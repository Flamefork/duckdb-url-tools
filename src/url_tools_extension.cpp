// url_tools reaches DuckDB only through the C extension API v2, by way of its C++ wrapper duckdb::cxx
// (docs/adr/0001-duckdb-c-api-v2.md). This file holds the entrypoint, so it includes the entrypoint header;
// that header also brings the C API's error codes, which a bind error has to name.
#include "duckdb_cpp_extension.hpp"
#include "ada.h"
#include "psl_index.hpp"
#include "ankerl/unordered_dense.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <deque>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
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
using duckdb::cxx::FunctionSignature;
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

// One value an axis accepts: the name the caller spells and the mode it selects.
template <class Mode>
struct ModeName {
	const char *name;
	Mode mode;
};

using QueryValuesModeName = ModeName<QueryValuesMode>;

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
	std::span<const QueryValuesModeName> modes;
};

constexpr ValuesAxis URL_COMPONENTS_AXIS {"url_components", COMPONENT_MODES};
constexpr ValuesAxis QUERY_PARAMS_AXIS {"query_params", MAP_MODES};
constexpr ValuesAxis QUERY_PARAM_AXIS {"query_param", SCALAR_MODES};

// Where in the text the parameters are (docs/adr/0002-analytics-url-model.md): the query of a URL, the whole text as
// a query string, or the loose reading of marketing strings.
enum class InputMode : uint8_t { URL, QUERY, LOOSE };

constexpr ModeName<InputMode> INPUT_MODES[] = {
    {"url", InputMode::URL}, {"query", InputMode::QUERY}, {"loose", InputMode::LOOSE}};

constexpr const char *INPUT_PARAMETER = "input";

// The case of parameter keys: as written, or with ASCII letters lower-cased so the case variants of a key merge.
enum class QueryKeysMode : uint8_t { EXACT, LOWER_CASE };

constexpr ModeName<QueryKeysMode> QUERY_KEYS_MODES[] = {{"exact", QueryKeysMode::EXACT},
                                                        {"lower_case", QueryKeysMode::LOWER_CASE}};

constexpr const char *QUERY_KEYS_PARAMETER = "query_keys";

// How a function that hands back URL text decodes it (docs/adr/0002-analytics-url-model.md): 'whatwg' is the
// parser's lossless serialization, 'iri' decodes what decodes losslessly (RFC 3987), 'full' decodes every escape.
enum class DecodeMode : uint8_t { WHATWG, IRI, FULL };

constexpr ModeName<DecodeMode> DECODE_MODES[] = {
    {"whatwg", DecodeMode::WHATWG}, {"iri", DecodeMode::IRI}, {"full", DecodeMode::FULL}};

constexpr const char *DECODE_PARAMETER = "decode";

// The pair separator of query_params and query_param, whatever the input.
constexpr const char *SEPARATOR_PARAMETER = "sep";

// The schemes whose tail after the host is text, not a URL path (docs/adr/0002-analytics-url-model.md).
constexpr const char *VERBATIM_PATH_SCHEMES_PARAMETER = "verbatim_path_schemes";

// The functions that take an option in their bind, by name: a bind error names its function.
constexpr char URL_HOST_NAME[] = "url_host";
constexpr char URL_PATH_NAME[] = "url_path";
constexpr char URL_QUERY_NAME[] = "url_query";
constexpr char URL_FRAGMENT_NAME[] = "url_fragment";
constexpr char URL_DOMAIN_NAME[] = "url_domain";
constexpr char URL_NORMALIZE_NAME[] = "url_normalize";
constexpr char URL_ORIGIN_NAME[] = "url_origin";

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
	// Appending decoded, repaired or lower-cased text keeps the views already held by the MAP collector valid.
	std::deque<std::string> copies;
	std::string url_buffer;
	// The decode axis's output, when it differs from the parser's text: a row's value is copied out of it before
	// the next value is decoded. url_normalize decodes its host apart from the rest of the string, into
	// decoded_host; url_origin decodes its host into decoded and puts the origin together around it in decoded_host.
	std::string decoded;
	std::string decoded_host;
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

struct Utf8Sequence {
	idx_t length;
	uint32_t code_point;
};

idx_t Utf8SequenceLength(uint8_t lead) {
	if (lead < 0x80U) {
		return 1;
	}
	if (lead < 0xC2U || lead > 0xF4U) {
		return 0;
	}
	if (lead < 0xE0U) {
		return 2;
	}
	return lead < 0xF0U ? 3 : 4;
}

// The well-formed UTF-8 sequence that starts at `pos`, or length 0 when the byte there does not start
// one: a stray continuation byte, a lead byte the rest of the input cannot complete, an overlong
// encoding, a surrogate, a code point past U+10FFFF.
Utf8Sequence ReadUtf8Sequence(std::string_view value, idx_t pos) {
	auto lead = static_cast<uint8_t>(value[pos]);
	auto length = Utf8SequenceLength(lead);
	if (length == 1) {
		return {1, lead};
	}
	if (length == 0 || value.size() - pos < length) {
		return {0, 0};
	}
	uint32_t code_point = lead & (0x7FU >> length);
	for (idx_t index = 1; index < length; index++) {
		uint32_t continuation = static_cast<uint8_t>(value[pos + index]);
		if ((continuation & 0xC0U) != 0x80U) {
			return {0, 0};
		}
		code_point = (code_point << 6U) | (continuation & 0x3FU);
	}
	constexpr uint32_t MIN_CODE_POINT[] = {0, 0, 0x80U, 0x800U, 0x10000U};
	if (code_point < MIN_CODE_POINT[length] || code_point > 0x10FFFFU ||
	    (code_point >= 0xD800U && code_point <= 0xDFFFU)) {
		return {0, 0};
	}
	return {length, code_point};
}

