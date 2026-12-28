#!/usr/bin/env python3
"""How often a search by plain words names the right element.

    measure.py --lci build/release/src/lci --out before.json

Each question of questions.json is asked twice: of the command line
(`lci search`) and of the MCP tool (`search`). A row names an answer when it is
in the answer's file and either starts at the answer's line or says that the
line is inside the answer. The rank counts the places shown up to the first
such row, in the order in which they are printed. Repositories are fetched at
their fixed commit into --work and indexed there.

With --control each question is the name of its first answer instead of its
words. That has to succeed nearly always: where it does not, a low rate says
something about this script and nothing about the search.
"""
import argparse
import collections
import concurrent.futures
import json
import os
import pathlib
import re
import subprocess
import sys
import tempfile
import time

HERE = pathlib.Path(__file__).resolve().parent
ROWS = 100


def run(argv, cwd=None, check=True):
    done = subprocess.run(argv, cwd=cwd, capture_output=True, text=True)
    if check and done.returncode != 0:
        raise RuntimeError(f"{argv}: exit {done.returncode}: {done.stderr[-800:]}")
    return done


def fetch(work, name, repository):
    folder = work / name
    if not (folder / ".git").exists():
        folder.mkdir(parents=True, exist_ok=True)
        run(["git", "init", "-q"], folder)
    if run(["git", "rev-parse", "-q", "--verify", "HEAD"], folder,
           False).returncode != 0:
        run(["git", "fetch", "-q", "--depth=1", repository["url"],
             repository["commit"]], folder)
        run(["git", "checkout", "-q", "FETCH_HEAD"], folder)
    at = run(["git", "rev-parse", "HEAD"], folder).stdout.strip()
    if at != repository["commit"]:
        raise RuntimeError(f"{folder} is at {at}, not {repository['commit']}")
    return folder


class Mcp:
    """One `lci mcp` over its standard input and output."""

    def __init__(self, lci, folder):
        self.process = subprocess.Popen(
            [lci, "mcp"], cwd=folder, text=True, stdin=subprocess.PIPE,
            stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        self.last_id = 0
        self.ask("initialize", {
            "protocolVersion": "2024-11-05", "capabilities": {},
            "clientInfo": {"name": "findability", "version": "1"}})

    def ask(self, method, params):
        self.last_id += 1
        self.process.stdin.write(json.dumps(
            {"jsonrpc": "2.0", "id": self.last_id, "method": method,
             "params": params}) + "\n")
        self.process.stdin.flush()
        for line in self.process.stdout:
            answer = json.loads(line)
            if answer.get("id") != self.last_id:
                continue
            if "error" in answer:
                raise RuntimeError(answer["error"])
            return answer["result"]
        raise RuntimeError("lci mcp ended without an answer")

    def search(self, query):
        """The answer once the index is built; it says so until then."""
        until = time.monotonic() + 600
        while True:
            result = self.ask("tools/call", {
                "name": "search",
                "arguments": {"pattern": query, "max": ROWS}})
            text = result["content"][0]["text"]
            if not result.get("isError"):
                return text
            if "index" not in text or time.monotonic() > until:
                raise RuntimeError(text[:500])
            time.sleep(0.5)

    def close(self):
        self.process.stdin.close()
        self.process.wait(timeout=60)


def element_rows(answer):
    """The elements that an answer names before its lines; main has none.
    They say where they start, so another one of the same name is no match."""
    return [(e["file"], e["line"], None)
            for e in answer.get("elements", [])]


def cli_rows(text, folder):
    answer = json.loads(text)
    out = element_rows(answer)
    for row in answer["results"]:
        hit = row["result"]
        path = hit["path"].removeprefix(str(folder) + "/")
        out.append((path, hit["line"],
                    (hit.get("context") or {}).get("block_name")))
    return out


def mcp_rows(text):
    answer = json.loads(text)
    out = element_rows(answer)
    for group in answer["results"]:
        inside = None
        for hit in group["hits"]:
            # Only the first of the rows inside one symbol names it.
            inside = hit.get("sym", inside)
            out.append((group["file"], hit["line"], inside))
    return out


def last_part(name):
    return re.split(r"::|\.", name or "")[-1]


def rank_of(rows, answers):
    """Rows inside one element count as one: they show one place to look."""
    seen = set()
    for path, line, inside in rows:
        seen.add((path, inside or line))
        for answer in answers:
            if path == answer["file"] and (
                    line == answer["line"] or
                    last_part(inside) == answer["name"]):
                return len(seen)
    return None


def measure(lci, work, name, repository, questions):
    folder = fetch(work, name, repository)
    mcp = Mcp(lci, folder)
    out = []
    try:
        for q in questions:
            from_mcp = mcp.search(q["query"])
            done = run([lci, "search", q["query"], "--json"], folder, False)
            if done.returncode != 0 or not done.stdout.strip():
                raise RuntimeError(f"{q['id']}: {done.stderr[-500:]}")
            out.append({
                "id": q["id"], "kind": q["kind"], "split": q["split"],
                "repository": name,
                "mcp": rank_of(mcp_rows(from_mcp), q["answers"]),
                "cli": rank_of(cli_rows(done.stdout, folder), q["answers"]),
                "mcp_characters": len(from_mcp),
            })
    finally:
        mcp.close()
        run([lci, "shutdown"], folder, False)
    return out


def rates(rows, way):
    ranks = [r[way] for r in rows]
    return {"questions": len(ranks),
            "first_3": sum(r is not None and r <= 3 for r in ranks),
            "first_10": sum(r is not None and r <= 10 for r in ranks)}


def with_servers_of_its_own():
    """No server of an earlier run answers: the sockets are in a new folder.

    `lci shutdown` comes back while the server is still on its way out, and
    the next command can then meet the old one.
    """
    folder = tempfile.TemporaryDirectory(
        prefix="lci-", dir="/tmp", ignore_cleanup_errors=True)
    os.environ["XDG_RUNTIME_DIR"] = folder.name
    return folder


def main():
    servers = with_servers_of_its_own()  # noqa: F841 - removed at the end
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--lci", required=True)
    parser.add_argument("--work", default="benchmarks/findability/.work")
    parser.add_argument("--out", required=True)
    parser.add_argument("--control", action="store_true")
    args = parser.parse_args()
    lci = str(pathlib.Path(args.lci).resolve())
    work = pathlib.Path(args.work).resolve()
    bank = json.loads((HERE / "questions.json").read_text())

    if args.control:
        for q in bank["questions"]:
            q["query"] = q["answers"][0]["name"]

    asked = collections.defaultdict(list)
    for q in bank["questions"]:
        asked[q["repository"]].append(q)
    with concurrent.futures.ThreadPoolExecutor() as pool:
        jobs = [pool.submit(measure, lci, work, name, bank["repositories"][name],
                            questions) for name, questions in asked.items()]
        rows = sorted((r for job in jobs for r in job.result()),
                      key=lambda r: r["id"])

    summary = {}
    for way in ("cli", "mcp"):
        summary[way] = {"all": rates(rows, way)}
        for field in ("split", "repository", "kind"):
            for value in sorted({r[field] for r in rows}):
                summary[way][value] = rates(
                    [r for r in rows if r[field] == value], way)
    pathlib.Path(args.out).write_text(json.dumps(
        {"summary": summary, "questions": rows}, indent=1) + "\n")
    for way, groups in summary.items():
        for group, r in groups.items():
            print(f"{way} {group}: first 3 {r['first_3']}/{r['questions']}, "
                  f"first 10 {r['first_10']}/{r['questions']}")


if __name__ == "__main__":
    sys.exit(main())
