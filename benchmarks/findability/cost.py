#!/usr/bin/env python3
"""What the index costs: time and memory of two builds of lci, side by side.

    cost.py --before old/lci --after build/release/src/lci --out cost.json

The two take turns, each time with a new server, so that a busy machine slows
both. `index` is the time the server says it took to index, `ready` is from nothing to the first answer of an exact search, `words`
the first question in plain words after it (it builds the dictionary), `again`
the same question once more. Memory is the server's own, before and after the
first question in plain words.
"""
import argparse
import json
import pathlib
import statistics
import time

from measure import HERE, fetch, run, with_servers_of_its_own

QUESTION = "remove old session files"


def once(lci, folder):
    servers = with_servers_of_its_own()  # noqa: F841 - removed at the end
    row = {}

    def timed(name, *argv):
        start = time.perf_counter()
        run([lci, *argv], folder, False)
        row[name] = round((time.perf_counter() - start) * 1000, 1)

    def memory(name):
        status = json.loads(run([lci, "status", "--json"], folder).stdout)
        row[name] = round(status["memory_rss_mb"], 1)
        row.setdefault("index_ms", status["build_duration_ms"])

    try:
        timed("ready_ms", "search", "zzqqxx", "--json")
        memory("ready_mb")
        timed("words_ms", "search", QUESTION, "--json")
        memory("words_mb")
        timed("again_ms", "search", QUESTION, "--json")
    finally:
        run([lci, "shutdown"], folder, False)
    return row


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--before", required=True)
    parser.add_argument("--after", required=True)
    parser.add_argument("--work", default="benchmarks/findability/.work")
    parser.add_argument("--runs", type=int, default=7)
    parser.add_argument("--out", required=True)
    args = parser.parse_args()
    work = pathlib.Path(args.work).resolve()
    builds = {"before": str(pathlib.Path(args.before).resolve()),
              "after": str(pathlib.Path(args.after).resolve())}
    bank = json.loads((HERE / "questions.json").read_text())
    out = {}
    for name, repository in bank["repositories"].items():
        folder = fetch(work, name, repository)
        runs = {way: [] for way in builds}
        for _ in range(args.runs):
            for way, lci in builds.items():
                runs[way].append(once(lci, folder))
        out[name] = {
            way: {key: {"median": statistics.median(r[key] for r in rows),
                        "least": min(r[key] for r in rows),
                        "most": max(r[key] for r in rows)}
                  for key in rows[0]}
            for way, rows in runs.items()}
        for way, row in out[name].items():
            print(name, way, {k: v["median"] for k, v in row.items()})
    pathlib.Path(args.out).write_text(json.dumps(out, indent=1) + "\n")


if __name__ == "__main__":
    main()
