// url_tools reaches DuckDB only through the C extension API v2, by way of its C++ wrapper duckdb::cxx
// (docs/adr/0001-duckdb-c-api-v2.md). This file holds the entrypoint, so it includes the entrypoint header;
// that header also brings the C API's error codes, which a bind error has to name.
#include "duckdb_cpp_extension.hpp"
#include "ada.h"
#include "psl_index.hpp"
#include "ankerl/unordered_dense.h"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <deque>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using duckdb::cxx::Arena;
using duckdb::cxx::Context;
using duckdb::cxx::Exception;
using duckdb::cxx::Extension;
using duckdb::cxx::Factory;
using duckdb::cxx::FunctionBindInput;
using duckdb::cxx::FunctionFallibility;
using duckdb::cxx::FunctionNullHandling;
using duckdb::cxx::FunctionStability;
using duckdb::cxx::idx_t;
using duckdb::cxx::InvalidInputException;
using duckdb::cxx::list_entry_t;
using duckdb::cxx::LogicalType;
using duckdb::cxx::LogicalTypeId;
using duckdb::cxx::ScalarExecutor;
using duckdb::cxx::ScalarFunction;
using duckdb::cxx::ValidityMask;
using duckdb::cxx::Value;
using duckdb::cxx::varchar_t;
using duckdb::cxx::Vector;
using duckdb::cxx::VectorView;

constexpr idx_t NO_INDEX = ~idx_t(0);

// How the values of a repeated query key are reported. The axis selects the result type, so it
// is resolved at bind time, never per row.
enum class QueryValuesMode : uint8_t { RAW, FIRST, LAST, ALL };

struct QueryValuesModeName {
	const char *name;
	QueryValuesMode mode;
};

// The modes each axis accepts, in the order its error messages list them. 'raw' is url_components'
// alone (hand back the query string and parse nothing); 'all' is not available where the result is
// a scalar.
constexpr QueryValuesModeName COMPONENT_MODES[] = {{"raw", QueryValuesMode::RAW},
                                                   {"first", QueryValuesMode::FIRST},
                                                   {"last", QueryValuesMode::LAST},
                                                   {"all", QueryValuesMode::ALL}};
constexpr QueryValuesModeName MAP_MODES[] = {
    {"all", QueryValuesMode::ALL}, {"first", QueryValuesMode::FIRST}, {"last", QueryValuesMode::LAST}};
constexpr QueryValuesModeName SCALAR_MODES[] = {{"first", QueryValuesMode::FIRST}, {"last", QueryValuesMode::LAST}};

// The axis's parameter name, the same in every function that has one.
constexpr const char *QUERY_VALUES_PARAMETER = "query_values";

struct ValuesAxis {
	const char *function_name;
	const QueryValuesModeName *modes;
	idx_t mode_count;
};

constexpr ValuesAxis URL_COMPONENTS_AXIS {"url_components", COMPONENT_MODES, std::size(COMPONENT_MODES)};
constexpr ValuesAxis QUERY_PARAMS_AXIS {"query_params", MAP_MODES, std::size(MAP_MODES)};
constexpr ValuesAxis QUERY_PARAMS_FROM_STRING_AXIS {"query_params_from_string", MAP_MODES, std::size(MAP_MODES)};
constexpr ValuesAxis QUERY_PARAMS_LOOSE_AXIS {"query_params_loose", MAP_MODES, std::size(MAP_MODES)};
constexpr ValuesAxis QUERY_PARAM_AXIS {"query_param", SCALAR_MODES, std::size(SCALAR_MODES)};

// query_params_from_string's pair separator.
constexpr const char *SEPARATOR_PARAMETER = "sep";

// The schemes whose tail after the host is text, not a URL path (docs/adr/0002-analytics-url-model.md).
constexpr const char *VERBATIM_PATH_SCHEMES_PARAMETER = "verbatim_path_schemes";

// The functions that take it, by name: a bind error names its function.
constexpr char URL_PATH_NAME[] = "url_path";
constexpr char URL_QUERY_NAME[] = "url_query";
constexpr char URL_FRAGMENT_NAME[] = "url_fragment";

// Every occurrence of every key, in arrival order; `next` chains the occurrences that share a
// key. One collection pass therefore serves all three value modes: 'first' and 'last' read the
// ends of a chain, 'all' walks it.
struct UrlToolsQueryValue {
	std::string_view value;
	idx_t next;
};

struct UrlToolsQueryParam {
	std::string_view key;
	idx_t first_value;
	idx_t last_value;
	idx_t count;
};

// One per execution thread (the init callback plants it), so a scan's threads never share it.
struct UrlToolsLocalState {
	std::vector<UrlToolsQueryParam> query_params;
	ankerl::unordered_dense::map<std::string_view, idx_t> query_param_index;
	std::vector<UrlToolsQueryValue> query_values;
	std::vector<std::pair<std::string, std::string>> decoded_pairs;
	// Sanitized copies of the keys/values that needed one. A deque, not a vector: the collection
	// holds views into these strings while more are still being appended.
	std::deque<std::string> sanitized;
	std::string url_buffer;
	// url_normalize's last base and its parse. A base repeats down its column — a constant, the page of a run of
	// links — so it is parsed once per run of equal values, not once per row.
	std::string base;
	std::optional<ada::result<ada::url_aggregator>> base_url;
};

void UrlToolsInitLocalState(ScalarFunction::InitInput &input) {
	input.SetInitData<UrlToolsLocalState>();
}

std::string_view StripLeadingChar(std::string_view input, char prefix) {
	if (!input.empty() && input.front() == prefix) {
		return input.substr(1);
	}
	return input;
}

std::string_view StripTrailingChar(std::string_view input, char suffix) {
	if (!input.empty() && input.back() == suffix) {
		return input.substr(0, input.size() - 1);
	}
	return input;
}

// The length of the well-formed UTF-8 sequence that starts at `pos`, or 0 when the byte there does
// not start one: a stray continuation byte, a lead byte the rest of the input cannot complete, an
// overlong encoding, a surrogate, a code point past U+10FFFF.
idx_t WellFormedSequenceLength(std::string_view value, idx_t pos) {
	uint32_t lead = static_cast<uint8_t>(value[pos]);
	idx_t length;
	uint32_t code_point;
	uint32_t overlong_mask;
	if (lead < 0x80U) {
		return 1;
	} else if ((lead & 0xE0U) == 0xC0U) {
		length = 2;
		code_point = lead & 0x1FU;
		overlong_mask = 0x000780U;
	} else if ((lead & 0xF0U) == 0xE0U) {
		length = 3;
		code_point = lead & 0x0FU;
		overlong_mask = 0x00F800U;
	} else if ((lead & 0xF8U) == 0xF0U) {
		length = 4;
		code_point = lead & 0x07U;
		overlong_mask = 0x1F0000U;
	} else {
		return 0;
	}
	if (value.size() - pos < length) {
		return 0;
	}
	for (idx_t index = 1; index < length; index++) {
		uint32_t continuation = static_cast<uint8_t>(value[pos + index]);
		if ((continuation & 0xC0U) != 0x80U) {
			return 0;
		}
		code_point = (code_point << 6U) | (continuation & 0x3FU);
	}
	if ((code_point & overlong_mask) == 0 || code_point > 0x10FFFFU || (code_point & 0x1FFF800U) == 0xD800U) {
		return 0;
	}
	return length;
}

bool IsWellFormedUtf8(std::string_view value) {
	idx_t pos = 0;
	// Almost every key and value is ASCII; that check is one pass the compiler vectorizes.
	while (pos < value.size() && static_cast<uint8_t>(value[pos]) < 0x80) {
		pos++;
	}
	while (pos < value.size()) {
		auto length = WellFormedSequenceLength(value, pos);
		if (length == 0) {
			return false;
		}
		pos += length;
	}
	return true;
}

