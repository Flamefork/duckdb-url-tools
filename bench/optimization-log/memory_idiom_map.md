# url_tools memory idiom optimization map

Ticket: `.scratch/port-from-jsono/issues/14-memory-idiom-and-copies.md` (local tracker, outside git). Worked by the
`optimization-loop` skill, entry "optimization", steps 1–8.

## Goal

Cut the copies of transformed text and the scratch capacity url_tools loses between rows, the way DuckDB's own
scalar functions hold memory: the result vector owns the output, transformed text of known length goes straight into
its string heap, scratch lives in the function's local state and keeps its capacity. Target functions are the ones
that transform text or collect parameters: `query_params`, `query_param`, `url_components`, the `decode := 'iri'` and
`'full'` modes, `url_normalize`, `url_origin`. Production load is the event assets of the sole consumer:
`url_components(..., 'last')` over web page locations and referrers, `query_params(..., 'last')` and
`query_param(..., 'label')` over mobile deep links.

Out of reach through the C API v2 (ADR 0001): an allocator or arena over DuckDB's memory, scratch counted in
`memory_limit`, a parse into a caller's buffer for the vendored ada (`third_party/` is not edited).

## Method

**Contract**

- **Target operation** — the functions above, each on its production input.
- **Main metric** — malloc-family allocations per row, `stand-bench allocations`, 100k rows, 2 iterations of the
  timed SQL, 1 thread, one call per build. Cases: `deeplink_query_params`, `deeplink_query_param`,
  `event_components`, `event_query_params`, `event_components_full`, `event_normalize_iri`, `event_origin`.
- **Control metrics**
  - Time: `stand-bench measure`, 1m rows, 1 thread, 5 runs, every `event_*` and `deeplink_*` operation; the figure is
    the median. This is the control that sees the cost a patch moves into DuckDB's string heap (see the blind spot
    below).
  - Allocations of `event_host` and `event_path`: they hand back the parser's text as it stands and show the floor
    every function pays before its own work.
  - Bytes per row of every allocation case.
  - Peak of live bytes on the synthetic `roaming_value_query_params` (bench/README.md, "Long value at a roaming
    pair") — only for the hypothesis that keeps scratch capacity between rows. On the other cases the peak follows
    the memory DuckDB takes through glibc and grows with the iterations.
- **Blind spot of the main metric** — the counter sees glibc malloc, the extension's `operator new` included, but not
  the jemalloc DuckDB keeps vectors and string heaps in. Text moved from a `std::string` into the vector's heap shows
  as an allocation that vanished, not one that moved; time is what weighs it.
- **End-to-end metric** — none: the ticket does not ask for one.
- **Data** — samples of production event URLs, supplied on the stand only (bench/README.md, "Event URL samples");
  shape measured in the samples themselves:

  | dataset | rows | distinct | median length | with a query | pairs per URL | keys > 15 B | values > 15 B | values with `+`/`%` | keys with upper case |
  |---|---|---|---|---|---|---|---|---|---|
  | `event_urls` | 100k / 1m | 23% | 52 B | 31% | 0.85 | 6% | 39% | 12% | 16% |
  | `event_deeplinks` | 100k / 1m | 99.6% | 2445 B | 100% | 14 | 21% | 57% | 29% | 0% |

  `event_urls` also carries non-ASCII text in 4.8% of the URLs and an IDN host in 0.006%: `decode := 'iri'` meets
  almost no host to convert. Synthetic data: `roaming_value` for the peak guard only.
- **Comparison** — the tree's build against the base commit's build in one call: `allocations --commit <base>` and
  `measure --commit <base>`. No other implementation: the question is url_tools against itself.
- **Runs and spread** — allocations: one call per build. The count does not depend on the stand's load; two calls
  of `query_param/100k` gave the same count to the allocation (stand-bench skill, section 7), so the spread is 0 and
  any change of the count is the patch's. Time: 5 runs, median; spread is the `url_tools@self` delta of the same run,
  the project's rule for a run's noise (`CLAUDE.md`, "Бенчмарки"). The regression gate of the final tree is
  `bench/compare_results.py` on the minimum of single-threaded rows.

**Decision rule.** A win moves the main metric down on at least one case, does not raise it on another, and keeps
every time control within its run's self delta.

## Baseline

2026-12-03, commit `dbf57d9` plus the uncommitted `roaming_value` case of this map's commit (bench files only; `src/`
as on `ad774ab`). Stand `data.staging.node.rickai.net`, DuckDB 2.0.1, glibc 2.28 image of the stand-bench skill.

