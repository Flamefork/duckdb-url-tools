import argparse
import json
import time
from collections import deque
from collections.abc import Callable
from functools import cache
from pathlib import Path
from statistics import median
from typing import TypedDict

import duckdb

from config import DEFAULT_RUNS
from config import DEFAULT_SIZES
from config import DEFAULT_THREADS
from config import OPERATIONS
from config import OperationSpec
from config import RESULTS_DIR
from config import SCHEMA_VERSION
from config import SIZES
from config import TARGETS
from config import URL_TOOLS_EXTENSION_PATH
from environment import collect_environment
from generate_data import DATASETS
from generate_data import data_path
from generate_data import ensure_data


def bootstrap_extensions(target_labels: set[str]) -> None:
    extension_targets = {
        extension: label for label in sorted(target_labels) for extension in TARGETS[label]["extensions"]
    }
    if not extension_targets:
        return

    # Install dependencies up front so the per-case connections can load them offline.
    with duckdb.connect() as con:
        for extension, label in extension_targets.items():
            try:
                con.execute(f"INSTALL {extension} FROM community")
            except duckdb.Error as error:
                hint = ""
                if label == "netquack" and extension == "netquack":
                    hint = " (first netquack install needs network; use --skip-netquack to bench without it)"
                raise RuntimeError(
                    f"failed to install extension {extension!r} for target {label!r}{hint}: {error}"
                ) from error


# The tree's own build keeps the label `url_tools`, so its rows stay comparable with every stored
# result; each extra build of the extension is one more url_tools target, `url_tools@<label>`.
def url_tools_builds(extra_targets: list[str]) -> dict[str, Path]:
    builds = {"url_tools": URL_TOOLS_EXTENSION_PATH}
    for argument in extra_targets:
        label, separator, path = argument.partition("=")
        if not separator or not label or not path:
            raise SystemExit(f"--target takes LABEL=PATH, got {argument!r}")
        target_label = f"url_tools@{label}"
        if target_label in builds:
            raise SystemExit(f"--target label {label!r} is given twice")
        builds[target_label] = Path(path)
    for target_label, path in builds.items():
        if not path.exists():
            hint = "run `uv run make release` first" if target_label == "url_tools" else "check --target"
            raise SystemExit(f"{path} not found for target {target_label!r}; {hint}")
    return builds


def stack_of(target_label: str) -> str:
    return target_label.partition("@")[0]


def connect(target_label: str, builds: dict[str, Path]) -> duckdb.DuckDBPyConnection:
    target = TARGETS[stack_of(target_label)]
    con = duckdb.connect(config={"allow_unsigned_extensions": "true"})
    for extension in target["extensions"]:
        con.execute(f"LOAD {extension}")
    if target["load_url_tools"]:
        con.load_extension(str(builds[target_label]))
    return con


def build_predates_input(label: str, con: duckdb.DuckDBPyConnection) -> bool:
    has_input = con.execute("""
        SELECT bool_or(list_contains(parameters, 'input'))
        FROM duckdb_functions()
        WHERE function_name = 'query_params' AND function_type = 'scalar'
        """).fetchone()[0]
    if has_input is None:
        raise RuntimeError(f"{label} has no query_params signature")
    if not has_input:
        print(f"{label} predates the input parameter; using its original query functions")
    return not has_input


def operation_targets(
    spec: OperationSpec, builds: dict[str, Path], before_input: Callable[[str], bool]
) -> dict[str, str]:
    targets = dict(spec["targets"])
    if "url_tools" in targets:
        for label in builds:
            if "url_tools_before" in spec and before_input(label):
                targets[label] = spec["url_tools_before"]
            else:
                targets[label] = spec["targets"]["url_tools"]
    return targets


def operation_sql(expr: str) -> str:
    return f"SELECT {expr} AS r FROM _bench_in"


def gate_rows_sql(column: str, values: list[str]) -> str:
    rows = ", ".join("('" + value.replace("'", "''") + "')" for value in values)
    return f"CREATE OR REPLACE TEMP TABLE _bench_in AS SELECT * FROM (VALUES {rows}) v({column})"


