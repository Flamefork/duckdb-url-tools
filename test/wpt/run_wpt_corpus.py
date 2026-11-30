from collections import Counter
from collections.abc import Callable
from json import loads as json_loads
from os import environ
from pathlib import Path
from re import compile as re_compile
from subprocess import run as subprocess_run
from sys import stderr
from typing import NotRequired
from typing import TypedDict
from typing import cast

CORPUS = Path(__file__).resolve().parent / "urltestdata.json"

# Split on (and keep) the bytes the CLI's line reader may swallow — see sql_literal.
CONTROL_BYTE = re_compile(r"([\x00-\x1f\x7f])")

# The single place that maps url_components struct fields onto WPT case keys:
# (struct field, WPT key, how the WPT value is normalized to ours). WPT reports
# `protocol` with its trailing ':', `search` with its leading '?' and `hash` with its
# leading '#'; url_components strips all three. Everywhere WPT spells a component it does
# not have as '' — an absent port, an opaque path's host, a URL carrying no query or
# fragment — url_components answers NULL, so an empty WPT value maps onto our None. The
# WHATWG getters collapse "absent" and "empty" the same way we do, which is what lets a
# single normalization stand in for both.
FIELD_MAPPING = (
    ("scheme", "protocol", lambda value: value.removesuffix(":")),
    ("host", "hostname", lambda value: value or None),
    ("port", "port", lambda value: int(value) if value else None),
    ("path", "pathname", lambda value: value or None),
    ("query", "search", lambda value: value.removeprefix("?") or None),
    ("fragment", "hash", lambda value: value.removeprefix("#") or None),
)

# Known deviations of the vendored ada from the pinned corpus — counted and printed, never
# silently suppressed. WPT commit b63305b743 (2026-06-25) applied a WHATWG change ("IDNA
# cannot fail ASCII domains, even if they start with xn--"), so an ASCII host carrying an
# invalid punycode label must now parse. Vendored ada v3.4.4 (released 2026-03) predates the
# change and still rejects such a host, so every function answers NULL for it.
#
# Keyed on exact inputs and on the exact deviation — a NULL answer where WPT expects one: a new
# mismatch, or a different deviation on these inputs (e.g. the host parses but a field is wrong),
# still fails the runner. When an ada bump makes one of these parse, the runner fails and says to
# delete the entry — an allowlist entry that stopped being needed is signal, not noise.
KNOWN_ADA_DEVIATIONS = frozenset(
    {
        "http://a.b.c.xn--pokxncvks",
        "http://a.b.c.XN--pokxncvks",
        "http://a.b.c.Xn--pokxncvks",
        "http://10.0.0.xn--pokxncvks",
        "http://10.0.0.XN--pokxncvks",
        "http://10.0.0.xN--pokxncvks",
        "https://xn--/",
        "file://xn--/p",
    }
)


# The getters the corpus records for every case that parses, the ones it records for some, and the fields
# that describe a case rather than its URL.
GETTERS = frozenset(
    ("href", "protocol", "username", "password", "host", "hostname", "port", "pathname", "search", "hash")
)
OPTIONAL_GETTERS = frozenset(("origin", "searchParams"))
CASE_NOTES = frozenset(("relativeTo", "comment"))


# A corpus case as the corpus spells it: the input, the base it is parsed against, whether WHATWG fails it
# (absent: it parses), and — for a case that parses — the string each getter gives for it: every one of
# GETTERS, and those of OPTIONAL_GETTERS the corpus records. wpt_case holds an entry to this shape.
class WptCase(TypedDict):
    input: str
    base: NotRequired[str | None]
    failure: NotRequired[bool]
    href: NotRequired[str]
    protocol: NotRequired[str]
    username: NotRequired[str]
    password: NotRequired[str]
    host: NotRequired[str]
    hostname: NotRequired[str]
    port: NotRequired[str]
    pathname: NotRequired[str]
    search: NotRequired[str]
    hash: NotRequired[str]
    origin: NotRequired[str]
    searchParams: NotRequired[str]
    relativeTo: NotRequired[str]
    comment: NotRequired[str]


def sql_literal(text: str) -> str:
    # A SQL expression evaluating to exactly `text`. The CLI reads stdin as newline-delimited
    # C-strings, so a control byte travelling raw on the wire is at the mercy of the line reader
    # before the statement is assembled — a NUL ends the line early, a 0x03 opening a continuation
    # line drops the statement outright. Splice control bytes back in with chr() so the wire only
    # ever carries printable text. (Copied from test/property/url_tools_property.py.)
    pieces = [
        f"chr({ord(chunk)})" if index % 2 else "'" + chunk.replace("'", "''") + "'"
        for index, chunk in enumerate(CONTROL_BYTE.split(text))
        if chunk
    ]
    return "(" + " || ".join(pieces) + ")" if pieces else "''"


