#!/usr/bin/env python3
"""Performance regression gate that compares commits, not stored times.

Runs the benchmark program of this commit and those of one or more earlier
commits in alternating rounds on the same machine, and fails when a benchmark
of this commit takes more than --threshold times as long as in any of them.
A machine that is slower than it was last month slows all of them alike, so it
neither fakes a regression nor hides one.

    scripts/bench_compare.py --current new/lci_benchmarks \\
        --against previous=old/lci_benchmarks --against v0.10.6=rel/lci_benchmarks \\
        --stored tests/benchmarks/baseline/linux-x64.json --out results/

What is judged is the median over the rounds of (this commit / earlier commit),
taken within each round: a machine that changes its speed between two rounds
does not change the ratio within one.

On a shared machine the same program differs by up to a factor of 3 within a
round, and among many benchmarks one median passes the limit by chance now and
then. So benchmarks beyond the limit are measured once more, alone, in as many
new rounds, and only those beyond it both times fail the gate.

Compare with the previous commit, to see which change was slow, and with the
last release, since many small slowdowns pass the first comparison one by one.

The stored times are only reported. Their names count: a benchmark that is
missing here or there fails the gate, so none can disappear unseen.

Exit codes: 0 ok, 1 regression/mismatch, 2 usage or missing input.
"""

import argparse
import os
import re
import statistics
import subprocess
import sys

import bench_gate
from bench_gate import fail

# Measured on the shared 12-core runner at loads of 3.7 to 6.2: the medians of
# unchanged code stayed within 1.35x. Higher loads are not measured.
DEFAULT_MAX_LOAD = 6.0


def judge(rounds: list[dict], current: str, reference: str) -> dict:
    """Benchmark name -> the ratios current/reference, one for each round.

    rounds: for each round {program name: {benchmark name: ns}}. Benchmarks the
    reference doesn't have yet are left out.
    """
    names = set(rounds[0][current]) & set(rounds[0][reference])
    return {
        n: [r[current][n] / r[reference][n] if r[reference][n] > 0 else float("inf")
            for r in rounds]
        for n in sorted(names)
    }


def regressions(ratios: dict, threshold: float) -> dict:
    medians = {n: statistics.median(v) for n, v in ratios.items()}
    return {n: m for n, m in medians.items() if m > threshold}


def order_of(programs: list[str], round_no: int) -> list[str]:
    """Each program runs first, last and in between equally often."""
    k = round_no % len(programs)
    return programs[k:] + programs[:k]


def run_once(name: str, path: str, args, round_no: int, only: str) -> dict:
    out = os.path.join(args.out, f"{name}-{round_no}.json")
    if os.path.exists(out):
        os.remove(out)  # an earlier run's result must not pass for this one's
    cmd = [path, f"--benchmark_filter={only}",
           f"--benchmark_min_time={args.min_time}",
           f"--benchmark_out={out}", "--benchmark_out_format=json"]
    p = subprocess.run(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
                       text=True)
    if p.returncode != 0:
        fail(f"round {round_no}: {name} ended with {p.returncode}:\n{p.stderr[-2000:]}")
    return bench_gate.extract_times_ns(bench_gate.load_json(out, f"{name}'s run"))


def run_rounds(programs: dict, args, numbers: range, only: str) -> list[dict]:
    return [{n: run_once(n, programs[n], args, i, only)
             for n in order_of(list(programs), i)} for i in numbers]


def exactly(names: set[str]) -> str:
    """The --benchmark_filter that runs these benchmarks and no others."""
    return "^(" + "|".join(re.sub(r"([][.^$*+?(){}|\\])", r"\\\1", n)
                           for n in sorted(names)) + ")$"


def confirm(suspects: dict, programs: dict, args) -> dict:
    """Of (reference, benchmark) -> ratio, those that are beyond the limit again."""
    print(f"bench_compare: {len(suspects)} beyond {args.threshold:.2f}x, measured again:")
    names = {n for _, n in suspects}
    references = {ref for ref, _ in suspects}
    again = {n: p for n, p in programs.items() if n == "current" or n in references}
    rounds = run_rounds(again, args, range(args.rounds, 2 * args.rounds), exactly(names))
    confirmed = {}
    for ref, name in suspects:
        ratios = judge(rounds, "current", ref)
        if name not in ratios:
            fail(f"{name} has no result in the second measurement against {ref}")
        first, second = suspects[ref, name], statistics.median(ratios[name])
        slow = second > args.threshold
        print(f"  {name}: {first:.2f}x of {ref}, then {second:.2f}x"
              + ("  << REGRESSION" if slow else "  not confirmed"))
        if slow:
            confirmed[ref, name] = second
    return confirmed


