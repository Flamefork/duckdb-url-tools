from collections.abc import Iterable
from json import loads as json_loads
from os import environ
from pathlib import Path
from re import compile as re_compile
from select import select
from subprocess import PIPE
from subprocess import Popen
from sys import stderr
from tempfile import TemporaryFile
from typing import Any
from urllib.parse import urlencode

from hypothesis import HealthCheck
from hypothesis import example
from hypothesis import given
from hypothesis import settings
from hypothesis import strategies as st

# Statement boundaries are marked by a sentinel SELECT, not a `.print`: the CLI's
# dot-command output is not ordered against the result renderer, so a `.print`
# can surface before the preceding query's rows. Routing the marker through the
# same renderer keeps it strictly after the rows. A missing marker (the pipe
# closed mid-query) is the crash signal the fuzz tests rely on.
SENTINEL_TOKEN = "URL_TOOLS_PROPERTY_SENTINEL_7c1d"
SENTINEL_LINE = f'[{{"url_tools_sentinel":"{SENTINEL_TOKEN}"}}]'

MAX_EXAMPLES = int(environ.get("URL_TOOLS_PROPERTY_MAX_EXAMPLES", "300"))

# Split on (and keep) the bytes the CLI's line reader may swallow — see sql_literal.
CONTROL_BYTE = re_compile(r"([\x00-\x1f\x7f])")

# Ceiling on how long one statement may go without producing output. A property query runs in
# milliseconds, so this only fires on a genuine stall: a CLI that treats the sent SQL as an
# incomplete statement (it blocks reading stdin for a continuation it never gets while we block
# reading stdout) deadlocks the pipe round-trip forever. The timeout converts that into a bounded
# UrlToolsCrash with the stuck statement and stderr tail, which restarts the process — the same
# recovery path as an outright process death.
DRAIN_TIMEOUT_SECONDS = float(environ.get("URL_TOOLS_PROPERTY_DRAIN_TIMEOUT", "30"))


class UrlToolsCrash(Exception):
    pass


class UrlToolsSession:
    # One long-lived CLI process: each query is a pipe round-trip rather than a
    # fresh process, so hypothesis can drive thousands of examples (and shrink
    # failures) without paying spawn cost per case. A crash restarts the process
    # so the next shrink attempt runs against a live session. The pipe is bytes,
    # decoded with replacement, so a stray non-UTF-8 byte in output never raises
    # on the Python side and masks a real C++ defect.
    def __init__(self, binary: Path, extension: Path) -> None:
        self.binary = binary
        self.extension = extension
        self.proc: Popen[bytes] | None = None
        self.stderr_file: Any = None
        self._start()

    def _start(self) -> None:
        # stderr goes to a temp file, not DEVNULL: SQL errors are still dropped from the
        # result stream (only stdout is parsed), but when the process dies the file holds
        # its last words — an ASan/UBSan stack trace under the sanitizer build — which the
        # crash message then surfaces. Detaching it entirely turns every sanitizer crash
        # into an undiagnosable "exited before sentinel" with no trace.
        self.stderr_file = TemporaryFile()
        self.proc = Popen(
            [str(self.binary), "-unsigned", "-batch", "-json"],
            stdin=PIPE,
            stdout=PIPE,
            stderr=self.stderr_file,
            bufsize=0,
        )
        self._send(".mode json")
        self._send(f"LOAD '{self.extension}';")
        self._drain()

    def _stderr_tail(self) -> str:
        if self.stderr_file is None:
            return ""
        self.stderr_file.seek(0)
        text = self.stderr_file.read().decode("utf-8", "replace")
        # The CLI's stderr also carries the pre-crash SQL errors of a long-lived session;
        # the actionable part is the final sanitizer report. A report begins with its header
        # and prints the top access stack *before* the long shadow-byte dump and SUMMARY, so
        # a fixed tail can drop the most useful frames. Anchor on the last report header and
        # return everything from there — the report is self-bounded, the noise before it is not.
        markers = ("ERROR: AddressSanitizer", "ERROR: LeakSanitizer", "runtime error:")
        start = max(text.rfind(marker) for marker in markers)
        if start < 0:
            return text[-8000:]
        return text[text.rfind("\n", 0, start) + 1 :]

    def _send(self, line: str) -> None:
        assert self.proc is not None and self.proc.stdin is not None
        self.proc.stdin.write(line.encode("utf-8") + b"\n")
        self.proc.stdin.flush()

    def _drain(self, context: str = "") -> list[str]:
        assert self.proc is not None and self.proc.stdout is not None
        self._send(f"SELECT '{SENTINEL_TOKEN}' AS url_tools_sentinel;")
        lines: list[str] = []
        while True:
            ready, _, _ = select([self.proc.stdout], [], [], DRAIN_TIMEOUT_SECONDS)
            if not ready:
                tail = self._stderr_tail()
                detail = f"\n--- CLI stderr tail ---\n{tail}" if tail.strip() else ""
                stmt = f"\n--- stuck statement ---\n{context}" if context else ""
                raise UrlToolsCrash(
                    f"CLI produced no output for {DRAIN_TIMEOUT_SECONDS:.0f}s "
                    f"(hang or incomplete statement){stmt}{detail}"
                )
            raw = self.proc.stdout.readline()
            if raw == b"":
                tail = self._stderr_tail()
                detail = f"\n--- CLI stderr tail ---\n{tail}" if tail.strip() else ""
                raise UrlToolsCrash(f"CLI process exited before sentinel{detail}")
            line = raw.decode("utf-8", "replace").rstrip("\n")
            if line == SENTINEL_LINE:
                return lines
            lines.append(line)

    def restart(self) -> None:
        if self.proc is not None:
            self.proc.kill()
            self.proc.wait()
        self._start()

    # A SQL error raised by the evaluated expression. `value()` collapses this to None (its
    # contract is "the value, or None for NULL/error"), but the 3-state `read()` returns it so a
    # fails-loud property can assert a LOUD ERROR specifically — not merely "not a value". `message`
    # is the CLI's stderr text for this one statement (the error goes to stderr, never the result
    # stream), so a property can pin the expected error to its real substring.
    class Errored:
        def __init__(self, message: str) -> None:
            self.message = message

    # Evaluate one scalar expression and return one of three states: an Errored (the SQL raised),
    # None (the result was SQL NULL or empty), or the value's text. The expression is cast to VARCHAR
    # so a JSON-typed result comes back as a single JSON string (the renderer would otherwise inline a
    # JSON column as a nested object, which is not round-trippable through json_loads). A UrlToolsCrash
    # here is a genuine process death, distinct from a SQL error (which leaves the process alive and
    # surfaces as Errored). An errored statement emits no result row, so its payload is empty; a NULL
    # result emits a row whose cell is null — the two are told apart by the payload, not stderr.
    def read(self, expr: str) -> "UrlToolsSession.Errored | str | None":
        if self.proc is None or self.proc.poll() is not None:
            self.restart()
        assert self.stderr_file is not None
        self.stderr_file.seek(0, 2)
        stderr_before = self.stderr_file.tell()
        try:
            stmt = f"SELECT CAST(({expr}) AS VARCHAR) AS v;"
            self._send(stmt)
            rows = self._drain(stmt)
        except UrlToolsCrash:
            self.restart()
            raise
        payload = "".join(rows).strip()
        parsed = json_loads(payload) if payload and payload != "[]" else None
        if not parsed:
            self.stderr_file.seek(stderr_before)
            return UrlToolsSession.Errored(self.stderr_file.read().decode("utf-8", "replace"))
        (cell,) = parsed[0].values()
        return None if cell is None else str(cell)


