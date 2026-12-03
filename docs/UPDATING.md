# Updating dependencies

## DuckDB version bump

url_tools is built on DuckDB's C extension API v2, through its C++ wrapper
`duckdb::cxx` (`docs/adr/0001-duckdb-c-api-v2.md`). v2 is unstable until DuckDB
declares it stable: a build pins the exact DuckDB version it was built against
(ABI `C_STRUCT_UNSTABLE` in the file footer), loads into no other version, and a
new release may change the API.

When a new DuckDB stable release comes out:

1. Bump both submodules:
   - `duckdb` → the new release tag:
     `git -C duckdb fetch --tags && git -C duckdb checkout vX.Y.Z`
   - `extension-ci-tools` → the patch branch matching that release; it can
     trail the DuckDB tag, so fall back to the newest patch branch that exists
     (DuckDB `v1.5.6` pairs with `extension-ci-tools` `v1.5.6`). A new minor
     line starts with only its freeze branch: DuckDB `v2.0.1` pairs with
     `extension-ci-tools` `v2.0-cyanoptera` until a `v2.0.x` branch appears.
     `git -C extension-ci-tools fetch && git -C extension-ci-tools checkout <branch>`
2. Update every version pin in `.github/workflows/MainDistributionPipeline.yml`.
   Both jobs (`duckdb-stable-build` and `code-quality-check`) pin three places
   each: the `uses:` ref of the reusable workflow (the ci-tools branch), and the
   `duckdb_version` (the DuckDB tag) and `ci_tools_version` (the ci-tools
   branch) inputs.
   (`Sanitizer.yml` pins no DuckDB version — it builds DuckDB from the submodule.
   `NextDuckDB.yml` needs no bump: it tracks DuckDB `main` on purpose.)
3. Pin the Python `duckdb` package to the same version in `pyproject.toml` and
   relock (`uv lock`). A built extension loads only into the exact version it
   was built for, so a bumped submodule with a stale package leaves the bench
   harness — the one tool that drives DuckDB from Python — unable to load
   `url_tools` at all. A local build of a tagged submodule takes the tag as its
   version (`OVERRIDE_GIT_DESCRIBE` in the `Makefile`); on an untagged DuckDB
   commit the build is versioned by hash and the package does not load it.
4. Pin `@duckdb/duckdb-wasm` in `test/wasm/package.json` to a build of the
   same DuckDB commit and relock (`npm install` in `test/wasm`). The
   `wasm-load-test` CI job loads the `wasm_eh` build into that engine, and
   DuckDB refuses an extension built for another version. The npm version does
   not name the DuckDB commit, and the `latest` tag can trail by a minor line:
   pin the newest build whose engine carries the tag's commit. A build carries
   it when this, run from the repository root, prints a count above zero:

   ```bash
   commit=$(git -C duckdb rev-parse --short=10 HEAD) &&
   (cd "$(mktemp -d)" && npm pack @duckdb/duckdb-wasm@<version> && tar -xzf ./*.tgz &&
     grep -c -a "$commit" package/dist/duckdb-base.wasm)
   ```

   No published build carries the commit yet — the job stays red until one
   appears. With emsdk on `PATH` (the version the Wasm job of the pinned
   extension-ci-tools sets up),
   `rm -rf build/wasm_eh && uv run make wasm_eh && uv run make wasm_load_test`
   runs the job locally. The clean build matters: the side module is relinked
   only when the extension's own archive changes, so a bump that changes only
   the `duckdb::cxx` wrapper would leave an incremental build testing the old
   module.
5. Rebuild and run the full gate: `uv run make verify`.
6. Run the property harness against the fresh build at its default budget —
   `verify` runs it at 100 examples only:
   `uv run make property_release`.
7. Run the bench harness once (`uv run --frozen python bench/run_benchmarks.py
   --sizes 100k --runs 1 --filter host --skip-missing-samples`). The correctness
   gate must pass. It checks that the new package and the new binary agree.
8. If the build breaks: the C API v2 or its wrapper changed. A red
   `NextDuckDB.yml` run usually names the change before the release. To find
   what moved, diff `duckdb/tools/cpp/duckdb_cpp.hpp` and
   `duckdb/src/include/duckdb_extension_v2.h` between the old and new tag, and
   read DuckDB's [release notes](https://github.com/duckdb/duckdb/releases).