// Replace each byte that does not start a well-formed sequence with U+FFFD and resume at the next
// byte, so the result is always valid UTF-8: per byte, not WHATWG maximal-subpart
// (test/sql/utf8_sanitize.test pins it).
std::string UrlToolsSanitizeUtf8(std::string_view value) {
	std::string out;
	out.reserve(value.size());
	idx_t pos = 0;
	while (pos < value.size()) {
		auto length = WellFormedSequenceLength(value, pos);
		if (length == 0) {
			out.append("\xEF\xBF\xBD");
			pos++;
		} else {
			out.append(value.substr(pos, length));
			pos += length;
		}
	}
	return out;
}

// Percent-decoding yields arbitrary bytes, and a DuckDB VARCHAR may not carry ill-formed UTF-8, so
// every key and value is repaired on the way into the collection — not on the way out. Sanitizing
// this early is what keeps map keys unique: distinct raw keys can collapse onto the same repaired
// string (every ill-formed byte becomes U+FFFD), and it is the repaired string that lands in the
// result, so it must be the one the dedup index sees.
std::string_view UrlToolsWellFormed(UrlToolsLocalState &local_state, std::string_view value) {
	if (IsWellFormedUtf8(value)) {
		return value;
	}
	return local_state.sanitized.emplace_back(UrlToolsSanitizeUtf8(value));
}

// Repeated keys keep first-occurrence order: the index map is only ever written on insert
// (try_emplace, never operator[]), so a repeat extends the key's value chain instead of moving
// the key to the back. One entry per key is what makes the written MAP valid — DuckDB does not
// check key uniqueness of a hand-written map vector.
//
// `override_from` is the first value index of an overriding pass: a key whose whole chain predates
// it was collected by a weaker source (query_params_loose collects the fragment's pseudo-query
// first, then lets the query override it), so its first occurrence here REPLACES that chain instead
// of extending it — while a repeat within the overriding pass appends as usual. A collection with
// nothing to override passes 0, which no chain can predate.
void UrlToolsPutQueryParam(UrlToolsLocalState &local_state, std::string_view key, std::string_view value,
                           idx_t override_from) {
	auto well_formed_key = UrlToolsWellFormed(local_state, key);
	auto value_index = local_state.query_values.size();
	local_state.query_values.push_back({UrlToolsWellFormed(local_state, value), NO_INDEX});

	auto [entry, inserted] =
	    local_state.query_param_index.try_emplace(well_formed_key, local_state.query_params.size());
	if (inserted) {
		local_state.query_params.push_back({well_formed_key, value_index, value_index, 1});
		return;
	}
	auto &param = local_state.query_params[entry->second];
	if (param.last_value < override_from) {
		param.first_value = value_index;
		param.last_value = value_index;
		param.count = 1;
		return;
	}
	local_state.query_values[param.last_value].next = value_index;
	param.last_value = value_index;
	param.count++;
}

void UrlToolsClearQueryParams(UrlToolsLocalState &local_state) {
	local_state.query_params.clear();
	local_state.query_param_index.clear();
	local_state.query_values.clear();
	local_state.decoded_pairs.clear();
	local_state.sanitized.clear();
}

// Splits a query string on a custom pair separator, mirroring the WHATWG form
// parsing that ada::url_search_params hardcodes for '&': empty segments are
// skipped, the key ends at the first '=', and each side decodes with the
// decoder ada uses for '&'. Decoded pairs are collected fully before taking views,
// so vector growth cannot invalidate them.
void UrlToolsCollectCustomSeparated(std::string_view query, std::string_view separator,
                                    UrlToolsLocalState &local_state) {
	auto &pairs = local_state.decoded_pairs;
	auto input = query;
	while (!input.empty()) {
		auto separator_index = input.find(separator);
		auto current = separator_index == std::string_view::npos ? input : input.substr(0, separator_index);
		if (!current.empty()) {
			auto equal = current.find('=');
			auto name = equal == std::string_view::npos ? current : current.substr(0, equal);
			auto value = equal == std::string_view::npos ? std::string_view() : current.substr(equal + 1);
			pairs.emplace_back(ada::unicode::form_urlencoded_decode(name), ada::unicode::form_urlencoded_decode(value));
		}
		if (separator_index == std::string_view::npos) {
			break;
		}
		input.remove_prefix(separator_index + separator.size());
	}
	for (const auto &pair : pairs) {
		UrlToolsPutQueryParam(local_state, pair.first, pair.second, 0);
	}
}

// Collects the decoded pairs of a raw (undecoded, no leading '?') query string into local_state.
// The collected views point into `params` or local_state.decoded_pairs, so both must outlive
// every read of the collection — hence `params` is owned by the caller, not by this function.
void UrlToolsCollectQueryParams(std::string_view query, std::string_view separator, ada::url_search_params &params,
                                UrlToolsLocalState &local_state) {
	if (query.empty()) {
		return;
	}
	if (separator == "&") {
		// Construct rather than reset: reset copies its input first, in case it points into the object itself.
		params = ada::url_search_params(query);
		local_state.query_params.reserve(params.size());
		for (const auto &entry : params) {
			UrlToolsPutQueryParam(local_state, entry.first, entry.second, 0);
		}
	} else {
		UrlToolsCollectCustomSeparated(query, separator, local_state);
	}
}

// A VARCHAR vector being filled: its data, its string heap and its validity, fetched once per
// (re)allocation of the vector. Every row written states its own validity, because the vector may
// carry the bits of an earlier chunk. The text is valid UTF-8 by construction — repaired on the way
// into the collection, or read from a VARCHAR — so it is copied into the heap unchecked.
struct StringColumn {
	explicit StringColumn(Vector vec)
	    : heap(vec.GetHeap()), data(vec.GetDataMutable<varchar_t>()), validity(vec.GetValidityMutable()) {
	}

	void Write(idx_t row, std::string_view text) {
		data[row] = heap.AddStringUnsafe(text);
		validity.SetValid(row);
	}

	void WriteNull(idx_t row) {
		validity.SetInvalid(row);
	}

	void Write(idx_t row, std::optional<std::string_view> text) {
		if (text) {
			Write(row, *text);
		} else {
			WriteNull(row);
		}
	}

	Arena heap;
	varchar_t *data;
	ValidityMask validity;
};

// A MAP vector is physically LIST(STRUCT(key, value)): entries are appended to the list child and
// each row stamps its own (offset, length). The child grows geometrically, so a chunk pays a handful
// of reallocations rather than one per row — but a grow moves the buffers, so the child columns are
// re-fetched after every one.
struct UrlToolsMapWriter {
	UrlToolsMapWriter(Vector map_vec, QueryValuesMode mode)
	    : entries(map_vec.GetChild(0)), rows(map_vec.GetDataMutable<list_entry_t>()),
	      row_validity(map_vec.GetValidityMutable()), mode(mode), columns(FetchColumns(entries, mode)) {
	}

	// The key is written as it stands and the value is not: an empty key is a key ('?=1' carries
	// one), while an empty value is the extension's NULL — '?flag', '?a=' and a key the query never
	// mentions all answer alike. What separates the first two from the third is the key, which the
	// map keeps either way, so nothing the map could say is lost by saying it once.
	void WriteRow(idx_t row, UrlToolsLocalState &local_state) {
		auto &params = local_state.query_params;
		ReserveEntries(entry_count + params.size());
		auto offset = entry_count;
		if (mode == QueryValuesMode::ALL) {
			ReserveValues(value_count + local_state.query_values.size());
			for (const auto &param : params) {
				columns.keys.Write(entry_count, param.key);
				columns.value_lists[entry_count] = list_entry_t {value_count, param.count};
				columns.value_list_validity.SetValid(entry_count);
				for (auto value = param.first_value; value != NO_INDEX; value = local_state.query_values[value].next) {
					WriteValue(columns.values, value_count, local_state.query_values[value].value);
					value_count++;
				}
				entry_count++;
			}
		} else {
			for (const auto &param : params) {
				columns.keys.Write(entry_count, param.key);
				auto value = mode == QueryValuesMode::FIRST ? param.first_value : param.last_value;
				WriteValue(columns.values, entry_count, local_state.query_values[value].value);
				entry_count++;
			}
		}
		rows[row] = list_entry_t {offset, params.size()};
		row_validity.SetValid(row);
	}