def sql_literal(text: str) -> str:
    # A SQL expression evaluating to exactly `text`. The persistent CLI reads stdin as
    # newline-delimited C-strings (local_getline), so a control byte travelling raw on the wire is
    # at the mercy of the line reader before the statement is ever assembled: a NUL terminates the
    # line early (the statement never completes and the pipe round-trip deadlocks), and a 0x03
    # opening a continuation line makes the shell drop the whole statement (it answers with no row
    # and no error, which reads exactly like a SQL failure). Neither is url_tools behavior. So keep
    # control bytes off the wire entirely and splice them back with chr(), which the parser applies
    # to the value while the transport only ever sees printable text.
    pieces = [
        f"chr({ord(chunk)})" if index % 2 else "'" + chunk.replace("'", "''") + "'"
        for index, chunk in enumerate(CONTROL_BYTE.split(text))
        if chunk
    ]
    return "(" + " || ".join(pieces) + ")" if pieces else "''"


SESSION = UrlToolsSession(
    Path(environ["URL_TOOLS_DUCKDB_BIN"]),
    Path(environ["URL_TOOLS_EXTENSION"]),
)

PROPERTY_SETTINGS = settings(
    max_examples=MAX_EXAMPLES,
    deadline=None,
    suppress_health_check=[HealthCheck.too_slow],
)

# The url_prefixes entry with an authority on a scheme the verbatim property declares.
VERBATIM_HOST_PREFIX = "goal://host"

# Bias inputs toward URL shapes without giving up raw junk: a sampled prefix puts
# examples on the absolute / relative / protocol-relative / bare-query parse paths,
# and the URL-flavored alphabet keeps the suffix dense in delimiters, percent
# escapes, and non-ASCII rather than diluting them across all of Unicode.
url_prefixes = st.sampled_from(
    [
        "",
        "/",
        "//",
        "?",
        "https://example.com",
        "https://example.com/path?",
        "https://user:pass@example.com:8443/p;x",
        "relative:/hit",
        "x-custom://host",
        VERBATIM_HOST_PREFIX,
        "goal:",
    ]
)
url_flavored_text = st.text(
    alphabet="%&=+?#/:@[].-_~!$'()*,;\\ ^`{}|<>\"\x00\tл微😀aZ09",
    max_size=120,
)
url_inputs = st.builds(
    lambda prefix, rest: prefix + rest,
    url_prefixes,
    st.one_of(url_flavored_text, st.text(max_size=120)),
)


QUERY_VALUES_MODES = ("raw", "first", "last", "all")
PARSED_QUERY_VALUES_MODES = ("first", "last", "all")
# query_param answers one value, so 'all' is a bind error there.
POINT_QUERY_VALUES_MODES = ("first", "last")
INPUT_MODES = ("url", "query", "loose")
QUERY_KEYS_MODES = ("exact", "lower_case")
separators = st.text(min_size=1, max_size=3)
# The separator of the parameter functions: the default one, which ada splits on, or the extension's own.
any_separator = st.one_of(st.just("&"), separators)


# Totality: url_components never raises in any mode, whatever the input — junk parses
# to a NULL row, never to a scan-killing error.
@PROPERTY_SETTINGS
@example(url="https://example.com/path?utm_source=duckdb#top", mode="raw")
@example(url="/search?q=%D0%BB&tab=products", mode="all")
@example(url="//host/protocol-relative", mode="first")
@example(url="http://[::1]:80/?k=%FF%FE", mode="last")
@given(url=url_inputs, mode=st.sampled_from(QUERY_VALUES_MODES))
def test_url_components_total(url: str, mode: str) -> None:
    result = SESSION.read(f"url_components({sql_literal(url)}, '{mode}')")
    assert not isinstance(result, UrlToolsSession.Errored), f"url_components errored: {result.message}"


# Read one value — a param map, a list of answers — as a Python object. It is cast to JSON because
# that is the one spelling the harness can parse back losslessly; for a MAP the cast itself is
# pinned by law 7 below.
def read_json(expr: str) -> Any:
    text = SESSION.read(f"CAST(({expr}) AS JSON)")
    assert not isinstance(text, UrlToolsSession.Errored), f"{expr} errored: {text.message}"
    return None if text is None else json_loads(text)


