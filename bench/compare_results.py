import argparse
import json
import sys
from pathlib import Path

from config import DEFAULT_MIN_EFFECT_MS
from config import DEFAULT_TOLERANCE_PCT
from config import RESULTS_DIR

CaseKey = tuple[str, str, str, int]
SELF_TARGET = "url_tools@self"


# The comparison reads one timing per case: its best run.
def load_results(path: Path) -> dict[CaseKey, float]:
    payload = json.loads(path.read_text())
    return {(row["operation"], row["target"], row["size"], row["threads"]): row["min_ms"] for row in payload["results"]}


def case_label(key: CaseKey) -> str:
    return "/".join(str(part) for part in key)


def delta_pct(base_ms: float, new_ms: float) -> float:
    return (new_ms - base_ms) / base_ms * 100 if base_ms else 0.0


# Both directions are judged on the delta that is printed, relative to the reference timing.
def classify(base_ms: float, new_ms: float, args: argparse.Namespace) -> tuple[float, int]:
    delta = delta_pct(base_ms, new_ms)
    if delta > args.tolerance_pct and new_ms - base_ms > args.min_effect_ms:
        return delta, 1
    if delta < -args.tolerance_pct and base_ms - new_ms > args.min_effect_ms:
        return delta, -1
    return delta, 0


# The gate compares builds timed in one run: the tree's build (`url_tools`) against the build of a
# commit (`url_tools@<commit>`), on the same machine under the same load. Only single-threaded rows
# gate: multi-threaded timings swing 18-36% run to run for the same binary on a machine that is not
# idle (measured over five back-to-back runs), so they stay visible for context. `url_tools@self`, a
# second copy of the tree's build, shows how much of a delta is this run's noise.
def gate_in_run(results: dict[CaseKey, float], args: argparse.Namespace) -> int:
    builds = sorted({key[1] for key in results if key[1].startswith("url_tools@") and key[1] != SELF_TARGET})
    if len(builds) != 1:
        found = ", ".join(builds) or "none"
        print(
            f"the gate needs exactly one commit build (url_tools@<commit>) in the run, found: {found}", file=sys.stderr
        )
        return 1
    (commit_target,) = builds
    gating = sorted(
        (operation, size)
        for operation, target, size, threads in results
        if target == "url_tools" and threads == 1 and (operation, commit_target, size, 1) in results
    )
    if not gating:
        print(f"no single-threaded url_tools case is shared by url_tools and {commit_target}", file=sys.stderr)
        return 1

    regressions = []
    header = f"{'case':<32} {'commit_ms':>9} {'tree_ms':>9} {'delta':>8} {'self':>7}"
    print(f"\ntree build (url_tools) against {commit_target}, single-threaded")
    print(header)
    print("-" * len(header))
    for operation, size in gating:
        commit_ms = results[(operation, commit_target, size, 1)]
        tree_ms = results[(operation, "url_tools", size, 1)]
        self_ms = results.get((operation, SELF_TARGET, size, 1))
        self_cell = f"{delta_pct(tree_ms, self_ms):>+6.1f}%" if self_ms is not None else f"{'-':>7}"
        label = f"{operation}/{size}/t1"
        delta, direction = classify(commit_ms, tree_ms, args)
        if direction > 0:
            regressions.append(label)
        marker = {1: " REGRESSION", -1: " improved", 0: ""}[direction]
        print(f"{label:<32} {commit_ms:>9.1f} {tree_ms:>9.1f} {delta:>+7.1f}% {self_cell}{marker}")
    print(
        "\nself is url_tools@self against url_tools, '-' without that target: a delta no larger than it in "
        "magnitude is this run's noise; it never affects the exit code"
    )

    if regressions:
        print(f"\n{len(regressions)} single-threaded url_tools regression(s) beyond {args.tolerance_pct}%:")
        for label in regressions:
            print(f"  {label}")
        return 1
    print(f"\nno single-threaded url_tools regressions beyond {args.tolerance_pct}%")
    return 0


# A stored baseline is a point in history taken under other load, often on another machine: its
# deltas are printed for orientation and never decide the exit code.
def print_against_baseline(
    baseline: dict[CaseKey, float], latest: dict[CaseKey, float], args: argparse.Namespace
) -> int:
    shared = sorted(set(baseline) & set(latest))
    if not shared:
        print("no shared cases between baseline and latest", file=sys.stderr)
        return 1
    for key in sorted(set(baseline) - set(latest)):
        print(f"note: {case_label(key)} is in baseline only")
    for key in sorted(set(latest) - set(baseline)):
        print(f"note: {case_label(key)} is in latest only (no baseline)")

    header = f"{'case':<48} {'base_ms':>9} {'latest_ms':>9} {'delta':>8}"
    print()
    print(header)
    print("-" * len(header))
    for key in shared:
        base_ms, latest_ms = baseline[key], latest[key]
        delta, direction = classify(base_ms, latest_ms, args)
        marker = {1: " slower", -1: " faster", 0: ""}[direction]
        print(f"{case_label(key):<48} {base_ms:>9.1f} {latest_ms:>9.1f} {delta:>+7.1f}%{marker}")
    print("\nthe baseline is history, not a gate: confirm a delta by timing both builds in one run")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Gate a run on its builds: the tree's url_tools build against one commit build timed in the "
        "same run. With --baseline, print the run's deltas against a stored result instead; those never gate."
    )
    parser.add_argument("--latest", type=Path, default=RESULTS_DIR / "latest.json")
    parser.add_argument("--baseline", type=Path, help="print deltas against this stored result, e.g. baseline.json")
    parser.add_argument("--tolerance-pct", type=float, default=DEFAULT_TOLERANCE_PCT)
    parser.add_argument("--min-effect-ms", type=float, default=DEFAULT_MIN_EFFECT_MS)
    args = parser.parse_args()

    latest = load_results(args.latest)
    if args.baseline:
        return print_against_baseline(load_results(args.baseline), latest, args)
    return gate_in_run(latest, args)


if __name__ == "__main__":
    raise SystemExit(main())