	void WriteNullRow(idx_t row) {
		WriteEmptyRange(row);
		row_validity.SetInvalid(row);
	}

	// A NULL map still carries a list entry; point it at an empty range so nothing reads past the
	// child's size. A struct field's NULL bit is set with its struct row, so that field needs only this.
	void WriteEmptyRange(idx_t row) {
		rows[row] = list_entry_t {entry_count, 0};
	}

	// Trims the children from their reserved capacity down to what was written.
	void Finish() {
		entries.SetSize(entry_count);
		if (mode == QueryValuesMode::ALL) {
			entries.GetChild(1).GetChild(0).SetSize(value_count);
		}
	}

private:
	// The columns a row writes into, fetched from the entries as they stand — on creation and after every
	// grow, since a grow moves the buffers.
	struct Columns {
		StringColumn keys;
		// A VARCHAR column for 'first' and 'last'; for 'all', the elements of the per-key value lists.
		StringColumn values;
		// 'all' only: the per-key (offset, length) entries of the LIST(VARCHAR) value column.
		list_entry_t *value_lists;
		ValidityMask value_list_validity;
	};

	static Columns FetchColumns(const Vector &entries, QueryValuesMode mode) {
		auto value_column = entries.GetChild(1);
		if (mode != QueryValuesMode::ALL) {
			return {StringColumn(entries.GetChild(0)), StringColumn(std::move(value_column)), nullptr,
			        ValidityMask {nullptr}};
		}
		auto value_lists = value_column.GetDataMutable<list_entry_t>();
		auto value_list_validity = value_column.GetValidityMutable();
		return {StringColumn(entries.GetChild(0)), StringColumn(value_column.GetChild(0)), value_lists,
		        value_list_validity};
	}

	static void WriteValue(StringColumn &column, idx_t index, std::string_view text) {
		if (text.empty()) {
			column.WriteNull(index);
		} else {
			column.Write(index, text);
		}
	}

	static idx_t GrownCapacity(idx_t capacity, idx_t needed) {
		return std::max(needed, capacity * 2);
	}

	void ReserveEntries(idx_t needed) {
		if (needed <= entry_capacity) {
			return;
		}
		entry_capacity = GrownCapacity(entry_capacity, needed);
		entries.SetSize(entry_capacity);
		columns = FetchColumns(entries, mode);
	}

	void ReserveValues(idx_t needed) {
		if (needed <= value_capacity) {
			return;
		}
		value_capacity = GrownCapacity(value_capacity, needed);
		auto value_strings = entries.GetChild(1).GetChild(0);
		value_strings.SetSize(value_capacity);
		columns.values = StringColumn(std::move(value_strings));
	}

	Vector entries;
	list_entry_t *rows;
	ValidityMask row_validity;
	QueryValuesMode mode;
	Columns columns;
	idx_t entry_count = 0;
	idx_t entry_capacity = 0;
	idx_t value_count = 0;
	idx_t value_capacity = 0;
};

// Collects `query` and writes it as one map row. `params` owns the decoded strings the collected
// views point at, so the collect and the write must share one scope.
void UrlToolsWriteQueryParamsMap(UrlToolsMapWriter &writer, idx_t row, std::string_view query,
                                 std::string_view separator, UrlToolsLocalState &local_state) {
	ada::url_search_params params;
	UrlToolsCollectQueryParams(query, separator, params, local_state);
	writer.WriteRow(row, local_state);
	UrlToolsClearQueryParams(local_state);
}

// The placeholder scheme a relative input is parsed under; a serialization of that input drops it again.
constexpr std::string_view RELATIVE_PLACEHOLDER = "relative:";

// Shared URL-input handling: absolute URLs of any scheme parse as-is; a single
// leading slash is a relative path (raw URL logs often carry bare paths), parsed
// via a placeholder scheme; a double slash is a protocol-relative URL, which is
// ambiguous without a base and treated as unparseable.
struct UrlToolsParsedInput {
	ada::result<ada::url_aggregator> url;
	bool relative;
};

// Whether a '/'-input is a path or a protocol-relative URL, ada decides: it drops an ASCII tab or newline
// anywhere in the input before it parses (WHATWG), so '/\t/host/p' is '//host/p'. A '/'-input that the
// placeholder scheme gives an authority is protocol-relative: unparseable, as any input without a scheme.
UrlToolsParsedInput UrlToolsParseInput(std::string_view raw, UrlToolsLocalState &local_state) {
	if (!raw.empty() && raw.front() == '/') {
		local_state.url_buffer.assign(RELATIVE_PLACEHOLDER);
		local_state.url_buffer.append(raw);
		auto url = ada::parse<ada::url_aggregator>(local_state.url_buffer);
		if (url && url->has_hostname()) {
			return {tl::unexpected(ada::errors::type_error), false};
		}
		return {std::move(url), true};
	}
	return {ada::parse<ada::url_aggregator>(raw), false};
}

// A fragment carries parameters only when it is SHAPED like a query, and what it is shaped like is
// decided by the text in FRONT of its first '?'. A '=' there means the fragment already IS a query
// string ('#access_token=t&next=/page?x=1', the OAuth implicit flow), so the whole of it is parsed
// and a '?' inside a value is just a character. Without that '=' the front is a route and its first
// '?' opens the parameters ('#/cart?utm_source=push', the single-page-app shape) — first, not last:
// a query starts where the first '?' is, and a later '?' sits inside a value, exactly as it does in a
// real URL. A fragment with neither is a plain anchor ('#top') and stays out.
std::string_view UrlToolsFragmentQuery(std::string_view fragment) {
	auto question = fragment.find('?');
	if (fragment.substr(0, question).find('=') != std::string_view::npos) {
		return fragment;
	}
	if (question != std::string_view::npos) {
		return fragment.substr(question + 1);
	}
	return {};
}

// The same question for a string that is not a URL at all (a page title, a half-expanded macro
// template): parameters start at its FIRST '?' — everything before it is prose — or the whole string
// is one query when it has no '?' but does have a '='.
std::string_view UrlToolsLooseQuery(std::string_view raw) {
	auto question = raw.find('?');
	if (question != std::string_view::npos) {
		return raw.substr(question + 1);
	}
	return raw.find('=') == std::string_view::npos ? std::string_view() : raw;
}

// One URL parse decides which of the two readings the input gets. A parseable one has both a
// fragment and a query, and they are not peers: the fragment's pseudo-query is the base, the query
// overrides it key by key (a key the query carries drops the fragment's values for it entirely).
// Anything that does not parse falls back on the string's own shape.
//
// Both collections own the decoded strings the collected views point at, so the caller owns them —
// they must outlive the map write, the fragment's as much as the query's.
void UrlToolsCollectLooseParams(std::string_view raw, ada::url_search_params &fragment_params,
                                ada::url_search_params &query_params, UrlToolsLocalState &local_state) {
	auto parsed = UrlToolsParseInput(raw, local_state);
	if (!parsed.url) {
		query_params = ada::url_search_params(UrlToolsLooseQuery(raw));
		for (const auto &entry : query_params) {
			UrlToolsPutQueryParam(local_state, entry.first, entry.second, 0);
		}
		return;
	}
	fragment_params = ada::url_search_params(UrlToolsFragmentQuery(StripLeadingChar(parsed.url->get_hash(), '#')));
	for (const auto &entry : fragment_params) {
		UrlToolsPutQueryParam(local_state, entry.first, entry.second, 0);
	}
	// Everything collected so far is fragment-side, so the current value count is the boundary the
	// overriding pass measures a key's chain against.
	auto override_from = local_state.query_values.size();
	query_params = ada::url_search_params(StripLeadingChar(parsed.url->get_search(), '?'));
	for (const auto &entry : query_params) {
		UrlToolsPutQueryParam(local_state, entry.first, entry.second, override_from);
	}
}