# Correctness gate: before anything is timed, every target of every operation
# about to be timed must agree on the curated rows where the contracts overlap
# exactly. A silent semantic divergence would otherwise turn the throughput
# comparison into a comparison of different work.
def run_gate(
    operations: dict[str, OperationSpec],
    plan: dict[str, dict[str, str]],
    target_labels: set[str],
    builds: dict[str, Path],
) -> None:
    for operation, spec in operations.items():
        targets = plan[operation]
        if len(targets) < 2:
            continue
        dataset = DATASETS[spec["input"]]
        gate_values = dataset["gate_rows"] + spec.get("extra_gate_urls", [])
        gate_sql = gate_rows_sql(dataset["column"], gate_values)
        outputs = {}
        for label, expr in targets.items():
            con = connect(label, builds)
            con.execute(gate_sql)
            outputs[label] = con.execute(operation_sql(expr)).fetchall()
            con.close()
        reference_label = next(iter(outputs))
        for label, values in outputs.items():
            if values != outputs[reference_label]:
                raise RuntimeError(
                    f"correctness gate failed for {operation}: "
                    f"{reference_label}={outputs[reference_label]!r} vs {label}={values!r}"
                )
    print(f"correctness gate passed ({', '.join(sorted(target_labels))})")


# One row of the result file.
class ResultRow(TypedDict):
    min_ms: float
    median_ms: float
    runs: int
    row_count: int
    operation: str
    target: str
    size: str
    threads: int


# The case's input and one unrecorded run of the timed SQL belong on the connection that will run the timed loop.
def prepare_case(con: duckdb.DuckDBPyConnection, expr: str, spec: OperationSpec, size: str, threads: int) -> str:
    dataset = spec["input"]
    column = DATASETS[dataset]["column"]
    path = data_path(dataset, size)
    con.execute(f"SET threads = {threads}")
    con.execute(f"CREATE OR REPLACE TEMP TABLE _bench_in AS SELECT {column} FROM read_parquet('{path}')")
    timed_sql = "CREATE OR REPLACE TEMP TABLE _bench_out AS " + operation_sql(expr)
    con.execute(timed_sql)
    return timed_sql


# Why the targets take turns is in bench/README.md. Shifting the order each round puts every target in every
# position once there are at least as many rounds as targets. Returns each target's timings in milliseconds.
def run_case(
    targets: dict[str, str], builds: dict[str, Path], spec: OperationSpec, size: str, threads: int, runs: int
) -> dict[str, list[float]]:
    target_runs = []
    for target_label, expr in targets.items():
        con = connect(target_label, builds)
        timed_sql = prepare_case(con, expr, spec, size, threads)
        target_runs.append((target_label, con, timed_sql, []))
    turns = deque(target_runs)
    for _ in range(runs):
        for _, con, timed_sql, times_ms in turns:
            start = time.perf_counter()
            con.execute(timed_sql)
            times_ms.append((time.perf_counter() - start) * 1000)
        turns.rotate(-1)
    for _, con, _, _ in target_runs:
        con.close()
    return {target_label: times_ms for target_label, _, _, times_ms in target_runs}


# A target's timing and its ratio to the tree's build; '-' where either timing is missing.
def ms_and_ratio(ms: float | None, url_tools_ms: float | None) -> tuple[str, str]:
    if ms is None:
        return "-", "-"
    return f"{ms:.1f}", f"{ms / url_tools_ms:.2f}" if url_tools_ms is not None else "-"