Commands (raw outputs stay outside git, in the ticket's research folder):

```bash
.claude/skills/stand-bench/stand-bench allocations --filter <case>/100k --iterations 2 --threads 1
.claude/skills/stand-bench/stand-bench measure --filter event_ --sizes 1m --threads 1 --runs 5 --skip-netquack
.claude/skills/stand-bench/stand-bench measure --filter deeplink_ --sizes 1m --threads 1 --runs 5 --skip-netquack
```

Allocations, 100k rows × 2 iterations:

| case | allocations per row | bytes per row | live peak, B | live end, B |
|---|---|---|---|---|
| `deeplink_query_params` | 13.152 | 6994 | 1,419,560 | 557,184 |
| `deeplink_query_param` | 4.055 | 4205 | 1,410,720 | 1,357,392 |
| `event_components` | 1.707 | 184 | 222,304 | 46,784 |
| `event_query_params` | 1.654 | 178 | 128,712 | 22,488 |
| `event_components_full` | 1.386 | 161 | 173,888 | 39,384 |
| `event_normalize_iri` | 1.209 | 127 | 104,032 | 24,944 |
| `event_origin` | 2.084 | 162 | 68,088 | 12,624 |
| `event_host` (floor) | 1.203 | 126 | 63,536 | 11,536 |
| `event_path` (floor) | 1.206 | 127 | 70,224 | 13,024 |
| `roaming_value_query_params` (guard) | 6.115 | 2857 | 1,794,264 | 1,469,984 |

Time, 1m rows, 1 thread, median of 5 runs, ms (load average before the run 1.99):

| operation | url_tools | self | self Δ |
|---|---|---|---|
| `event_host` | 187.1 | 190.5 | +1.8% |
| `event_path` | 201.4 | 203.5 | +1.0% |
| `event_host_iri` | 210.4 | 211.9 | +0.7% |
| `event_components` | 615.2 | 619.0 | +0.6% |
| `event_components_iri` | 537.5 | 540.8 | +0.6% |
| `event_components_full` | 426.7 | 425.6 | −0.3% |
| `event_query_params` | 405.0 | 400.5 | −1.1% |
| `event_query_params_all` | 426.8 | 418.9 | −1.9% |
| `event_query_param` | 212.8 | 215.8 | +1.4% |
| `event_utm_loose` | 411.8 | 411.1 | −0.2% |
| `event_normalize` | 243.7 | 232.5 | −4.6% |
| `event_normalize_iri` | 413.6 | 402.5 | −2.7% |
| `event_normalize_full` | 308.8 | 307.3 | −0.5% |
| `event_origin` | 235.2 | 232.5 | −1.2% |
| `event_origin_iri` | 278.2 | 280.3 | +0.8% |
| `deeplink_query_params` | 8422.2 | 8301.9 | −1.4% |
| `deeplink_query_params_all` | 8595.1 | 8522.5 | −0.8% |
| `deeplink_query_param` | 2919.4 | 2900.4 | −0.6% |

Where the allocations come from — a one-off DHAT profile (valgrind 3.22 of the stand-bench image) of the whole
driver process, `bench/profile_driver.py <build> <case>/100k 1 1`, so the warm-up and the one timed iteration, 200k
row evaluations; the blocks whose stack passes through the extension, per row evaluation, by the nearest frames:

| case | site | blocks per row | bytes per block |
|---|---|---|---|
| `deeplink_query_params` | `form_urlencoded_decode` of a key or value with no `+` or `%`: `std::string(input)` | 7.97 | 31 |
| | `form_urlencoded_decode` of a key or value with `+` or `%`: its decoded string | 2.99 | 673 |
| | `ada::parse`: the `url_aggregator`'s href buffer | 1.00 | 4083 |
| | a node of the `decoded_pairs` deque, freed by `clear()` at the end of the row | 1.00 | 512 |
| | everything else through the extension | 0.03 | |
| `event_components` | `ada::parse`: the href buffer and ada's own percent-encoding of the query | 1.15 | 77–309 |
| | `form_urlencoded_decode`, no `+` or `%` | 0.26 | 54 |
| | `form_urlencoded_decode`, with `+` or `%` | 0.13 | 113 |
| | `decoded_pairs` node | 0.02 | 512 |
| `event_normalize_iri` | `ada::parse` only; the decoded text reuses `local_state.decoded` | 1.17 | |
| `event_origin` | `ada::parse` | 1.15 | |
| | `url_aggregator::get_origin()`: the origin string | 0.88 | 31 |

`UrlToolsSanitizeUtf8` and the lower-cased key copies in `copies` show at 0.001 per row or below; `DecodeHostText`'s
`escaped_host` and ada's IDNA buffers do not show at all. Outside the extension the window's floor is the
`event_host` row of the allocations table: the parse's buffer plus about 0.04 of DuckDB's own glibc allocations.

Raw profiles and the scripts that took them stay outside git, in the ticket's research folder.

## Prior

- No earlier map for these functions: url_tools has kept no optimization maps before this one. The duckdb-jsono maps
  (`~/Development/ff/duckdb-jsono/bench/optimization-log/`) cover jsono's own operations; only the idiom carries over.
- Ticket 15's probe on the synthetic corpus: about 1.98 allocations per row common to every function, 0.05 more for
  `query_param`, 0.29 more for `query_params`. Its values fit the 15-byte small-string buffer of libstdc++, so the
  decoder and capacity hypotheses could not show there; the production samples carry long values (table above).
- Already in the base: scratch that keeps its capacity — `url_buffer`, `decoded`, `decoded_host`, the base cache, the
  collector's vectors and index; finished bytes written into the vector with one copy (`AddStringUnsafe`); LIST and
  MAP grown through their child vectors.
- Checked now: whether the copies of transformed text and the capacity lost by the collector's strings are a
  measurable share of the allocations and time of the target functions on production shapes.

## Hypotheses

Every experiment runs the main metric's cases with `allocations --commit <base>`, the time controls with
`measure --commit <base> --filter event_` and `--filter deeplink_` on 1m, and `uv run make release && uv run make
test` plus the property and plan harnesses before any measuring. The base is this map's commit.

| # | idea (smallest patch) | cause (evidence) | prediction | correctness check | control that catches a false win | complexity and risk signs | decision | Δ main | spread | numstat |
|---|---|---|---|---|---|---|---|---|---|---|
| H1 | a key or value with no `+` or `%` is collected as a view into the parser's query text, without calling `form_urlencoded_decode` | 7.97 of 13.15 allocations per row of `deeplink_query_params` are `std::string(input)` of the decoder's untransformed path; 0.26 of `event_components` | allocations per row: `deeplink_query_params` −8 (13.15 → ~5.2), `deeplink_query_param` down by the keys it skips, `event_components` and `event_query_params` −0.26; time of `deeplink_*` down a few percent | `query_params*.test`, `decode.test`, `utf8_sanitize.test`, property (key uniqueness, totality); the view must not outlive the `url_aggregator` of the row | time of every `event_*`/`deeplink_*` operation within the self delta | a fast path beside the decoder | **taken** (step 8). The review fix keeps decoded text in shared `copies` until the MAP write and clears it after each scalar key comparison (see H1 journal and Final build). | Original H1: `deeplink_query_params` −8.970, `deeplink_query_param` −2.991, `event_components` and `event_query_params` −0.278; no other case moves | 0 (counts) | `19 9 src/url_tools_extension.cpp` |
| H3a | the collector keeps its decoded strings between rows: the deque is reused slot by slot instead of `clear()`-ed, and a slot's string is assigned, keeping its capacity | 2.99 decoded strings (673 B) and 1.00 deque node per row of `deeplink_query_params` are freed at the end of every row | `deeplink_query_params` −4 (the decoded strings and the node); the guard's live peak up by about 32 long values (~8 KB) | as H1 | guard peak on `roaming_value_query_params`; time | changes the collector's data structure; state that must stay consistent with the row (the count of slots in use) | not tested | | | |
| H3b | one scratch buffer per row for the decoded text of the pairs, reserved to the length of the row's query text — form decoding never lengthens text, so views into it stay valid — with the form decoding written into it in place of `form_urlencoded_decode` | as H3a, and the slots of H3a keep every slot at its longest value across rows, which a long value at a roaming pair grows to many long values | as H1 and H3a together on the main cases; the guard's live peak unchanged | as H1, plus a test of the decoding (`+`, valid and broken escapes, a `%` at the end) | guard peak; time | replaces the decoding algorithm with our own; a second path for parameters (H1's views) next to it | rejected: time of `deeplink_query_params` +8.0% over H1 | over H1: `deeplink_query_params` −2.995, `event_components` and `event_query_params` −0.135 | 0 (counts) | `64 24 src/url_tools_extension.cpp`, `7 0 test/sql/query_params.test` (H1 included) |
| H2 | transformed text (`decode := 'iri'`/`'full'`, `url_normalize`'s serialization, `url_origin`'s decoded host) written straight into the vector's heap instead of through `local_state.decoded` | the profile shows no allocation on that path: `decoded` keeps its capacity, so the patch removes one copy of a ~50-byte text per row, not an allocation | main metric unchanged (the counter cannot see the heap); time down by less than the self delta | | | | not tested | | | |
| H4 | `DecodeHostText` reuses a scratch `escaped_host` and IDNA buffers | none: the profile shows no allocation from these sites on `event_urls`, whose hosts are IDN in 0.006% of the rows | none measurable on the production samples | | | | not tested | | | |
| H5 | `url_origin` takes the origin as a slice of the href when the URL's origin is the scheme, host and port at its start (no credentials, not `blob:`), and calls `get_origin()` otherwise | 0.88 of 2.08 allocations per row of `event_origin` are the string `get_origin()` builds | `event_origin` −0.88 (2.08 → ~1.2), `event_origin_iri` likewise; time of `event_origin*` down a few percent | `url_origin.test`, WPT origin rows, property | time of the other `event_*` operations | a fast path beside `get_origin()` | **taken** (step 8) | `event_origin` −0.879; no other case moves | 0 (counts) | `22 8 src/url_tools_extension.cpp`, `6 0 test/sql/url_origin.test` |
| H3c (from H3b) | H3b with the decoder as one tight loop that writes into room for the whole text and cuts it to length, and `EscapedByte` reading its two hex digits without `std::from_chars` | H3b's decoder calls `find_first_of`, `append` and `from_chars` per escape, and a deep link's long values are runs of escapes | allocations as H3b; time of `deeplink_query_params` at or below H1's | as H3b | as H3b | as H3b, and `EscapedByte` is shared with `decode := 'iri'` | **rejected** at step 8, on the advice of the second opinion (Fable): its win is allocations only, and it makes the decoding our own beside ada | over H1: as H3b | 0 (counts) | `67 24 src/url_tools_extension.cpp`, `7 0 test/sql/query_params.test` (H1 included) |

H3a is not run: `form_urlencoded_decode` returns a string of its own, so a slot assigned from it takes that
string's buffer and frees its own — the slot keeps no capacity. Keeping capacity needs a decoder that writes into the
caller's string, and with one, H3b's single buffer, bounded by the row's text, saves the same allocations without
growing every slot to the longest value it ever held. H3b runs on top of H1 (`115151e`): after H1 only escaped texts
reach the decoder, and the question is what keeping their buffer adds.

H2 and H4 are not run: H4 has no evidence on production shapes, and H2 moves no allocation, so the main metric cannot
judge it and its time effect is below the noise. The rows stay so that the ticket's starting hypotheses each have a
decision.

## Journal

### H1 — a pair's text with no `+` or `%` is its own decoding (2026-12-03)

Original patch: `UrlToolsFormDecoded` returns the text itself when it has neither `+` nor `%`, and otherwise keeps
`form_urlencoded_decode`'s string in `local_state.form_decoded` (a `std::deque<std::string>`, in place of the deque of
decoded pairs) until the row is written; `query_params`, `url_components` and `query_param` (its keys and its value)
call it. Saved patch: `.scratch/port-from-jsono/research/14/patches/H1.patch`; as a commit object for later
comparisons, `115151e` (base `e3423fb` plus the patch, on no branch).

Review fix on top of the accepted H1 (`09f3a1f`): keep ada's decoded strings in the shared `copies` deque instead
of a separate `form_decoded` deque. MAP collection retains the strings until the row is written. Scalar lookup
clears `copies` after each key comparison, retaining only a view of the matching value until the search ends.
This keeps the H1 fast path and ada decoding. The measurements below are for the original experiment. See
Final build for the review measurements of scalar lookup and the peak guard.

Checks: `uv run make release && uv run make test` (17 files), `make plan_release`, `make property_release` with 100
examples, `make wpt_release` — all pass. Measured with `run_cases.sh <out> --commit e3423fb`: the ten allocation cases
of the contract, then `measure --filter event_` and `--filter deeplink_` on 1m, 5 runs.

`git diff --stat`: `src/url_tools_extension.cpp | 28 +++++++++++++++++++---------`.

| case | allocations per row, base → H1 | bytes per row | live peak, B |
|---|---|---|---|
| `deeplink_query_params` | 13.152 → 4.182 | 6994 → 6172 | 1,419,640 → 1,419,880 |
| `deeplink_query_param` | 4.055 → 1.064 | 4206 → 4101 | 1,410,912 → 1,410,664 |
| `event_components` | 1.707 → 1.429 | 184 → 161 | 222,816 → 222,320 |
| `event_query_params` | 1.654 → 1.376 | 178 → 155 | 128,840 → 128,808 |
| `event_components_full`, `event_normalize_iri`, `event_origin`, `event_host`, `event_path` | unchanged | unchanged | within 400 B |
| `roaming_value_query_params` | 6.115 → 2.115 | 2857 → 777 | 1,794,008 → 1,794,376 |

The base build's counts in this call equal the baseline's to the allocation; its live peak differs from the
baseline's by up to a few hundred bytes, which is the peak's noise between calls.

| operation (1m, median ms) | base | H1 | self Δ |
|---|---|---|---|
| `deeplink_query_params` | 8441.6 | 8003.4 | −0.7% |
| `deeplink_query_params_all` | 8695.6 | 8245.9 | −1.1% |
| `deeplink_query_param` | 2867.5 | 2691.1 | −0.7% |
| `event_components` | 618.4 | 583.6 | +0.1% |
| `event_query_params` | 396.9 | 374.0 | +2.0% |
| `event_query_params_all` | 408.2 | 382.9 | +1.5% |
| `event_utm_loose` | 399.6 | 378.9 | −0.7% |
| `event_components_full` | 441.2 | 422.3 | +2.4% |
| other `event_*` | | within the run's self delta (up to ±5.1%) | |

The model held and undercounted: the 7.97 copies of the profile went, and so did the deque's extra nodes, now that a
deque element is one string (32 B) and not a pair (64 B) and only escaped texts enter it. Time of the parameter
functions falls 5–6%, past their self delta; the H5 run below shows a build with the target path unchanged moving
as much, so this time is weak evidence, and step 8 weighs H1 by its instruction counters. Decision: a win with one
sign — a fast path beside the decoder — so **to Ilya**.

### H3b — one buffer per row and our own form decoder, over H1 (2026-12-03)

Patch over H1: `local_state.form_decoded` becomes one `std::string`; `UrlToolsWriteParamsRow` reserves it to
`base.size() + query.size()` and `UrlToolsFormDecoded` appends each escaped text to it through `AppendFormDecoded`, a
WHATWG form decoder of our own (`+` a space, `%XX` its byte through `EscapedByte`, any other `%` kept), and hands back
a view of the appended part; `query_param` clears the buffer before each key and before the value. New SQL test in
`test/sql/query_params.test`: `+`, `%2B`, a `%` without two hex digits, `%` as a key and value, `query_param` of the
same text. Saved patch (H1 included): `.scratch/port-from-jsono/research/14/patches/H1+H3b.patch`.

Checks as H1, all pass. Measured with `run_cases.sh <out> --commit 115151e` (H1).

| case | allocations per row, H1 → H3b | bytes per row | live peak, B |
|---|---|---|---|
| `deeplink_query_params` | 4.182 → 1.187 | 6172 → 4125 | 1,419,640 → 1,424,208 |
| `deeplink_query_param` | 1.064 → 1.062 | 4101 → 4100 | within 200 B |
| `event_components` | 1.429 → 1.294 | 161 → 145 | 222,752 → 228,392 |
| `event_query_params` | 1.376 → 1.241 | 155 → 139 | 128,760 → 134,960 |
| other event cases | unchanged | unchanged | within 1 KB |
| `roaming_value_query_params` | 2.115 → 1.115 | 777 → 513 | 1,794,296 → 1,793,712 |

The buffer stays at the longest pair text of the sample — 4–6 KB more live bytes at the peak, bounded by one row —
and the guard, whose rows are all the same length, does not grow.

| operation (1m, median ms) | H1 | H3b | self Δ |
|---|---|---|---|
| `deeplink_query_params` | 8010.4 | 8651.4 | −0.3% |
| `deeplink_query_params_all` | 8104.4 | 8981.0 | −0.5% |
| `deeplink_query_param` | 2644.5 | 2655.9 | −1.3% |
| `event_query_params` | 379.6 | 397.1 | 0.0% |
| `event_query_params_all` | 384.2 | 415.1 | −2.0% |
| `event_utm_loose` | 376.2 | 397.9 | +0.4% |
| `event_components` | 580.8 | 597.5 | +0.8% |

The allocation model held; time went the other way, 5–11% slower on the parameter functions, past the self delta.
The decoder does per escape what ada's does per run: a `find_first_of`, an `append`, a `from_chars`. Decision:
**rejected**, it slows the target down; H3c fixes the decoder.

### H3c — H3b with a tight decoder loop, over H1 (2026-12-03)

Patch over H3b: `AppendFormDecoded` resizes the buffer by the text's length, writes the decoding byte by byte through
a pointer and cuts the buffer to the written length; `EscapedByte` reads its two hex digits with a small digit
function instead of `std::from_chars`. Saved patch (H1 included):
`.scratch/port-from-jsono/research/14/patches/H1+H3c.patch`.

Checks as H1, all pass. Measured with `run_cases.sh <out> --commit 115151e` (H1). Allocations, bytes and peaks equal
H3b's to within the peak's noise (`deeplink_query_params` 4.182 → 1.187, `event_components` and `event_query_params`
−0.135, guard 2.115 → 1.115, guard peak 1,794,264 → 1,793,824).

| operation (1m, median ms) | H1 | H3c | self Δ |
|---|---|---|---|
| `deeplink_query_params` | 7882.2 | 7800.9 | −0.5% |
| `deeplink_query_params_all` | 8385.6 | 8098.8 | −1.1% |
| `deeplink_query_param` | 2753.3 | 2698.6 | +1.2% |
| `event_query_params` | 370.8 | 371.0 | +1.9% |
| `event_query_params_all` | 398.9 | 390.0 | +2.8% |
| `event_components` | 581.7 | 586.6 | −1.7% |
| `event_utm_loose` | 368.4 | 386.8 | +0.7% |
| other `event_*` | | within the run's self delta (up to ±4.1%) | |

`event_utm_loose` is 5.0% slower than H1, past its self delta, as it was under H3b. Its counters on 1m, 10
iterations (`stand-bench counters --filter event_utm_loose/1m --iterations 10 --threads 1 --commit 115151e`):
instructions +0.53%, cycles +0.85% per iteration — within the 3% the stand-bench skill counts as cycles' noise, and far
from 5%. Time added without work added is code layout (stand-bench skill, section 5), so the control does not count
as worse. Decision: a win on the main metric (−3 allocations per row on deep links over H1) with the deep links'
time at or below H1's, and signs — our own decoder in place of ada's, `EscapedByte` shared with `'iri'` — so
**to Ilya**.

### H5 — the origin as a view of the href (2026-12-03)

Patch: `url_origin` takes `get_href().substr(0, protocol + "//" + host)` for a special URL other than `file:` without
credentials, and `get_origin()` for the rest (`blob:`, `file:`, credentials, non-special schemes); under `'iri'` and
`'full'` a decoded host is put together with the origin's scheme and port in `local_state.decoded_host` instead of
`std::string::replace` on the built origin. New SQL test in `test/sql/url_origin.test`: credentials stay out of the
origin, with a plain and a decoded host. Saved patch: `.scratch/port-from-jsono/research/14/patches/H5.patch`.

Checks as H1, all pass. Measured with `run_cases.sh <out> --commit e3423fb`.

| case | allocations per row, base → H5 | bytes per row |
|---|---|---|
| `event_origin` | 2.084 → 1.205 | 162 → 126 |
| every other case | unchanged | unchanged |

| operation (1m, median ms) | base | H5 | self Δ |
|---|---|---|---|
| `event_origin` | 230.2 | 193.9 | −1.6% |
| `event_origin_iri` | 274.7 | 234.1 | −1.8% |
| `event_components_full` | 445.5 | 419.0 | +1.9% |
| `deeplink_query_params` | 8281.4 | 7892.7 | −0.1% |
| other operations | | within the run's self delta (up to ±2.1%) | |

`url_origin` loses the allocation of the profile and 15–16% of its time. `deeplink_query_params` ran 4.7% faster
with code the patch does not touch and the same allocations to the one: a build whose target path is unchanged can
differ by about 5% in time, past the self delta, from layout alone. Time differences of that size in this map
(H1's deep links, H3c's `event_utm_loose`) are therefore weak evidence either way; the allocation counts and the
counters are not. Decision: a win with one sign — a fast path beside `get_origin()` — so **to Ilya**.

## Outcome

2026-12-03. The three patches that came out **to Ilya** went to him as one question, with a table of patch, win,
numstat, complexity and risk. At his request a second opinion (Fable) advised H1 and H5, and against H3c. H3c's
proven win is allocations only: −3 per deep-link row over H1, with time within the noise. Its cost is a form decoder
of our own beside ada's, which would then own WHATWG form decoding. Ilya took that advice: **H1 and H5 taken, H3c
rejected**. The condition for bringing H3c back to him was that it run more than 3% fewer instructions than H1.

**Final build** — base `e3423fb` plus H1 and H5, with review fixes. Memory-related changes:

- `src/url_tools_extension.cpp` — H1's `UrlToolsFormDecoded` returns unescaped text as a view. The H1 review fix
  stores decoded text in shared `copies` until the MAP write and clears it after every scalar key comparison.
  H5 takes an origin slice. H5 differs from its measured patch in one condition: the slice is taken when the
  host starts right after the scheme's `//` in the href (`host.data() == href.data() + protocol.size() + 2`, the
  check `DecodeHref` already makes), in place of `!has_credentials()`. The fast path then rests on the layout it
  slices, not on why the layout holds.
