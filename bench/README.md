# Benchmark harness

This directory serves two purposes:

- catch performance regressions in `url_tools`: the tree's build against the build of a commit,
  timed in one run;
- compare `url_tools` operations against [netquack](https://github.com/hatamiarash7/duckdb-netquack)
  (the community URL extension) and stock DuckDB SQL on comparable tasks.

## Quick start

```bash
uv run make release                                  # the bench loads this build as target url_tools
uv run --frozen python bench/run_benchmarks.py --skip-missing-samples --target main=path/to/main/url_tools.duckdb_extension
uv run --frozen python bench/compare_results.py      # url_tools vs url_tools@main in latest.json
```

These commands run anywhere; timings worth comparing come from the stand (see
[Regression workflow](#regression-workflow)), not from a busy workstation.

`--target LABEL=PATH` (repeatable) times one more build of the extension as target
`url_tools@LABEL`. Each build runs the selected `url_tools` operations in its own
connection. By default, the harness selects all timing operations. With `--filter`, it
selects only operations whose names contain the given substring for both the
correctness gate and timing.
The correctness gate compares results for operations with at least two active
targets. The harness skips the gate for single-target operations and still times
them.

`run_benchmarks.py` generates missing synthetic Parquet input files for the selected
operations in `bench/data/`, runs a correctness gate, and times every case. It never
replaces an existing file. After a change to `bench/generate_data.py`, regenerate all
supported sizes with
`uv run --frozen python bench/generate_data.py --sizes 10k,100k,1m --force`.
The first run needs network access to install `netquack` from the community
repository (`--skip-netquack` benches without it).

Useful flags:

```bash
uv run --frozen python bench/run_benchmarks.py --filter host --sizes 10k --runs 3 --threads 1 --skip-missing-samples
```

Every case runs once per DuckDB thread count (default `--threads 1,8`) so
single-thread cost and parallel scaling are visible side by side.

The targets of one case (an operation at one size and thread count) take turns:
each is prepared and warmed up, then every round times each target once, the
order shifting by one place from round to round. A stretch of load on the
machine falls on consecutive timings of different targets rather than on the
whole phase of one target.

## Regression workflow

Time on the shared Data Staging stand, not on a workstation: the maintainers'
skill `stand-bench` (`.claude/skills/stand-bench/`, kept outside the repository
with the project's other agent skills) builds the tree and a commit there
and runs this harness with targets `url_tools` (the tree), `url_tools@self` (a
second copy of it) and `url_tools@<commit>`. After a performance-relevant change:

```bash
.claude/skills/stand-bench/stand-bench measure --commit main --threads 1 && uv run --frozen python bench/compare_results.py
```

`compare_results.py` is the gate. It exits non-zero when a **single-threaded**
`url_tools` case is slower than the same case of the one commit build in the run
beyond `--tolerance-pct` (default 10%) and `--min-effect-ms` (default 1 ms). It
also exits non-zero when the run carries no commit build, or more than one, or no
single-threaded case both builds share — a run with nothing to gate is not a pass.
Next to each delta it prints `url_tools@self` against `url_tools` (`-` when the
run has no `self` target): a delta no larger than that in magnitude is the run's
noise. `self` never affects the exit code.

Multi-threaded rows appear in the harness summary but never gate, and the gate
does not print them: on a machine that is not idle they
swing 18–36% run to run for the same binary (measured over five back-to-back
runs), and the stock-SQL rows drift with them — that is CPU contention, not this
extension's code. A gate that can be tripped by a background VM is a coin flip,
so parallel scaling stays informational. netquack/native rows never gate either.

`bench/results/baseline.json` is committed on purpose; `latest.json`,
`counters.json`, `allocations.json`, `perf/` and `bench/data/` are generated and git-ignored. The baseline is a point in history
and the reference for the ratios to stock SQL, taken on the stand by a full
`measure --threads 1` of the code it is committed with: code changed after it was
taken means taking it again. It never gates, because it was timed under other
load:

```bash
uv run --frozen python bench/compare_results.py --baseline bench/results/baseline.json
```

prints the deltas of `latest.json` against it and exits zero whatever they are;
with no case shared by both files it exits non-zero.

## Counters of one case

Time cannot tell the cost of new code from a shift of the whole build — other
inlining, another code layout. `bench/profile_driver.py` runs one case — an
operation at one size and thread count, the `operation`, `size` and `threads` of
a result row — on one build. It prepares the case as the harness does, warms it
up, then runs its timed SQL in a loop. For operations that define
`url_tools_before`, the harness selects that expression when the build's
`query_params` predates the `input` axis. With
`--perf-control` it lets `perf stat` or `perf record` count only that loop. The
skill's `counters` and `record` run it on the stand under perf for the tree's
build and a commit's, each in its own process: events per iteration, and a flat
per-function breakdown of them.

With `--count-allocations` the driver counts the malloc family on that loop
instead, through `bench/alloc_counter.c` preloaded with `LD_PRELOAD`: the loop's
allocations and their usable bytes, and the peak and end growth of live bytes
over the loop's start. The skill's `allocations` call builds the library in the
container and turns the figures into allocations and bytes per row. It sees
glibc malloc, the extension's `operator new` included, but not the jemalloc
DuckDB keeps its vectors and string heaps in.

## Operation set

Only targets with a comparable practical spelling of a task are present; a
missing cell means that stack has no comparable form.

| operation | url_tools | netquack | native (stock SQL) |
|---|---|---|---|
| `host` | `url_host(url)` | `extract_host(url)` | `regexp_extract(...)` |
| `path` | `url_path(url)` | `extract_path(url)` | `regexp_extract(...)` |
| `query_param` | `query_param(url, 'utm_source')` | `url_decode(regexp_extract(extract_query_string(url), ...))` | `regexp_extract(...)` |
| `query_params_all` | `query_params(url, 'last')` | `map(...)` over the `extract_query_parameters` table function | `map_from_entries(...)` over `str_split` |
| `components` | `url_components(url)` | — | — |
| `query`, `fragment` | `url_query(url)`, `url_fragment(url)` | — | — |
| `normalize`, `origin` | `url_normalize(url)`, `url_origin(url)` | — | — |
| `host_iri`, `query_iri`, `components_iri`, `normalize_iri` | `url_host(url, decode := 'iri')`, … | — | — |
| `host_full`, `query_full`, `components_full`, `normalize_full` | `url_host(url, decode := 'full')`, … | — | — |
| `utm_loose` | `query_params(url, 'last', 'loose')` | — | `map_concat(...)` over two `regexp_extract`/`str_split` passes |
| `params_from_string` | `query_params(qs, 'last', 'query')` | — | `map_from_entries(...)` over `str_split` |
| `event_*`, `deeplink_*` | url_tools functions on the event URL samples, below | — | — |
| `roaming_value_query_params` | `query_params(url, 'last')` on a long value at a roaming pair, below | — | — |

The `decode` operations take one function per decoding path: the host text
(`url_domain` and `url_origin` read it too), the component text (path, query and
fragment alike; the corpus escapes the query most), the whole serialization, and
all fields at once. The timed corpus carries hosts of `xn--` labels and path
segments with percent-escapes so that both modes do their work: on an ASCII host
and an unescaped path `'iri'` only checks the characters. Their gate rows add two
URLs with such a host and escapes in the path and the query (`DECODE_GATE_URLS`);
on the shared rows every mode spells the same text.
Use `--target` with another url_tools build that supports `decode` to check these
rows. Each decode operation has only one active target when the run uses the
tree's build alone.

`utm_loose` is the operation the sole consumer hand-rolled before the loose input
existed (rick/data's `utm_params_json` macro): find the fragment, shape its
pseudo-query, take the query tail — the same string walked three times. The
`native` spelling mirrors the loose *contract* — the fragment rule (a `=` before
the fragment's first `?` means the fragment *is* a query string, otherwise the
tail after that first `?`), the opaque-path rule (a non-special scheme without a
following `/` is read by the string's shape) and the key ending at the first `=`
included — so both sides compute one answer; only the number of passes differs.

`utm_loose` and `params_from_string` define `url_tools_before` in
`bench/config.py`. Up to commit `d2aac05` these operations used
`query_params_loose` and `query_params_from_string`. When the run includes
either operation, the runner checks each build's `query_params` signature once
in `duckdb_functions()`. The presence of the `input` parameter selects the
SQL for both operations.

Contract differences that stay in (the correctness gate pins agreement on
curated rows where the contracts overlap exactly):

- `native` extracts **raw** (undecoded) values; `url_tools` decodes per WHATWG
  form semantics, and netquack's `url_decode` matches that on `%XX` and `+`.
- `url_tools` returns no empty strings at all: junk input, a component the URL
  does not carry (`url_query` of a URL with no query) and a parameter with no
  value (`?flag`) are alike `NULL`, and a parameter result for junk is an empty
  MAP. netquack/native yield `''` throughout. The gate rows are curated so the
  two contracts overlap exactly, which is why the difference stays out of them.
- The map operations time the `'last'` mode: `MAP(VARCHAR, VARCHAR)` is what the
  netquack/native emulations build, so the two sides stay comparable. `'all'`
  (the default) has no counterpart in either stack.
- The generated data has no duplicate query keys: the MAP-based emulations
  error on duplicates, and last-wins correctness is owned by the property
  harness, not the bench.
- The **timed** `urls` corpus carries plain anchors (`#frag`), not single-page-app
  fragments, so `utm_loose` times the merge on realistic query-carrying URLs
  rather than on the fragment path. Whether the fragment is worth parsing is
  decided by two `string_view` scans either way. The **gate** rows do carry the
  fragment shapes (SPA route, OAuth-style fragment, a fragment key the query
  overrides): timing them is pointless, but agreeing on them is not — that branch
  is the reason the loose input exists.
- Every gate URL carries `utm_source` in its **query**: the regex emulations
  cannot tell a query from a fragment, so a URL carrying it only in the fragment
  would make `query_param` disagree about the NULL-vs-`''` difference above
  rather than about the operation.

## Event URL samples

The generated corpus is the shape someone wrote down; the `event_*` and
`deeplink_*` operations run on URLs taken from production events, the shape the
extension actually meets. The samples cannot live in this public repository:
the `event_urls` and `event_deeplinks` datasets are supplied, not generated, as
`bench/data/<dataset>_{100k,1m}.parquet` with one VARCHAR column `url` and
exactly the rows of the size (the per-row figures divide by the size's row
count). On the stand they lie in the bench data volume next to the generated
files. By default, the harness exits with an error that names the missing file
if a selected operation needs a sample that is absent at any requested size.
With `--skip-missing-samples`, it lists and skips those operations at all sizes.
It exits with an error if no operations remain. `generate_data.py --force`
leaves supplied samples alone.

- `event_urls` — web page locations and referrers of web analytics events, an
  equal share per source field and, within it, per site. They are short (median
  about 50 bytes) and repeat (a popular page recurs); three in ten carry a
  query, of about three pairs, and four in ten values are longer than 15 bytes.
- `event_deeplinks` — mobile deep links of one app, the input `query_params`
  and `query_param` take in production. A deep link carries a dozen
  percent-escaped pairs in a few kilobytes, so it is a dataset of its own: in one
  mixed sample the deep links would take most of the time.

The `event_*` operations take the functions whose text the extension
transforms — decoded parameters, decode modes, the normalized serialization, the
origin — plus `event_host` and `event_path`, which hand back the parser's text as
it stands and so show what every function pays before its own work. The map
operations and `event_components` time the `'last'` mode the production assets
call; `*_query_params_all` times `'all'`.

Read results relative within one run (same machine state); cross-session
absolute numbers are not comparable.

## Long value at a roaming pair

Select `roaming_value_query_params` with `stand-bench allocations` to measure the
peak of live bytes. The timing harness excludes it. Each row of the generated
`roaming_value` dataset carries 32 pairs. One of them, at a different pair from row to row, holds a value of
256 bytes with `+` in it, so the form decoder writes it into a buffer of its
own. The decoder's scratch is bounded by one URL only while it gives its
buffers back between rows: scratch that kept each pair's buffer would grow
every one of them to the long value, and the peak would show 32 long values
where a row has one. On the other cases the peak follows the memory DuckDB
takes through glibc and grows with the iterations, so only this case shows the
size of the extension's scratch.
