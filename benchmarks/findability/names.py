#!/usr/bin/env python3
"""What the check of names says about recent commits.

    names.py --lci build/release/src/lci --out names.json

Takes the last ten commits before the fixed one in each repository that change
code and are no merges, checks each out, and asks `lci git-analyze --focus
words`. A reader then writes "agree": true or false beside each finding; the
check stays off by default while fewer than 8 of 10 are agreed with.
"""
import argparse
import json
import pathlib
import sys

from measure import HERE, run, with_servers_of_its_own

COMMITS = 10
DEPTH = 200
CODE = ["*.cs", "*.go", "*.py", "*.ts", "*.js"]


def history(work, name, repository):
    folder = work / f"history-{name}"
    if not (folder / ".git").exists():
        folder.mkdir(parents=True, exist_ok=True)
        run(["git", "init", "-q"], folder)
        run(["git", "fetch", "-q", f"--depth={DEPTH}", repository["url"],
             repository["commit"]], folder)
    commits = run(["git", "log", "--no-merges", f"-{COMMITS}", "--format=%H",
                   repository["commit"], "--", *CODE], folder).stdout.split()
    if len(commits) != COMMITS:
        raise RuntimeError(f"{name}: {len(commits)} commits")
    return folder, commits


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
    commits, findings = [], []
    for name, repository in bank["repositories"].items():
        folder, picked = history(work, name, repository)
        for commit in picked:
            run(["git", "checkout", "-q", "--force", commit], folder)
            try:
                report = json.loads(run(
                    [lci, "git-analyze", "-s", "commit", "-b", commit, "-f",
                     "words", "-m", "100", "-j"], folder).stdout)
            finally:
                run([lci, "shutdown"], folder, False)
            found = report.get("naming_issues") or []
            changed = report["summary"]
            commits.append({
                "repository": name, "commit": commit, "findings": len(found),
                "symbols": changed.get("symbols_added", 0) +
                changed.get("symbols_modified", 0)})
            for f in found:
                symbol = f["new_symbol"]
                findings.append({
                    "repository": name, "commit": commit,
                    "name": symbol["name"], "file": symbol["file_path"],
                    "line": symbol.get("line"), "type": f["issue_type"],
                    "issue": f["issue"], "suggestion": f["suggestion"],
                    "agree": None})
    pathlib.Path(args.out).write_text(json.dumps(
        {"commits": commits, "findings": findings}, indent=1) + "\n")
    print(f"{len(commits)} commits, {sum(c['symbols'] for c in commits)} "
          f"changed elements, {len(findings)} findings")


if __name__ == "__main__":
    sys.exit(main())