- `test/sql/url_origin.test` — credentials stay out of the origin, with a plain and a decoded host.
- `test/sql/query_params.test` — escapes with lower-case hex digits, in keys and values: the parameter tests had
  none, and `urlencode`, the property oracle, writes upper case only.
- `test/property/url_tools_property.py` — `test_url_origin_is_scheme_host_port`: in every decode mode the origin of
  an `http`, `https`, `ws`, `wss` or `ftp` URL is `url_scheme`, `url_host` in that mode and `url_port`. WPT checks
  the origin in the default mode only.

H1 review measurements, `76add2e` → `09f3a1f`, 100k rows × 2 iterations, one thread:

| case | allocations per row | live peak, B |
|---|---|---|
| `deeplink_query_param` | 1.06351 → 1.06349 | 1,410,792 → 1,409,928 |
| `roaming_value_query_params` (guard) | 2.11540 → 2.11538 | 1,794,328 → 1,793,432 |

The guard ran on the uncommitted review fix. Its build log and the clean `09f3a1f` lookup log report the same
image manifest. The guard peak did not grow.

**Full gate on the reviewed build (2026-12-03)** — clean `0f6a6de` against the ticket base `e3423fb`. The stand
ran without a filter at 100k and 1m rows, five runs per case and one thread. The SQL correctness gate passed.
The timing JSON contains all 76 operation-size cases for both builds and the self control, including 30 on
event URLs and 6 on deep links. No sample cases were skipped. The peak guard is profile-only.
`bench/compare_results.py` passed with no regression above its default thresholds (10% and 1 ms).

