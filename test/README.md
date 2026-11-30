# Tests

`test/sql/` holds [SQLLogicTests](https://duckdb.org/dev/sqllogictest/intro.html) —
the primary test format for this extension. One `.test` file per function or
related cluster of behavior.

Run them from the repo root. A test target runs whatever binary is already built,
so build first:

```bash
uv run make release && uv run make test       # release build
uv run make debug && uv run make test_debug   # debug build
```

`uv run make verify` is the full pre-PR gate; what it runs and why, and how to run
each harness below against another build, is in [Tests](../README.md#tests) of the
main README.

Each SQLLogic file must start with `# group: [sql]` and `require url_tools`
(add `require json` for cases that inspect the JSON results with json_*
functions). Keep output deterministic — sort results or use fixed inputs.

All url_tools functions are total over arbitrary input: cover junk input,
NULL input, and empty-string behavior alongside the happy path. For bug fixes,
add or update a focused SQLLogic case before changing the implementation.

## Vector size 2

```bash
uv run --frozen make vector_size_2 && uv run --frozen make test_vector_size_2
```

Builds DuckDB and the extension with `STANDARD_VECTOR_SIZE=2` (assert-enabled, like `relassert`)
in `build/vector_size_2` and runs the SQLLogic suite there, as DuckDB's own CI does. With two rows
per chunk, nearly every test row sits next to a chunk boundary: rows sharing local state across
chunks, the map writer growing its child lists, constant and dictionary vectors cut short. CI runs
it as its own job in `.github/workflows/Sanitizer.yml`.

## Property harness (non-SQLLogic)

The totality contract ("junk yields NULL or `{}`, never an error") is enforced
by a hypothesis property/fuzz harness that drives the built CLI:

```bash
uv run make property_release
```

Besides totality and the laws between functions, it holds **row isolation**: every call shape of
the surface — each function, each mode of its axis, positional and named — gives a row of a
multi-row scan the same answer as that row alone. The rows of a chunk share the function's local
state, and only the clearing between rows keeps one row's leftovers out of the next.

`URL_TOOLS_PROPERTY_MAX_EXAMPLES` scales the example budget (default 300). The
harness runs in CI (`.github/workflows/Sanitizer.yml`) both under sanitizers
and against a plain release build: a small budget on every push, PR and manual
run, a deep sweep weekly.

## Bound-plan round-trip (non-SQLLogic)

```bash
uv run make plan_release
```

An optional argument is identified by its **name**
(`query_params_from_string(qs, query_values := 'last')` is not
`query_params_from_string(qs, 'last')` — the first names the axis, the second
gives a separator). Serializing a **bound** plan is the one thing that re-binds a
function from arguments no caller wrote: DuckDB's deserializer re-runs both bind
passes on the deserialized call. If the re-bind read an argument on another
parameter than the first bind did, that call would come back as a separator of
`'last'` — a silently wrong answer with no error anywhere.

The bind data needs no serialization of its own because both passes re-derive it
from the arguments. This harness is what holds that up: named, reordered, left at
the default or cast from an ENUM, each argument has to come back on the parameter
it was bound to.

No SQL statement serializes a bound plan — `PRAGMA enable_verification` round-trips
the *parsed* statement and `PREPARE` keeps the bound plan in memory — so SQLLogic
cannot reach this path at all. `duckdb/tools/plan_serializer` can, and the harness
drives it: it plans the last statement, writes the bound plan out, reads it back,
executes the deserialized plan and compares it against executing the statement
directly.

Cases use a **column** input where they can: a constant one folds away in any
pipeline that optimizes before it serializes, taking the function expression out of
the plan with it.

## WPT URL corpus (non-SQLLogic)

`test/wpt/urltestdata.json` is the WHATWG conformance corpus from
[web-platform-tests](https://github.com/web-platform-tests/wpt), pinned at commit
`181476aa16e8b28a07698bef3a0275fa53dd22e5`. It checks `url_components` against
the same adversarial cases browser vendors hold their URL parsers to, so the glue
between ada and the struct — scheme/fragment stripping, NULL semantics, field
mapping — is pinned by the spec rather than by examples this repo thought of.
Refreshing the corpus is a deliberate act, not an automatic one; see
`docs/UPDATING.md`.

```bash
uv run make wpt_release
```

The runner also runs under sanitizers in CI.

**Case selection** — a corpus entry is compared only if it is a case (not a
section-comment string), has no `base` (`url_components` resolves no base URL),
and has a non-empty `input` that does not start with `/` (this repo deliberately
parses `/`-prefixed input as a relative path instead of failing). Failure cases
must yield a NULL row; the rest are compared on every field of the default struct
— `scheme`, `host`, `port`, `path`, `query` and `fragment` — so default-port
normalization and the raw query are pinned by the spec too. Kept and skipped counts
are printed per reason; nothing is dropped silently.

**Coverage gap, recorded honestly**: the `/`-prefix skip rule never actually
fires — every relative input in the corpus carries a `base`, so the base-less
filter already excludes it. The corpus therefore pins absolute-URL parsing and
failure semantics only, and does not exercise the `relative:` placeholder-scheme
path in `UrlToolsParseInput` at all. That path stays covered by SQLLogic cases.

**Known ada deviations** — `KNOWN_ADA_DEVIATIONS` in the runner allowlists 8
cases, counted and printed in the summary (never silently suppressed). WPT commit
`b63305b743` (2026-06-25) applied a WHATWG change — IDNA cannot fail ASCII
domains, even ones starting with `xn--` — so an ASCII host carrying an invalid
punycode label (`http://a.b.c.xn--pokxncvks`, `https://xn--/`, …) must now parse.
The vendored ada v3.4.4 predates the change, still rejects such a host, and
`url_components` returns NULL. The allowlist is keyed on the exact inputs and on
the exact deviation, so a new mismatch — or one of these inputs deviating
*differently* — still fails the run. It is a tripwire, not an exemption: if an
allowlisted case starts matching WPT (an ada bump caught up) the runner fails and
tells you to delete the entry.

## Wasm load test (non-SQLLogic)

```bash
uv run make wasm_eh && uv run make wasm_load_test
```

Needs emsdk on `PATH`, at the version the Wasm job of the pinned extension-ci-tools sets up, and
Node. `test/wasm/load_test.cjs` loads the `wasm_eh` build into DuckDB-Wasm — the npm package pinned
in `test/wasm/package.json`, installed from its lockfile — and runs two checks: `url_host`
returns its value, and a `PREPARE` with a placeholder axis defers its bind to `EXECUTE`, which
returns the value. Every harness above runs against a native build, and the distribution pipeline
only builds the Wasm modules; this is the one check that a module loads. It fails on what a build
cannot show: wrapper symbols left unresolved in the side module, an entrypoint DuckDB-Wasm does not
find, a footer the engine refuses, a C++ exception that cannot end inside the module (the bind
error of the placeholder is one the wrapper throws and catches). CI runs it as the
`wasm-load-test` job on the `wasm_eh` artifact of the distribution pipeline; `wasm_mvp` and
`wasm_threads` are built, not loaded. `verify` does not run it.