# Mode key-invariance (law 2): the values axis changes values only. The key set and its
# first-occurrence order are the same in every parsed mode, every key carries at least one
# value under 'all', and 'first'/'last' are the ends of that list. Checked on both spellings of
# the same collection — the standalone function and the struct field — which also pins that the
# two never drift apart.
@PROPERTY_SETTINGS
@example(url="https://example.com/?a=1&a=2&b=%2B")
@example(url="https://example.com/?a=&a=&a=")
@example(url="/search?q=%D0%BB&tab=products")
@given(url=url_inputs)
def test_query_values_modes_agree(url: str) -> None:
    literal = sql_literal(url)
    maps: dict[str, Any] = {}
    for mode in PARSED_QUERY_VALUES_MODES:
        maps[mode] = read_json(f"query_params({literal}, '{mode}')")
        assert maps[mode] is not None, f"query_params({mode!r}) returned NULL for a non-NULL input"
        field = read_json(f"(url_components({literal}, '{mode}')).query_params")
        # An unparseable URL has no component row at all; it still has an (empty) parameter map.
        agrees = field == maps[mode] if field is not None else maps[mode] == {}
        assert agrees, f"query_params({mode!r}) is {maps[mode]!r}, the struct field is {field!r}"
    assert list(maps["first"]) == list(maps["all"]), f"'first' keys differ from 'all': {maps!r}"
    assert list(maps["last"]) == list(maps["all"]), f"'last' keys differ from 'all': {maps!r}"
    for key, values in maps["all"].items():
        assert values, f"key {key!r} carries no values: {maps!r}"
        assert maps["first"][key] == values[0], f"'first' is not the head of 'all' for {key!r}: {maps!r}"
        assert maps["last"][key] == values[-1], f"'last' is not the tail of 'all' for {key!r}: {maps!r}"


# Point/object agreement (law 3): query_param(u, k, m, …) is exactly query_params(u, m, …)[k] under the same input,
# separator and key case — for every key the text carries (empty values included) and for a key it does not carry,
# where both are NULL. Under 'loose' that holds the fragment-and-query override to one reading on both sides.
@PROPERTY_SETTINGS
@example(url="https://example.com/?a=1&a=2&b=", input_mode="url", keys="exact", separator="&")
@example(url="https://example.com/?%FF=1", input_mode="url", keys="exact", separator="&")
@example(url="/p?flag&x=1", input_mode="url", keys="exact", separator="&")
@example(url="https://x/?A=1&a=#/p?a=2&B=3", input_mode="loose", keys="lower_case", separator="&")
@example(url="K=v1|k=v2|%FF=3", input_mode="query", keys="lower_case", separator="|")
@given(
    url=url_inputs,
    input_mode=st.sampled_from(INPUT_MODES),
    keys=st.sampled_from(QUERY_KEYS_MODES),
    separator=any_separator,
)
def test_query_param_agrees_with_the_map(url: str, input_mode: str, keys: str, separator: str) -> None:
    literal = sql_literal(url)
    options = f"'{input_mode}', {sql_literal(separator)}, '{keys}'"
    for mode in POINT_QUERY_VALUES_MODES:
        entries = read_json(f"query_params({literal}, '{mode}', {options})")
        for key in list(entries) + ["url_tools_absent_key"]:
            point = SESSION.read(f"query_param({literal}, {sql_literal(key)}, '{mode}', {options})")
            assert not isinstance(point, UrlToolsSession.Errored), f"query_param errored: {point.message}"
            expected = entries[key] if key in entries else None
            assert point == expected, f"query_param({key!r}, {mode!r}) is {point!r}, the map says {expected!r}"


# Key uniqueness is our invariant, not DuckDB's: a hand-written map vector is not validated in
# release builds, so only the collector's dedup stands behind it. Checked on map_keys, not on the
# JSON form — a JSON parser would silently collapse a duplicate key and hide the defect.
# Merging the case variants of a key is the same dedup, so the key case is drawn as well, and so is the input: the
# loose one merges two sources into one map.
@PROPERTY_SETTINGS
@example(url="https://example.com/?a=1&a=2&a=3", mode="all", input_mode="url", keys="exact")
@example(url="https://example.com/?%FF=1&%FE=2", mode="last", input_mode="url", keys="exact")
@given(
    url=url_inputs,
    mode=st.sampled_from(PARSED_QUERY_VALUES_MODES),
    input_mode=st.sampled_from(INPUT_MODES),
    keys=st.sampled_from(QUERY_KEYS_MODES),
)
def test_map_keys_are_unique(url: str, mode: str, input_mode: str, keys: str) -> None:
    literal = sql_literal(url)
    for map_expr in (
        f"(url_components({literal}, '{mode}', query_keys := '{keys}')).query_params",
        f"query_params({literal}, '{mode}', '{input_mode}', query_keys := '{keys}')",
    ):
        map_keys = read_json(f"map_keys({map_expr})")
        if map_keys is None:
            continue
        assert len(map_keys) == len(set(map_keys)), f"duplicate keys in {map_expr}: {map_keys!r}"
        if keys == "lower_case":
            assert not any(c.isascii() and c.isupper() for key in map_keys for c in key), f"{map_expr}: {map_keys!r}"


def test_case_folded_keys_survive_loose_merge() -> None:
    url = "'https://example.com/?A=1&a=2#/p?a=3&B=4&b=5'"
    loose_keys = read_json(f"map_keys(query_params({url}, 'all', 'loose', query_keys := 'lower_case'))")
    assert loose_keys == ["a", "b"], f"expected ['a', 'b'] after merging both sources, got {loose_keys!r}"
    component_keys = read_json(f"map_keys((url_components({url}, 'all', query_keys := 'lower_case')).query_params)")
    assert component_keys == ["a"], f"expected ['a'] from the URL query, got {component_keys!r}"