On the minimum times used by the gate, the largest improvements were `event_origin` at 1m (−20.9%) and 100k
(−18.8%), and `event_origin_iri` at 100k (−16.3%) and 1m (−14.9%). `deeplink_query_params` at 100k improved
by 13.2%. The largest increases were `normalize` at 1m (+3.3%, self −1.3%) and `event_normalize` at 1m
(+3.1%, self −5.1%). The run's JSON and gate log are in
`.scratch/port-from-jsono/research/14/review-round-2/`.

**Original H1+H5 measurements** — the runs below precede the review fixes. The A/A control commit is `8899d4f`.

Checks: `uv run make verify` passed in full except `format-check`, which wanted one comment re-wrapped, and passed
after `make format-fix`. That run covers release, SQL tests, plan, WPT, property on 100 examples, relassert and its
tests. `make property_release` passed on 300 examples. `make tidy-check` did not run on the Mac (no `clang-tidy`); it
runs in CI.

Commands (raw outputs outside git, `.scratch/port-from-jsono/research/14/final/`; the script is `run_final.sh` there):

```bash
stand-bench allocations --filter <case>/100k --iterations 2 --threads 1 --commit e3423fb
stand-bench measure --commit e3423fb --threads 1 && uv run --frozen python bench/compare_results.py --latest <gate.json>
stand-bench counters --filter deeplink_query_params/1m --iterations 10 --threads 1 --commit e3423fb --commit 115151e --commit cf33924
stand-bench counters --filter event_query_params/1m --iterations 10 --threads 1 --commit e3423fb   # and event_components
stand-bench measure --filter event_ --sizes 1m --threads 1 --runs 5 --skip-netquack --commit 8899d4f   # and deeplink_
```