# The url_normalize answer WPT's href stands for. Where WPT keeps an empty query or fragment
# ('https://x/p?#'), url_normalize drops its '?' and '#' — an empty component is no component — so the
# expected href is WPT's with them dropped. The getters `search` and `hash` say whether each is empty: both
# read '' for an empty component as for an absent one, and a '?' or '#' that ends what is left of the href
# is that empty component's.
def normalized_href(case: WptCase) -> str:
    fragment = case["hash"]
    rest = case["href"].removesuffix(fragment) if fragment else case["href"].removesuffix("#")
    return (rest.removesuffix("?") if not case["search"] else rest) + fragment


# The url_origin answer WPT's origin stands for: WPT spells an opaque origin as the string "null",
# url_origin answers NULL there.
def normalized_origin(case: WptCase) -> str | None:
    origin = case["origin"]
    return None if origin == "null" else origin


# The extension's reading of a relative path (UrlToolsParseInput): one leading '/', and the first
# character after it that is not a tab or a newline — WHATWG drops those before it parses — is not '/'.
def is_relative_path(text: str) -> bool:
    return text.startswith("/") and not text[1:].lstrip("\t\n\r").startswith("/")


# Every corpus entry is a case or a section-comment string. A case's input is a string, its base a string,
# null or absent, its `failure` a boolean when present — absent, the case parses. A case that parses records
# every getter of GETTERS, a failing one none; every getter and note is a string. Anything else — an unknown
# field among them — is a corpus shape this runner does not know, and it stops the run rather than being
# counted as a comment or read by a check.
def wpt_case(entry: dict) -> WptCase | None:
    input_, base, failure = entry.get("input"), entry.get("base"), entry.get("failure", False)
    if not isinstance(input_, str) or not isinstance(base, str | None) or not isinstance(failure, bool):
        return None
    fields = entry.keys() - {"input", "base", "failure"}
    if not fields <= GETTERS | OPTIONAL_GETTERS | CASE_NOTES or not all(isinstance(entry[key], str) for key in fields):
        return None
    if fields & (GETTERS | OPTIONAL_GETTERS) if failure else not GETTERS <= fields:
        return None
    return cast(WptCase, entry)


def corpus_cases(corpus: list) -> tuple[list[WptCase], int]:
    cases: list[WptCase] = []
    comments = 0
    for entry in corpus:
        if isinstance(entry, dict) and (case := wpt_case(entry)):
            cases.append(case)
        elif isinstance(entry, str):
            comments += 1
        else:
            raise SystemExit(f"corpus entry neither a case nor a section comment: {entry!r}")
    return cases, comments


# Case selection, one rule per function: the reason a case is skipped, or None to compare it. The extension
# deviates from WHATWG for '/'-prefixed input without a base (parsed as a relative path rather than
# failing), so those cases are not comparable and are skipped by reason — never silently dropped.
# url_components and url_origin resolve no base URL; url_origin reads its input as WHATWG does, so it
# skips nothing else but the cases without an origin to compare.
def components_skip(case: WptCase) -> str | None:
    if case.get("base") is not None:
        return "needs base URL"
    if not case["input"]:
        return "empty input"
    if is_relative_path(case["input"]):
        return "'/'-prefixed (documented relative-parse deviation)"
    return None


def normalize_skip(case: WptCase) -> str | None:
    if case.get("base") is None and is_relative_path(case["input"]):
        return "'/'-prefixed without base (documented relative-parse deviation)"
    return None


def origin_skip(case: WptCase) -> str | None:
    if case.get("base") is not None:
        return "needs base URL"
    return None if case.get("failure") or "origin" in case else "no origin in corpus"


def select_cases(cases: list[WptCase], skip_reason: Callable[[WptCase], str | None]) -> tuple[list[WptCase], Counter]:
    kept: list[WptCase] = []
    skipped: Counter = Counter()
    for case in cases:
        if reason := skip_reason(case):
            skipped[reason] += 1
        else:
            kept.append(case)
    return kept, skipped