def report(ratios: dict, rounds: list[dict], current: str, reference: str,
           threshold: float) -> None:
    width = max(map(len, ratios))
    print(f"bench_compare: {current} against {reference}, {len(ratios)} benchmarks, "
          f"{len(rounds)} rounds, limit {threshold:.2f}x")
    for n, v in ratios.items():
        ref = statistics.median(r[reference][n] for r in rounds)
        cur = statistics.median(r[current][n] for r in rounds)
        m = statistics.median(v)
        print(f"  {n:<{width}}  {ref:>12.0f}ns -> {cur:>12.0f}ns  {m:5.2f}x "
              f"(rounds {min(v):.2f} to {max(v):.2f})"
              + ("  << beyond the limit" if m > threshold else ""))
    for n in sorted(set(rounds[0][current]) - set(ratios)):
        print(f"  {n:<{width}}  not in {reference}: not compared")
        if os.environ.get("GITHUB_ACTIONS") == "true":
            print(f"::warning title=benchmark not compared::{n} is not in {reference}")


def main() -> None:
    p = argparse.ArgumentParser(description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--current", required=True, help="benchmark program of this commit")
    p.add_argument("--against", required=True, action="append", metavar="NAME=PROGRAM",
                   help="benchmark program of an earlier commit; can be repeated")
    p.add_argument("--stored", help="baseline JSON: names are checked, times reported")
    p.add_argument("--out", required=True, help="folder for the results of the rounds")
    p.add_argument("--rounds", type=int, default=9)
    p.add_argument("--threshold", type=float, default=1.5,
                   help="fail when a median ratio exceeds this (default 1.5)")
    p.add_argument("--filter", default="-RealProject", help="--benchmark_filter")
    p.add_argument("--min-time", default="0.1s", help="--benchmark_min_time")
    p.add_argument("--max-load", type=float,
                   default=float(os.environ.get("BENCH_GATE_MAX_LOAD",
                                                DEFAULT_MAX_LOAD)),
                   help="1-min load average above which nothing is enforced "
                        "(default 6.0, env BENCH_GATE_MAX_LOAD)")
    args = p.parse_args()
    if args.threshold <= 1.0:
        fail("--threshold must be > 1.0", code=2)
    if args.rounds < 3:
        fail("--rounds must be at least 3", code=2)

    programs = {"current": args.current}
    for a in args.against:
        name, sep, path = a.partition("=")
        if not sep or not name or name in programs:
            fail(f"--against needs NAME=PROGRAM with a name of its own: {a!r}", code=2)
        programs[name] = path
    for name, path in programs.items():
        if not os.access(path, os.X_OK):
            fail(f"no program for {name}: {path}", code=2)
    os.makedirs(args.out, exist_ok=True)

    gate_active, _ = bench_gate.check_load(args.max_load)
    rounds = run_rounds(programs, args, range(args.rounds), args.filter)

    if args.stored:
        stored = bench_gate.stored_times(bench_gate.load_json(args.stored, "baseline"))
        bench_gate.check_names(stored, rounds[0]["current"])
        as_rounds = [{"current": r["current"], "stored times": stored} for r in rounds]
        ratios = judge(as_rounds, "current", "stored times")
        print("bench_compare: for information, against the stored times:")
        for n, v in ratios.items():
            print(f"  {n}: {statistics.median(v):.2f}x")

    suspects = {}
    for name in list(programs)[1:]:
        ratios = judge(rounds, "current", name)
        if not ratios:
            fail(f"no benchmark in common with {name}")
        report(ratios, rounds, "current", name, args.threshold)
        suspects |= {(name, n): m for n, m in regressions(ratios, args.threshold).items()}

    if gate_active and suspects:
        confirmed = confirm(suspects, programs, args)
        if confirmed:
            fail(f"{len(confirmed)} regression(s) beyond {args.threshold:.2f}x, twice:\n  "
                 + "\n  ".join(f"{n}: {m:.2f}x of {ref}" for (ref, n), m in confirmed.items()))
    if not gate_active:
        print(f"bench_compare: SKIPPED (machine loaded) — {len(suspects)} apparent "
              "regression(s), NOT enforced", file=sys.stderr)
        return
    print("bench_compare: OK — no regression beyond the limit")


if __name__ == "__main__":
    main()