# v1's JSON, spelled out: compact separators, keys in first-occurrence order, non-ASCII raw, '"' and
# backslash escaped, and the C0 controls escaped with their short form where they have one and
# \uXXXX — UPPERCASE hex — otherwise. That hex case is why the oracle is written out instead of
# borrowed from Python's json, which spells the very same escape in lowercase and would fail a byte
# comparison for a reason of its own.
JSON_SHORT_ESCAPES = {'"': '\\"', "\\": "\\\\", "\b": "\\b", "\f": "\\f", "\n": "\\n", "\r": "\\r", "\t": "\\t"}


def v1_json_string(text: str) -> str:
    escaped = []
    for char in text:
        if char in JSON_SHORT_ESCAPES:
            escaped.append(JSON_SHORT_ESCAPES[char])
        elif char < " ":
            escaped.append(f"\\u{ord(char):04X}")
        else:
            escaped.append(char)
    return '"' + "".join(escaped) + '"'


def v1_json_object(entries: dict[str, str | None]) -> str:
    return (
        "{"
        + ",".join(
            f"{v1_json_string(key)}:{'null' if value is None else v1_json_string(value)}"
            for key, value in entries.items()
        )
        + "}"
    )


# v1 compatibility anchor (law 7): CAST(query_params(u, 'last') AS JSON) is what v1's JSON-returning
# query_params wrote, with one deliberate departure — v1 spelled an empty value as "", and the MAP
# writes NULL, so the JSON reads null. Everything else about the spelling (key order, compact
# separators, escaping) is held byte-for-byte against the independent oracle above. The consumer's
# migration off the JSON spelling is only verifiable while this holds.
@PROPERTY_SETTINGS
@example(url="https://example.com/path?utm_source=duckdb#top")
@example(url="https://example.com/?a=1&a=2&b=%2B")
@example(url="https://example.com/?bad=%FF&%FF=x")
@example(url="https://example.com/?q=%22quoted%22%5C&nl=%0A&tab=%09")
@given(url=url_inputs)
def test_last_map_matches_v1_json(url: str) -> None:
    literal = sql_literal(url)
    map_json = SESSION.read(f"CAST(query_params({literal}, 'last') AS JSON)")
    assert not isinstance(map_json, UrlToolsSession.Errored), f"query_params errored: {map_json.message}"
    assert map_json is not None, "query_params returned NULL for a non-NULL input"
    every_value = read_json(f"query_params({literal}, 'all')")
    v1_json = v1_json_object({key: values[-1] for key, values in every_value.items()})
    assert map_json == v1_json, f"the MAP as JSON is {map_json!r}, v1 wrote {v1_json!r}"


# Raw/parsed agreement (law 5): the raw query the accessor hands back is exactly the string the param
# functions parse. Restore the query delimiter so the query input skips that byte even when the first key
# starts with '?'.
@PROPERTY_SETTINGS
@example(url="https://example.com/?a=1&a=2&b=%2B")
@example(url="https://example.com/??a=1")
@example(url="/search?q=%D0%BB&tab=products")
@given(url=url_inputs)
def test_raw_query_reparses_to_the_same_params(url: str) -> None:
    literal = sql_literal(url)
    from_raw = read_json(f"query_params('?' || url_query({literal}), input := 'query')")
    direct = read_json(f"query_params({literal})")
    if from_raw is None:
        # url_query was NULL, so there is no query to reparse — the URL does not parse, or it parses
        # and carries none. Either way the parameters of a URL with no query are none.
        assert direct == {}, f"no query to reparse but query_params = {direct!r}"
    else:
        assert from_raw == direct, f"the raw query parses to {from_raw!r}, query_params says {direct!r}"


# The struct field of url_components(u, 'raw'), by accessor.
URL_ACCESSORS = {
    "url_scheme": "scheme",
    "url_host": "host",
    "url_port": "port",
    "url_path": "path",
    "url_query": "query",
    "url_fragment": "fragment",
}


# Each accessor against the field of the same name of url_components(u, 'raw'), with the same trailing
# arguments on both sides, all read in one statement; the struct is returned for the caller's own checks.
def assert_accessors_agree(literal: str, accessors: Iterable[str], extra_args: str = "") -> Any:
    calls = ", ".join(f"{accessor} := {accessor}({literal}{extra_args})" for accessor in accessors)
    read = read_json(f"struct_pack(components := url_components({literal}, 'raw'{extra_args}), {calls})")
    components = read["components"]
    for accessor in accessors:
        field = URL_ACCESSORS[accessor]
        component = None if components is None else components[field]
        assert (
            read[accessor] == component
        ), f"{accessor} is {read[accessor]!r}, the struct field {field} is {component!r}"
    return components


# Accessor/struct agreement (law 4): each accessor is the corresponding url_components(u, 'raw')
# field on every input — the relative-input NULLs (no scheme/host/port without an authority) and the
# NULL-for-empty convention included. The accessors exist to skip the other five fields, so this
# property is what keeps the cheap spelling honest against the complete one.
@PROPERTY_SETTINGS
@example(url="https://sub.shop.co.uk:8443/p/x?a=1&b=%20&a=2#f")
@example(url="https://x.com:443/")
@example(url="/p?a=1#f")
@example(url="//host/protocol-relative")
@given(url=url_inputs)
def test_accessors_agree_with_components(url: str) -> None:
    assert_accessors_agree(sql_literal(url), URL_ACCESSORS)


# The accessors that take the decode axis.
TEXT_ACCESSORS = ("url_host", "url_path", "url_query", "url_fragment")


# The schemes the verbatim properties declare: one the prefixes start inputs with, one they do not.
VERBATIM_SCHEMES = "['goal', 'autogoal']"
# The accessors that take the list.
TAIL_ACCESSORS = ("url_path", "url_query", "url_fragment")


