#!/usr/bin/env python3
"""How many characters it takes to learn something about an element.

    characters.py --lci build/release/src/lci --out characters.json

The elements are the first answers of questions.json. For each: the whole file
(`cat`), the lines of the element (`sed -n`), what `lci show` prints, and what
it prints with levels. All are counted as printed.
"""
import argparse
import json
import pathlib
import re
import statistics
import sys

from measure import HERE, fetch, run, with_servers_of_its_own

LEVELS = ["signature", "summary", "tags,name,signature",
          "signature,summary,parent", "related", "meta", "all"]


def ways(lci, folder, answer):
    target = f"{answer['file']}:{answer['name']}"
    whole = run([lci, "show", target, "--max-lines", "100000"], folder).stdout
    text = (folder / answer["file"]).read_text(errors="replace")
    # The heads of what `lci show` prints: file:first-last kind name.
    places = [(int(a), int(b)) for a, b in re.findall(
        rf"^{re.escape(answer['file'])}:(\d+)-(\d+) ", whole, re.M)]
    if not places:
        raise RuntimeError(f"{target}: no place in {whole[:200]!r}")
    lines = text.splitlines(keepends=True)
    out = {"cat": len(text),
           "sed": sum(len("".join(lines[a - 1:b])) for a, b in places),
           "show": len(whole)}
    for levels in LEVELS:
        out[levels] = len(run([lci, "show", target, "--levels", levels],
                              folder).stdout)
    return {"element": target, **out}


def main():
    servers = with_servers_of_its_own()  # noqa: F841 - removed at the end
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--lci", required=True)
    parser.add_argument("--work", default="benchmarks/findability/.work")
    parser.add_argument("--out", required=True)
    args = parser.parse_args()
    lci = str(pathlib.Path(args.lci).resolve())
    work = pathlib.Path(args.work).resolve()
    bank = json.loads((HERE / "questions.json").read_text())
    rows = []
    for name, repository in bank["repositories"].items():
        folder = fetch(work, name, repository)
        try:
            rows += [ways(lci, folder, q["answers"][0])
                     for q in bank["questions"] if q["repository"] == name]
        finally:
            run([lci, "shutdown"], folder, False)
    median = {way: statistics.median(r[way] for r in rows)
              for way in rows[0] if way != "element"}
    pathlib.Path(args.out).write_text(
        json.dumps({"median": median, "elements": rows}, indent=1) + "\n")
    print(json.dumps(median, indent=1))


if __name__ == "__main__":
    sys.exit(main())
