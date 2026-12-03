from pathlib import Path
from typing import Literal
from typing import NotRequired
from typing import TypedDict

BENCH_DIR = Path(__file__).parent
DATA_DIR = BENCH_DIR / "data"
RESULTS_DIR = BENCH_DIR / "results"
PROJECT_ROOT = BENCH_DIR.parent

URL_TOOLS_EXTENSION_PATH = PROJECT_ROOT / "build" / "release" / "extension" / "url_tools" / "url_tools.duckdb_extension"

SCHEMA_VERSION = 1
BENCH_SEED = 42
DEFAULT_RUNS = 5
DEFAULT_THREADS = [1, 8]
DEFAULT_TOLERANCE_PCT = 10.0
DEFAULT_MIN_EFFECT_MS = 1.0

SIZES = {
    "10k": 10_000,
    "100k": 100_000,
    "1m": 1_000_000,
}
DEFAULT_SIZES = ["100k", "1m"]

# Targets are separate connections: each loads only what its stack needs, so one
# target's extensions cannot help or hinder another's plan.
TARGETS = {
    "url_tools": {"extensions": [], "load_url_tools": True},
    "netquack": {"extensions": ["netquack"], "load_url_tools": False},
    "native": {"extensions": [], "load_url_tools": False},
}

# The loose extraction hand-rolled without the function, the way the sole consumer's `utm_params_json`
# macro had to write it: find the fragment, shape its pseudo-query, then take the query tail — the
# same string walked three times, where query_params(…, input := 'loose') walks it once. Spelled in stock
# SQL (the `native` target loads nothing), and written to mirror the loose CONTRACT, the '=' rule and
# the opaque-path rule included, so the two sides compute one answer and the comparison stays a comparison.
#
# A text is read as a URL when it has a hierarchical path: a scheme followed by '/', a special scheme
# (whose path is hierarchical without the slash), or a path from '/' that is not protocol-relative. Any
# other text — a URL with an opaque path ('a:b=1&c=2', 'mailto:…') included — is read by its shape: no
# fragment, and the query is the tail after its first '?', '#' and all, or the whole text when it has
# no '?' but has a '='.
LOOSE_AS_URL = "regexp_matches(url, '^(?i:[a-z][a-z0-9+.-]*:/|(?:https?|wss?|ftp|file):|/(?:[^/]|$))')"
LOOSE_FRAGMENT = "regexp_extract(url, '#(.*)$', 1)"
LOOSE_FRAGMENT_QUERY = (
    f"CASE WHEN NOT {LOOSE_AS_URL} THEN '' "
    f"WHEN strpos(split_part({LOOSE_FRAGMENT}, '?', 1), '=') > 0 THEN {LOOSE_FRAGMENT} "
    f"WHEN strpos({LOOSE_FRAGMENT}, '?') > 0 THEN regexp_extract({LOOSE_FRAGMENT}, '\\?(.*)$', 1) "
    f"ELSE '' END"
)
# The lambda shares one '?' search between its test and its substring offset. Keeping it inside
# ELSE lets DuckDB evaluate it only for text read by its shape.
LOOSE_QUERY = f"""
    CASE WHEN {LOOSE_AS_URL} THEN regexp_extract(url, '^[^?#]*\\?([^#]*)', 1)
         ELSE list_transform([strpos(url, '?')], lambda question:
             CASE WHEN question > 0 THEN substr(url, question + 1)
                  WHEN strpos(url, '=') > 0 THEN url
                  ELSE '' END
         )[1]
    END
"""


def loose_entries(source: str) -> str:
    # The key ends at the FIRST '=' and everything after it is the value, further '=' included: the
    # OAuth fragment's `next=/page?x=1` is one pair, and `split_part(p, '=', 2)` would hand back a
    # value cut at the second '='. A pair without '=' is a key with an empty value, as in a real query.
    return (
        "map_from_entries([(split_part(p, '=', 1), "
        "CASE WHEN strpos(p, '=') > 0 THEN substr(p, strpos(p, '=') + 1) ELSE '' END) "
        f"for p in str_split({source}, '&') if p <> ''])"
    )


DatasetName = Literal["urls", "query_strings", "event_urls", "event_deeplinks", "roaming_value"]


class OperationSpec(TypedDict):
    input: DatasetName
    targets: dict[str, str]
    # The same operation on a build whose query_params signature predates the input parameter.
    url_tools_before: NotRequired[str]
    # Gate rows for this operation beyond the shared ones: inputs that reach its own branch, on which the other
    # stacks would disagree with url_tools about a documented contract difference rather than about the task.
    extra_gate_urls: NotRequired[list[str]]
    profile_only: NotRequired[bool]