# Verbatim tail: with the schemes declared, url_components and the tail accessors stay total and
# agree field by field; on a listed scheme the path is a suffix of the input — the raw tail, never a
# re-encoding — and the query and the fragment are absent. Where the generated text after
# "goal://host" opens with a delimiter, that text is the whole path, so the property reaches a
# non-NULL path on every such input, the first example among them.
@PROPERTY_SETTINGS
@example(url="goal://host/clicked on link Очки href=/search/?q=Очки#x ")
@example(url="goal:\n//host/p\tq ")
@example(url="goal://host   ")
@example(url="/rel?x#y")
@given(url=url_inputs)
def test_verbatim_tail_is_a_suffix_of_the_input(url: str) -> None:
    components = assert_accessors_agree(sql_literal(url), TAIL_ACCESSORS, f", {VERBATIM_SCHEMES}")
    rest = url[len(VERBATIM_HOST_PREFIX) :] if url.startswith(VERBATIM_HOST_PREFIX) else ""
    if rest[:1] in ("/", "?", "#"):
        # After "scheme://host" and a delimiter WHATWG has no failure left, so the input parses.
        assert components is not None, f"{url!r} did not parse"
        assert components["scheme"] == "goal", f"{url!r} has a scheme {components['scheme']!r}"
        assert components["path"] == rest, f"{url!r} has a path {components['path']!r}, its tail is {rest!r}"
    if components is None or components["scheme"] not in ("goal", "autogoal"):
        return
    assert components["query"] is None and components["fragment"] is None, f"{url!r} kept {components!r}"
    path = components["path"]
    assert path is None or url.endswith(path), f"{url!r} has a path {path!r} that is not its tail"


# Domain containment (law 8): a non-NULL url_domain is a suffix of url_host and carries at least one
# dot. It is a public suffix plus one label, so it can be neither absent from the host nor a single
# label. url_domain is the one function whose answer comes out of a vendored data file, and this is
# what keeps that answer tied to the host it was derived from — whatever the list says.
@PROPERTY_SETTINGS
@example(url="https://m.ozon.ru/p/1")
@example(url="https://shop.example.co.uk/")
@example(url="https://кто.рф/")
@example(url="https://a.foo.ck/")
@example(url="https://192.168.0.1/")
@given(url=url_inputs)
def test_domain_is_a_suffix_of_the_host(url: str) -> None:
    literal = sql_literal(url)
    domain = SESSION.read(f"url_domain({literal})")
    assert not isinstance(domain, UrlToolsSession.Errored), f"url_domain errored: {domain.message}"
    if domain is None:
        return
    host = SESSION.read(f"url_host({literal})")
    assert not isinstance(host, UrlToolsSession.Errored), f"url_host errored: {host.message}"
    assert host is not None, f"url_domain is {domain!r} for a URL with no host at all"
    assert host.endswith(domain), f"url_domain {domain!r} is not a suffix of the host {host!r}"
    assert "." in domain, f"url_domain {domain!r} carries no dot, so it is not a suffix plus a label"


DECODE_MODES = ("whatwg", "iri", "full")
URL_WITH_ESCAPED_COMPONENTS = "https://xn--e1afmkfd.xn--p1ai/%D0%BF%7e%2f?q=%EE%80%80#%E2%80%AE"
# The decode calls that do not return a url_components field or the struct itself.
OTHER_DECODE_CALLS = [
    "url_domain({u}, decode := '{mode}')",
    "url_normalize({u}, decode := '{mode}')",
    "url_normalize('../c', {u}, '{mode}')",
    "url_origin({u}, decode := '{mode}')",
]

# Text dense in what the decode axis reads: escapes of every byte class — unreserved and reserved ASCII,
# lead and continuation bytes, bytes outside UTF-8, a bidi control's, a private-use character's — and the
# delimiters they sit between, after a host in punycode, an opaque host or no host at all.
escape_tokens = st.sampled_from(
    ["%D0", "%bf", "%E2", "%80", "%AE", "%ff", "%7e", "%2F", "%25", "%00", "%C2", "%85", "%EE", "%F0", "%9F", "%98"]
    + ["%", "%4", "a", "/", "?", "#", ".", "@", ":", " ", "|", "[", "]", "{", "}", "^", "`", '"', "<", ">", "\\"]
)
escaped_inputs = st.builds(
    lambda prefix, tokens: prefix + "".join(tokens),
    st.sampled_from(["https://xn--e1afmkfd.xn--p1ai/", "https://a.xn--zz.com/", "myapp://", "s:", "/", "https://x/?"]),
    st.lists(escape_tokens, max_size=24),
)


# Totality of the decode axis: in every mode each function with the axis answers without an error, and
# never with an empty string — decoding an escape never empties a component. The accessors agree with the
# struct's fields in each mode. The URL with escaped components requires a result with all four text fields.
@PROPERTY_SETTINGS
@example(url=URL_WITH_ESCAPED_COMPONENTS)
@example(url="myapp://%D0%9F%ff/%C2%85")
@example(url="https://x/%F0%9F%98")
@example(url="/a/%00%25")
@given(url=st.one_of(url_inputs, escaped_inputs))
def test_decode_total(url: str) -> None:
    literal = sql_literal(url)
    for mode in DECODE_MODES:
        components = assert_accessors_agree(literal, TEXT_ACCESSORS, f", decode := '{mode}'")
        if url == URL_WITH_ESCAPED_COMPONENTS:
            assert components is not None, f"url_components({literal}, decode := '{mode}') answered NULL"
            for accessor in TEXT_ACCESSORS:
                field = URL_ACCESSORS[accessor]
                assert components[field], f"url_components({literal}, decode := '{mode}').{field} has no text"
        if components is not None:
            for field, value in components.items():
                assert value != "", f"url_components({literal}, decode := '{mode}').{field} answered an empty string"
        for call in OTHER_DECODE_CALLS:
            expression = call.format(u=literal, mode=mode)
            result = SESSION.read(expression)
            assert not isinstance(result, UrlToolsSession.Errored), f"{expression} errored: {result.message}"
            assert result != "", f"{expression} answered an empty string"


