from os import environ
from pathlib import Path
from subprocess import run as subprocess_run
from sys import stderr
from tempfile import TemporaryDirectory

# Serializing a BOUND plan is the one thing that re-binds a function from arguments the caller never
# wrote: DuckDB's deserializer re-runs the bind callback on the deserialized children (see
# FunctionSerializer::Deserialize). An optional argument is identified by its name, so a re-bind that
# read an argument on another parameter would turn query_params(qs, query_values := 'last', input := 'query')
# into an input of 'last' — a silently wrong answer with no error anywhere. Both bind passes
# re-derive the bind data from the arguments, which is why no bind-data Serialize callback is needed;
# this harness is what holds that up: each argument has to come back on the parameter it was bound to.
#
# No SQL statement serializes a bound plan — PRAGMA enable_verification round-trips the PARSED
# statement and PREPARE keeps the bound plan in memory — so SQLLogic cannot reach this at all.
# duckdb/tools/plan_serializer can: it plans the last statement, writes the bound plan out, reads it
# back, executes the deserialized plan and compares it against executing the statement directly.
#
# A case is (name, setup statements, the statement whose plan is round-tripped). A column input is
# the load-bearing shape: a constant one folds away in any pipeline that optimizes before it
# serializes, taking the function expression out of the plan with it.
SETUP = [
    "CREATE TABLE t AS SELECT 'a=1|A=2|b=3' AS qs, 'https://e.com/p?A=1;a=2#/r?b=3;B=4' AS l, 'https://e.com/p?a=1&a=2&b=3#f' AS u, 'goal://e.com/a?b#c' AS g,"
    " 'https://a.xn--e1afmkfd.xn--p1ai/%D0%BF%7e%2f?q=%7e%2f#%7e%2f' AS d;",
]