// An empty component is no component. WHATWG's own getters already collapse an absent query onto an
// empty one ('https://x/p' and 'https://x/p?' both read ''), and the distinctions the parser could
// still draw — an opaque path's missing host against a file URL's empty one — are not distinctions a
// caller acts on. So the extension draws none of them and answers NULL for all of it: one spelling
// of "nothing is here", never an empty string. The single empty string that survives anywhere is a
// MAP key, where it IS the key and nothing is missing.
std::optional<std::string_view> NullIfEmpty(std::string_view value) {
	if (value.empty()) {
		return std::nullopt;
	}
	return value;
}

// One parsed input as every component reader sees it. `verbatim` says the caller declared its tail
// after the host verbatim (docs/adr/0002-analytics-url-model.md); only the functions that take
// verbatim_path_schemes set it, from the scheme.
struct UrlRow {
	const ada::url_aggregator &url;
	bool relative;
	std::string_view raw;
	bool verbatim = false;
};

// One reader per component, shared by the accessors and by url_components' struct: the two spellings
// of "the scheme of this URL" are the same code, so they cannot drift apart. A relative input has no
// authority, so scheme, host and port are absent together. A scheme needs no emptiness check: a URL
// that parses at all carries one. A verbatim tail is read only here, so it reaches every function the
// same way: the path is the text, and there is no query or fragment to read out of it.
using UrlStringField = std::optional<std::string_view> (*)(const UrlRow &);

std::optional<std::string_view> UrlSchemeField(const UrlRow &row) {
	if (row.relative) {
		return std::nullopt;
	}
	return StripTrailingChar(row.url.get_protocol(), ':');
}

// A relative input has no scheme of its own — the placeholder is the extension's, never the caller's —
// so it is never verbatim.
bool IsVerbatimPathScheme(const std::vector<std::string> &schemes, std::optional<std::string_view> scheme) {
	return scheme && std::find(schemes.begin(), schemes.end(), *scheme) != schemes.end();
}

std::optional<std::string_view> UrlHostField(const UrlRow &row) {
	if (row.relative) {
		return std::nullopt;
	}
	return NullIfEmpty(row.url.get_hostname());
}

// WHATWG strips these from both ends of the input before parsing.
bool IsC0ControlOrSpace(char c) {
	return static_cast<uint8_t>(c) <= 0x20;
}

// The tail of the raw input after the host, byte for byte: ada's own components are its serialization,
// which percent-encodes the text, cuts it at '?' and '#' and drops the whitespace WHATWG strips. The
// input parsed with a scheme, so its first ':' ends that scheme. ada says whether an authority follows;
// if one does, the two '/' that open it are the next two in the input — WHATWG drops the tabs and
// newlines between them — and the host ends at the first '/', '?' or '#' after them, as WHATWG ends a
// non-special authority. Without any of those the host runs to the C0 controls and spaces WHATWG strips
// from the end, and they are the tail. Without an authority the tail starts right after the ':'.
std::optional<std::string_view> VerbatimPathField(const ada::url_aggregator &url, std::string_view raw) {
	auto tail = raw.find(':') + 1;
	if (url.has_hostname()) {
		auto second_slash = raw.find('/', raw.find('/', tail) + 1);
		tail = raw.find_first_of("/?#", second_slash + 1);
		if (tail == std::string_view::npos) {
			tail = raw.size();
			while (tail > second_slash + 1 && IsC0ControlOrSpace(raw[tail - 1])) {
				tail--;
			}
		}
	}
	return NullIfEmpty(raw.substr(tail));
}

std::optional<std::string_view> UrlPathField(const UrlRow &row) {
	if (row.verbatim) {
		return VerbatimPathField(row.url, row.raw);
	}
	return NullIfEmpty(row.url.get_pathname());
}

std::optional<std::string_view> UrlQueryField(const UrlRow &row) {
	if (row.verbatim) {
		return std::nullopt;
	}
	return NullIfEmpty(StripLeadingChar(row.url.get_search(), '?'));
}

std::optional<std::string_view> UrlFragmentField(const UrlRow &row) {
	if (row.verbatim) {
		return std::nullopt;
	}
	return NullIfEmpty(StripLeadingChar(row.url.get_hash(), '#'));
}

// ada normalizes the port away when it equals the scheme's default (WHATWG), and reports what is
// left as an already-validated 16-bit decimal — so the conversion cannot fail.
std::optional<uint16_t> UrlPortField(const UrlRow &row) {
	if (row.relative || !row.url.has_port()) {
		return std::nullopt;
	}
	auto port = row.url.get_port();
	uint16_t value = 0;
	std::from_chars(port.data(), port.data() + port.size(), value);
	return value;
}

// A bind error the caller made. The code makes DuckDB report it as its own Binder Error, as it
// reports an unknown argument name.
[[noreturn]] void ThrowBinderError(const std::string &message) {
	throw Exception(DUCKDB_V2_ERROR_QUERY_BINDER, message);
}

std::string QueryParamsMapTypeName(QueryValuesMode mode) {
	return mode == QueryValuesMode::ALL ? "MAP(VARCHAR, VARCHAR[])" : "MAP(VARCHAR, VARCHAR)";
}

// The query_values axis selects the shape of the query field: 'raw' hands back the undecoded query
// string and collects nothing, the parsed modes hand back a MAP whose value type is what the mode
// promises.
std::string UrlComponentsTypeName(QueryValuesMode mode) {
	auto query_field =
	    mode == QueryValuesMode::RAW ? std::string("query VARCHAR") : "query_params " + QueryParamsMapTypeName(mode);
	return "STRUCT(scheme VARCHAR, host VARCHAR, port USMALLINT, path VARCHAR, " + query_field + ", fragment VARCHAR)";
}

std::string ValuesAxisModeList(const ValuesAxis &axis) {
	std::string names;
	for (idx_t index = 0; index < axis.mode_count; index++) {
		if (index > 0) {
			names += ", ";
		}
		names += "'" + std::string(axis.modes[index].name) + "'";
	}
	return names;
}

// An argument the binder has to resolve — the axis, which selects the result type, and the
// separator — is a constant of the call: a column reference or a NULL is a caller bug, loud here.
// `expected` completes the error messages ("one of 'all', 'first', 'last'").
//
// The resolve-types pass sees the argument before DuckDB's implicit cast to VARCHAR, so an ENUM
// arrives as an ENUM and is cast here, through the client's casts as DuckDB's own would be. An
// unresolved placeholder propagates DuckDB's own "not resolved" error, which defers the bind to
// EXECUTE; an expression that fails to evaluate propagates its own error.
Value BindConstantArgument(FunctionBindInput &input, const char *function_name, const char *parameter_name,
                           const std::string &expected) {
	// The parameter has a default, so the call always carries it: the binder places a named, positional or
	// defaulted argument at its signature position, and FindArg reads that position from the signature.
	// Only a registration without the parameter finds nothing.
	auto index = input.FindArg(parameter_name);
	if (!index) {
		throw InvalidInputException(std::string(function_name) + " is registered without the parameter " +
		                            parameter_name);
	}
	std::optional<Value> value;
	try {
		value = input.GetConstantArgument(*index);
	} catch (const Exception &error) {
		if (error.GetCode() != DUCKDB_V2_ERROR_QUERY_BINDER) {
			throw;
		}
		ThrowBinderError(std::string(function_name) + ": " + parameter_name + " must be a constant, " + expected);
	}
	if (value->IsNull()) {
		ThrowBinderError(std::string(function_name) + ": " + parameter_name + " must not be NULL, expected " +
		                 expected);
	}
	return *std::move(value);
}