# Curated rows where every target's contract overlaps exactly (absolute http(s),
# non-empty path, utm_source present in the QUERY, no percent-encoding, no
# duplicate keys): the correctness gate asserts all targets agree here before
# anything is timed. utm_source has to sit in the query because the regex
# emulations cannot tell a query from a fragment — a URL carrying it only in the
# fragment would make them disagree about a contract difference already
# documented (NULL vs ''), not about the operation.
#
# The last three rows are the branch utm_loose exists for, one row per fragment
# rule: a single-page-app route with a query tail, a fragment that IS a query
# string (the OAuth implicit flow — a '?' inside a value is not a separator), and
# a fragment key the query overrides whose parameters start at the fragment's
# FIRST '?', so the '?' inside `next=/a?b=1` is a character and not a separator
# either. Row 2's '#frag' is the fourth rule, the plain anchor that contributes
# nothing.
GATE_URLS = [
    "https://example.com/path/to?utm_source=news&q=duck",
    "https://sub.shop.co.uk:8443/catalog/item?utm_source=email&id=42#frag",
    "http://example.org/a/b/c?utm_source=cpc&ref=x",
    "https://example.com/p?{a=1&utm_source=email#{a",
    "https://shop.example.com/app?utm_source=email&id=7#/cart?promo=x",
    "https://app.example.com/callback?utm_source=email#access_token=t&next=/page?x=1",
    "https://example.com/p?utm_source=news#/cart?utm_source=push&next=/a?b=1",
]
# Hierarchical URLs can have a scheme without a host and a '?' in a fragment value.
# The remaining rows exercise both ways of finding parameters in text read by its shape.
LOOSE_ONLY_GATE_URLS = [
    "myapp:/cart?utm_source=url#promo=frag",
    "myapp:/p#x=1?y=2",
    "#/p?promo=frag",
    "mailto:a@b?subject=x",
    "utm_source=direct&promo=raw",
]

# The rows that reach the decode branches: hosts of xn-- labels that ToUnicode turns into Unicode, and percent-escapes
# of ASCII, of a '/' and of UTF-8 text in the path and the query. On the shared rows every mode spells the same text.
DECODE_GATE_URLS = [
    "https://xn--e1afmkfd.xn--p1ai/caf%C3%A9/a%20b%2Fc?utm_source=email&q=%D0%BF",
    "http://shop.xn--mller-kva.de:8080/%D0%BA%D0%B0%D1%82%D0%B0%D0%BB%D0%BE%D0%B3/%7eitem?utm_source=a+b%26c#%D1%8F",
]

GATE_QUERY_STRINGS = [
    "utm_source=news&q=duck",
    "utm_source=email&id=42",
]


