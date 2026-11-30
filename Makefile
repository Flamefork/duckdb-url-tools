PROJ_DIR := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))

# Configuration of extension
EXT_NAME=url_tools
EXT_CONFIG=${PROJ_DIR}extension_config.cmake

# Default to the Ninja generator locally (faster configure + incremental rebuilds). CI already
# sets GEN=ninja in its environment, so ?= leaves CI untouched and only changes the local default.
# The Wasm targets take Unix Makefiles instead: see the override after the include.
GEN ?= ninja

# DuckDB 2.0 versions a build by commit hash unless told its version, and the PyPI duckdb package
# (the bench harness) does not load a hash-versioned build. CI tells it through DUCKDB_VERSION, which
# wins over this; a local build of a tagged submodule takes the tag. On an untagged DuckDB commit this
# stays empty. Recursive, so it reads the DuckDB tree ci-tools builds from (DUCKDB_SRCDIR, set below);
# --git-dir rather than -C, so a DuckDB tree without its own .git cannot take the tag of a repository above it.
OVERRIDE_GIT_DESCRIBE ?= $(shell git --git-dir=$(DUCKDB_SRCDIR)/.git tag --points-at HEAD | head -n 1)

# Include the Makefile from extension-ci-tools
include extension-ci-tools/makefiles/duckdb_extension.Makefile

# The ci-tools Wasm recipes configure with $(GENERATOR) but always build with `emmake make`, which
# finds no Makefile in a Ninja tree ("No targets specified and no makefile found"). GENERATOR is
# computed from GEN when the include is parsed, so overriding GEN per target comes too late: override
# GENERATOR itself, for the Wasm targets and the Wasm configuration step they depend on, naming the
# generator `emmake make` needs rather than leaving the choice to CMake (CMAKE_GENERATOR in the
# environment would pick Ninja again). Per target, so a native goal in the same make call keeps Ninja.
wasm_mvp wasm_eh wasm_threads extension_configuration_wasm: GENERATOR=-G "Unix Makefiles"

# The ci-tools wasm_threads recipe compiles with $(WASM_COMPILE_TIME_EH_FLAGS), which the pinned
# ci-tools never defines, so the threads module came out without C++ exceptions: the duckdb::cxx
# wrapper, which throws and catches inside the module, then reported every bind error as
# "Invalid Error". DuckDB-Wasm builds its threads engine with the same exception flags as the wasm_eh
# one. duckdb/extension-ci-tools#465 points the recipe at WASM_CXX_EH_FLAGS on main; drop this once
# the ci-tools version CI pins carries it.
wasm_threads: WASM_COMPILE_TIME_EH_FLAGS = $(WASM_CXX_EH_FLAGS)

# The ci-tools tidy-check passes clang-tidy the file and header filter '$(PROJ_DIR)src/.*/', which
# matches only files in subdirectories of src/: both translation units sit directly in src/, so the CI
# tidy job checked nothing and stayed green. The same recipe with the filter widened to src/, under the
# variable name duckdb/extension-ci-tools#393 proposes for it; drop this copy once the ci-tools version
# CI pins carries that fix. make warns that it overrides the recipe. The runner passes when its filter
# selects no file, so the recipe also fails unless the runner's own report counts at least one selected
# file; a report line this pinned runner no longer prints fails the check too.
# The analysis reads the project's .clang-tidy (the nearest one above each source); the copy in
# build/tidy serves only the runner's probe call. A local run takes the binary from TIDY_BINARY when it
# names one, e.g. Homebrew LLVM's, which is not on PATH; otherwise clang-tidy comes from PATH.
TIDY_SRC_REGEX = $(PROJ_DIR)src/
tidy-check:
	mkdir -p ./build/tidy
	cmake $(GENERATOR) $(BUILD_FLAGS) $(EXT_DEBUG_FLAGS) -DDISABLE_UNITY=1 -DCLANG_TIDY=1 -S $(DUCKDB_SRCDIR) -B build/tidy
	cp duckdb/.clang-tidy build/tidy/.clang-tidy
	cd build/tidy && python3 ../../duckdb/scripts/run-clang-tidy.py '$(TIDY_SRC_REGEX)' -header-filter '$(TIDY_SRC_REGEX)' -quiet ${TIDY_THREAD_PARAMETER} ${TIDY_BINARY_PARAMETER} ${TIDY_PERFORM_CHECKS} > run-clang-tidy.log 2>&1; status=$$?; cat run-clang-tidy.log; exit $$status
	grep -Eq '^Running clang-tidy shard [0-9]+/[0-9]+ on [1-9][0-9]* of' build/tidy/run-clang-tidy.log || { echo 'tidy-check: clang-tidy selected no file under $(TIDY_SRC_REGEX)'; exit 1; }

