# The SQLLogic test targets hand their files to the runner DuckDB generates at build/<type>/test/run, and
# the runner retries a failed batch when CI is set and passes if the retry does. The assert and sanitizer
# targets (test_relassert in verify, test_debug and test_vector_size_2 in CI) must turn that off so an
# intermittent failure fails the run, and run with vector verification; test_release keeps the runner's
# default. Every target makes unittest fail, not skip, a test whose extension did not load (--require);
# test_debug, test_release and test_reldebug keep a caller's T after those arguments. This runs each
# target through the real make recipe in a scratch directory whose build/<type>/test/run is
# recording_runner.py, so a ci-tools change to RUN_TEST or T that drops an argument fails here.
# Usage: runner_args.py [make command], `verify` passes $(MAKE).

from json import loads
from os import environ
from pathlib import Path
from subprocess import run
from sys import argv
from tempfile import TemporaryDirectory

REPO_ROOT = Path(__file__).resolve().parents[2]
RUNNER = Path(__file__).resolve().parent / "recording_runner.py"
PREFIX = "runner-args:"
NO_RETRIES = ["--max-retries", "0"]
REQUIRE = ["--test-flags", "--require url_tools --require json"]
VECTOR_CONFIG = ["--test-config", "test/configs/internal_vector_verification.json"]

# (make arguments, build directory the runner is taken from, runner arguments after the --require guard
# every target passes first)
CASES = [
    (["test_debug"], "debug", [*NO_RETRIES, *VECTOR_CONFIG, "test/*"]),
    (
        ["test_debug", "T=test/sql/query_params.test"],
        "debug",
        [*NO_RETRIES, *VECTOR_CONFIG, "test/sql/query_params.test"],
    ),
    (["test_relassert"], "relassert", [*NO_RETRIES, *VECTOR_CONFIG, "test/*"]),
    (["test_relassert", "T=test/sql/query_params.test"], "relassert", [*NO_RETRIES, *VECTOR_CONFIG, "test/*"]),
    (["test_vector_size_2"], "vector_size_2", [*NO_RETRIES, *VECTOR_CONFIG, "test/*"]),
    (["test_release"], "release", ["test/*"]),
    (["test_release", "T=test/sql/query_params.test"], "release", ["test/sql/query_params.test"]),
    (["test"], "release", ["test/*"]),
    (["test_reldebug"], "reldebug", ["test/*"]),
]
# A caller's T with its own --test-flags would replace the guard in the runner, so make must refuse it.
# argparse takes the prefix --test-f for --test-flags as well.
REFUSED = ["test_release", 'T=--test-f "--emit-on-skip" test/*']


def main():
    make = argv[1] if len(argv) > 1 else "make"
    # Only PATH and CI: the caller's make overrides (MAKEFLAGS, SKIP_TESTS, T) must not reach the probe.
    env = {"PATH": environ["PATH"], "CI": "true"}
    with TemporaryDirectory() as scratch:
        root = Path(scratch)
        # The Makefile includes ci-tools and reads the duckdb submodule by relative path.
        for name in ["duckdb", "extension-ci-tools"]:
            (root / name).symlink_to(REPO_ROOT / name)
        for build in {build for _, build, _ in CASES}:
            (root / "build" / build / "test").mkdir(parents=True)
            (root / "build" / build / "test" / "run").symlink_to(RUNNER)

        def run_make(make_args):
            return run(
                [make, "--no-print-directory", "-f", str(REPO_ROOT / "Makefile"), *make_args],
                cwd=root,
                env=env,
                capture_output=True,
                text=True,
            )

        for make_args, build, tail in CASES:
            result = run_make(make_args)
            if result.returncode != 0:
                raise SystemExit(f"{make_args}: make exited {result.returncode}:\n{result.stderr.strip()}")
            recorded = [line[len(PREFIX) :] for line in result.stdout.splitlines() if line.startswith(PREFIX)]
            if len(recorded) != 1:
                raise SystemExit(f"{make_args}: expected one runner call, got {len(recorded)}:\n{result.stdout}")
            runner, *arguments = loads(recorded[0])
            if runner != f"./build/{build}/test/run":
                raise SystemExit(f"{make_args}: runner called as {runner}, expected ./build/{build}/test/run")
            expected = [*REQUIRE, *tail]
            if arguments != expected:
                raise SystemExit(f"{make_args}: runner got {arguments}, expected {expected}")
        result = run_make(REFUSED)
        if result.returncode == 0 or "T carries its own --test-flags" not in result.stderr:
            raise SystemExit(f"{REFUSED}: make did not refuse a T with its own --test-flags:\n{result.stdout}")
    print(f"runner arguments: {len(CASES)} calls checked, a T with its own --test-flags refused")


if __name__ == "__main__":
    main()