std::string BindConstantStringArgument(FunctionBindInput &input, const char *function_name, const char *parameter_name,
                                       const std::string &expected) {
	auto value = BindConstantArgument(input, function_name, parameter_name, expected);
	auto &factory = input.GetContext().GetFactory();
	auto text = value.Cast(factory, factory.CreateType(LogicalTypeId::VARCHAR));
	return std::string(text.Get<varchar_t>().view());
}

// The schemes in the lower case ada gives every scheme, so a match ignores case. A special scheme is a
// caller bug: its tail is always a URL path, and its host ends by rules of its own ('\\' as '/', no "//"
// needed), which the raw tail does not follow. The bind pass sees the list already cast to VARCHAR[].
std::vector<std::string> BindVerbatimPathSchemes(FunctionBindInput &input, const char *function_name) {
	const std::string expected = "a list of schemes";
	auto list = BindConstantArgument(input, function_name, VERBATIM_PATH_SCHEMES_PARAMETER, expected);
	auto count = list.GetChildCount();
	std::vector<std::string> schemes;
	schemes.reserve(count);
	for (idx_t index = 0; index < count; index++) {
		auto element = list.GetChild(index);
		if (element.IsNull()) {
			ThrowBinderError(std::string(function_name) + ": " + VERBATIM_PATH_SCHEMES_PARAMETER +
			                 " must not contain NULL, expected " + expected);
		}
		std::string scheme(element.Get<varchar_t>().view());
		for (auto &c : scheme) {
			if (c >= 'A' && c <= 'Z') {
				c = static_cast<char>(c - 'A' + 'a');
			}
		}
		if (ada::scheme::is_special(scheme)) {
			ThrowBinderError(std::string(function_name) + ": " + VERBATIM_PATH_SCHEMES_PARAMETER + " must not hold '" +
			                 scheme + "', a special scheme always has a URL path");
		}
		schemes.push_back(std::move(scheme));
	}
	return schemes;
}

std::string BindValuesAxisArgument(FunctionBindInput &input, const ValuesAxis &axis) {
	return BindConstantStringArgument(input, axis.function_name, QUERY_VALUES_PARAMETER,
	                                  "one of " + ValuesAxisModeList(axis));
}

QueryValuesMode LookupQueryValuesMode(const std::string &name, const ValuesAxis &axis) {
	for (idx_t index = 0; index < axis.mode_count; index++) {
		if (name == axis.modes[index].name) {
			return axis.modes[index].mode;
		}
	}
	ThrowBinderError(std::string(axis.function_name) + ": unknown " + QUERY_VALUES_PARAMETER + " '" + name +
	                 "', expected one of " + ValuesAxisModeList(axis));
}

QueryValuesMode BindQueryValuesMode(FunctionBindInput &input, const ValuesAxis &axis) {
	return LookupQueryValuesMode(BindValuesAxisArgument(input, axis), axis);
}

struct QueryValuesBindData {
	QueryValuesMode mode;

	bool operator==(const QueryValuesBindData &other) const {
		return mode == other.mode;
	}
};

// The axis selects the result type, so the resolve-types pass reads it; the bind pass reads it again
// for the bind data, which only that pass may set. Both run on every bind, including the re-bind of
// a deserialized plan, so the bind data needs no serialization of its own.
template <const ValuesAxis &AXIS>
void ResolveQueryParamsMapType(ScalarFunction::ResolveTypesInput &input) {
	auto mode = BindQueryValuesMode(input, AXIS);
	input.SetReturnType(input.GetContext().GetFactory().ParseType(QueryParamsMapTypeName(mode)));
}

void ResolveUrlComponentsType(ScalarFunction::ResolveTypesInput &input) {
	auto mode = BindQueryValuesMode(input, URL_COMPONENTS_AXIS);
	input.SetReturnType(input.GetContext().GetFactory().ParseType(UrlComponentsTypeName(mode)));
}

template <const ValuesAxis &AXIS>
void BindQueryValues(ScalarFunction::BindInput &input) {
	input.SetBindData<QueryValuesBindData>(QueryValuesBindData {BindQueryValuesMode(input, AXIS)});
}

struct UrlComponentsBindData {
	QueryValuesMode mode;
	std::vector<std::string> verbatim_path_schemes;

	bool operator==(const UrlComponentsBindData &other) const {
		return mode == other.mode && verbatim_path_schemes == other.verbatim_path_schemes;
	}
};

void BindUrlComponents(ScalarFunction::BindInput &input) {
	const auto &axis = URL_COMPONENTS_AXIS;
	input.SetBindData<UrlComponentsBindData>(
	    UrlComponentsBindData {BindQueryValuesMode(input, axis), BindVerbatimPathSchemes(input, axis.function_name)});
}

// The bind data of the tail accessors is the list itself: a vector compares as the engine needs.
// The function's name is a template argument because it names the caller's errors.
template <const char *FUNCTION_NAME>
void BindVerbatimPathSchemesOnly(ScalarFunction::BindInput &input) {
	input.SetBindData<std::vector<std::string>>(BindVerbatimPathSchemes(input, FUNCTION_NAME));
}

struct QueryParamsFromStringBindData {
	QueryValuesMode mode;
	std::string separator;

	bool operator==(const QueryParamsFromStringBindData &other) const {
		return mode == other.mode && separator == other.separator;
	}
};

// The separator is a constant of the call, so an empty one is a bind error and the function never
// fails at runtime: DuckDB may then evaluate it once per storage dictionary value instead of once
// per row.
void BindQueryParamsFromString(ScalarFunction::BindInput &input) {
	const auto &axis = QUERY_PARAMS_FROM_STRING_AXIS;
	auto separator = BindConstantStringArgument(input, axis.function_name, SEPARATOR_PARAMETER, "a non-empty string");
	if (separator.empty()) {
		ThrowBinderError(std::string(axis.function_name) + ": " + SEPARATOR_PARAMETER + " must not be empty");
	}
	input.SetBindData<QueryParamsFromStringBindData>(
	    QueryParamsFromStringBindData {BindQueryValuesMode(input, axis), std::move(separator)});
}

void BindQueryParam(ScalarFunction::BindInput &input) {
	auto name = BindValuesAxisArgument(input, QUERY_PARAM_AXIS);
	// 'all' is a legal mode on every map-returning function; a scalar result cannot carry a list, so
	// name the function that hands one back rather than only listing what is allowed here.
	if (name == "all") {
		ThrowBinderError("query_param: query_values 'all' has no scalar result, use query_params(url, 'all')");
	}
	input.SetBindData<QueryValuesBindData>(QueryValuesBindData {LookupQueryValuesMode(name, QUERY_PARAM_AXIS)});
}

std::string_view VarcharArgument(const VectorView &view, idx_t row) {
	return view.Data<varchar_t>()[view.SelAt(row)].view();
}