# The ASCII grammar of RFC 3987 §2.2. The Unicode escape policy has its own SQLLogic cases.
def iri_text(extra: str = "") -> str:
    return rf"(?:[A-Za-z0-9._~!$&'()*+,;=\-{extra}]|%[A-Fa-f0-9]{{2}}|[^\x00-\x7F])*"


IRI_HOST = rf"(?:{iri_text()}|\[[0-9A-Fa-f:]+\])"
IRI_PATH = iri_text(":@/")
IRI_QUERY_OR_FRAGMENT = iri_text(":@/?")
IRI_AUTHORITY = rf"(?:{iri_text(':')}@)?{IRI_HOST}(?::[0-9]*)?"
IRI_ACCESSORS = {
    "url_host": re_compile(IRI_HOST),
    "url_path": re_compile(IRI_PATH),
    "url_query": re_compile(IRI_QUERY_OR_FRAGMENT),
    "url_fragment": re_compile(IRI_QUERY_OR_FRAGMENT),
}
# Once '//' opens an authority after a scheme, the host cannot match as part of the path.
IRI_NORMALIZED = re_compile(
    rf"(?:[A-Za-z][A-Za-z0-9+.\-]*:(?://{IRI_AUTHORITY}(?=/|[?#]|$)|(?!//))|(?=/))"
    + rf"{IRI_PATH}(?:\?{IRI_QUERY_OR_FRAGMENT})?(?:#{IRI_QUERY_OR_FRAGMENT})?"
)
IRI_COMPLETE_INPUT = 's://u%:p%@h"`{a}%:42/p|%?q^%#f#%'


@PROPERTY_SETTINGS
@example(url=IRI_COMPLETE_INPUT)
@example(url='https://a"`{b}.xn--p1ai:8443/')
@example(url="s://[::1]:42/a%")
@example(url="s:a b<>")
@example(url="/p[]?q^#f#")
@given(url=st.one_of(url_inputs, escaped_inputs))
def test_iri_ascii_grammar(url: str) -> None:
    literal = sql_literal(url)
    grammars = IRI_ACCESSORS | {"url_normalize": IRI_NORMALIZED}
    calls = ", ".join(f"{name} := {name}({literal}, decode := 'iri')" for name in grammars)
    result = read_json(f"struct_pack({calls})")
    for name, grammar in grammars.items():
        value = result[name]
        if url == IRI_COMPLETE_INPUT:
            assert value, f"{name} returned no text for {url!r}"
        if value is not None:
            assert grammar.fullmatch(value), f"{name} on {url!r} produced invalid IRI text {value!r}"


# Totality of the string-to-string functions: url_normalize never raises, whatever the input and the
# base — a NULL one included — and neither does url_origin; junk answers NULL and nothing answers ''.
@PROPERTY_SETTINGS
@example(url="HTTP://Ex.COM:80/a/../b?#", base=None)
@example(url="../c", base="https://example.com/a/b")
@example(url="/a/../b?x", base=None)
@example(url="?", base="https://example.com/a/b?q")
@given(url=url_inputs, base=st.one_of(st.none(), url_inputs))
def test_url_normalize_total(url: str, base: str | None) -> None:
    normalized = SESSION.read(f"url_normalize({sql_literal(url)}, {sql_cell(base)})")
    assert not isinstance(normalized, UrlToolsSession.Errored), f"url_normalize errored: {normalized.message}"
    assert normalized != "", "url_normalize answered an empty string"


@PROPERTY_SETTINGS
@example(url="https://Ex.com:8443/p?q")
@example(url="blob:https://a.com/x")
@example(url="myapp://open")
@given(url=url_inputs)
def test_url_origin_total(url: str) -> None:
    origin = SESSION.read(f"url_origin({sql_literal(url)})")
    assert not isinstance(origin, UrlToolsSession.Errored), f"url_origin errored: {origin.message}"
    assert origin != "", "url_origin answered an empty string"


# The schemes whose URLs have a tuple origin.
ORIGIN_SCHEMES = ("http", "https", "ws", "wss", "ftp")


# The origin of a URL with such a scheme is its scheme, host and port in every mode of the decode axis, the host
# decoded as url_host decodes it. url_origin takes it apart from these accessors — mostly as a slice of the href,
# credentials skipped — so they are its oracle in the modes WPT does not check.
@PROPERTY_SETTINGS
@example(url="https://u:p@xn--e1afmkfd.xn--p1ai:8443/p", example_scheme="https")
@example(url="HTTP://@Ex.COM:80/", example_scheme="http")
@example(url="http://[::1]:8080/", example_scheme="http")
@given(url=st.one_of(url_inputs, escaped_inputs), example_scheme=st.none())
def test_url_origin_is_scheme_host_port(url: str, example_scheme: str | None) -> None:
    literal = sql_literal(url)
    decoded = ", ".join(
        f"{mode} := struct_pack(origin := url_origin({literal}, decode := '{mode}'), "
        f"host := url_host({literal}, decode := '{mode}'))"
        for mode in DECODE_MODES
    )
    read = read_json(f"struct_pack(scheme := url_scheme({literal}), port := url_port({literal}), {decoded})")
    scheme = read["scheme"]
    if example_scheme is not None:
        assert scheme == example_scheme, f"url_scheme({literal}) is {scheme!r}, not {example_scheme!r}"
    if scheme not in ORIGIN_SCHEMES:
        return
    port = "" if read["port"] is None else f":{read['port']}"
    for mode in DECODE_MODES:
        origin = read[mode]["origin"]
        expected = f"{scheme}://{read[mode]['host']}{port}"
        assert origin == expected, f"url_origin({literal}, '{mode}') is {origin!r}, not {expected!r}"