9. After a minor-version bump, re-check the rules in `CLAUDE.md` that lean on
   DuckDB's behaviour rather than on the API's types (the bind passes, function
   flags, vector verification in the assert legs, the test runner's working
   directory): a minor release can move that code with every gate green. Find
   in the new `duckdb/` the code each rule rests on and confirm its reason still
   holds.
10. Commit the submodule bumps, the workflow edits, the `pyproject.toml` /
    `uv.lock` pin and the `test/wasm` pin and lockfile together, then push and
    confirm the distribution pipeline is green. Check also that its test step
    still runs `make test_release`: the log shows the runner called with
    `--test-flags` carrying `REQUIRE_UNITTEST_FLAGS` from the `Makefile`. Once the DuckDB tree
    has `scripts/ci/run_extension_autoload_tests.py`, extension-ci-tools may
    test through its test bundle instead (`supports_test_bundle` in
    `scripts/ci_phase.py`), which never calls `make test_release`, so the
    `Makefile` guard that fails a test whose extension did not load stops
    applying in CI.

## Vendored dependencies (third_party/)

`third_party/` is never edited by hand. Updates replace whole files with a
fresh upstream release and sync `docs/THIRD_PARTY_NOTICES.md`.

### ada (URL parser)

1. Download the amalgamated build (`singleheader.zip`) attached to the target
   release at https://github.com/ada-url/ada/releases.
2. Replace `third_party/ada/ada.h` and `third_party/ada/ada.cpp` with the new
   files. The amalgamation also ships `ada_c.h`, which this repo does not use.
3. Update the ada version in `docs/THIRD_PARTY_NOTICES.md`.
4. Refresh the pinned WPT URL corpus in the same commit (re-fetch
   `url/resources/urltestdata.json`, update the commit in
   `docs/THIRD_PARTY_NOTICES.md`). `verify` runs the WPT runner, and a new ada
   may legitimately turn allowlisted cases green: the runner fails until the
   stale `KNOWN_ADA_DEVIATIONS` entries are deleted (see `test/README.md`). A
   refreshed corpus also changes how many cases each check compares: the runner
   fails until the counts pinned in its `CHECKS` match the new corpus.
5. Run `uv run make verify`, then the property harness at its default budget
   (see above). ada parses arbitrary untrusted input, so also confirm the
   Sanitizer CI run on the push is green — it exercises the parser under
   ASan + UBSan.

### Public Suffix List (url_domain)

The list is a data dependency, not code: it is pinned to an upstream commit and
compiled into the binary, so `url_domain` answers the same for a given build no
matter when or where it runs. It is never fetched at build or at run time.

1. Pick the commit to pin (the list changes most days; a refresh is a deliberate
   act, like the WPT corpus). Download that exact revision — from the
   `publicsuffix/list` repository, or from
   https://publicsuffix.org/list/public_suffix_list.dat, which serves the tip:

   ```shell
   curl -o third_party/psl/public_suffix_list.dat \
     https://raw.githubusercontent.com/publicsuffix/list/<commit>/public_suffix_list.dat
   ```
2. Regenerate the compiled rule table (the only file in `third_party/` that is
   produced rather than downloaded; the extension links it, never the `.dat`):

   ```shell
   uv run scripts/generate_psl.py
   ```
3. Update the pinned commit and its date in `docs/THIRD_PARTY_NOTICES.md`.
4. Run `uv run make verify` and the property harness (see above). Registrable
   domains move with the list: a suffix added upstream (a new eTLD, a new entry
   in the PRIVATE section) legitimately changes `url_domain` for hosts under it,
   so a SQLLogic case failing after a refresh is a decision to make, not
   automatically a bug — check the rule in the new `.dat` before touching the
   test.
5. Commit the `.dat`, the regenerated table and the notices together: they are
   one snapshot, and a build from a mixed pair is not reproducible.

### ankerl unordered_dense

1. Take `include/ankerl/unordered_dense.h` (and `stl.h`, if still present) from
   the target release at https://github.com/martinus/unordered_dense/releases.
2. Replace the files under `third_party/ankerl/`.
3. Update the version in `docs/THIRD_PARTY_NOTICES.md`.
4. Run `uv run make verify`.