// url_components(url [, query_values [, verbatim_path_schemes]]) -> STRUCT(scheme, host, port, path, query VARCHAR |
// query_params MAP, fragment). Total over arbitrary input: unparseable values yield a NULL row instead of an error, so
// one junk value cannot fail a whole scan.
void UrlComponentsScalarFun(ScalarFunction::ExecInput &input) {
	auto &local_state = input.GetInitData<UrlToolsLocalState>();
	auto &bind_data = input.GetBindData<UrlComponentsBindData>();
	auto mode = bind_data.mode;
	auto urls = input.GetArg(0).GetView();
	auto count = input.GetRowCount();
	auto result = input.GetResult();
	// SetNull below checks its row against the vector's size, so the size comes first: it may reallocate,
	// which would invalidate every pointer fetched before it.
	result.SetSize(count);
	auto row_validity = result.GetValidityMutable();

	StringColumn scheme(result.GetChild(0));
	StringColumn host(result.GetChild(1));
	auto port_vec = result.GetChild(2);
	auto ports = port_vec.GetDataMutable<uint16_t>();
	auto port_validity = port_vec.GetValidityMutable();
	StringColumn path(result.GetChild(3));
	StringColumn fragment(result.GetChild(5));
	// The query field: the raw string, or the map the parsed modes collect.
	std::optional<StringColumn> query;
	std::optional<UrlToolsMapWriter> query_params;
	if (mode == QueryValuesMode::RAW) {
		query.emplace(result.GetChild(4));
	} else {
		query_params.emplace(result.GetChild(4), mode);
	}

	// A NULL struct row requires NULL fields, which SetNull sets with it. It leaves a NULL map's list entry
	// alone, and that entry still has to point inside the map's child.
	auto write_null_row = [&](idx_t row) {
		result.SetNull(row);
		if (query_params) {
			query_params->WriteEmptyRange(row);
		}
	};

	for (idx_t row = 0; row < count; row++) {
		if (!urls.IsValid(row)) {
			write_null_row(row);
			continue;
		}
		auto raw = VarcharArgument(urls, row);
		if (raw.empty()) {
			write_null_row(row);
			continue;
		}
		auto parsed = UrlToolsParseInput(raw, local_state);
		if (!parsed.url) {
			write_null_row(row);
			continue;
		}
		UrlRow url {*parsed.url, parsed.relative, raw};
		auto scheme_text = UrlSchemeField(url);
		url.verbatim = IsVerbatimPathScheme(bind_data.verbatim_path_schemes, scheme_text);

		row_validity.SetValid(row);
		scheme.Write(row, scheme_text);
		host.Write(row, UrlHostField(url));
		auto port = UrlPortField(url);
		if (port) {
			ports[row] = *port;
			port_validity.SetValid(row);
		} else {
			port_validity.SetInvalid(row);
		}
		path.Write(row, UrlPathField(url));
		auto query_text = UrlQueryField(url);
		if (query) {
			query->Write(row, query_text);
		} else {
			UrlToolsWriteQueryParamsMap(*query_params, row, query_text.value_or(std::string_view()), "&", local_state);
		}
		fragment.Write(row, UrlFragmentField(url));
	}

	if (query_params) {
		query_params->Finish();
	}
}

// Every map-returning function shares one result shape: a map vector written row by row from the first
// argument, NULL for a NULL input. Only where a row's parameters come from differs, so that is all a
// caller writes.
template <class WriteRow>
void UrlToolsWriteMapResult(ScalarFunction::ExecInput &input, QueryValuesMode mode, WriteRow write_row) {
	auto texts = input.GetArg(0).GetView();
	auto count = input.GetRowCount();
	UrlToolsMapWriter writer(input.GetResult(), mode);
	for (idx_t row = 0; row < count; row++) {
		if (!texts.IsValid(row)) {
			writer.WriteNullRow(row);
			continue;
		}
		write_row(writer, row, VarcharArgument(texts, row));
	}
	writer.Finish();
}

// query_params(url [, query_values]) -> MAP of decoded query parameters. Accepts the same inputs as
// url_components; anything without a parseable query yields an empty map, so downstream key access stays
// uniform. NULL input is the one NULL map: it is the absence of a URL, not of parameters.
void QueryParamsScalarFun(ScalarFunction::ExecInput &input) {
	auto &local_state = input.GetInitData<UrlToolsLocalState>();
	UrlToolsWriteMapResult(input, input.GetBindData<QueryValuesBindData>().mode,
	                       [&](UrlToolsMapWriter &writer, idx_t row, std::string_view url) {
		                       auto parsed = UrlToolsParseInput(url, local_state);
		                       auto query =
		                           parsed.url ? StripLeadingChar(parsed.url->get_search(), '?') : std::string_view();
		                       UrlToolsWriteQueryParamsMap(writer, row, query, "&", local_state);
	                       });
}

// query_params_loose(text [, query_values]) -> MAP from a string that CARRIES parameters without having to
// be a well-formed URL: a single-page-app fragment ('#/cart?utm_source=push'), a page title with a query
// tail, a bare query string. What it does NOT collect is the point: a plain anchor ('#top') and prose are
// not parameters, so a fragment needs a '?' or a '=' before it counts. A URL can carry both, and then a key
// its query carries replaces every value the fragment gave that key.
void QueryParamsLooseScalarFun(ScalarFunction::ExecInput &input) {
	auto &local_state = input.GetInitData<UrlToolsLocalState>();
	UrlToolsWriteMapResult(input, input.GetBindData<QueryValuesBindData>().mode,
	                       [&](UrlToolsMapWriter &writer, idx_t row, std::string_view text) {
		                       ada::url_search_params fragment_params;
		                       ada::url_search_params query_params;
		                       UrlToolsCollectLooseParams(text, fragment_params, query_params, local_state);
		                       writer.WriteRow(row, local_state);
		                       UrlToolsClearQueryParams(local_state);
	                       });
}

// query_params_from_string(query [, sep [, query_values]]) -> MAP from a bare query string (no URL around
// it); a leading '?' is tolerated. The separator comes from the bind data.
void QueryParamsFromStringScalarFun(ScalarFunction::ExecInput &input) {
	auto &local_state = input.GetInitData<UrlToolsLocalState>();
	auto &bind_data = input.GetBindData<QueryParamsFromStringBindData>();
	std::string_view separator(bind_data.separator);
	UrlToolsWriteMapResult(input, bind_data.mode, [&](UrlToolsMapWriter &writer, idx_t row, std::string_view query) {
		UrlToolsWriteQueryParamsMap(writer, row, StripLeadingChar(query, '?'), separator, local_state);
	});
}

// query_param(url, key [, query_values]) -> the decoded value of one key. It stops at that value: no map is
// built and no per-key collection happens, which is the whole reason to reach for it instead of
// query_params(url)[key]. An absent key, a valueless key ('?flag') and a key with an empty value ('?a=') all
// answer NULL — the same answer query_params(url)[key] gives, since an empty value is written as NULL there
// too. A caller who needs to tell them apart asks the map for its keys, which is where that fact lives.
void QueryParamScalarFun(ScalarFunction::ExecInput &input) {
	auto &local_state = input.GetInitData<UrlToolsLocalState>();
	auto mode = input.GetBindData<QueryValuesBindData>().mode;
	auto urls = input.GetArg(0);
	auto keys = input.GetArg(1);
	auto result = input.GetResult();
	auto heap = result.GetHeap();
	// The axis is read from the bind data, so the executor is handed only the url and key columns.
	ScalarExecutor::Execute<std::optional<varchar_t>, varchar_t, varchar_t>(
	    urls, keys, result, input.GetRowCount(),
	    [&](const varchar_t &url, const varchar_t &key_input) -> std::optional<varchar_t> {
		    auto parsed = UrlToolsParseInput(url.view(), local_state);
		    if (!parsed.url) {
			    return std::nullopt;
		    }
		    ada::url_search_params params(StripLeadingChar(parsed.url->get_search(), '?'));

		    // The map's keys are the sanitized ones, so the comparison has to run against those too —
		    // otherwise a key with ill-formed bytes would be unreachable through this function.
		    local_state.sanitized.clear();
		    auto key = key_input.view();
		    std::optional<std::string_view> found;
		    for (const auto &entry : params) {
			    if (UrlToolsWellFormed(local_state, entry.first) != key) {
				    continue;
			    }
			    found = entry.second;
			    if (mode == QueryValuesMode::FIRST) {
				    break;
			    }
		    }
		    if (!found || found->empty()) {
			    return std::nullopt;
		    }
		    return heap.AddStringUnsafe(UrlToolsWellFormed(local_state, *found));
	    });
}