def run_select(expression: str, cases: list[WptCase], binary: Path, extension: Path) -> list:
    values = ",\n".join(
        f"({index}, {sql_literal(case['input'])}, {'NULL' if (base := case.get('base')) is None else sql_literal(base)})"
        for index, case in enumerate(cases)
    )
    script = "\n".join(
        [
            ".mode json",
            f"LOAD '{extension}';",
            f"WITH cases(i, u, b) AS (VALUES\n{values}\n)\nSELECT i, {expression} AS c FROM cases ORDER BY i;",
        ]
    )
    result = subprocess_run(
        [str(binary), "-unsigned", "-batch", "-json"],
        input=script.encode("utf-8"),
        capture_output=True,
        check=True,
    )
    rows = json_loads(result.stdout.decode("utf-8"))
    # The corpus is the contract: a row per kept case, or the transport lost cases and every
    # comparison below is suspect.
    if [row["i"] for row in rows] != list(range(len(cases))):
        raise SystemExit(f"CLI returned {len(rows)} rows for {len(cases)} cases (transport dropped cases)")
    return [row["c"] for row in rows]


# A deviation is (field, expected, got); "<row>" means the whole struct, not one field.
def components_deviations(case: WptCase, components: dict | None) -> list[tuple]:
    if case.get("failure"):
        return [] if components is None else [("<row>", None, components)]
    if components is None:
        return [("<row>", "<struct>", None)]
    return [
        (field, expected, components[field])
        for field, wpt_key, normalize in FIELD_MAPPING
        for expected in [normalize(case[wpt_key])]
        if components[field] != expected
    ]


def scalar_deviations(expected_of: Callable[[WptCase], str | None]) -> Callable[[WptCase, str | None], list[tuple]]:
    def deviations(case: WptCase, got: str | None) -> list[tuple]:
        expected = None if case.get("failure") else expected_of(case)
        return [] if got == expected else [("<value>", expected, got)]

    return deviations


# A check is one function against the corpus: its case selection, the SQL that reads one case, the
# deviations of its answer from WPT's, and how many cases it compares. The corpus is pinned, and so is that
# count: a selection that keeps more or fewer cases fails the run instead of passing on what is left, and a
# corpus refresh updates the counts (docs/UPDATING.md).
CHECKS = (
    ("url_components", components_skip, "url_components(u)", components_deviations, 554),
    ("url_normalize", normalize_skip, "url_normalize(u, b)", scalar_deviations(normalized_href), 891),
    ("url_origin", origin_skip, "url_origin(u)", scalar_deviations(normalized_origin), 455),
)


def main() -> int:
    cases, comments = corpus_cases(json_loads(CORPUS.read_text(encoding="utf-8")))
    binary = Path(environ["URL_TOOLS_DUCKDB_BIN"])
    extension = Path(environ["URL_TOOLS_EXTENSION"])

    failures: list[str] = []
    unseen_deviations = set(KNOWN_ADA_DEVIATIONS)
    for name, skip_reason, expression, deviations_for, pinned_count in CHECKS:
        kept, skipped = select_cases(cases, skip_reason)
        skipped["section comment"] = comments
        if len(kept) != pinned_count:
            failures.append(f"{name} compares {len(kept)} cases, the pinned corpus gives {pinned_count}")
        results = run_select(expression, kept, binary, extension)
        known = 0
        mismatches = 0
        for case, answer in zip(kept, results, strict=True):
            deviations = deviations_for(case, answer)
            unseen_deviations.discard(case["input"])
            if case["input"] not in KNOWN_ADA_DEVIATIONS:
                lines = [f"field={f} expected={e!r} got={g!r}" for f, e, g in deviations]
            elif not deviations:
                lines = ["now matches WPT: delete it from KNOWN_ADA_DEVIATIONS"]
            elif answer is not None:
                lines = [
                    f"deviates differently than KNOWN_ADA_DEVIATIONS records: field={f} expected={e!r} got={g!r}"
                    for f, e, g in deviations
                ]
            else:
                lines = []
                known += 1
            failures += [f"{name} input={case['input']!r} base={case.get('base')!r} {line}" for line in lines]
            mismatches += len(lines)
        reasons = ", ".join(f"{count} {reason}" for reason, count in sorted(skipped.items()))
        print(
            f"{name}: {len(kept)} cases, {mismatches} mismatches, {known} known ada deviations "
            f"({sum(skipped.values())} skipped: {reasons})"
        )

    failures += [
        f"input={stale!r} is in KNOWN_ADA_DEVIATIONS but no longer a checked corpus case: delete it"
        for stale in sorted(unseen_deviations)
    ]

    for line in failures:
        print(line, file=stderr)
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