`cf33924` is base plus H1 and H3c, and `8899d4f` is the original H1+H5 tree; both are commit objects on no branch. The last
line is an A/A run: the tree against a commit build of the very same code.

**Original gate**: `compare_results.py` found no single-threaded regression beyond 10%. It flags `roaming_value_query_params`
improved, −13 to −14%; on the synthetic rows `origin` is −9% and `params_from_string` −10%.

Allocations, 100k rows × 2 iterations, base → final:

| case | allocations per row | bytes per row | live peak, B |
|---|---|---|---|
| `deeplink_query_params` | 13.152 → 4.182 | 6994 → 6172 | 1,419,416 → 1,419,880 |
| `deeplink_query_param` | 4.055 → 1.064 | 4206 → 4101 | 1,410,912 → 1,410,664 |
| `event_components` | 1.707 → 1.429 | 184 → 161 | 222,672 → 222,528 |
| `event_query_params` | 1.654 → 1.376 | 178 → 155 | 128,968 → 128,952 |
| `event_origin` | 2.084 → 1.205 | 162 → 126 | 68,440 → 68,088 |
| `event_components_full`, `event_normalize_iri`, `event_host`, `event_path` | unchanged | unchanged | within 400 B |
| `roaming_value_query_params` (guard) | 6.115 → 2.115 | 2857 → 777 | 1,794,040 → 1,794,408 |