// url_scheme / url_host / url_path / url_query / url_fragment (url) -> one component of the URL.
// What they do NOT do is why they exist: one parse, one field read, no query parsing, no map, no
// struct — the cost of url_components(url, 'raw') without the five fields the caller did not ask for.
// Each equals that struct's field on every input because both read it through the same function.
// The accessors of the tail after the host also take verbatim_path_schemes, which their bind reads
// into the bind data; the executor is handed only the url column.
template <UrlStringField GetField, bool TAKES_VERBATIM_PATH_SCHEMES>
void UrlStringAccessorFun(ScalarFunction::ExecInput &input) {
	auto &local_state = input.GetInitData<UrlToolsLocalState>();
	const std::vector<std::string> *schemes = nullptr;
	if constexpr (TAKES_VERBATIM_PATH_SCHEMES) {
		schemes = &input.GetBindData<std::vector<std::string>>();
	}
	auto result = input.GetResult();
	auto heap = result.GetHeap();
	ScalarExecutor::Execute<std::optional<varchar_t>, varchar_t>(
	    input.GetArg(0), result, input.GetRowCount(), [&](const varchar_t &url) -> std::optional<varchar_t> {
		    auto parsed = UrlToolsParseInput(url.view(), local_state);
		    if (!parsed.url) {
			    return std::nullopt;
		    }
		    UrlRow row {*parsed.url, parsed.relative, url.view()};
		    if (schemes && !schemes->empty()) {
			    row.verbatim = IsVerbatimPathScheme(*schemes, UrlSchemeField(row));
		    }
		    auto field = GetField(row);
		    if (!field) {
			    return std::nullopt;
		    }
		    return heap.AddStringUnsafe(*field);
	    });
}

// url_port(url) -> USMALLINT. The one accessor whose component is not text; the same NULLs
// (unparseable input, relative input, no port, the scheme's default port) reach it as one nullopt.
void UrlPortScalarFun(ScalarFunction::ExecInput &input) {
	auto &local_state = input.GetInitData<UrlToolsLocalState>();
	ScalarExecutor::Execute<std::optional<uint16_t>, varchar_t>(
	    input, [&](const varchar_t &url) -> std::optional<uint16_t> {
		    auto parsed = UrlToolsParseInput(url.view(), local_state);
		    if (!parsed.url) {
			    return std::nullopt;
		    }
		    return UrlPortField(UrlRow {*parsed.url, parsed.relative, url.view()});
	    });
}

// url_domain(url) -> the registrable domain of the URL's host (eTLD+1), the unit "one site" is
// counted in: every host under m.ozon.ru and ozon.ru answers ozon.ru. NULL where no such unit
// exists — an IP literal, a host that IS a public suffix, a single label, a URL that does not parse.
// The host is the parser's serialization, so an IDN host answers in punycode, the form it stores in.
void UrlDomainScalarFun(ScalarFunction::ExecInput &input) {
	auto &local_state = input.GetInitData<UrlToolsLocalState>();
	auto heap = input.GetResult().GetHeap();
	ScalarExecutor::Execute<std::optional<varchar_t>, varchar_t>(
	    input, [&](const varchar_t &url) -> std::optional<varchar_t> {
		    auto parsed = UrlToolsParseInput(url.view(), local_state);
		    // An address is not a name: there is no suffix to look up and no site to group by. The
		    // parser has already classified the host, so nothing is re-derived from its text here.
		    if (!parsed.url || parsed.url->host_type != ada::url_host_type::DEFAULT) {
			    return std::nullopt;
		    }
		    auto host = UrlHostField(UrlRow {*parsed.url, parsed.relative, url.view()});
		    auto domain = host ? duckdb::UrlToolsRegistrableDomain(*host) : std::nullopt;
		    if (!domain) {
			    return std::nullopt;
		    }
		    return heap.AddStringUnsafe(*domain);
	    });
}

// A base is a WHATWG base URL: when it does not parse on its own, its failure is the row's.
ada::result<ada::url_aggregator> UrlToolsParseAgainstBase(std::string_view url, std::string_view base,
                                                          UrlToolsLocalState &local_state) {
	if (!local_state.base_url || local_state.base != base) {
		local_state.base.assign(base);
		local_state.base_url = ada::parse<ada::url_aggregator>(base);
	}
	auto &base_url = *local_state.base_url;
	if (!base_url) {
		return base_url;
	}
	return ada::parse<ada::url_aggregator>(url, &*base_url);
}

// url_normalize(url [, base]) -> the WHATWG serialization of the URL, resolved against the base when there
// is one (docs/adr/0002-analytics-url-model.md). A NULL base is no base: the optional argument is one
// signature's parameter with a NULL default, so an omitted base and a NULL one are the same call. Without a
// base a relative input normalizes as the path UrlToolsParseInput reads it as; with one, the base is a
// WHATWG base URL — absolute, so a relative base does not parse and the row is NULL. An empty query or
// fragment is no component, as everywhere in the extension, so its '?' or '#' is dropped, the way the
// WHATWG setters drop it.
void UrlNormalizeScalarFun(ScalarFunction::ExecInput &input) {
	auto &local_state = input.GetInitData<UrlToolsLocalState>();
	auto heap = input.GetResult().GetHeap();
	ScalarExecutor::Execute<std::optional<varchar_t>, varchar_t, std::optional<varchar_t>>(
	    input, [&](const varchar_t &url, const std::optional<varchar_t> &base) -> std::optional<varchar_t> {
		    auto parsed =
		        base ? UrlToolsParsedInput {UrlToolsParseAgainstBase(url.view(), base->view(), local_state), false}
		             : UrlToolsParseInput(url.view(), local_state);
		    if (!parsed.url) {
			    return std::nullopt;
		    }
		    if (parsed.url->has_search() && parsed.url->get_search().empty()) {
			    parsed.url->set_search("");
		    }
		    if (parsed.url->has_hash() && parsed.url->get_hash().empty()) {
			    parsed.url->set_hash("");
		    }
		    auto href = parsed.url->get_href();
		    if (parsed.relative) {
			    href.remove_prefix(RELATIVE_PLACEHOLDER.size());
		    }
		    return heap.AddStringUnsafe(href);
	    });
}

// url_origin(url) -> the WHATWG origin, scheme://host[:port]. ada spells an opaque origin — a non-special
// scheme other than blob over http or https, whose origin is the origin of the URL inside it; file; data — as
// the string "null"; the extension answers NULL there. A relative input has no origin, so it is parsed as
// WHATWG parses it, without UrlToolsParseInput's path reading: with no scheme and no base, it does not parse.
void UrlOriginScalarFun(ScalarFunction::ExecInput &input) {
	auto heap = input.GetResult().GetHeap();
	ScalarExecutor::Execute<std::optional<varchar_t>, varchar_t>(
	    input, [&](const varchar_t &url) -> std::optional<varchar_t> {
		    auto parsed = ada::parse<ada::url_aggregator>(url.view());
		    if (!parsed) {
			    return std::nullopt;
		    }
		    auto origin = parsed->get_origin();
		    if (origin == "null") {
			    return std::nullopt;
		    }
		    return heap.AddStringUnsafe(origin);
	    });
}

// Every function is total over its input — junk yields NULL or an empty map, never an error — so it
// is declared infallible, which lets DuckDB evaluate it once per storage dictionary value instead of
// once per row; the caller's errors are all raised at bind. Same input, same answer: consistent.
ScalarFunction UrlToolsStatelessFunction(Factory &factory, const char *name, ScalarFunction::ExecCallback exec) {
	auto function = ScalarFunction::Create(factory);
	function.SetName(name)
	    .SetExecCallback(exec)
	    .SetStability(FunctionStability::CONSISTENT)
	    .SetFallibility(FunctionFallibility::INFALLIBLE);
	return function;
}

// A function that reads its input through UrlToolsParseInput or collects query parameters keeps a local state.
ScalarFunction UrlToolsFunction(Factory &factory, const char *name, ScalarFunction::ExecCallback exec) {
	auto function = UrlToolsStatelessFunction(factory, name, exec);
	function.SetInitCallback(UrlToolsInitLocalState);
	return function;
}

