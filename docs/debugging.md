# Hunting a bug the suite cannot see

The SQLLogic suite answers "is the behaviour right on this machine". These recipes answer the harder
question — "is the behaviour right on a machine we do not have" — and each catches a class none of
the others do. They are recipes, not gates. What already runs automatically: ASan and UBSan in the
relassert leg of `uv run --frozen make verify` and on every push in
`.github/workflows/Sanitizer.yml`; TSan and Valgrind memcheck weekly and on demand in the same
workflow.

Run each against a build of the current tree. The release suite can also run straight from the
unittest binary — `./build/release/test/unittest "test/*"` from the repository root runs every
url_tools test file — which is how the macOS allocator recipes below inject themselves.

`build/debug` keeps its CMake cache, and three recipes below change it: `THREADSAN=1`,
`CMAKE_CXX_FLAGS` and `ENABLE_JEMALLOC` all stay cached. A later plain `make debug` would build
the same variant again without saying so, so every debug recipe below starts from a wiped
`build/debug`, and a plain debug build after one of them needs the same wipe first.

## AddressSanitizer + UndefinedBehaviorSanitizer

```bash
rm -rf build/debug && uv run --frozen make debug && uv run --frozen make test_debug
```

Use-after-free, out-of-bounds on an *allocation*, and undefined behaviour. A Debug build of DuckDB
carries both sanitizers by default, and `test_debug` adds DuckDB's vector verification. The
`ASan + UBSan` job of `Sanitizer.yml` runs this on every push to `main` and every pull request,
followed by the property, WPT and plan harnesses (`property_debug`, `wpt_debug`, `plan_debug`). The
relassert leg of `verify` carries the same two sanitizers on an optimized build: on this DuckDB line
`FORCE_ASSERT` turns them on.

On Linux, add `EXT_DEBUG_FLAGS=-DENABLE_JEMALLOC=OFF` to the build, as CI does: there DuckDB
allocates its vectors and string heaps through jemalloc, and ASan neither fills nor guards memory it
did not allocate. macOS builds DuckDB without jemalloc. CI also sets `ASAN_OPTIONS` (stack
use-after-return on, every allocation filled with garbage) — copy them from the job to reproduce a CI
report.

It does **not** see reads of uninitialised memory, data races, or an index past a container's
`size()` that stays inside its `capacity()`.

## ThreadSanitizer

```bash
rm -rf build/debug && THREADSAN=1 uv run --frozen make debug && TSAN_OPTIONS=halt_on_error=0 uv run --frozen make test_debug
```

Data races — the class no other tool here reports. url_tools' shared state is the Public Suffix List
index and ada's static tables, read by every thread of a scan; `test/sql/parallel_scan.test` is the
file that runs the functions on several threads at once. The `TSan` job of `Sanitizer.yml` runs this
weekly and on demand.

TSan cannot coexist with the other two; DuckDB's CMake drops ASan and UBSan when `THREADSAN=1`. `halt_on_error=0`
reports every race in one pass instead of aborting on the first, and the run still fails. CI also
loads DuckDB's own suppressions (`duckdb/.sanitizer-thread-suppressions.txt`) to silence known races
inside DuckDB; this local run keeps them visible.

## libc++ hardening (macOS)

```bash
rm -rf build/debug && EXT_DEBUG_FLAGS='-DCMAKE_CXX_FLAGS=-D_LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_DEBUG' \
  uv run --frozen make debug && uv run --frozen make test_debug
```

Container bounds against `size()` (not just the allocation), some range preconditions of algorithms, and
**strict weak ordering validation inside `std::sort`**. It does not track iterator invalidation: an
iterator kept across `erase` or a reallocation that still points into live storage dereferences
without a message. A comparator that is not a strict weak ordering sorts
differently under different standard libraries and can run off the end of the range; this turns that
from a platform mystery into a message.

The mode must reach every translation unit, DuckDB included: inline standard library code compiled
with and without it would mix in one binary. Pass it through `EXT_DEBUG_FLAGS`, which lands in
`CMAKE_CXX_FLAGS` for the whole build, not through `CXXFLAGS` on an already configured build
directory.

The Linux CI jobs build against **libstdc++**, where this macro is a silent no-op. The equivalents
there are `_GLIBCXX_ASSERTIONS` (bounds only) and `_GLIBCXX_DEBUG` (full, ABI-affecting). Neither is
wired into CI.

## Guard-page allocator (macOS)

```bash
DYLD_INSERT_LIBRARIES=/usr/lib/libgmalloc.dylib ./build/release/test/unittest "test/sql/<one>.test"
```

One guard page after each allocation, so an overrun past the end or a use-after-free traps on the
instruction that does it rather than on the corruption it causes later. Allocations sit on 16-byte
boundaries, so an overrun into that alignment slack passes, and so does an underrun unless
`MALLOC_PROTECT_BEFORE=1` moves the guard page in front of the buffer. Tens to hundreds of times slower — point
it at a single suspect file, never the suite.

A cheaper, coarser version of the same idea needs no rebuild and no library:

```bash
MallocScribble=1 MallocPreScribble=1 MallocGuardEdges=1 ./build/release/test/unittest "test/*"
```

Freed memory is filled with `0x55` and fresh memory with `0xAA`. That turns "the freed bytes happened
to still look right" — the reason a dangling read can be invisible on one platform and fatal on
another — into a wrong answer here.

## Uninitialised reads

Neither ASan nor the hardening modes detect a *read* of uninitialised memory. That needs
MemorySanitizer, which requires every dependency including the standard library rebuilt
instrumented, or Valgrind's memcheck, which runs only on Linux:

```bash
uv run --frozen make memcheck
```

The target builds `reldebug` without jemalloc, so memcheck sees DuckDB's own buffers, and runs the
whole SQLLogic suite under Valgrind; any memcheck error fails it. The `Valgrind Memcheck` job of
`Sanitizer.yml` runs it weekly and on demand. Valgrind is tens of times slower than native.

## Never pipe the test runner

Do not pass the output of the test runner — `make test*`, `build/*/test/run`, `unittest` — through
`tail`, `grep` or any other pipe. Without `pipefail` the pipeline reports the status of its last
command, so a crashed binary reads as a pass: the first TSan run of jsono "passed" that way while it
died two thirds of the way through. Write the output to a file instead and read the file:

```bash
log=$(mktemp); uv run --frozen make test_debug >| "$log" 2>&1; echo "exit $?"; less "$log"
```