CASES = [
    # The name is the only thing separating the four same-typed optionals of query_params and query_param
    # (query_values, input, sep, query_keys). Lose it and one becomes another.
    ("named axis, column input", "SELECT query_params(qs, query_values := 'last', input := 'query') AS m FROM t;"),
    (
        "named axis, constant input",
        "SELECT query_params('a=1&a=2&b=3', query_values := 'first', input := 'query') AS m;",
    ),
    # Named out of order, so losing any name puts two arguments on one parameter; the ENUM separator is
    # also cast to VARCHAR, which has to keep it on its parameter.
    (
        "every optional named, reversed, ENUM separator",
        "SELECT query_params(qs, query_keys := 'lower_case', sep := '|'::ENUM ('|'), input := 'query',"
        " query_values := 'first') AS m FROM t;",
    ),
    # The mirror image: unnamed arguments must stay on their positions across the round-trip.
    ("positional input and separator", "SELECT query_params(qs, 'all', 'query', '|') AS m FROM t;"),
    (
        "positional input, separator and key case",
        "SELECT query_params(l, 'last', 'loose', ';', 'lower_case') AS m FROM t;",
    ),
    ("named separator alone", "SELECT query_params(l, sep := ';') AS m FROM t;"),
    ("named key case alone", "SELECT query_params(l, 'all', query_keys := 'lower_case') AS m FROM t;"),
    ("named input alone", "SELECT query_params(l, input := 'loose') AS m FROM t;"),
    (
        "query_param positional options",
        "SELECT query_param(l, 'B', 'first', 'loose', ';', 'lower_case') AS v FROM t;",
    ),
    (
        "query_param named options, reversed",
        "SELECT query_param(qs, 'A', query_keys := 'lower_case', sep := '|', input := 'query',"
        " query_values := 'first') AS v FROM t;",
    ),
    ("query_param named separator alone", "SELECT query_param(l, 'a', sep := ';') AS v FROM t;"),
    # url_components takes the key case after decode, and it selects nothing without a parsed values mode.
    (
        "url_components positional key case",
        "SELECT url_components(l, 'all', [], 'whatwg', 'lower_case') AS c FROM t;",
    ),
    (
        "url_components named key case before the axis",
        "SELECT url_components(l, query_keys := 'lower_case', query_values := 'last') AS c FROM t;",
    ),
    # The axis selects the return type on these too, so a misbind changes the plan's types.
    ("url_components named axis", "SELECT url_components(u, query_values := 'all') AS c FROM t;"),
    ("url_components default", "SELECT url_components(u) AS c FROM t;"),
    ("query_params named axis", "SELECT query_params(u, query_values := 'last') AS m FROM t;"),
    ("query_params loose named axis", "SELECT query_params(u, query_values := 'last', input := 'loose') AS m FROM t;"),
    ("query_param named axis", "SELECT query_param(u, 'a', query_values := 'first') AS v FROM t;"),
    # The scheme list sits after the axis on url_components and is the only optional of the tail
    # accessors; lost on re-bind, the goal's tail would be cut back into path, query and fragment.
    ("url_components positional schemes", "SELECT url_components(g, 'first', ['goal']) AS c FROM t;"),
    (
        "url_components named schemes before the axis",
        "SELECT url_components(g, verbatim_path_schemes := ['goal'], query_values := 'last') AS c FROM t;",
    ),
    ("url_path named schemes", "SELECT url_path(g, verbatim_path_schemes := ['goal']) AS p FROM t;"),
    ("url_path positional schemes", "SELECT url_path(g, ['goal']) AS p FROM t;"),
    ("url_query named schemes", "SELECT url_query(g, verbatim_path_schemes := ['goal']) AS q FROM t;"),
    ("url_query positional schemes", "SELECT url_query(g, ['goal']) AS q FROM t;"),
    ("url_fragment named schemes", "SELECT url_fragment(g, verbatim_path_schemes := ['goal']) AS f FROM t;"),
    ("url_fragment positional schemes", "SELECT url_fragment(g, ['goal']) AS f FROM t;"),
    # decode is the last parameter of each function that takes it. Its default reproduces the WHATWG text, so a
    # re-bind that dropped it or read it on another parameter would answer 'iri' or 'full' with the undecoded text;
    # the URL carries a punycode host and escapes every mode spells differently.
    ("url_host positional decode", "SELECT url_host(d, 'iri') AS h FROM t;"),
    ("url_host named decode", "SELECT url_host(d, decode := 'full') AS h FROM t;"),
    ("url_path positional schemes and decode", "SELECT url_path(d, ['goal'], 'full') AS p FROM t;"),
    (
        "url_path named decode before the schemes",
        "SELECT url_path(d, decode := 'iri', verbatim_path_schemes := ['goal']) AS p FROM t;",
    ),
    ("url_query named decode", "SELECT url_query(d, decode := 'full') AS q FROM t;"),
    ("url_query positional decode", "SELECT url_query(d, ['goal'], 'iri') AS q FROM t;"),
    ("url_fragment named decode", "SELECT url_fragment(d, decode := 'iri') AS f FROM t;"),
    ("url_fragment positional decode", "SELECT url_fragment(d, ['goal'], 'full') AS f FROM t;"),
    ("url_components positional decode", "SELECT url_components(d, 'raw', ['goal'], 'iri') AS c FROM t;"),
    (
        "url_components named decode before the axis",
        "SELECT url_components(d, decode := 'full', query_values := 'all') AS c FROM t;",
    ),
    ("url_domain positional decode", "SELECT url_domain(d, 'iri') AS m FROM t;"),
    ("url_domain named decode", "SELECT url_domain(d, decode := 'full') AS m FROM t;"),
    ("url_normalize positional base and decode", "SELECT url_normalize('../x%7e', d, 'iri') AS n FROM t;"),
    ("url_normalize named decode without a base", "SELECT url_normalize(d, decode := 'full') AS n FROM t;"),
    ("url_origin positional decode", "SELECT url_origin(d, 'iri') AS o FROM t;"),
    ("url_origin named ENUM decode", "SELECT url_origin(d, decode := 'full'::ENUM ('full')) AS o FROM t;"),
    # An argument of another type is cast to VARCHAR by DuckDB; the cast has to stay on the axis.
    (
        "named ENUM axis",
        "SELECT query_params(qs, query_values := 'last'::ENUM ('last'), input := 'query'::ENUM ('query')) AS m FROM t;",
    ),
]


def roundtrip(serializer: Path, work_dir: Path, name: str, statement: str) -> str | None:
    # plan_serializer reads one statement per line and serializes the plan of the last one.
    sql_file = work_dir / "case.sql"
    sql_file.write_text("\n".join(SETUP + [statement]) + "\n")
    plan_file = work_dir / "case.plan"
    for mode in ("serialize", "deserialize"):
        result = subprocess_run(
            [str(serializer), mode, str(sql_file), str(plan_file)],
            capture_output=True,
        )
        if result.returncode != 0:
            detail = (result.stderr or result.stdout).decode("utf-8", "replace").strip()
            return f"{name}: {mode} failed\n{detail}"
    return None


def main() -> int:
    serializer = Path(environ["URL_TOOLS_PLAN_SERIALIZER"])

    with TemporaryDirectory() as temp_dir:
        failures = [
            failure
            for name, statement in CASES
            if (failure := roundtrip(serializer, Path(temp_dir), name, statement)) is not None
        ]

    for failure in failures:
        print(failure, file=stderr)
    print(f"{len(CASES)} bound-plan round-trips, {len(failures)} mismatches")
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