# The parameter functions are total under every input, separator and key case — the loose and the query-string
# inputs take text that is not even expected to be a URL — and query_params always yields a map, never NULL for a
# non-NULL input, while query_param answers a value or NULL.
@PROPERTY_SETTINGS
@example(url="https://s.ru/#/cart?utm_source=push", mode="last", input_mode="loose", keys="exact", separator="&")
@example(url="Заголовок страницы?utm_source=qr", mode="all", input_mode="loose", keys="lower_case", separator="&")
@example(url="utm_source=x&utm_medium=y", mode="first", input_mode="query", keys="exact", separator="&")
@example(url="a:b=1;C=2", mode="all", input_mode="loose", keys="lower_case", separator=";")
@example(url="k=v1|key2=v2", mode="all", input_mode="query", keys="exact", separator="|")
@example(url="a=1;;b=2", mode="last", input_mode="query", keys="exact", separator=";;")
@example(url="just some text", mode="all", input_mode="url", keys="exact", separator="&")
@given(
    url=st.one_of(url_inputs, st.text(max_size=120)),
    mode=st.sampled_from(PARSED_QUERY_VALUES_MODES),
    input_mode=st.sampled_from(INPUT_MODES),
    keys=st.sampled_from(QUERY_KEYS_MODES),
    separator=any_separator,
)
def test_query_params_total(url: str, mode: str, input_mode: str, keys: str, separator: str) -> None:
    literal = sql_literal(url)
    options = f"'{input_mode}', {sql_literal(separator)}, '{keys}'"
    result = read_json(f"query_params({literal}, '{mode}', {options})")
    assert isinstance(result, dict), f"query_params({options}) yielded {result!r}"
    if mode == "all":
        assert all(isinstance(values, list) and values for values in result.values()), f"'all' is not lists: {result!r}"
    for key in list(result)[:2] + ["a"]:
        point = SESSION.read(f"query_param({literal}, {sql_literal(key)}, 'last', {options})")
        assert not isinstance(point, UrlToolsSession.Errored), f"query_param errored: {point.message}"


# Loose conservativity (law 6): the loose input only ever ADDS the parameters a fragment shaped like a query carries.
# Where there is no such fragment — no fragment at all, a plain anchor — it is the 'url' input exactly, so a consumer
# can swap one for the other without auditing its URLs. Two inputs are where the two are allowed to differ, and loose
# reads both by the string's shape: an unparseable one, and a URL with an opaque path — no host and a path that does
# not start with '/'. The check skips a little more than that: a URL with an empty host and an empty path reads the
# same as an opaque one here.
@PROPERTY_SETTINGS
@example(url="https://example.com/?a=1&a=2#top")
@example(url="https://example.com/?a=1&a=2")
@example(url="/search?q=%D0%BB&tab=products#anchor")
@given(url=url_inputs)
def test_loose_is_conservative(url: str) -> None:
    literal = sql_literal(url)
    components = read_json(f"url_components({literal})")
    if components is None:
        return
    opaque = components["scheme"] is not None and components["host"] is None
    if opaque and not (components["path"] or "").startswith("/"):
        return
    fragment = components["fragment"]
    if fragment is not None and ("?" in fragment or "=" in fragment):
        return
    for mode in PARSED_QUERY_VALUES_MODES:
        loose = read_json(f"query_params({literal}, '{mode}', 'loose')")
        strict = read_json(f"query_params({literal}, '{mode}')")
        assert loose == strict, f"loose is {loose!r}, query_params({mode!r}) is {strict!r}"


# Differential oracle: Python's urlencode emits WHATWG-compatible form encoding
# ('+' for space, %XX for reserved bytes, UTF-8), so decoding its output must
# reproduce the source dict exactly — empty keys included. An empty VALUE is the one
# thing the round trip does not return as it went in: the map writes it as NULL, so the
# oracle carries the same collapse rather than the round trip pretending it does not happen.
@PROPERTY_SETTINGS
@example(params={"": "", "a": ""})
@example(params={"q": "л 微", "emoji": "😀", "plus": "1+2=3", "amp": "a&b"})
@given(params=st.dictionaries(st.text(max_size=20), st.text(max_size=20), max_size=8))
def test_urlencode_round_trip(params: dict[str, str]) -> None:
    encoded = urlencode(params)
    result = read_json(f"query_params({sql_literal(encoded)}, 'last', 'query')")
    expected = {key: value or None for key, value in params.items()}
    assert result == expected, f"urlencode({params!r}) = {encoded!r} decoded to {result!r}"


# Every call shape of the surface: each function, each mode of its axis, positional and named. The
# input is the `u` column; query_param's key is the `k` column, so the key changes from row to row too.
AXIS_FUNCTIONS = [
    ("url_components", "u", QUERY_VALUES_MODES),
    ("query_params", "u", PARSED_QUERY_VALUES_MODES),
    ("query_param", "u, k", POINT_QUERY_VALUES_MODES),
]