The counts equal the separate H1 and H5 measurements to the allocation: the two patches touch disjoint paths.

Time, 1m rows, 1 thread, median of 5 runs, ms. Base → final comes from the gate run. The A/A Δ comes from the second
run and is the build-to-build spread of identical code; the self Δ, a copy of one binary, does not see that spread.

| operation | base | final | Δ | self Δ | A/A Δ |
|---|---|---|---|---|---|
| `event_origin` | 223.8 | 191.0 | −14.6% | +1.4% | −0.5% |
| `event_origin_iri` | 268.4 | 232.4 | −13.4% | +1.5% | −0.8% |
| `event_query_params` | 405.3 | 375.9 | −7.2% | +0.6% | +0.9% |
| `event_utm_loose` | 398.0 | 372.5 | −6.4% | +0.3% | +0.7% |
| `deeplink_query_param` | 2837.0 | 2665.3 | −6.1% | +0.1% | −0.6% |
| `event_components` | 613.6 | 588.7 | −4.1% | −0.9% | −0.4% |
| `event_query_params_all` | 403.0 | 388.2 | −3.7% | −0.7% | −0.6% |
| `deeplink_query_params` | 8436.4 | 8207.0 | −2.7% | −2.1% | +0.4% |
| `deeplink_query_params_all` | 8616.8 | 8388.5 | −2.6% | −0.2% | +1.5% |
| other `event_*` (untouched paths) | | | −1.1% … +2.9% | −1.4% … +1.6% | −4.0% … +4.9% |