# One entry per operation; `targets` maps target label to the timed expression
# over the `_bench_in` temp table (with the input dataset's column). Only targets with a
# comparable practical form are present — the absence of a target IS the
# statement that the stack has no comparable spelling of the task.
#
# Contract differences that stay in (documented, gate rows avoid them):
# - `native` extracts raw (undecoded) values; url_tools decodes per WHATWG and
#   netquack's url_decode matches it on %XX and '+'.
# - url_tools returns no empty strings at all: junk input, a component the URL
#   does not carry and a parameter with no value are alike NULL (a parameter map
#   for junk is empty rather than NULL). netquack/native yield '' throughout.
# - The map operations time the 'last' mode: MAP(VARCHAR, VARCHAR) is the shape
#   the netquack/native emulations produce, so the comparison stays a comparison.
OPERATIONS: dict[str, OperationSpec] = {
    "host": {
        "input": "urls",
        "targets": {
            "url_tools": "url_host(url)",
            "netquack": "extract_host(url)",
            "native": "regexp_extract(url, '^[a-zA-Z][a-zA-Z0-9+.-]*://(?:[^/?#@]*@)?([^/?#:]+)', 1)",
        },
    },
    # Both sides consult a Public Suffix List, which is the only way to answer this at all — stock SQL
    # has no comparable spelling, and its absence here is that statement.
    "domain": {
        "input": "urls",
        "targets": {
            "url_tools": "url_domain(url)",
            "netquack": "extract_domain(url)",
        },
    },
    "path": {
        "input": "urls",
        "targets": {
            "url_tools": "url_path(url)",
            "netquack": "extract_path(url)",
            "native": "regexp_extract(url, '^[a-zA-Z][a-zA-Z0-9+.-]*://[^/?#]*([^?#]*)', 1)",
        },
    },
    "query_param": {
        "input": "urls",
        "targets": {
            "url_tools": "query_param(url, 'utm_source')",
            "netquack": "url_decode(regexp_extract(extract_query_string(url), '(?:^|&)utm_source=([^&]*)', 1))",
            "native": "regexp_extract(url, '[?&]utm_source=([^&#]*)', 1)",
        },
    },
    "query_params_all": {
        "input": "urls",
        "targets": {
            "url_tools": "query_params(url, 'last')",
            "netquack": "(SELECT map(list(key), list(value)) FROM extract_query_parameters(_bench_in.url))",
            "native": (
                "map_from_entries([(split_part(p, '=', 1), split_part(p, '=', 2)) "
                "for p in str_split(nullif(regexp_extract(url, '\\?([^#]*)', 1), ''), '&')])"
            ),
        },
    },
    # The other functions with the decode axis, at its default: each reads its own text, so each is a path of
    # its own to time against the commit before a change to it.
    **{
        name: OperationSpec(input="urls", targets={"url_tools": f"url_{name}(url)"})
        for name in ("components", "query", "fragment", "normalize", "origin")
    },
    # The decode axis off its default, one function per decoding path: the host text (which url_domain and url_origin
    # read too), the component text (path, query and fragment alike; the query is the component the corpus escapes
    # most), the whole serialization, and all fields at once.
    **{
        f"{name}_{decode}": OperationSpec(
            input="urls",
            targets={"url_tools": f"url_{name}(url, decode := '{decode}')"},
            extra_gate_urls=DECODE_GATE_URLS,
        )
        for name in ("host", "query", "components", "normalize")
        for decode in ("iri", "full")
    },
    # Before the input axis (commit d2aac05 and earlier) the loose reading was query_params_loose, which also
    # read a URL with an opaque path as a URL. The timed corpus carries two such texts, 'javascript:void(0)'
    # and 'mailto:', with neither '?' nor '=', so both rules answer {} for them and both spellings do one work.
    "utm_loose": {
        "input": "urls",
        "targets": {
            "url_tools": "query_params(url, 'last', 'loose')",
            "native": f"map_concat({loose_entries(LOOSE_FRAGMENT_QUERY)}, {loose_entries(LOOSE_QUERY)})",
        },
        "url_tools_before": "query_params_loose(url, 'last')",
        "extra_gate_urls": LOOSE_ONLY_GATE_URLS,
    },
    # The functions whose text the extension transforms, and two that hand back the parser's text as it stands, on
    # web page URLs and referrers taken from production events (bench/README.md, "Event URL samples"). The map
    # operations and url_components time the 'last' mode the production assets call.
    **{
        f"event_{name}": OperationSpec(input="event_urls", targets={"url_tools": expr})
        for name, expr in {
            "host": "url_host(url)",
            "path": "url_path(url)",
            "host_iri": "url_host(url, decode := 'iri')",
            "components": "url_components(url, 'last')",
            "components_iri": "url_components(url, decode := 'iri')",
            "components_full": "url_components(url, decode := 'full')",
            "query_params": "query_params(url, 'last')",
            "query_params_all": "query_params(url)",
            "query_param": "query_param(url, 'utm_source')",
            "utm_loose": "query_params(url, 'last', 'loose')",
            "normalize": "url_normalize(url)",
            "normalize_iri": "url_normalize(url, decode := 'iri')",
            "normalize_full": "url_normalize(url, decode := 'full')",
            "origin": "url_origin(url)",
            "origin_iri": "url_origin(url, decode := 'iri')",
        }.items()
    },
    # The parameter functions on mobile deep links taken from production events, as the production assets call them.
    **{
        f"deeplink_{name}": OperationSpec(input="event_deeplinks", targets={"url_tools": expr})
        for name, expr in {
            "query_params": "query_params(url, 'last')",
            "query_params_all": "query_params(url)",
        }.items()
    },
    "deeplink_query_param": {
        "input": "event_deeplinks",
        "targets": {"url_tools": "query_param(url, 'label')"},
        "extra_gate_urls": ["myapp://open/p?label=summer%20sale"],
    },
    # The case for the peak of live bytes, not for time: a long value at another pair from row to row
    # (bench/README.md, "Long value at a roaming pair").
    "roaming_value_query_params": {
        "input": "roaming_value",
        "targets": {"url_tools": "query_params(url, 'last')"},
        "profile_only": True,
    },
    "params_from_string": {
        "input": "query_strings",
        "url_tools_before": "query_params_from_string(qs, '&', 'last')",
        "targets": {
            "url_tools": "query_params(qs, 'last', 'query')",
            "native": (
                "map_from_entries([(split_part(p, '=', 1), split_part(p, '=', 2)) "
                "for p in str_split(nullif(qs, ''), '&')])"
            ),
        },
    },
}
