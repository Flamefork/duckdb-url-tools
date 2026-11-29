PROJ_DIR := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))

# Configuration of extension
EXT_NAME=url_tools
EXT_CONFIG=${PROJ_DIR}extension_config.cmake

# Default to the Ninja generator locally (faster configure + incremental rebuilds). CI already
# sets GEN=ninja in its environment, so ?= leaves CI untouched and only changes the local default.
GEN ?= ninja

# Include the Makefile from extension-ci-tools
include extension-ci-tools/makefiles/duckdb_extension.Makefile

# extension-ci-tools ships the `relassert` build (RelWithDebInfo + FORCE_ASSERT=1) but no runner
# for its unittest binary, and vector_size_2 below is a build of its own; mirror test_release_internal
# against each build directory.
.PHONY: test_relassert test_vector_size_2
test_relassert test_vector_size_2: test_%:
	./build/$*/$(TEST_PATH) "$(TESTS_BASE_DIRECTORY)*"

# The same assert-enabled build with DuckDB's vector size cut from 2048 to 2, as DuckDB's own CI does
# ("Vector Sizes" in its Main.yml): every chunk then holds at most two rows, so the SQLLogic suite walks
# what a default-size chunk never reaches on test-sized input — a chunk boundary between rows that share
# the function's local state, the map writer's ListVector::Reserve growing on almost every row, a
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

# Aggregate local pre-PR gate. The legs are recipe steps rather than prerequisites because make runs
# prerequisites in an unspecified order (and in parallel under -j), while each test leg must run the
# binary the build leg before it just produced.
# The relassert leg is not redundant coverage: D_ASSERT is compiled out of `release`, so DuckDB's
# internal contracts (vector types, validity, string_t lifetimes) hold only there — a
# constant-vector violation shipped green through this gate once already. On this DuckDB line
# FORCE_ASSERT also turns on ASan and UBSan by default, so relassert is the local sanitizer leg too.
# `debug` would catch the same class at -O0 and an 8 GB build tree; relassert keeps the asserts and
# the optimizer.
# The harnesses run here, not only in CI after a push: a named-axis misbind once passed this gate green
# and only the plan round-trip catches it in seconds. The property budget is 100 examples, not the
# harness's default 300, so the gate stays seconds long; it goes on the sub-make's command line, which
# a budget given on the caller's make command line cannot override.
# (tidy-check is run separately; it needs the CI clang-tidy/compile-db setup.)
.PHONY: verify
verify:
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
# CMake line, so the OFF wins.
.PHONY: memcheck
memcheck: EXT_RELEASE_FLAGS += -DENABLE_JEMALLOC=OFF
memcheck: reldebug
	valgrind --tool=memcheck --track-origins=yes --leak-check=no --error-exitcode=99 \
		./build/reldebug/$(TEST_PATH) "$(TESTS_BASE_DIRECTORY)*"

# DuckDB's format-check only walks src/ and test/, so the Python under bench/ and scripts/ has no
# formatter behind it. Same black settings as duckdb/scripts/format.py (declared in pyproject.toml),
# so the two gates enforce one standard and never fight over the same file.
PYTHON_DIRS = bench scripts

.PHONY: format-check-python format-python
format-check-python:
	uv run --frozen black --check $(PYTHON_DIRS)

format-python:
	uv run --frozen black $(PYTHON_DIRS)
