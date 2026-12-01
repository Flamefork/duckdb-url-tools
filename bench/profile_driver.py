import argparse
import contextlib
import stat
from collections.abc import Iterator
from pathlib import Path
from typing import TextIO

from config import OPERATIONS
from config import SIZES
from generate_data import ensure_data
from run_benchmarks import build_predates_input
from run_benchmarks import connect
from run_benchmarks import operation_targets
from run_benchmarks import prepare_case


def positive_int(value: str) -> int:
    try:
        parsed = int(value)
    except ValueError:
        raise argparse.ArgumentTypeError(f"expected integer, got {value!r}") from None
    if parsed < 1:
        raise argparse.ArgumentTypeError(f"expected positive integer, got {parsed}")
    return parsed


def perf_fifo(value: str) -> Path:
    path = Path(value)
    try:
        mode = path.stat().st_mode
    except OSError as error:
        raise argparse.ArgumentTypeError(f"{path}: {error.strerror}") from None
    if not stat.S_ISFIFO(mode):
        raise argparse.ArgumentTypeError(f"{path}: expected a FIFO")
    return path


def resolve_case(filter_text: str) -> tuple[str, str]:
    operation, separator, size = filter_text.partition("/")
    if not separator or operation not in OPERATIONS or size not in SIZES:
        raise ValueError(
            f"filter is <operation>/<size>, got {filter_text!r}; "
            f"operations: {', '.join(OPERATIONS)}; sizes: {', '.join(SIZES)}"
        )
    return operation, size


def perf_command(control: TextIO, acks: TextIO, command: str) -> None:
    control.write(f"{command}\n")
    control.flush()
    # perf answers "ack\n" followed by a NUL, so the previous answer's NUL starts the next line.
    reply = acks.readline().strip("\x00\n")
    if reply != "ack":
        raise RuntimeError(f"perf answered {command!r} with {reply!r} instead of 'ack'")


# Counts or records perf events only inside the block, through the fifos of perf stat/record --control.
@contextlib.contextmanager
def perf_counting(control_fifo: Path, ack_fifo: Path) -> Iterator[None]:
    with open(control_fifo, "w") as control, open(ack_fifo) as acks:
        perf_command(control, acks, "enable")
        yield
        perf_command(control, acks, "disable")


# Prepares the case on the build as run_benchmarks.py does, then runs its timed SQL `iterations` times inside
# `around_loop`.
def run_case_loop(
    extension_path: Path,
    operation: str,
    size: str,
    iterations: int,
    threads: int,
    around_loop: contextlib.AbstractContextManager,
) -> None:
    spec = OPERATIONS[operation]
    builds = {"url_tools": extension_path}
    with connect("url_tools", builds) as con:
        expr = operation_targets(spec, builds, lambda label: build_predates_input(label, con))["url_tools"]
        ensure_data({spec["input"]}, [size])
        timed_sql = prepare_case(con, expr, spec, size, threads)
        with around_loop:
            for _ in range(iterations):
                con.execute(timed_sql)


def main() -> None:
    parser = argparse.ArgumentParser(description="Run one url_tools benchmark case in a tight loop for perf")
    parser.add_argument("extension_path", type=Path, help="the url_tools build to run the case on")
    parser.add_argument("filter", help="the case as <operation>/<size>, the operation and size of a result row")
    parser.add_argument("iterations", type=positive_int)
    parser.add_argument("threads", type=positive_int, help="SET threads, the thread count of a result row")
    parser.add_argument(
        "--perf-control",
        nargs=2,
        type=perf_fifo,
        metavar=("CTL", "ACK"),
        help="Fifos of `perf stat` or `perf record` with `--delay=-1 --control fifo:CTL,ACK`: count or record events "
        "only on the timed loop, without startup, case preparation and warm-up",
    )
    args = parser.parse_args()

    around_loop = perf_counting(*args.perf_control) if args.perf_control is not None else contextlib.nullcontext()
    try:
        operation, size = resolve_case(args.filter)
    except ValueError as error:
        parser.exit(2, f"Error: {error}\n")
    run_case_loop(args.extension_path, operation, size, args.iterations, args.threads, around_loop)


if __name__ == "__main__":
    main()
