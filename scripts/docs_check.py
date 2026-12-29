#!/usr/bin/env python3
"""Hold the documentation against the program.

docs/REFERENCE.md is what `lci --help` and the MCP `tools/list` say. The examples in docs/I-WANT-TO.md are run in a copy
of tests/docs_sample. Exits 1 and shows the difference when a page says something else. `--update` writes the pages.

An example is a ```console block. A line `$ lci ...` is a command, a line `> tool {...}` a call of an MCP tool, and what
follows, up to the next one, is the whole answer. A line `...` stands for lines that the page leaves out. Times in ms may
differ. JSON answers stand on the page indented.

Every design note in docs/plans has its state in its first line.
"""

import argparse
import difflib
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import threading
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SAMPLE = ROOT / "tests" / "docs_sample"
REFERENCE = ROOT / "docs" / "REFERENCE.md"
EXAMPLES = ROOT / "docs" / "I-WANT-TO.md"
PLANS = ROOT / "docs" / "plans"
STATE = re.compile(r"> State: (built|partly built|designed only|dropped|a report)\b")
TIMEOUT = 60  # seconds for one answer


class Program:
    """lci in a throwaway copy of the sample, away from the user's settings and index servers."""

    def __init__(self, lci: Path, tmp: Path):
        self.lci, self.root = str(lci.resolve()), tmp / "sample"
        run_dir = tmp / "run"
        run_dir.mkdir(mode=0o700)
        self.env = {k: v for k, v in os.environ.items() if not k.startswith(("LCI_", "GIT_"))}
        self.env |= {"HOME": str(tmp), "XDG_CONFIG_HOME": str(tmp), "XDG_RUNTIME_DIR": str(run_dir), "TMPDIR": str(tmp),
                     "GIT_CONFIG_GLOBAL": os.devnull, "GIT_CONFIG_NOSYSTEM": "1"}
        shutil.copytree(SAMPLE / "repo", self.root)
        self.git("init", "-q", "-b", "main")
        self.git("add", "-A")
        self.git("-c", "user.name=docs", "-c", "user.email=docs@example.invalid", "commit", "-qm", "sample")
        shutil.copytree(SAMPLE / "edit", self.root, dirs_exist_ok=True)  # the edit that nobody has staged
        self.mcp = None

    def git(self, *args):
        subprocess.run(["git", *args], cwd=self.root, env=self.env, check=True)

    def command(self, *args) -> str:
        p = subprocess.run([self.lci, *args], cwd=self.root, env=self.env, text=True, stdin=subprocess.DEVNULL,
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=TIMEOUT)
        return p.stdout

    def rpc(self, method: str, params: dict) -> dict:
        if self.mcp is None:
            self.mcp = subprocess.Popen([self.lci, "mcp"], cwd=self.root, env=self.env, text=True, stdin=subprocess.PIPE,
                                        stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
            self.rpc("initialize", {"protocolVersion": "2025-06-18", "capabilities": {},
                                    "clientInfo": {"name": "docs_check", "version": "1"}})
        self.mcp.stdin.write(json.dumps({"jsonrpc": "2.0", "id": 1, "method": method, "params": params}) + "\n")
        self.mcp.stdin.flush()
        late = threading.Timer(TIMEOUT, self.mcp.kill)
        late.start()
        line = self.mcp.stdout.readline()
        late.cancel()
        if not line:
            raise RuntimeError(f"lci mcp gave no answer to {method} {params}")
        return json.loads(line)["result"]

    def tool(self, name: str, arguments: dict) -> str:
        text = self.rpc("tools/call", {"name": name, "arguments": arguments})["content"][0]["text"]
        try:
            return json.dumps(json.loads(text), indent=1, ensure_ascii=False)
        except ValueError:
            return text

    def close(self):
        if self.mcp is not None:
            self.mcp.stdin.close()
            self.mcp.wait(TIMEOUT)
        self.command("shutdown")


def lines_of(text: str) -> list[str]:
    return [line.rstrip() for line in text.strip("\n").splitlines()]


def commands(program: Program, path: tuple = ()):
    """Every command with its help, in the order of the program."""
    help_text = program.command(*path, "--help")
    yield path, help_text
    _, _, listed = help_text.partition("\nSubcommands:\n")
    for name in re.findall(r"^  ([a-z][a-z-]*)", listed, re.M):
        yield from commands(program, (*path, name))


def reference(program: Program) -> str:
    out = ["# Reference", "",
           "Every command and every MCP tool with its options, as the program itself states them. Written by",
           "`scripts/docs_check.py --lci <lci> --update`; don't edit it. What to use when is in",
           "[I want to ...](I-WANT-TO.md), what the MCP tools answer in [TOOLS.md](TOOLS.md).", "", "## Commands"]
    for path, text in commands(program):
        out += ["", f"### {' '.join(('lci', *path))}", "", "```text", *lines_of(text), "```"]
    out += ["", "## MCP tools"]
    for tool in program.rpc("tools/list", {})["tools"]:
        schema = tool["inputSchema"]
        out += ["", f"### {tool['name']}", "", tool["description"]]
        rows = [f"| `{name}`{' (required)' if name in schema.get('required', []) else ''} | {p['type']} | "
                + " ".join(p.get("description", "").split()).replace("|", "\\|") + " |"
                for name, p in schema.get("properties", {}).items()]
        if rows:
            out += ["", "| Parameter | Type | Meaning |", "|---|---|---|", *rows]
    return "\n".join(out) + "\n"


def matches(shown: list[str], answer: list[str]) -> bool:
    """Whether the page shows this answer, with `...` for any lines left out."""
    pattern = "".join(r"(?:.*\n)*" if line.strip() == "..." else re.escape(line) + "\n" for line in shown)
    pattern = re.sub(r"\d+(\\\.\d+)?ms\b", lambda _: r"[\d.]+ms", pattern)
    return re.fullmatch(pattern, "".join(line + "\n" for line in answer)) is not None


def examples(program: Program, page: str) -> str:
    """The page with the program's own answer wherever it shows another one."""
    def block(m: re.Match) -> str:
        out = []
        for part in re.split(r"^(?=[$>] )", m[1], flags=re.M):
            if not part:
                continue
            question, *shown = part.rstrip("\n").split("\n")
            if question.startswith("$ lci "):
                answer = program.command(*shlex.split(question)[2:])
            elif call := re.fullmatch(r"> (\w+) (\{.*\})", question):
                answer = program.tool(call[1], json.loads(call[2]))
            else:
                raise ValueError(f"neither `$ lci ...` nor `> tool {{...}}`: {question!r}")
            answer = lines_of(answer)
            while shown and not shown[-1]:
                shown.pop()
            out.append("\n".join([question, *(shown if shown and matches(shown, answer) else answer)]))
        return "```console\n" + "\n\n".join(out) + "\n```"
    result, count = re.subn(r"^```console\n(.*?)^```$", block, page, flags=re.M | re.S)
    if not count:
        raise ValueError(f"{EXAMPLES.name} has no example")
    return result


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--lci", type=Path, required=True, help="the lci to ask")
    ap.add_argument("--update", action="store_true", help="write the pages in place of comparing them")
    args = ap.parse_args()
    wrong = 0
    # In /tmp: with a longer path lci passes over XDG_RUNTIME_DIR, and the index server joins those of the user.
    with tempfile.TemporaryDirectory(prefix="lci-docs-", dir="/tmp") as tmp:
        program = Program(args.lci, Path(tmp))
        try:
            pages = {REFERENCE: reference(program), EXAMPLES: examples(program, EXAMPLES.read_text())}
        finally:
            program.close()
    for path, right in pages.items():
        name = path.relative_to(ROOT)
        page = path.read_text() if path.exists() else ""
        if page == right:
            print(f"{name}: right")
        elif args.update:
            path.write_text(right)
            print(f"{name}: written")
        else:
            wrong += 1
            sys.stdout.writelines(difflib.unified_diff(page.splitlines(True), right.splitlines(True),
                                                       f"{name} (committed)", f"{name} (what lci says)"))
    for note in sorted(PLANS.glob("*.md")):
        if not STATE.match(note.read_text()):
            wrong += 1
            print(f"{note.relative_to(ROOT)}: the first line gives no state ({STATE.pattern})")
    if wrong:
        print("\nThe documentation differs from the program. If the program is right:\n"
              "  python3 scripts/docs_check.py --lci <lci> --update")
    return 1 if wrong else 0


if __name__ == "__main__":
    sys.exit(main())