# extension-ci-tools ships the `relassert` build (RelWithDebInfo + FORCE_ASSERT=1) but no test target
# for it, and vector_size_2 below is a build of its own. Both run through the ci-tools RUN_TEST recipe,
# as test_release does: it calls the runner DuckDB generates next to each unittest binary
# (build/<type>/test/run, DuckDB's run_tests.py), which spreads the files over worker processes and
# honours SKIP_TESTS. With CI set the runner retries a failed batch and passes if the retry does, so an
# intermittent failure under the asserts and sanitizers would pass the gate: --max-retries 0 turns that
# off. The sanitizer CI jobs run test_debug, so it keeps the caller's arguments and gets the same flag;
# test_release keeps the runner's retries. test/make/runner_args.py checks the argv each target hands
# the runner.
# Vector and chunk verification (sizes, validity, vector types) is a runtime setting since DuckDB 2.0,
# not a property of the build; the assert and debug builds switch it on with DuckDB's config. The runner
# works from the duckdb/ directory, so the config path is relative to it.
# Every target also passes unittest --require for each extension the tests `require`. Without it the
# runner reports a test whose extension did not load as skipped, not failed: it swallows the exception
# of a failed load as well, so a build that lost url_tools ran nothing and still passed, in CI too,
# which calls test_release. With --require that test fails with `require url_tools: FAILED`.
# T is assembled once for every RUN_TEST target: the guard, the target's own arguments, then the test
# selection — the caller's T, which test_relassert and test_vector_size_2 ignore. The runner keeps only
# the last --test-flags it is given, and argparse takes any prefix down to --test-f for it, so a word of
# the caller's T that starts so would drop the guard: make stops instead. The assembled T is set on the
# test targets only: a T from the environment is exported, and set globally it would reach the sub-make
# verify runs already guarded. The guard is an override, so a make command line cannot empty it.
override REQUIRE_UNITTEST_FLAGS = --require url_tools --require json
CHECKED_RUNNER_ARGS = --max-retries 0 --test-config test/configs/internal_vector_verification.json
TEST_SELECTION := $(T)
.PHONY: test_relassert test_vector_size_2
test_release test_reldebug test_debug test_relassert test_vector_size_2: override T = \
	--test-flags "$(REQUIRE_UNITTEST_FLAGS)" $(TARGET_RUNNER_ARGS) \
	$(if $(filter --test-f% "--test-f% '--test-f%,$(TEST_SELECTION)),$(error T carries its own --test-flags, which \
	would replace the unittest flags $(REQUIRE_UNITTEST_FLAGS): add the flag to REQUIRE_UNITTEST_FLAGS in the Makefile \
	instead),$(TEST_SELECTION))
test_debug test_relassert test_vector_size_2: TARGET_RUNNER_ARGS = $(CHECKED_RUNNER_ARGS)
test_relassert test_vector_size_2: TEST_SELECTION = "$(TESTS_BASE_DIRECTORY)*"
test_relassert test_vector_size_2: test_%:
	$(call RUN_TEST,$*)

# The same assert-enabled build with DuckDB's vector size cut from 2048 to 2, as DuckDB's own CI does
# ("Vector Sizes" in its Main.yml): every chunk then holds at most two rows, so the SQLLogic suite walks
# what a default-size chunk never reaches on test-sized input — a chunk boundary between rows that share
# the function's local state, the map writer growing its list child on almost every row, a
# constant or dictionary vector cut at the boundary. Its own build directory, because the vector size is
# a CMake cache variable: configured into build/relassert, it would stay there for the next plain
# `make relassert`. jemalloc is off for the reason memcheck turns it off below: on Linux DuckDB allocates
# its vectors and string heaps through it, out of reach of the ASan that FORCE_ASSERT brings, so an
# overrun at a chunk boundary would go unseen. It is on the recipe's CMake line, after the caller's
# EXT_RELEASE_FLAGS, so no flags passed to make bring jemalloc back.
.PHONY: vector_size_2
vector_size_2: ${EXTENSION_CONFIG_STEP}
	mkdir -p build/vector_size_2
	cmake $(GENERATOR) $(BUILD_FLAGS) $(EXT_RELEASE_FLAGS) $(VCPKG_MANIFEST_FLAGS) -DCMAKE_BUILD_TYPE=RelWithDebInfo -S $(DUCKDB_SRCDIR) -DFORCE_ASSERT=1 -DSTANDARD_VECTOR_SIZE=2 -DENABLE_JEMALLOC=OFF -B build/vector_size_2
	cmake --build build/vector_size_2 --config RelWithDebInfo

# The plan, WPT and property harnesses by build name, as test_% above: `make wpt_debug` runs the WPT
# corpus against build/debug. Each recipe hands its harness the paths of its own build, so a path
# exported for a by-hand run of a harness never redirects a target; the rest of the caller's
# environment (property budget, sanitizer options) passes through. The build files are prerequisites:
# a missing build stops make, naming the file, before the harness starts.
HARNESS_BUILDS = release debug relassert
HARNESS_CLI = build/%/duckdb build/%/extension/$(EXT_NAME)/$(EXT_NAME).duckdb_extension
HARNESS_CLI_ENV = URL_TOOLS_DUCKDB_BIN=$(word 1,$^) URL_TOOLS_EXTENSION=$(word 2,$^)
PLAN_TARGETS = $(addprefix plan_,$(HARNESS_BUILDS))
WPT_TARGETS = $(addprefix wpt_,$(HARNESS_BUILDS))
PROPERTY_TARGETS = $(addprefix property_,$(HARNESS_BUILDS))
.PHONY: $(PLAN_TARGETS) $(WPT_TARGETS) $(PROPERTY_TARGETS)
$(PLAN_TARGETS): plan_%: build/%/tools/plan_serializer
	URL_TOOLS_PLAN_SERIALIZER=$< uv run --frozen test/plan/run_plan_roundtrip.py
$(WPT_TARGETS): wpt_%: $(HARNESS_CLI)
	$(HARNESS_CLI_ENV) uv run --frozen test/wpt/run_wpt_corpus.py
$(PROPERTY_TARGETS): property_%: $(HARNESS_CLI)
	$(HARNESS_CLI_ENV) uv run --frozen test/property/url_tools_property.py

# The Wasm load test against a local wasm_eh build (`make wasm_eh` first, with emsdk on PATH), as the
# wasm-load-test CI job runs it against the CI artifact. Not part of verify: it needs emsdk and Node.
WASM_EH_EXTENSION = build/wasm_eh/extension/$(EXT_NAME)/$(EXT_NAME).duckdb_extension.wasm
.PHONY: wasm_load_test
wasm_load_test: $(WASM_EH_EXTENSION)
	cd test/wasm && npm ci --prefer-offline
	node test/wasm/load_test.cjs $<

# Aggregate local pre-PR gate; first, a quick check that the test targets hand the runner the arguments
# above. The legs are recipe steps rather than prerequisites because make runs
# prerequisites in an unspecified order (and in parallel under -j), while each test leg must run the
# binary the build leg before it just produced.
# The relassert leg is not redundant coverage: D_ASSERT is compiled out of `release`, so DuckDB's
# internal contracts (vector types, validity, string_t lifetimes) hold only there — a
# constant-vector violation shipped green through this gate once already. On this DuckDB line
# FORCE_ASSERT also turns on ASan and UBSan by default, so relassert is the local sanitizer leg too,
# and test_relassert switches on vector verification.
# `debug` would catch the same class at -O0 and an 8 GB build tree; relassert keeps the asserts and
# the optimizer.
# The harnesses run here, not only in CI after a push: a named-axis misbind once passed this gate green
# and only the plan round-trip catches it in seconds. The property budget is 100 examples, not the
# harness's default 300, so the gate stays seconds long; it goes on the sub-make's command line, which
# a budget given on the caller's make command line cannot override.
# (tidy-check is run separately; it needs the CI clang-tidy/compile-db setup.)
.PHONY: verify
verify:
	uv run --frozen python test/make/runner_args.py $(MAKE)
	$(MAKE) release
	$(MAKE) test
	$(MAKE) plan_release
	$(MAKE) wpt_release
	$(MAKE) property_release URL_TOOLS_PROPERTY_MAX_EXAMPLES=100
	$(MAKE) relassert
	$(MAKE) test_relassert
	$(MAKE) format-check
	$(MAKE) format-check-python

# Valgrind sees what the sanitizer builds compile around: uninitialized reads in an optimized build
# without instrumentation changing the layout. RelWithDebInfo keeps the optimizer and the frames.
# Leaks are off for the same reason as ASAN_OPTIONS=detect_leaks=0 in CI: the DuckDB runtime is
# noisy there. --error-exitcode makes any memcheck error fail the target, not just print.
# jemalloc is off: on Linux DuckDB allocates its vectors and string heaps through it, and memcheck
# tracks definedness only through the malloc it replaces, so an uninitialized read from a reused
# result buffer would pass unseen. A target-specific append, not a recursive make: it reaches the
# reldebug prerequisite without re-quoting the caller's flags, and EXT_RELEASE_FLAGS comes last on the
# CMake line, so the OFF wins. It runs unittest without the runner, so it passes the --require guard of
# the test targets above itself.
.PHONY: memcheck
memcheck: EXT_RELEASE_FLAGS += -DENABLE_JEMALLOC=OFF
memcheck: reldebug
	valgrind --tool=memcheck --track-origins=yes --leak-check=no --error-exitcode=99 \
		./build/reldebug/$(TEST_PATH) $(REQUIRE_UNITTEST_FLAGS) "$(TESTS_BASE_DIRECTORY)*"

# DuckDB's format-check only walks src/ and test/, so the Python under bench/ and scripts/ has no
# formatter behind it. Same black settings as duckdb/scripts/format.py (declared in pyproject.toml),
# so the two gates enforce one standard and never fight over the same file.
PYTHON_DIRS = bench scripts

.PHONY: format-check-python format-python
format-check-python:
	uv run --frozen black --check $(PYTHON_DIRS)

format-python:
	uv run --frozen black $(PYTHON_DIRS)