Value VarcharValue(Factory &factory, const char *text) {
	return Value::Create(factory, varchar_t(text));
}

} // namespace

// The findings come from DuckDB's C header behind the macro: the C API vtable is a mutable global the load fills, and
// a C header has only C-style casts. DuckDB suppresses the same on its side of that global.
// NOLINTNEXTLINE(cppcoreguidelines-pro-type-cstyle-cast,bugprone-multi-level-implicit-pointer-conversion,cppcoreguidelines-avoid-non-const-global-variables)
DUCKDB_CPP_EXTENSION_ENTRYPOINT(Extension &extension, Context &context) {
	auto &factory = context.GetFactory();
	auto varchar = factory.CreateType(LogicalTypeId::VARCHAR);
	auto any = factory.CreateType(LogicalTypeId::ANY);

	// The functions with an axis or a separator take NULL handling on themselves: under the default the
	// binder folds a call with a NULL constant argument straight to NULL, so query_values := NULL would
	// quietly answer NULL instead of failing. A NULL input still yields NULL, written by the function.
	// Where the result type comes from the axis, ANY is the registration-time placeholder and the
	// resolve-types callback names the real one.
	auto varchar_list = factory.ParseType("VARCHAR[]");
	auto no_schemes = Value::CreateList(factory, varchar);
	auto url_components = UrlToolsFunction(factory, "url_components", UrlComponentsScalarFun);
	url_components.SetResolveTypesCallback(ResolveUrlComponentsType)
	    .SetBindCallback(BindUrlComponents)
	    .SetNullHandling(FunctionNullHandling::SPECIAL);
	url_components.GetSignature()
	    .AddParameter("url", varchar)
	    .AddParameter(QUERY_VALUES_PARAMETER, varchar, VarcharValue(factory, "raw"))
	    .AddParameter(VERBATIM_PATH_SCHEMES_PARAMETER, varchar_list, no_schemes)
	    .SetReturnType(any);
	extension.Register(url_components);

	auto query_params = UrlToolsFunction(factory, "query_params", QueryParamsScalarFun);
	query_params.SetResolveTypesCallback(ResolveQueryParamsMapType<QUERY_PARAMS_AXIS>)
	    .SetBindCallback(BindQueryValues<QUERY_PARAMS_AXIS>)
	    .SetNullHandling(FunctionNullHandling::SPECIAL);
	query_params.GetSignature()
	    .AddParameter("url", varchar)
	    .AddParameter(QUERY_VALUES_PARAMETER, varchar, VarcharValue(factory, "all"))
	    .SetReturnType(any);
	extension.Register(query_params);

	auto query_params_from_string =
	    UrlToolsFunction(factory, "query_params_from_string", QueryParamsFromStringScalarFun);
	query_params_from_string.SetResolveTypesCallback(ResolveQueryParamsMapType<QUERY_PARAMS_FROM_STRING_AXIS>)
	    .SetBindCallback(BindQueryParamsFromString)
	    .SetNullHandling(FunctionNullHandling::SPECIAL);
	query_params_from_string.GetSignature()
	    .AddParameter("query", varchar)
	    .AddParameter(SEPARATOR_PARAMETER, varchar, VarcharValue(factory, "&"))
	    .AddParameter(QUERY_VALUES_PARAMETER, varchar, VarcharValue(factory, "all"))
	    .SetReturnType(any);
	extension.Register(query_params_from_string);

	auto query_params_loose = UrlToolsFunction(factory, "query_params_loose", QueryParamsLooseScalarFun);
	query_params_loose.SetResolveTypesCallback(ResolveQueryParamsMapType<QUERY_PARAMS_LOOSE_AXIS>)
	    .SetBindCallback(BindQueryValues<QUERY_PARAMS_LOOSE_AXIS>)
	    .SetNullHandling(FunctionNullHandling::SPECIAL);
	query_params_loose.GetSignature()
	    .AddParameter("text", varchar)
	    .AddParameter(QUERY_VALUES_PARAMETER, varchar, VarcharValue(factory, "all"))
	    .SetReturnType(any);
	extension.Register(query_params_loose);

	// The scalar result type never varies, but the axis still has to be resolved at bind time: 'all' has
	// no scalar answer, and that is a caller bug worth reporting before the scan.
	auto query_param = UrlToolsFunction(factory, "query_param", QueryParamScalarFun);
	query_param.SetBindCallback(BindQueryParam).SetNullHandling(FunctionNullHandling::SPECIAL);
	query_param.GetSignature()
	    .AddParameter("url", varchar)
	    .AddParameter("key", varchar)
	    .AddParameter(QUERY_VALUES_PARAMETER, varchar, VarcharValue(factory, "last"))
	    .SetReturnType(varchar);
	extension.Register(query_param);

	// The accessors of the tail after the host take the verbatim schemes, which the bind reads.
	auto register_tail_accessor = [&](const char *name, ScalarFunction::ExecCallback exec,
	                                  ScalarFunction::BindCallback bind) {
		auto accessor = UrlToolsFunction(factory, name, exec);
		accessor.SetBindCallback(bind).SetNullHandling(FunctionNullHandling::SPECIAL);
		accessor.GetSignature()
		    .AddParameter("url", varchar)
		    .AddParameter(VERBATIM_PATH_SCHEMES_PARAMETER, varchar_list, no_schemes)
		    .SetReturnType(varchar);
		extension.Register(accessor);
	};
	register_tail_accessor(URL_PATH_NAME, UrlStringAccessorFun<UrlPathField, true>,
	                       BindVerbatimPathSchemesOnly<URL_PATH_NAME>);
	register_tail_accessor(URL_QUERY_NAME, UrlStringAccessorFun<UrlQueryField, true>,
	                       BindVerbatimPathSchemesOnly<URL_QUERY_NAME>);
	register_tail_accessor(URL_FRAGMENT_NAME, UrlStringAccessorFun<UrlFragmentField, true>,
	                       BindVerbatimPathSchemesOnly<URL_FRAGMENT_NAME>);

	// The other accessors have no argument besides the url and no bind: their result type is fixed, and
	// NULL input yielding NULL is exactly the default null handling.
	auto usmallint = factory.CreateType(LogicalTypeId::USMALLINT);
	auto register_accessor = [&](const char *name, ScalarFunction::ExecCallback exec, const LogicalType &return_type) {
		auto accessor = UrlToolsFunction(factory, name, exec);
		accessor.GetSignature().AddParameter("url", varchar).SetReturnType(return_type);
		extension.Register(accessor);
	};
	register_accessor("url_scheme", UrlStringAccessorFun<UrlSchemeField, false>, varchar);
	register_accessor("url_host", UrlStringAccessorFun<UrlHostField, false>, varchar);
	register_accessor("url_port", UrlPortScalarFun, usmallint);
	register_accessor("url_domain", UrlDomainScalarFun, varchar);

	// url_origin reads its input as WHATWG does, without UrlToolsParseInput, so it keeps no local state.
	auto url_origin = UrlToolsStatelessFunction(factory, "url_origin", UrlOriginScalarFun);
	url_origin.GetSignature().AddParameter("url", varchar).SetReturnType(varchar);
	extension.Register(url_origin);

	// The base is a value of the row, and a NULL one is no base: the function sees NULL arguments itself, or the
	// binder would fold a call without a base, which carries the NULL default, straight to NULL.
	auto url_normalize = UrlToolsFunction(factory, "url_normalize", UrlNormalizeScalarFun);
	url_normalize.SetNullHandling(FunctionNullHandling::SPECIAL);
	url_normalize.GetSignature()
	    .AddParameter("url", varchar)
	    .AddParameter("base", varchar, Value::CreateNull(factory, varchar))
	    .SetReturnType(varchar);
	extension.Register(url_normalize);
}