bool IsWellFormedUtf8(std::string_view value) {
	idx_t pos = 0;
	// Almost every key and value is ASCII; that check is one pass the compiler vectorizes.
	while (pos < value.size() && static_cast<uint8_t>(value[pos]) < 0x80) {
		pos++;
	}
	while (pos < value.size()) {
		auto length = ReadUtf8Sequence(value, pos).length;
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
		auto length = ReadUtf8Sequence(value, pos).length;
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
	return local_state.copies.emplace_back(UrlToolsSanitizeUtf8(value));
}

bool IsAsciiUpper(char c) {
	return c >= 'A' && c <= 'Z';
}

char AsciiLower(char c) {
	return IsAsciiUpper(c) ? static_cast<char>(c - 'A' + 'a') : c;
}

// A key as the collection holds it: under 'lower_case' its ASCII letters lower-cased and every other byte kept, so
// the case variants of a key meet in one index entry. It runs on the repaired key, which is what the map holds.
std::string_view UrlToolsKeyForm(UrlToolsLocalState &local_state, std::string_view key, QueryKeysMode keys) {
	if (keys == QueryKeysMode::EXACT || std::none_of(key.begin(), key.end(), IsAsciiUpper)) {
		return key;
	}
	auto &lower = local_state.copies.emplace_back(key);
	std::transform(lower.begin(), lower.end(), lower.begin(), AsciiLower);
	return lower;
}

// Whether a collected key (already repaired) is the key a caller asked for, under the key-case axis: lower-casing
// both sides compares the forms UrlToolsKeyForm would give them, without building either.
bool UrlToolsKeyMatches(std::string_view key, std::string_view wanted, QueryKeysMode keys) {
	if (keys == QueryKeysMode::EXACT) {
		return key == wanted;
	}
	return key.size() == wanted.size() && std::equal(key.begin(), key.end(), wanted.begin(),
	                                                 [](char a, char b) { return AsciiLower(a) == AsciiLower(b); });
}

// Repeated keys keep first-occurrence order: the index map is only ever written on insert
// (try_emplace, never operator[]), so a repeat extends the key's value chain instead of moving
// the key to the back. One entry per key is what makes the written MAP valid — DuckDB does not
// check key uniqueness of a hand-written map vector.
//
// `override_from` is the first value index of an overriding pass: a key whose whole chain predates
// it was collected by a weaker source (the loose input collects the fragment's pseudo-query
// first, then lets the query override it), so its first occurrence here REPLACES that chain instead
// of extending it — while a repeat within the overriding pass appends as usual. A collection with
// nothing to override passes 0, which no chain can predate.
void UrlToolsPutQueryParam(UrlToolsLocalState &local_state, std::string_view key, std::string_view value,
                           idx_t override_from, QueryKeysMode keys) {
	auto well_formed_key = UrlToolsKeyForm(local_state, UrlToolsWellFormed(local_state, key), keys);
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
	local_state.copies.clear();
}

// WHATWG form splitting, the one ada::url_search_params hardcodes for '&', on any separator: skip empty segments
// and split on the first '='. Visitors decode the sides they need with ada's form decoder. The query source has
// already removed its delimiter, so a leading '?' here belongs to the first key, where ada would strip it. ada's
// refusal of an input over its limit has nothing to refuse here: the extension never lowers the limit from the
// length of the longest VARCHAR. '&' goes through this loop too: reading it through ada::url_search_params instead
// cost query_param about 7% more instructions per row (stand-bench counters, query_param/1m).
// Views point into the query text. The visitor returns false to stop at the current pair.
template <class Visit>
void UrlToolsForEachPair(std::string_view query, std::string_view separator, Visit visit) {
	while (!query.empty()) {
		auto separator_index = query.find(separator);
		if (separator_index == 0) {
			// A run of empty segments needs only a prefix scan, starting after the separator we just found.
			if (separator.size() == 1) {
				query.remove_prefix(std::min(query.find_first_not_of(separator.front(), 1), query.size()));
			} else {
				do {
					query.remove_prefix(separator.size());
				} while (query.starts_with(separator));
			}
			continue;
		}
		auto current = separator_index == std::string_view::npos ? query : query.substr(0, separator_index);
		auto equal = current.find('=');
		auto name = equal == std::string_view::npos ? current : current.substr(0, equal);
		auto value = equal == std::string_view::npos ? std::string_view() : current.substr(equal + 1);
		if (!visit(name, value)) {
			return;
		}
		if (separator_index == std::string_view::npos) {
			break;
		}
		query.remove_prefix(separator_index + separator.size());
	}
}

// How query_params and query_param read and key a row's parameters.
struct QueryParamsOptions {
	InputMode input;
	std::string separator;
	QueryKeysMode keys;

	bool operator==(const QueryParamsOptions &other) const {
		return input == other.input && separator == other.separator && keys == other.keys;
	}
};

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

// Form decoding turns '+' into a space and decodes escapes, so a text with neither is its own decoding: it stays a view
// into the row's text instead of a copy.
std::string_view UrlToolsFormDecoded(UrlToolsLocalState &local_state, std::string_view text) {
	if (text.find_first_of("+%") == std::string_view::npos) {
		return text;
	}
	return local_state.copies.emplace_back(ada::unicode::form_urlencoded_decode(text));
}

// The base (a fragment's pseudo-query) is collected first. The query overrides its values key by key,
// using the first query-side value index as the boundary. The decoded texts outlive the write of the map row.
void UrlToolsWriteParamsRow(UrlToolsMapWriter &writer, idx_t row, std::string_view base, std::string_view query,
                            std::string_view separator, QueryKeysMode keys, UrlToolsLocalState &local_state) {
	auto collect = [&](std::string_view text, idx_t override_from) {
		UrlToolsForEachPair(text, separator, [&](std::string_view key, std::string_view value) {
			UrlToolsPutQueryParam(local_state, UrlToolsFormDecoded(local_state, key),
			                      UrlToolsFormDecoded(local_state, value), override_from, keys);
			return true;
		});
	};
	collect(base, 0);
	collect(query, local_state.query_values.size());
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

// The same question for a string read by its shape — not a URL at all (a page title, a half-expanded macro
// template) or a URL with an opaque path: parameters start at its FIRST '?' — everything before it is prose — or the
// whole string is one query when it has no '?' but does have a '='.
std::string_view UrlToolsLooseQuery(std::string_view raw) {
	auto question = raw.find('?');
	if (question != std::string_view::npos) {
		return raw.substr(question + 1);
	}
	return raw.find('=') == std::string_view::npos ? std::string_view() : raw;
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

std::optional<std::string_view> UrlQueryField(const UrlRow &row) {
	if (row.verbatim) {
		return std::nullopt;
	}
	return NullIfEmpty(StripLeadingChar(row.url.get_search(), '?'));
}

// A loose input that parses with a hierarchical path supplies the query and the fragment's pseudo-query.
// Unparseable text and opaque paths are read by their shape so a scheme like 'a:' cannot hide parameters.
// The visitor runs while the parsed URL still owns both views.
template <class Visit>
void UrlToolsWithParamTexts(std::string_view text, InputMode input, UrlToolsLocalState &local_state, Visit visit) {
	if (input == InputMode::QUERY) {
		visit(std::string_view(), StripLeadingChar(text, '?'));
		return;
	}
	auto parsed = UrlToolsParseInput(text, local_state);
	bool loose = input == InputMode::LOOSE;
	if (loose && (!parsed.url || parsed.url->has_opaque_path)) {
		visit(std::string_view(), UrlToolsLooseQuery(text));
		return;
	}
	if (!parsed.url) {
		visit(std::string_view(), std::string_view());
		return;
	}
	auto base = loose ? UrlToolsFragmentQuery(StripLeadingChar(parsed.url->get_hash(), '#')) : std::string_view();
	auto query = UrlQueryField(UrlRow {*parsed.url, parsed.relative, text});
	visit(base, query.value_or(std::string_view()));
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

// The parser emits ASCII URL components. 'iri' also escapes literals that WHATWG permits but IRI syntax
// forbids in the component. When decoding leaves a value unchanged, the caller can keep its original view.

// The byte a "%XX" escape at `pos` stands for, or nullopt when no escape starts there: a '%' without two hex
// digits after it is a plain character.
std::optional<uint8_t> EscapedByte(std::string_view text, idx_t pos) {
	if (pos + 3 > text.size() || text[pos] != '%') {
		return std::nullopt;
	}
	auto digits = text.data() + pos + 1;
	uint8_t byte = 0;
	auto result = std::from_chars(digits, digits + 2, byte, 16);
	if (result.ec != std::errc {} || result.ptr != digits + 2) {
		return std::nullopt;
	}
	return byte;
}

// RFC 3986 unreserved: an escape of it means the character itself (§6.2.2.2).
constexpr bool IsUnreservedAscii(uint8_t byte) {
	return (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z') || (byte >= '0' && byte <= '9') ||
	       byte == '-' || byte == '.' || byte == '_' || byte == '~';
}

enum class IriComponent : uint8_t { HOST, USERINFO, PATH, QUERY, FRAGMENT };

constexpr auto IriAsciiLiterals(std::string_view extra) {
	std::array<bool, 128> allowed {};
	for (size_t byte = 0; byte < allowed.size(); byte++) {
		allowed[byte] = IsUnreservedAscii(static_cast<uint8_t>(byte));
	}
	for (auto ch : std::string_view("!$&'()*+,;=")) {
		allowed[static_cast<uint8_t>(ch)] = true;
	}
	for (auto ch : extra) {
		allowed[static_cast<uint8_t>(ch)] = true;
	}
	return allowed;
}

// RFC 3987 §2.2. A '%' always needs inspection, including in otherwise valid IRI text.
constexpr std::array IRI_ASCII_LITERALS {
    IriAsciiLiterals(""),     IriAsciiLiterals(":"),    IriAsciiLiterals(":@/"),
    IriAsciiLiterals(":@/?"), IriAsciiLiterals(":@/?"),
};

// RFC 3987 §2.2 allows ucschar and, in a query, iprivate. Keep Unicode Bidi_Control escaped to cover
// the controls added since §4.1. C1 controls lie below ucschar, noncharacters between and at the ends
// of its ranges.
bool IsIriCharacter(uint32_t code_point, bool query) {
	if (code_point == 0x061CU || (code_point >= 0x200EU && code_point <= 0x200FU) ||
	    (code_point >= 0x202AU && code_point <= 0x202EU) || (code_point >= 0x2066U && code_point <= 0x2069U)) {
		return false;
	}
	if (code_point < 0xA0U) {
		return false;
	}
	if (code_point <= 0xD7FFU) {
		return true;
	}
	if (code_point >= 0xE000U && code_point <= 0xF8FFU) {
		return query;
	}
	if (code_point < 0x10000U) {
		return (code_point >= 0xF900U && code_point <= 0xFDCFU) || (code_point >= 0xFDF0U && code_point <= 0xFFEFU);
	}
	if ((code_point & 0xFFFFU) > 0xFFFDU) {
		return false;
	}
	if (code_point >= 0xF0000U) {
		return query;
	}
	return code_point < 0xE0000U || code_point >= 0xE1000U;
}

std::array<char, 3> UppercaseEscape(uint8_t byte) {
	constexpr std::string_view HEX_DIGITS = "0123456789ABCDEF";
	return {'%', HEX_DIGITS[byte >> 4U], HEX_DIGITS[byte & 0xFU]};
}

// RFC 3986 §6.2.2 normalizes escapes and RFC 3987 §3.2 decodes the Unicode an IRI may carry.
// Append only if a byte changes. The caller can otherwise use the original text directly.
bool AppendIriDecoded(std::string &out, std::string_view text, IriComponent component) {
	const auto &allowed = IRI_ASCII_LITERALS[static_cast<uint8_t>(component)];
	idx_t copied_until = 0;
	auto replace = [&](idx_t pos, idx_t length, std::string_view replacement) {
		out.append(text.substr(copied_until, pos - copied_until));
		out.append(replacement);
		copied_until = pos + length;
	};
	for (idx_t pos = 0; pos < text.size();) {
		auto literal = static_cast<uint8_t>(text[pos]);
		if (literal >= allowed.size() || allowed[literal]) {
			pos++;
			continue;
		}
		auto byte = EscapedByte(text, pos);
		if (byte && IsUnreservedAscii(*byte)) {
			auto ch = static_cast<char>(*byte);
			replace(pos, 3, {&ch, 1});
			pos += 3;
			continue;
		}
		if (byte && *byte >= 0x80U) {
			// A broken sequence consumes just its lead escape.
			char bytes[4] = {static_cast<char>(*byte)};
			auto length = Utf8SequenceLength(*byte);
			idx_t count = 1;
			for (; count < length; count++) {
				auto next_byte = EscapedByte(text, pos + 3 * count);
				if (!next_byte || (*next_byte & 0xC0U) != 0x80U) {
					break;
				}
				bytes[count] = static_cast<char>(*next_byte);
			}
			if (count == length) {
				auto sequence = ReadUtf8Sequence(std::string_view(bytes, count), 0);
				if (sequence.length != 0 && IsIriCharacter(sequence.code_point, component == IriComponent::QUERY)) {
					replace(pos, 3 * sequence.length, std::string_view(bytes, sequence.length));
					pos += 3 * sequence.length;
					continue;
				}
			}
		}
		idx_t length = byte ? 3 : 1;
		auto escape = UppercaseEscape(byte.value_or(literal));
		std::string_view replacement(escape.data(), escape.size());
		if (text.substr(pos, length) != replacement) {
			replace(pos, length, replacement);
		}
		pos += length;
	}
	if (copied_until == 0) {
		return false;
	}
	out.append(text.substr(copied_until));
	return true;
}

// 'full' turns escapes into arbitrary bytes, and a VARCHAR carries only UTF-8: the bytes that do not form it
// are repaired as a parameter value's are.
void AppendFullDecoded(std::string &out, std::string_view text, idx_t first_percent) {
	auto decoded = ada::unicode::percent_decode(text, first_percent);
	if (IsWellFormedUtf8(decoded)) {
		out.append(decoded);
	} else {
		out.append(UrlToolsSanitizeUtf8(decoded));
	}
}

std::string_view DecodeText(std::string_view text, DecodeMode decode, IriComponent component, std::string &buffer) {
	if (decode == DecodeMode::WHATWG) {
		return text;
	}
	if (decode == DecodeMode::IRI) {
		buffer.clear();
		if (AppendIriDecoded(buffer, text, component)) {
			return buffer;
		}
		return text;
	}
	auto first_percent = text.find('%');
	if (first_percent == std::string_view::npos) {
		return text;
	}
	buffer.clear();
	AppendFullDecoded(buffer, text, first_percent);
	return buffer;
}

// An IPv6 literal is bracketed in the parser's hostname and in a serialized origin. IPv4 digits and dots
// already pass the reg-name grammar. A special scheme's domain goes through UTS #46 ToUnicode first.
// url_domain selects a suffix by its offset in the ASCII hostname, but IDNA still validates the whole domain.
std::string_view DecodeHostText(std::string_view host, bool special, DecodeMode decode, std::string &buffer,
                                size_t suffix_start = 0) {
	auto text = host.substr(suffix_start);
	if (decode == DecodeMode::WHATWG || (decode == DecodeMode::IRI && host.starts_with('['))) {
		return text;
	}
	if (!special) {
		return DecodeText(text, decode, IriComponent::HOST, buffer);
	}
	// Ada keeps failed labels verbatim. Reverse the conversion on the whole candidate: when it contains
	// Unicode, ToASCII validates even the leftover ACE labels and checks all labels in their bidi context.
	// WHATWG's domain to Unicode keeps the entire ASCII domain if the conversion cannot round-trip.
	if (text.find("xn--") != std::string_view::npos && ada::idna::to_unicode(host, buffer) && buffer != host &&
	    buffer.size() <= ada::idna::max_domain_input_bytes && ada::idna::to_ascii(buffer) == host) {
		auto unicode = std::string_view(buffer);
		// The successful round-trip preserves label boundaries, even when their byte offsets change.
		auto prefix = host.substr(0, suffix_start);
		for (auto labels = std::count(prefix.begin(), prefix.end(), '.'); labels > 0; labels--) {
			unicode.remove_prefix(unicode.find('.') + 1);
		}
		if (decode == DecodeMode::IRI) {
			std::string escaped_host;
			if (AppendIriDecoded(escaped_host, unicode, IriComponent::HOST)) {
				buffer.swap(escaped_host);
				return buffer;
			}
		}
		return unicode;
	}
	return decode == DecodeMode::IRI ? DecodeText(text, decode, IriComponent::HOST, buffer) : text;
}

// The accessors and url_components read each field with the same decoding rules.
std::optional<std::string_view> UrlHostTextField(const UrlRow &row, DecodeMode decode, std::string &buffer) {
	auto host = UrlHostField(row);
	return host ? std::optional {DecodeHostText(*host, row.url.is_special(), decode, buffer)} : std::nullopt;
}

std::optional<std::string_view> UrlPathTextField(const UrlRow &row, DecodeMode decode, std::string &buffer) {
	// A verbatim tail is text, so the axis leaves it as the caller wrote it.
	if (row.verbatim) {
		return VerbatimPathField(row.url, row.raw);
	}
	return NullIfEmpty(DecodeText(row.url.get_pathname(), decode, IriComponent::PATH, buffer));
}

std::optional<std::string_view> UrlQueryTextField(const UrlRow &row, DecodeMode decode, std::string &buffer) {
	auto query = UrlQueryField(row);
	return query ? std::optional {DecodeText(*query, decode, IriComponent::QUERY, buffer)} : std::nullopt;
}

std::optional<std::string_view> UrlFragmentTextField(const UrlRow &row, DecodeMode decode, std::string &buffer) {
	if (row.verbatim) {
		return std::nullopt;
	}
	auto fragment = StripLeadingChar(row.url.get_hash(), '#');
	return NullIfEmpty(DecodeText(fragment, decode, IriComponent::FRAGMENT, buffer));
}

// Use the parser's component offsets to keep the delimiters in its serialization separate from the text
// they enclose. On 'full', decoding the enclosed text can still introduce a delimiter.
std::string_view DecodeHref(const ada::url_aggregator &url, DecodeMode decode, UrlToolsLocalState &local_state) {
	auto href = url.get_href();
	if (decode == DecodeMode::WHATWG) {
		return href;
	}
	const auto &components = url.get_components();
	auto fragment_start = components.hash_start == ada::url_components::omitted ? href.size() : components.hash_start;
	auto query_start =
	    components.search_start == ada::url_components::omitted ? fragment_start : components.search_start;
	auto &out = local_state.decoded;
	out.clear();
	auto append_part = [&](std::string_view part, IriComponent component) {
		if (decode == DecodeMode::IRI) {
			if (AppendIriDecoded(out, part, component)) {
				return;
			}
		} else if (auto first_percent = part.find('%'); first_percent != std::string_view::npos) {
			AppendFullDecoded(out, part, first_percent);
			return;
		}
		out.append(part);
	};
	idx_t after_host = 0;
	if (url.has_hostname()) {
		auto host = url.get_hostname();
		// Ada's host_start points at the '@' separator when credentials are present.
		if (host.data() != href.data() + components.host_start) {
			auto userinfo_start = components.protocol_end + 2;
			out.append(href.substr(0, userinfo_start));
			append_part(href.substr(userinfo_start, components.host_start - userinfo_start), IriComponent::USERINFO);
			out.push_back('@');
		} else {
			out.append(href.substr(0, components.host_start));
		}
		out.append(DecodeHostText(host, url.is_special(), decode, local_state.decoded_host));
		after_host = components.host_end;
	}
	out.append(href.substr(after_host, components.pathname_start - after_host));
	append_part(href.substr(components.pathname_start, query_start - components.pathname_start), IriComponent::PATH);
	if (query_start < fragment_start) {
		out.push_back('?');
		append_part(href.substr(query_start + 1, fragment_start - query_start - 1), IriComponent::QUERY);
	}
	if (fragment_start < href.size()) {
		out.push_back('#');
		append_part(href.substr(fragment_start + 1), IriComponent::FRAGMENT);
	}
	return out;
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

// "one of 'raw', 'first'": what an axis accepts, in the order its table lists it.
template <class Mode>
std::string ExpectedModes(std::span<const ModeName<Mode>> modes) {
	std::string names = "one of ";
	for (idx_t index = 0; index < modes.size(); index++) {
		if (index > 0) {
			names += ", ";
		}
		names += "'" + std::string(modes[index].name) + "'";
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
		std::transform(scheme.begin(), scheme.end(), scheme.begin(), AsciiLower);
		if (ada::scheme::is_special(scheme)) {
			ThrowBinderError(std::string(function_name) + ": " + VERBATIM_PATH_SCHEMES_PARAMETER + " must not hold '" +
			                 scheme + "', a special scheme always has a URL path");
		}
		schemes.push_back(std::move(scheme));
	}
	return schemes;
}

template <class Mode>
Mode LookupMode(const std::string &name, const char *function_name, const char *parameter_name,
                std::span<const ModeName<Mode>> modes) {
	for (const auto &mode : modes) {
		if (name == mode.name) {
			return mode.mode;
		}
	}
	ThrowBinderError(std::string(function_name) + ": unknown " + parameter_name + " '" + name + "', expected " +
	                 ExpectedModes(modes));
}

template <class Mode>
Mode BindMode(FunctionBindInput &input, const char *function_name, const char *parameter_name,
              std::span<const ModeName<Mode>> modes) {
	auto name = BindConstantStringArgument(input, function_name, parameter_name, ExpectedModes(modes));
	return LookupMode(name, function_name, parameter_name, modes);
}

QueryValuesMode BindQueryValuesMode(FunctionBindInput &input, const ValuesAxis &axis) {
	return BindMode(input, axis.function_name, QUERY_VALUES_PARAMETER, axis.modes);
}

// The decode axis selects no result type, so only the bind pass reads it.
DecodeMode BindDecodeMode(FunctionBindInput &input, const char *function_name) {
	return BindMode(input, function_name, DECODE_PARAMETER, std::span<const ModeName<DecodeMode>>(DECODE_MODES));
}

// The axis selects the result type, so the resolve-types pass reads it; the bind pass reads it again
// for the bind data, which only that pass may set. Both run on every bind, including the re-bind of
// a deserialized plan, so the bind data needs no serialization of its own.
void ResolveQueryParamsMapType(ScalarFunction::ResolveTypesInput &input) {
	auto mode = BindQueryValuesMode(input, QUERY_PARAMS_AXIS);
	input.SetReturnType(input.GetContext().GetFactory().ParseType(QueryParamsMapTypeName(mode)));
}

void ResolveUrlComponentsType(ScalarFunction::ResolveTypesInput &input) {
	auto mode = BindQueryValuesMode(input, URL_COMPONENTS_AXIS);
	input.SetReturnType(input.GetContext().GetFactory().ParseType(UrlComponentsTypeName(mode)));
}

QueryKeysMode BindQueryKeysMode(FunctionBindInput &input, const char *function_name) {
	return BindMode(input, function_name, QUERY_KEYS_PARAMETER,
	                std::span<const ModeName<QueryKeysMode>>(QUERY_KEYS_MODES));
}

struct UrlComponentsBindData {
	QueryValuesMode mode;
	std::vector<std::string> verbatim_path_schemes;
	DecodeMode decode;
	QueryKeysMode keys;

	bool operator==(const UrlComponentsBindData &other) const {
		return mode == other.mode && verbatim_path_schemes == other.verbatim_path_schemes && decode == other.decode &&
		       keys == other.keys;
	}
};

void BindUrlComponents(ScalarFunction::BindInput &input) {
	const auto &axis = URL_COMPONENTS_AXIS;
	auto mode = BindQueryValuesMode(input, axis);
	auto keys = BindQueryKeysMode(input, axis.function_name);
	// 'raw' hands back the query text and collects no keys, so there is nothing for the key case to apply to.
	if (mode == QueryValuesMode::RAW && keys != QueryKeysMode::EXACT) {
		ThrowBinderError("url_components: query_keys 'lower_case' applies to collected parameters, use query_values "
		                 "'first', 'last' or 'all'");
	}
	input.SetBindData<UrlComponentsBindData>(UrlComponentsBindData {
	    mode, BindVerbatimPathSchemes(input, axis.function_name), BindDecodeMode(input, axis.function_name), keys});
}

// The options of a function that hands back one piece of URL text. Only the accessors of the tail after the host
// take verbatim_path_schemes; the others keep the list empty.
struct UrlTextBindData {
	std::vector<std::string> verbatim_path_schemes;
	DecodeMode decode;

	bool operator==(const UrlTextBindData &other) const {
		return verbatim_path_schemes == other.verbatim_path_schemes && decode == other.decode;
	}
};

// The function's name is a template argument because it names the caller's errors.
template <const char *FUNCTION_NAME>
void BindUrlText(ScalarFunction::BindInput &input) {
	std::vector<std::string> schemes;
	if (input.FindArg(VERBATIM_PATH_SCHEMES_PARAMETER)) {
		schemes = BindVerbatimPathSchemes(input, FUNCTION_NAME);
	}
	input.SetBindData<UrlTextBindData>(UrlTextBindData {std::move(schemes), BindDecodeMode(input, FUNCTION_NAME)});
}

// The separator is a constant of the call, so an empty one is a bind error and the function never
// fails at runtime: DuckDB may then evaluate it once per storage dictionary value instead of once
// per row.
QueryParamsOptions BindQueryParamsOptions(FunctionBindInput &input, const char *function_name) {
	auto input_mode =
	    BindMode(input, function_name, INPUT_PARAMETER, std::span<const ModeName<InputMode>>(INPUT_MODES));
	auto separator = BindConstantStringArgument(input, function_name, SEPARATOR_PARAMETER, "a non-empty string");
	if (separator.empty()) {
		ThrowBinderError(std::string(function_name) + ": " + SEPARATOR_PARAMETER + " must not be empty");
	}
	return {input_mode, std::move(separator), BindQueryKeysMode(input, function_name)};
}

struct QueryParamsBindData {
	QueryValuesMode mode;
	QueryParamsOptions options;

	bool operator==(const QueryParamsBindData &other) const {
		return mode == other.mode && options == other.options;
	}
};

void BindQueryParams(ScalarFunction::BindInput &input) {
	const auto &axis = QUERY_PARAMS_AXIS;
	input.SetBindData<QueryParamsBindData>(
	    QueryParamsBindData {BindQueryValuesMode(input, axis), BindQueryParamsOptions(input, axis.function_name)});
}

void BindQueryParam(ScalarFunction::BindInput &input) {
	const auto &axis = QUERY_PARAM_AXIS;
	auto name =
	    BindConstantStringArgument(input, axis.function_name, QUERY_VALUES_PARAMETER, ExpectedModes(axis.modes));
	// 'all' is a legal mode on every map-returning function; a scalar result cannot carry a list, so
	// name the function that hands one back rather than only listing what is allowed here.
	if (name == "all") {
		ThrowBinderError("query_param: query_values 'all' has no scalar result, use query_params(text, 'all')");
	}
	input.SetBindData<QueryParamsBindData>(
	    QueryParamsBindData {LookupMode(name, axis.function_name, QUERY_VALUES_PARAMETER, axis.modes),
	                         BindQueryParamsOptions(input, axis.function_name)});
}

std::string_view VarcharArgument(const VectorView &view, idx_t row) {
	return view.Data<varchar_t>()[view.SelAt(row)].view();
}

// url_components(url [, query_values [, verbatim_path_schemes [, decode [, query_keys]]]]) -> STRUCT(scheme, host,
// port, path, query VARCHAR | query_params MAP, fragment). Total over arbitrary input: unparseable values yield a NULL
// row instead of an error, so one junk value cannot fail a whole scan.
void UrlComponentsScalarFun(ScalarFunction::ExecInput &input) {
	auto &local_state = input.GetInitData<UrlToolsLocalState>();
	auto &bind_data = input.GetBindData<UrlComponentsBindData>();
	auto mode = bind_data.mode;
	auto decode = bind_data.decode;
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

		// Each field is copied into the result before the next one is decoded into the same buffer.
		row_validity.SetValid(row);
		scheme.Write(row, scheme_text);
		host.Write(row, UrlHostTextField(url, decode, local_state.decoded));
		auto port = UrlPortField(url);
		if (port) {
			ports[row] = *port;
			port_validity.SetValid(row);
		} else {
			port_validity.SetInvalid(row);
		}
		path.Write(row, UrlPathTextField(url, decode, local_state.decoded));
		// The parameters decode as form values whatever the axis: it spells the text of the URL, not the map.
		if (query) {
			query->Write(row, UrlQueryTextField(url, decode, local_state.decoded));
		} else {
			auto query_text = UrlQueryField(url);
			UrlToolsWriteParamsRow(*query_params, row, std::string_view(), query_text.value_or(std::string_view()), "&",
			                       bind_data.keys, local_state);
		}
		fragment.Write(row, UrlFragmentTextField(url, decode, local_state.decoded));
	}

	if (query_params) {
		query_params->Finish();
	}
}

// query_params(text [, query_values [, input [, sep [, query_keys]]]]) -> MAP of decoded parameters, found where the
// input axis says. Anything that carries none — no query, junk, an empty string — yields an empty map, so downstream
// key access stays uniform. NULL input is the one NULL map: it is the absence of a text, not of parameters.
//
// The loose input collects what a string CARRIES without having to be a well-formed URL: a single-page-app fragment
// ('#/cart?utm_source=push'), a page title with a query tail, a bare query string. What it does NOT collect is the
// point: a plain anchor ('#top') and prose are not parameters, so a fragment needs a '?' or a '=' before it counts.
void QueryParamsScalarFun(ScalarFunction::ExecInput &input) {
	auto &local_state = input.GetInitData<UrlToolsLocalState>();
	auto &bind_data = input.GetBindData<QueryParamsBindData>();
	const auto &options = bind_data.options;
	auto texts = input.GetArg(0).GetView();
	auto count = input.GetRowCount();
	UrlToolsMapWriter writer(input.GetResult(), bind_data.mode);
	for (idx_t row = 0; row < count; row++) {
		if (!texts.IsValid(row)) {
			writer.WriteNullRow(row);
			continue;
		}
		auto text = VarcharArgument(texts, row);
		UrlToolsWithParamTexts(text, options.input, local_state, [&](std::string_view base, std::string_view query) {
			UrlToolsWriteParamsRow(writer, row, base, query, options.separator, options.keys, local_state);
		});
	}
	writer.Finish();
}

// A view of the first or last matching value in the query text, before decoding. A valueless key yields an empty
// view, so it still overrides a match in the fragment. nullopt means the query does not carry the key.
std::optional<std::string_view> UrlToolsFindParam(std::string_view query, std::string_view key, QueryValuesMode mode,
                                                  const QueryParamsOptions &options, UrlToolsLocalState &local_state) {
	std::optional<std::string_view> found;
	UrlToolsForEachPair(query, options.separator, [&](std::string_view name, std::string_view value) {
		// The map's keys are the repaired ones, so the comparison runs against those too —
		// otherwise a key with ill-formed bytes would be unreachable through this function.
		auto decoded = UrlToolsFormDecoded(local_state, name);
		const auto matches = UrlToolsKeyMatches(UrlToolsWellFormed(local_state, decoded), key, options.keys);
		local_state.copies.clear();
		if (matches) {
			found = value;
			return mode != QueryValuesMode::FIRST;
		}
		return true;
	});
	return found;
}

// query_param(text, key [, query_values [, input [, sep [, query_keys]]]]) -> the decoded value of one key. It
// decodes each visited key and keeps only a view of the selected value until the search ends. An absent key, a
// valueless key ('?flag') and a key with an empty value ('?a=') all answer NULL, just as query_params(text)[key] does.
// A caller who needs to tell them apart asks the map for its keys. Under the loose input a key the query carries
// hides the fragment's, as it does in the map.
void QueryParamScalarFun(ScalarFunction::ExecInput &input) {
	auto &local_state = input.GetInitData<UrlToolsLocalState>();
	auto &bind_data = input.GetBindData<QueryParamsBindData>();
	auto mode = bind_data.mode;
	const auto &options = bind_data.options;
	auto texts = input.GetArg(0);
	auto keys = input.GetArg(1);
	auto result = input.GetResult();
	auto heap = result.GetHeap();
	// The options are read from the bind data, so the executor is handed only the text and key columns.
	ScalarExecutor::Execute<std::optional<varchar_t>, varchar_t, varchar_t>(
	    texts, keys, result, input.GetRowCount(),
	    [&](const varchar_t &text, const varchar_t &key) -> std::optional<varchar_t> {
		    std::optional<varchar_t> value;
		    UrlToolsWithParamTexts(text.view(), options.input, local_state,
		                           [&](std::string_view base, std::string_view query) {
			                           auto found = UrlToolsFindParam(query, key.view(), mode, options, local_state);
			                           if (!found) {
				                           found = UrlToolsFindParam(base, key.view(), mode, options, local_state);
			                           }
			                           if (found && !found->empty()) {
				                           auto decoded = UrlToolsFormDecoded(local_state, *found);
				                           value = heap.AddStringUnsafe(UrlToolsWellFormed(local_state, decoded));
			                           }
		                           });
		    local_state.copies.clear();
		    return value;
	    });
}

// url_scheme / url_host / url_path / url_query / url_fragment (url) -> one component of the URL.
// What they do NOT do is why they exist: one parse, one field read, no query parsing, no map, no
// struct — the cost of url_components(url, 'raw') without the five fields the caller did not ask for.
// Each equals that struct's field on every input because both read and decode it through the same
// functions. All but url_scheme take options, which their bind reads into the bind data; the executor
// is handed only the url column.
template <auto GetField>
void UrlStringAccessorFun(ScalarFunction::ExecInput &input) {
	auto &local_state = input.GetInitData<UrlToolsLocalState>();
	constexpr bool takes_decode = !std::is_same_v<decltype(GetField), UrlStringField>;
	const UrlTextBindData *bind_data = nullptr;
	if constexpr (takes_decode) {
		bind_data = &input.GetBindData<UrlTextBindData>();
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
		    std::optional<std::string_view> field;
		    if constexpr (takes_decode) {
			    if (!bind_data->verbatim_path_schemes.empty()) {
				    row.verbatim = IsVerbatimPathScheme(bind_data->verbatim_path_schemes, UrlSchemeField(row));
			    }
			    field = GetField(row, bind_data->decode, local_state.decoded);
		    } else {
			    field = GetField(row);
		    }
		    return field ? std::optional {heap.AddStringUnsafe(*field)} : std::nullopt;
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
// The domain is looked up in the parser's serialization of the host — an IDN host in punycode, the
// form the list matches — and only then spelled as the decode axis asks, by its scheme's host rule.
void UrlDomainScalarFun(ScalarFunction::ExecInput &input) {
	auto &local_state = input.GetInitData<UrlToolsLocalState>();
	auto decode = input.GetBindData<UrlTextBindData>().decode;
	auto result = input.GetResult();
	auto heap = result.GetHeap();
	ScalarExecutor::Execute<std::optional<varchar_t>, varchar_t>(
	    input.GetArg(0), result, input.GetRowCount(), [&](const varchar_t &url) -> std::optional<varchar_t> {
		    auto parsed = UrlToolsParseInput(url.view(), local_state);
		    // An address is not a name: there is no suffix to look up and no site to group by. The
		    // parser has already classified the host, so nothing is re-derived from its text here.
		    if (!parsed.url || parsed.url->host_type != ada::url_host_type::DEFAULT) {
			    return std::nullopt;
		    }
		    UrlRow row {*parsed.url, parsed.relative, url.view()};
		    auto host = UrlHostField(row);
		    auto domain = host ? duckdb::UrlToolsRegistrableDomain(*host) : std::nullopt;
		    if (!domain) {
			    return std::nullopt;
		    }
		    auto domain_start = static_cast<size_t>(domain->data() - host->data());
		    return heap.AddStringUnsafe(
		        DecodeHostText(*host, row.url.is_special(), decode, local_state.decoded, domain_start));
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

// url_normalize(url [, base [, decode]]) -> the WHATWG serialization of the URL, resolved against the base when there
// is one (docs/adr/0002-analytics-url-model.md). A NULL base is no base: the optional argument is one
// signature's parameter with a NULL default, so an omitted base and a NULL one are the same call. Without a
// base a relative input normalizes as the path UrlToolsParseInput reads it as; with one, the base is a
// WHATWG base URL — absolute, so a relative base does not parse and the row is NULL. An empty query or
// fragment is no component, as everywhere in the extension, so its '?' or '#' is dropped, the way the
// WHATWG setters drop it. The decode axis spells the serialization part by part (DecodeHref).
void UrlNormalizeScalarFun(ScalarFunction::ExecInput &input) {
	auto &local_state = input.GetInitData<UrlToolsLocalState>();
	auto decode = input.GetBindData<UrlTextBindData>().decode;
	auto result = input.GetResult();
	auto heap = result.GetHeap();
	ScalarExecutor::Execute<std::optional<varchar_t>, varchar_t, std::optional<varchar_t>>(
	    input.GetArg(0), input.GetArg(1), result, input.GetRowCount(),
	    [&](const varchar_t &url, const std::optional<varchar_t> &base) -> std::optional<varchar_t> {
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
		    // The placeholder scheme has no escape, so it leads the decoded string as it leads the serialization.
		    auto href = DecodeHref(*parsed.url, decode, local_state);
		    if (parsed.relative) {
			    href.remove_prefix(RELATIVE_PLACEHOLDER.size());
		    }
		    return heap.AddStringUnsafe(href);
	    });
}

// url_origin(url [, decode]) -> the WHATWG origin, scheme://host[:port]. ada spells an opaque origin — a non-special
// scheme other than blob over http or https, whose origin is the origin of the URL inside it; file; data — as
// the string "null"; the extension answers NULL there. A relative input has no origin, so it is parsed as
// WHATWG parses it, without UrlToolsParseInput's path reading: with no scheme and no base, it does not parse.
//
// An origin that is not opaque has a special scheme — blob's is the http or https URL inside it — so its host
// is a special host, and nothing else in it can carry an escape: the decode axis changes only the host.
void UrlOriginScalarFun(ScalarFunction::ExecInput &input) {
	auto &local_state = input.GetInitData<UrlToolsLocalState>();
	auto decode = input.GetBindData<UrlTextBindData>().decode;
	auto result = input.GetResult();
	auto heap = result.GetHeap();
	ScalarExecutor::Execute<std::optional<varchar_t>, varchar_t>(
	    input.GetArg(0), result, input.GetRowCount(), [&](const varchar_t &url) -> std::optional<varchar_t> {
		    auto parsed = ada::parse<ada::url_aggregator>(url.view());
		    if (!parsed) {
			    return std::nullopt;
		    }
		    // ada's get_origin() builds the origin of a special URL other than file: as a new string,
		    // scheme://host[:port]. When the host follows the scheme's "//" in the href, with no credentials between
		    // them, the href starts with that very text, so the origin is a view of it. The other URLs still take
		    // get_origin().
		    auto href = parsed->get_href();
		    auto protocol = parsed->get_protocol();
		    auto parsed_host = parsed->get_host();
		    std::string built_origin;
		    std::string_view origin;
		    if (parsed->is_special() && parsed->type != ada::scheme::FILE &&
		        parsed_host.data() == href.data() + protocol.size() + 2) {
			    origin = href.substr(0, protocol.size() + 2 + parsed_host.size());
		    } else {
			    built_origin = parsed->get_origin();
			    if (built_origin == "null") {
				    return std::nullopt;
			    }
			    origin = built_origin;
		    }
		    if (decode == DecodeMode::WHATWG) {
			    return heap.AddStringUnsafe(origin);
		    }
		    // scheme://host[:port], where an IPv6 host is bracketed and carries the only other ':'.
		    auto host_start = origin.find("://") + 3;
		    auto host_end = origin[host_start] == '[' ? origin.find(']', host_start) + 1 : origin.find(':', host_start);
		    auto host = origin.substr(host_start, host_end - host_start);
		    auto decoded_host = DecodeHostText(host, true, decode, local_state.decoded);
		    if (decoded_host.data() == host.data()) {
			    return heap.AddStringUnsafe(origin);
		    }
		    auto &decoded_origin = local_state.decoded_host;
		    decoded_origin.assign(origin.substr(0, host_start));
		    decoded_origin.append(decoded_host);
		    decoded_origin.append(origin.substr(host_start + host.size()));
		    return heap.AddStringUnsafe(decoded_origin);
	    });
}

// Every function is total over its input — junk yields NULL or an empty map, never an error — so it
// is declared infallible, which lets DuckDB evaluate it once per storage dictionary value instead of
// once per row; the caller's errors are all raised at bind. Same input, same answer: consistent.
// Every function keeps a local state: its parse buffers, its query collection, its decode buffers.
ScalarFunction UrlToolsFunction(Factory &factory, const char *name, ScalarFunction::ExecCallback exec) {
	auto function = ScalarFunction::Create(factory);
	function.SetName(name)
	    .SetExecCallback(exec)
	    .SetStability(FunctionStability::CONSISTENT)
	    .SetFallibility(FunctionFallibility::INFALLIBLE)
	    .SetInitCallback(UrlToolsInitLocalState);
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
	// The decode axis is the last parameter of every function that hands back URL text, so a positional call
	// written before it keeps its meaning.
	auto whatwg = VarcharValue(factory, "whatwg");
	auto exact = VarcharValue(factory, "exact");
	auto url_components = UrlToolsFunction(factory, "url_components", UrlComponentsScalarFun);
	url_components.SetResolveTypesCallback(ResolveUrlComponentsType)
	    .SetBindCallback(BindUrlComponents)
	    .SetNullHandling(FunctionNullHandling::SPECIAL);
	url_components.GetSignature()
	    .AddParameter("url", varchar)
	    .AddParameter(QUERY_VALUES_PARAMETER, varchar, VarcharValue(factory, "raw"))
	    .AddParameter(VERBATIM_PATH_SCHEMES_PARAMETER, varchar_list, no_schemes)
	    .AddParameter(DECODE_PARAMETER, varchar, whatwg)
	    .AddParameter(QUERY_KEYS_PARAMETER, varchar, exact)
	    .SetReturnType(any);
	extension.Register(url_components);

	// query_params and query_param read their parameters by the same options, in the same order after the
	// arguments each had before them, so a positional call written before the options keeps its meaning.
	auto add_query_params_options = [&](FunctionSignature signature) {
		signature.AddParameter(INPUT_PARAMETER, varchar, VarcharValue(factory, "url"))
		    .AddParameter(SEPARATOR_PARAMETER, varchar, VarcharValue(factory, "&"))
		    .AddParameter(QUERY_KEYS_PARAMETER, varchar, exact);
	};
	auto query_params = UrlToolsFunction(factory, "query_params", QueryParamsScalarFun);
	query_params.SetResolveTypesCallback(ResolveQueryParamsMapType)
	    .SetBindCallback(BindQueryParams)
	    .SetNullHandling(FunctionNullHandling::SPECIAL);
	query_params.GetSignature()
	    .AddParameter("text", varchar)
	    .AddParameter(QUERY_VALUES_PARAMETER, varchar, VarcharValue(factory, "all"))
	    .SetReturnType(any);
	add_query_params_options(query_params.GetSignature());
	extension.Register(query_params);

	// The scalar result type never varies, but the axis still has to be resolved at bind time: 'all' has
	// no scalar answer, and that is a caller bug worth reporting before the scan.
	auto query_param = UrlToolsFunction(factory, "query_param", QueryParamScalarFun);
	query_param.SetBindCallback(BindQueryParam).SetNullHandling(FunctionNullHandling::SPECIAL);
	query_param.GetSignature()
	    .AddParameter("text", varchar)
	    .AddParameter("key", varchar)
	    .AddParameter(QUERY_VALUES_PARAMETER, varchar, VarcharValue(factory, "last"))
	    .SetReturnType(varchar);
	add_query_params_options(query_param.GetSignature());
	extension.Register(query_param);

	// The functions that hand back one piece of URL text; those of the tail after the host also take the
	// verbatim schemes. Their bind reads the options.
	auto register_text_function = [&](const char *name, ScalarFunction::ExecCallback exec,
	                                  ScalarFunction::BindCallback bind, bool takes_verbatim_path_schemes) {
		auto function = UrlToolsFunction(factory, name, exec);
		function.SetBindCallback(bind).SetNullHandling(FunctionNullHandling::SPECIAL);
		auto signature = function.GetSignature();
		signature.AddParameter("url", varchar);
		if (takes_verbatim_path_schemes) {
			signature.AddParameter(VERBATIM_PATH_SCHEMES_PARAMETER, varchar_list, no_schemes);
		}
		signature.AddParameter(DECODE_PARAMETER, varchar, whatwg).SetReturnType(varchar);
		extension.Register(function);
	};
	register_text_function(URL_HOST_NAME, UrlStringAccessorFun<UrlHostTextField>, BindUrlText<URL_HOST_NAME>, false);
	register_text_function(URL_PATH_NAME, UrlStringAccessorFun<UrlPathTextField>, BindUrlText<URL_PATH_NAME>, true);
	register_text_function(URL_QUERY_NAME, UrlStringAccessorFun<UrlQueryTextField>, BindUrlText<URL_QUERY_NAME>, true);
	register_text_function(URL_FRAGMENT_NAME, UrlStringAccessorFun<UrlFragmentTextField>,
	                       BindUrlText<URL_FRAGMENT_NAME>, true);
	register_text_function(URL_DOMAIN_NAME, UrlDomainScalarFun, BindUrlText<URL_DOMAIN_NAME>, false);
	// url_origin reads its input as WHATWG does, without UrlToolsParseInput; its local state is the decode buffer.
	register_text_function(URL_ORIGIN_NAME, UrlOriginScalarFun, BindUrlText<URL_ORIGIN_NAME>, false);

	// The other accessors have no argument besides the url and no bind: their result type is fixed, and
	// NULL input yielding NULL is exactly the default null handling.
	auto usmallint = factory.CreateType(LogicalTypeId::USMALLINT);
	auto register_accessor = [&](const char *name, ScalarFunction::ExecCallback exec, const LogicalType &return_type) {
		auto accessor = UrlToolsFunction(factory, name, exec);
		accessor.GetSignature().AddParameter("url", varchar).SetReturnType(return_type);
		extension.Register(accessor);
	};
	register_accessor("url_scheme", UrlStringAccessorFun<UrlSchemeField>, varchar);
	register_accessor("url_port", UrlPortScalarFun, usmallint);

	// The base is a value of the row, and a NULL one is no base: the function sees NULL arguments itself, or the
	// binder would fold a call without a base, which carries the NULL default, straight to NULL.
	auto url_normalize = UrlToolsFunction(factory, URL_NORMALIZE_NAME, UrlNormalizeScalarFun);
	url_normalize.SetBindCallback(BindUrlText<URL_NORMALIZE_NAME>).SetNullHandling(FunctionNullHandling::SPECIAL);
	url_normalize.GetSignature()
	    .AddParameter("url", varchar)
	    .AddParameter("base", varchar, Value::CreateNull(factory, varchar))
	    .AddParameter(DECODE_PARAMETER, varchar, whatwg)
	    .SetReturnType(varchar);
	extension.Register(url_normalize);
}