The A/A run moved untouched operations by up to ±5%. On one build a difference of that size is layout, not work. The
origin rows stand well past it. On the parameter rows the counters settle what the time alone cannot.

Instructions and cycles per iteration, 1m rows, 10 iterations:

| case | build | instructions | cycles | L1-dcache-load-misses |
|---|---|---|---|---|
| `deeplink_query_params` | base | 92.28 G | 35.15 G | 311.5 M |
| | H1 (`115151e`) | 89.81 G (−2.7%) | 33.81 G (−3.8%) | 275.5 M |
| | final | 89.87 G (−2.6%) | 33.53 G (−4.6%) | 277.2 M |
| | H1 + H3c (`cf33924`) | 92.28 G (+2.7% over H1) | 31.96 G (−5.5% under H1) | 264.0 M |
| `event_query_params` | base → final | 3.169 G → 3.045 G (−3.9%) | 1.696 G → 1.535 G (−9.5%) | 14.1 M → 13.0 M |
| `event_components` | base → final | 4.633 G → 4.487 G (−3.2%) | 2.598 G → 2.397 G (−7.7%) | 28.9 M → 21.6 M |

H1 does less work, past the counters' noise: up to 0.25% for instructions and 3% for cycles (stand-bench skill,
section 5). H3c does not meet the condition for coming back: it runs 2.7% *more* instructions than H1, as many as the
base. Its decoder spends in instructions what it saves in allocations.

**Decisions** — H1 taken, H5 taken (with the layout check), H3c rejected at step 8, H3b rejected (time), H3a,
H2 and H4 not tested (reasons in the table).

**Unclear, and next hypotheses**

- H3c runs 5.5% fewer cycles than H1, with more instructions and fewer L1 misses. No time run has shown that as
  wall time past the noise: −1% on `deeplink_query_params`, −3.4% with `'all'`. Why the cycles fall is not
  established. A guess: the deque nodes and the strings ada returns stop scattering the row's data.
- After H1 a deep-link row is 1.2 allocations from the floor, and still takes 8 µs. The time is no longer malloc. To
  see where it goes, run `stand-bench record` on `deeplink_query_params`. Fable's guess: C API calls per key and
  value; not checked.
- `event_components_full` stays 0.18 allocations per row over the floor. A guess, from the table and not from a
  profile: `ada::unicode::percent_decode` in `'full'` returns a new string per escaped component.

**Outside the commit**: the samples and `bench/data/`; the raw outputs, scripts and patches under
`.scratch/port-from-jsono/research/14/`; `CLAUDE.md`, which the global gitignore keeps out of git. Its "Векторы"
section now records the memory idiom url_tools follows.