def surface_calls(separator: str) -> list[str]:
    sep = sql_literal(separator)
    calls = [f"{accessor}(u)" for accessor in URL_ACCESSORS] + ["url_domain(u)", "url_origin(u)"]
    calls += ["url_normalize(u)", "url_normalize(u, u)", "url_normalize('../c', u)"]
    calls += ["url_normalize(u, 'https://example.com/a/b')"]
    calls += [f"{accessor}(u, {VERBATIM_SCHEMES})" for accessor in TAIL_ACCESSORS]
    calls += [f"url_components(u, '{mode}', {VERBATIM_SCHEMES})" for mode in QUERY_VALUES_MODES]
    # The decoding modes share the local state's decode buffers, positional and named.
    for mode in DECODE_MODES:
        if mode == "whatwg":
            continue
        calls += [f"{accessor}(u, decode := '{mode}')" for accessor in TEXT_ACCESSORS]
        calls += [f"url_components(u, decode := '{mode}')"]
        calls += [call.format(u="u", mode=mode) for call in OTHER_DECODE_CALLS]
        calls += [f"{accessor}(u, '{mode}')" for accessor in ("url_host", "url_domain", "url_origin")]
        calls += [f"{accessor}(u, {VERBATIM_SCHEMES}, '{mode}')" for accessor in TAIL_ACCESSORS]
        calls += [f"url_components(u, 'all', {VERBATIM_SCHEMES}, '{mode}')", f"url_normalize(u, u, '{mode}')"]
    for function, args, modes in AXIS_FUNCTIONS:
        calls.append(f"{function}({args})")
        calls += [f"{function}({args}, '{mode}')" for mode in modes]
        calls += [f"{function}({args}, query_values := '{mode}')" for mode in modes]
    # The input, separator and key-case options of the parameter functions, positional and named: every input
    # with the default separator and the drawn one, under either key case.
    calls += [f"url_components(u, '{mode}', query_keys := 'lower_case')" for mode in PARSED_QUERY_VALUES_MODES]
    for input_mode in INPUT_MODES:
        for keys in QUERY_KEYS_MODES:
            calls += [
                f"query_params(u, 'all', '{input_mode}', '&', '{keys}')",
                f"query_params(u, 'last', '{input_mode}', {sep}, '{keys}')",
                f"query_params(u, input := '{input_mode}', sep := {sep}, query_keys := '{keys}', query_values := 'first')",
                f"query_param(u, k, 'first', '{input_mode}', '&', '{keys}')",
                f"query_param(u, k, query_keys := '{keys}', sep := {sep}, input := '{input_mode}')",
            ]
    return calls


# A cell of the batch: a string, or a NULL typed as the column so a batch of NULLs still binds.
def sql_cell(text: str | None) -> str:
    return "CAST(NULL AS VARCHAR)" if text is None else sql_literal(text)


# Row isolation: a row's answer does not depend on the rows the same scan ran before it. The rows of
# a chunk share one local state — the collected keys and values, the decoded pairs, the sanitized
# copies, the relative-URL buffer — and only the clearing between rows keeps one row's leftovers out
# of the next. Every call runs over the whole batch in one scan (a VALUES list reaches the function as
# one chunk of a column, so nothing folds into a per-row constant) and is held against the same call
# on each row alone. All calls share one statement per scan, so an example costs one round trip per
# row, not one per call. Each answer is compared as its JSON text, not as a parsed object: a parsed
# object forgets key order and collapses a duplicate key, and both are part of the map contract.
# NULL rows sit between the others, and the custom separator and the keys are drawn as well.
@PROPERTY_SETTINGS
@example(
    rows=[("https://x/?a=1&a=2&%FF=3", "a"), (None, None), ("/p?b=1#c=2", "b"), ("https://x/", "a")],
    separator="|",
)
@example(rows=[("k=v1|k2=v2|k=v3", "k"), ("Заголовок?utm=1", "utm"), ("", "")], separator="|")
@example(rows=[("a=1;;b=2;;a=3", None), (None, "a"), ("b=4", "b")], separator=";;")
@example(rows=[("https://пример.рф/a", None), ("https://кто.рф/b", None)], separator="&")
@given(
    rows=st.lists(
        st.tuples(st.one_of(st.none(), url_inputs), st.one_of(st.none(), st.text(max_size=8))),
        min_size=2,
        max_size=6,
    ),
    separator=separators,
)
def test_rows_are_isolated(rows: list[tuple[str | None, str | None]], separator: str) -> None:
    calls = surface_calls(separator)
    every_call = "[" + ", ".join(f"CAST(to_json({call}) AS VARCHAR)" for call in calls) + "]"
    values = ", ".join(f"({index}, {sql_cell(url)}, {sql_cell(key)})" for index, (url, key) in enumerate(rows))
    batch = read_json(f"(SELECT list({every_call} ORDER BY i) FROM (VALUES {values}) t(i, u, k))")
    assert batch is not None, "the batch returned no list"
    for (url, key), in_batch in zip(rows, batch, strict=True):
        alone = read_json(f"(SELECT {every_call} FROM (VALUES ({sql_cell(url)}, {sql_cell(key)})) t(u, k))")
        assert alone is not None, f"{url!r} alone returned no list"
        for call, batch_text, alone_text in zip(calls, in_batch, alone, strict=True):
            assert batch_text == alone_text, f"{call} on {url!r} in {rows!r} is {batch_text!r}, alone {alone_text!r}"


PROPERTIES = [
    test_url_components_total,
    test_query_values_modes_agree,
    test_query_param_agrees_with_the_map,
    test_map_keys_are_unique,
    test_case_folded_keys_survive_loose_merge,
    test_last_map_matches_v1_json,
    test_raw_query_reparses_to_the_same_params,
    test_accessors_agree_with_components,
    test_verbatim_tail_is_a_suffix_of_the_input,
    test_domain_is_a_suffix_of_the_host,
    test_url_normalize_total,
    test_url_origin_total,
    test_url_origin_is_scheme_host_port,
    test_decode_total,
    test_iri_ascii_grammar,
    test_query_params_total,
    test_loose_is_conservative,
    test_urlencode_round_trip,
    test_rows_are_isolated,
]


def main() -> int:
    failures = 0
    for prop in PROPERTIES:
        name = prop.__name__
        try:
            prop()
        except UrlToolsCrash as crash:
            failures += 1
            print(f"CRASH  {name}: {crash}", file=stderr)
        except AssertionError as failure:
            failures += 1
            print(f"FAIL   {name}: {failure}", file=stderr)
        else:
            print(f"ok     {name}")
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