def print_summary(results: list[ResultRow]) -> None:
    by_case: dict[tuple, dict[str, float]] = {}
    for row in results:
        by_case.setdefault((row["operation"], row["size"], row["threads"]), {})[row["target"]] = row["min_ms"]
    header = f"{'operation':<20} {'size':>5} {'thr':>3} {'url_tools':>10} {'netquack':>10} {'nq/ut':>6} {'native':>10} {'nat/ut':>7}"
    print()
    print(header)
    print("-" * len(header))
    for (operation, size, threads), timings in by_case.items():
        url_tools_ms = timings.get("url_tools")
        url_tools_cell = f"{url_tools_ms:.1f}" if url_tools_ms is not None else "-"
        netquack_ms, netquack_ratio = ms_and_ratio(timings.get("netquack"), url_tools_ms)
        native_ms, native_ratio = ms_and_ratio(timings.get("native"), url_tools_ms)
        print(
            f"{operation:<20} {size:>5} {threads:>3} {url_tools_cell:>10} "
            f"{netquack_ms:>10} {netquack_ratio:>6} {native_ms:>10} {native_ratio:>7}"
        )
    print("\nratios are target_ms / url_tools_ms: above 1.00 means url_tools is faster")

    builds = sorted({label for timings in by_case.values() for label in timings if "@" in label})
    if not builds:
        return
    header = f"{'operation':<20} {'size':>5} {'thr':>3} {'url_tools':>10}" + "".join(
        f" {label.partition('@')[2][:12]:>12} {'/ut':>6}" for label in builds
    )
    print()
    print(header)
    print("-" * len(header))
    for (operation, size, threads), timings in by_case.items():
        url_tools_ms = timings.get("url_tools")
        if url_tools_ms is None:
            continue
        cells = "".join(
            f" {ms:>12} {ratio:>6}"
            for ms, ratio in (ms_and_ratio(timings.get(label), url_tools_ms) for label in builds)
        )
        print(f"{operation:<20} {size:>5} {threads:>3} {url_tools_ms:>10.1f}{cells}")
    print("\nbuild ratios are build_ms / url_tools_ms of the tree's build: above 1.00 means the tree's build is faster")


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument(
        "--filter",
        default="",
        help="only run operations whose name contains this substring",
    )
    parser.add_argument("--runs", type=int, default=DEFAULT_RUNS)
    parser.add_argument("--sizes", default=",".join(DEFAULT_SIZES))
    parser.add_argument("--threads", default=",".join(str(t) for t in DEFAULT_THREADS))
    parser.add_argument("--skip-netquack", action="store_true")
    parser.add_argument(
        "--skip-missing-samples",
        action="store_true",
        help="skip selected operations whose supplied sample is missing at any requested size",
    )
    parser.add_argument("--output", type=Path, default=RESULTS_DIR / "latest.json")
    parser.add_argument(
        "--target",
        action="append",
        default=[],
        metavar="LABEL=PATH",
        help="also time the url_tools build at PATH as target url_tools@LABEL; repeatable",
    )
    args = parser.parse_args()

    sizes = args.sizes.split(",")
    for size in sizes:
        if size not in SIZES:
            raise SystemExit(f"unknown size {size!r}; known: {', '.join(SIZES)}")
    thread_modes = [int(t) for t in args.threads.split(",")]
    operations = {
        name: spec for name, spec in OPERATIONS.items() if args.filter in name and not spec.get("profile_only", False)
    }
    if args.skip_missing_samples:
        missing_samples = {
            dataset
            for dataset, spec in DATASETS.items()
            if spec["generate"] is None and any(not data_path(dataset, size).is_file() for size in sizes)
        }
        skipped_operations = [name for name, spec in operations.items() if spec["input"] in missing_samples]
        if skipped_operations:
            for name in skipped_operations:
                del operations[name]
            print(
                f"skipping operations with missing samples: {', '.join(skipped_operations)} "
                "(bench/README.md, Event URL samples)"
            )
    if not operations:
        raise SystemExit(f"no operations match filter {args.filter!r}")

    builds = url_tools_builds(args.target)
    skipped = {"netquack"} if args.skip_netquack else set()
    bootstrap_extensions({label for spec in operations.values() for label in spec["targets"]} - skipped)

    @cache
    def before_input(label: str) -> bool:
        with connect(label, builds) as con:
            return build_predates_input(label, con)

    plan = {
        operation: {
            label: expr for label, expr in operation_targets(spec, builds, before_input).items() if label not in skipped
        }
        for operation, spec in operations.items()
    }
    target_labels = {label for targets in plan.values() for label in targets}

    ensure_data({spec["input"] for spec in operations.values()}, sizes)
    run_gate(operations, plan, target_labels, builds)

    results = []
    for operation, spec in operations.items():
        for size in sizes:
            for threads in thread_modes:
                timings = run_case(plan[operation], builds, spec, size, threads, args.runs)
                for target_label, times_ms in timings.items():
                    row = ResultRow(
                        min_ms=round(min(times_ms), 3),
                        median_ms=round(median(times_ms), 3),
                        runs=args.runs,
                        row_count=SIZES[size],
                        operation=operation,
                        target=target_label,
                        size=size,
                        threads=threads,
                    )
                    results.append(row)
                    print(
                        f"{operation}/{target_label}/{size}/t{threads}: "
                        f"min {row['min_ms']} ms, median {row['median_ms']} ms"
                    )

    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(
        json.dumps(
            {
                "schema_version": SCHEMA_VERSION,
                "environment": collect_environment(),
                "results": results,
            },
            indent=2,
            ensure_ascii=False,
        )
        + "\n"
    )
    print(f"\nwrote {args.output}")
    print_summary(results)


if __name__ == "__main__":
    main()
