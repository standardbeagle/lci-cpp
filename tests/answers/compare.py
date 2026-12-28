#!/usr/bin/env python3
"""Asks lci the questions a language server has answered and counts the right answers.

An answer is complete, or short and says so in its own text, or wrong: something in
it is false, or something is left out without a word.
Usage: compare.py <lci binary> <truth dir> <repository dir> <out dir> [language...]
"""
import collections, fnmatch, json, os, pathlib, re, subprocess, sys

from mcp import Mcp

LCI, TRUTH, REPOS, OUT = sys.argv[1], *(pathlib.Path(p).resolve() for p in sys.argv[2:5])
CALLABLE = {"function", "method", "constructor"}
TYPES = {"class", "interface", "struct", "enum", "record", "type", "trait"}
NAV = ["def", "refs", "callers", "tree", "inspect", "search", "grep"]
TOOLS = ["get_context", "context", "find_files", "side_effects", "git_analysis", "code_insight"]


class Repo:
    def __init__(self, lang):
        self.lang, self.root = lang, REPOS / lang
        self.truth = json.load(open(TRUTH / f"{lang}.json"))
        self.score, self.faults = collections.defaultdict(lambda: [0, 0, 0]), []
        self.text = {}

    def cli(self, *args):
        p = subprocess.run([LCI, "-r", str(self.root), *map(str, args)], capture_output=True, text=True, timeout=300)
        return p.stdout, p.stderr, p.returncode

    def js(self, *args):
        out, err, code = self.cli(*args)
        try: return json.loads(out)
        except json.JSONDecodeError: return {"_error": (err or out).strip()[-200:]}

    def rel(self, p):
        p = str(p).replace("//", "/")
        return os.path.relpath(p, self.root) if p.startswith("/") else p

    def bodiless(self, f, name, line):
        """A declaration without a body: `;` comes before any `{` and before the next blank line."""
        text = re.split(r"\n\s*\n", "\n".join(self.lines(f)[line - 1:line + 12]))[0]
        return self.lang in ("cpp", "ts") and re.match(r"[^{;]*;", text) is not None

    def lines(self, f):
        if f not in self.text: self.text[f] = (self.root / f).read_text(errors="replace").replace("\r", "").split("\n")
        return self.text[f]

    def judge(self, command, subject, faults, short=False):
        """Counts one answer; `short` holds when it lacks something and says so."""
        faults = [x for x in faults if x]
        self.score[command][2 if faults else 1 if short else 0] += 1
        if faults: self.faults.append((command, subject, faults))

    # -- one symbol -----------------------------------------------------------
    def symbol(self, e):
        name, at = e["name"], (e["file"], e["line"])
        word = re.compile(r"(?<![\w$])" + re.escape(name) + r"(?![\w$])")
        who = f"{name} {at[0]}:{at[1]}"
        # The definition, where the sampled place only declares.
        home = {at, *(tuple(d) for d in e["defs"])}
        # A server also names implicit uses (conversions), on lines without the name.
        has = lambda p, n: p in self.known and bool(word.search("\n".join(self.lines(p)[n - 1:n + 2])))
        e["refs"] = [r for r in e["refs"] if has(*r)]

        out, err, _ = self.cli("def", name)
        locs = {(self.rel(m[1]), int(m[2])) for l in out.splitlines() if (m := re.match(r"(.+?):(\d+)(?::\d+)? \[", l))}
        short = not home & locs and "definitions not shown" in out
        self.judge("def", who, [not home & locs and not short and f"misses it; has {sorted(locs)[:3]}",
                                *(f"{p}:{n} has no {name}" for p, n in sorted(locs) if not word.search(self.lines(p)[n - 1]))][:4], short)

        out, err, _ = self.cli("refs", name, "--max", 100000)
        locs = {(self.rel(m[1]), int(m[2])) for l in out.splitlines() if (m := re.match(r"(.+?):(\d+)(?::\d+)?:", l))}
        # Files that a build makes are not in the index.
        miss = [f"{p}:{n}" for p, n in map(tuple, e["refs"]) if (p, n) not in locs]
        lexical = re.search(r"^(\d+) lexical-only", out, re.M)
        short = bool(miss) and lexical is not None and int(lexical[1]) >= len(miss)
        self.judge("refs", who, [miss and not short and f"misses {len(miss)} of {len(e['refs'])}: {miss[:3]}",
                                 *(f"{p}:{n} has no {name}" for p, n in sorted(locs) if not word.search(self.lines(p)[n - 1]))][:4], short)

        j = self.js("inspect", name, "--json")
        mine = [s for s in j.get("symbols", []) if (self.rel(s["file"]), s["line"]) in home]
        f = [not mine and f"misses it; has {[(self.rel(s['file']), s['line']) for s in j.get('symbols', [])][:3]}"]
        if mine:
            s = mine[0]
            f += [s["line"] == at[1] and abs(s.get("end_line", s["line"]) - e["end"]) > 1 and f"end {s.get('end_line')} is {e['end']}",
                  (s["type"] in CALLABLE) != (e["kind"] in CALLABLE) and f"type {s['type']} is {e['kind']}"]
            n, t, u = s.get("incoming_refs", 0), len(e["refs"]), "lines_with_name" in s
            f += [n > t and f"{n} incoming refs, there are {t}", n < t and not u and f"{n} incoming refs of {t}, no word on the rest"]
        self.judge("inspect", who, f, mine and n < t)

        if e["kind"] in CALLABLE:
            many = sum(1 for x in j.get("symbols", []) if x["type"] in CALLABLE) > 1
            true = {(c[0], n) for c in e["callers"] or [] for n in c[2] if has(c[0], n)}
            j = self.js("callers", name, "--json", "--max", 1000)
            sure = {(self.rel(c["file_path"]), n) for c in j.get("callers", []) for n in c["call_lines"]}
            maybe = {(self.rel(c["file_path"]), c["line"]) for k in ("dynamic_call_sites", "unresolved_call_sites") for c in j.get(k, [])}
            miss, false = sorted(true - sure - maybe), sorted(sure - true - {tuple(r) for r in e["refs"]})
            if many: false = [x for x in false if not word.search(self.lines(x[0])[x[1] - 1])]
            said = j.get("lines_with_name", 0) >= len(true)
            self.judge("callers", who, [j.get("_error"), miss and not said and f"misses {len(miss)} of {len(true)}: {miss[:3]}",
                                        false and f"false: {false[:3]}"], miss or true - sure)

            if e["callees"] is not None and not many:
                true = {(c[0], c[2]): c[1] for c in e["callees"] if c[0] in self.known}
                out, _, _ = self.cli("tree", name, "--max-depth", 1)
                j = self.js("tree", name, "--json", "--max-depth", 1)
                kids = ((j.get("tree") or {}).get("tree") or {}).get("root", {}).get("children", [])
                have = {(self.rel(k["file_path"]), k["line"]): k["name"] for k in kids if k.get("file_path")}
                said = re.search(r"also calls|not (shown|resolved|followed)|unresolved|left out|uncertain", out)
                miss = {k: v for k, v in true.items() if k not in have}
                false = {k: v for k, v in have.items() if k not in true and self.lang != "x"}
                self.judge("tree", who, [j.get("_error"), miss and not said and f"misses {len(miss)} of {len(true)}: {list(miss.items())[:3]}",
                                         false and f"false: {list(false.items())[:3]}"], miss)
        self.text_search(name, word)
        self.context(name, home, e)

    # -- text -----------------------------------------------------------------
    def text_search(self, name, word):
        true = {(f, i + 1) for f in self.listed if not f.endswith((".ai", ".png", ".ico")) for i, l in enumerate(self.lines(f)) if name in l}
        out, _, _ = self.cli("grep", name, "--max-results", 100000)
        have = {(self.rel(m[1]), int(m[2])) for l in out.splitlines() if (m := re.match(r"(.+?):(\d+):\d+:", l))}
        self.judge("grep", name, [true - have and f"misses {len(true - have)} of {len(true)}: {sorted(true - have)[:3]}",
                                  have - true and f"false: {sorted(have - true)[:3]}"])
        out, err, _ = self.cli("search", name)
        have, cur = set(), None
        for l in out.splitlines():
            if (m := re.match(r"(\S+?):(\d+)(?: |$)", l)): cur = self.rel(m[1]); have.add((cur, int(m[2])))
            elif cur and (m := re.match(r"\s*(\d+) \|", l)): have.add((cur, int(m[1])))
        shown = {x for x in have if x in true}
        said = re.search(r"more|not shown|limit|left out|truncated|of \d+", out + err)
        wrong = [x for x in have if x[1] > len(self.lines(x[0]))]
        self.judge("search", name, [true - shown and not said and f"shows {len(shown)} of {len(true)} lines, says {out.splitlines()[:1]}",
                                    wrong and f"no such line {wrong[:3]}"], true - shown)

    # -- one file -------------------------------------------------------------
    def file(self, f, syms):
        skip = {"type_parameter", "module", "package", "namespace"}
        true = {("operator()" if s["name"] == "operator" else s["name"].lstrip("~"), s["line"]): s["kind"]
                for s in syms if not s["local"] and s["kind"] not in skip and s["name"] != "script" and not s["name"].startswith("using namespace") and not (self.lang == "svelte" and s["kind"] == "field")}
        for command, args in (("browse", ["browse", f, "--json", "--max", 100000]), ("symbols", ["symbols", "--file", f, "--json", "--max", 100000])):
            j = self.js(*args)
            rows = [s for s in j.get("symbols", []) if self.rel(s.get("file", f)) == f and s["type"] not in skip]
            have = {(s["name"].split("::")[-1].split(".")[-1].lstrip("~"), s["line"]): s["type"] for s in rows}
            miss = {k: v for k, v in true.items() if k not in have}
            false = {k: v for k, v in have.items() if not (0 < k[1] <= len(self.lines(f)) and k[0] in "\n".join(self.lines(f)[k[1] - 1:k[1] + 3])) and v != "class"}
            extra = {k: v for k, v in have.items() if k not in true and k not in false}
            only_declared = {k for k, v in miss.items() if v in CALLABLE | TYPES and self.bodiless(f, *k)}
            short = bool(only_declared) and j.get("declarations_without_body", 0) >= len(only_declared)
            if short: miss = {k: v for k, v in miss.items() if k not in only_declared}
            self.judge(command, f, [j.get("_error"), miss and f"misses {len(miss)} of {len(true)}: {list(miss.items())[:5]}",
                                    false and f"false: {list(false.items())[:4]}"], short)
            if extra and command == "browse": self.extra.append((f, list(extra.items())[:6], len(extra)))

    # -- the MCP tools without a command of their own -------------------------
    def context(self, name, home, e):
        """get_context and context: where the symbol is and its text."""
        j = self.mcp.call("get_context", name=name, include_call_hierarchy=True)
        c = [c for c in j.get("contexts", []) if (c["file_path"], c["line"]) in home] if isinstance(j, dict) else []
        have = {(c["file_path"], c["line"]) for c in j.get("contexts", [])} if isinstance(j, dict) else j
        f = [not c and f"misses it; has {str(have)[:150]}"]
        short = False
        if c and e["kind"] in CALLABLE and len(j["contexts"]) == 1:
            true = {x[1].split("(")[0].split(".")[-1] for x in e["callers"] or [] if x[0] in self.known}
            # A server names a call outside of any function after its file.
            true = {n for n in true if n.isidentifier() and n not in ("ts", "svelte", "py") and not any(os.path.basename(x[0]).startswith(n + ".") for x in e["callers"])}
            miss = true - {n.split(".")[-1].split("::")[-1] for n in c[0].get("caller_names", [])}
            short = bool(miss) and any("unresolved" in k or "dynamic" in k or "lines_with_name" in k for k in c[0])
            f.append(miss and not short and f"misses callers {sorted(miss)[:4]}")
        self.judge("get_context", f"{name} {sorted(home)[0]}", f, short)

        ref = {"f": e["file"], "s": name}
        saved = self.mcp.call("context", operation="save", refs=[ref], to_string=True)
        j = self.mcp.call("context", operation="load", from_string=saved["manifest"]) if "manifest" in saved else saved
        r = (j.get("refs") or [{}])[0] if isinstance(j, dict) else {}
        # A range can end at the start of the line after the last one.
        want = self.lines(e["file"])[e["line"] - 1:e["end"]]
        want[-1] = want[-1][:e["end_col"]]
        want = "\n".join(want).strip().rstrip(",;")
        got = (r.get("source") or "").replace("\r", "").strip().rstrip(",;")
        same = any(g == want for g in (got, "\n".join(got.split("\n")[1:]))) or want in got and len(got) < len(want) + 400
        said = isinstance(j, dict) and any(u.get("symbol") == name for u in j.get("unresolved", []))
        self.judge("context", f"{name} {e['file']}:{e['line']}", [not same and not said and f"text differs: {got[:80]!r} is not {want[:80]!r}"], not same)

    def project(self, ext):
        """find_files, side_effects, git_analysis, code_insight over the whole repository."""
        for f in list(self.truth["files"]):
            stem = os.path.basename(f).split(".")[0]
            j = self.mcp.call("find_files", pattern=stem, max=200)
            true = {x for x in self.listed if stem in os.path.basename(x)}
            have = {x["path"] for x in j.get("results", [])}
            self.judge("find_files", stem, [true - have and not j.get("truncated") and not j.get("hidden_left_out") and f"misses {sorted(true - have)[:3]}",
                                            have - self.known and f"no such file {sorted(have - self.known)[:3]}"], true - have)
        for g in ("*" + ext[0], "**/*test*"):
            j = self.mcp.call("find_files", pattern=g, max=200)
            true = {x for x in self.listed if fnmatch.fnmatchcase(x if "/" in g else os.path.basename(x), g) or fnmatch.fnmatchcase("/" + x, g)}
            have = {x["path"] for x in j.get("results", [])}
            self.judge("find_files", g, [have - true and f"false {sorted(have - true)[:3]}",
                                         len(true) != j.get("total_matches", 0) + j.get("hidden_left_out", 0) and f"says {j.get('total_matches')} of {len(true)}"], true - have)

        # A function that writes, throws or prints in its own text is not pure.
        effect = {"cs": r"\bthrow\b|Console\.Write|File\.\w+\(", "ts": r"\bthrow\b|console\.\w+\(|\bfetch\(", "svelte": r"\bthrow\b|console\.\w+\(",
                  "go": r"\bpanic\(|fmt\.F?[Pp]rint|\bos\.(Open|Create|Remove|Write|Read|Mkdir)|http\.(Get|Post)", "py": r"^\s*raise\b|\bprint\(|\bopen\(",
                  "cpp": r"\bthrow\b|\bf?printf\(|\bfopen\(|\bfwrite\("}[self.lang]
        for f, syms in self.truth["files"].items():
            funcs = {s["line"]: s for s in syms if s["kind"] in CALLABLE and not s["local"] and s["end"] > s["line"] and not self.bodiless(f, s["name"], s["line"])}
            if not funcs: continue
            j = self.mcp.call("side_effects", mode="file", file_path=f, max_results=10000)
            rows = {r["line"]: r for r in j.get("results", [])} if isinstance(j, dict) else {}
            miss = [f"{s['name']}:{n}" for n, s in funcs.items() if n not in rows]
            false = [f"{r['symbol_name']}:{n}" for n, r in rows.items() if r["is_pure"]
                     and any(re.search(effect, l) and not l.strip().startswith(("//", "#", "*")) for l in self.lines(f)[n - 1:r["end_line"]])]
            self.judge("side_effects", f, [miss and f"misses {len(miss)} of {len(funcs)}: {miss[:4]}", false and f"not pure: {false[:4]}"])

        git = lambda *a: subprocess.run(["git", "-C", str(self.root), *a], capture_output=True, text=True).stdout
        for sha in git("log", "--no-merges", "--format=%H", "-12").split():
            if not git("rev-parse", "--verify", "-q", sha + "^").strip(): continue
            true = [x for x in git("diff", "--name-only", "--no-renames", sha + "^", sha).splitlines()]
            j = self.mcp.call("git_analysis", scope="commit", base_ref=sha)
            n = j.get("summary", {}).get("files_changed") if isinstance(j, dict) else j
            self.judge("git_analysis", sha[:8], [n != len(true) and f"{n} files changed of {len(true)}: {true[:4]}"])

        text = str(self.mcp.call("code_insight", mode="structure"))
        m = re.search(r"files=(\d+)", text)
        self.judge("code_insight", "structure", [not m or int(m[1]) != len(self.listed) and f"{m and m[1]} files of {len(self.listed)}"])
        types = {k: int(v) for k, v in re.findall(r"(\.\w+)=(\d+)", text.split("types:")[-1].split("\n")[0])}
        true = sum(f.endswith(ext[0]) for f in self.listed)
        self.judge("code_insight", "types", [types.get(ext[0]) != true and f"{types.get(ext[0])} {ext[0]} files of {true}"])
        text = str(self.mcp.call("code_insight", mode="git_hotspots", time_window="1y"))
        for f, n in re.findall(r"^  (\S+) changes=(\d+) authors", text.split("ownership:")[0], re.M):
            true = len(git("log", "--no-merges", "--full-history", "--since=1 year ago", "--format=%h", "--", f).split())
            self.judge("code_insight", f"hotspot {f}", [int(n) != true and f"{n} changes of {true}"])

    def run(self):
        self.extra = []
        subprocess.run([LCI, "-r", str(self.root), "shutdown"], capture_output=True)
        out, err, _ = self.cli("list")
        self.listed = [self.rel(l) for l in out.splitlines() if l.startswith("/")]
        tracked = subprocess.run(["git", "-C", self.root, "ls-files"], capture_output=True, text=True).stdout.splitlines()
        ext = {"cs": (".cs",), "ts": (".ts",), "svelte": (".svelte", ".ts"), "go": (".go",), "py": (".py",), "cpp": (".cc", ".h")}[self.lang]
        gone = [f for f in tracked if f.endswith(ext) and f not in set(self.listed)]
        said = "Left out" in err
        self.judge("list", self.lang, [gone and not said and f"misses {len(gone)}: {gone[:4]}"], gone)
        self.known = set(self.listed)
        for f, syms in self.truth["files"].items(): self.file(f, syms)
        self.mcp = Mcp(LCI, self.root)
        for e in self.truth["symbols"]: self.symbol(e)
        self.project(ext)
        self.mcp.close()
        subprocess.run([LCI, "-r", str(self.root), "shutdown"], capture_output=True)
        with open(OUT / f"{self.lang}.txt", "w") as o:
            for c, w, fs in self.faults: print(c, "|", w, "|", " ; ".join(map(str, fs)), file=o)
            for x in self.extra: print("extra |", *x, file=o)
        return dict(self.score)


OUT.mkdir(exist_ok=True)
table = {l: Repo(l).run() for l in sys.argv[5:] or ["cs", "ts", "svelte", "go", "py", "cpp"] if (TRUTH / f"{l}.json").exists()}
json.dump(table, open(OUT / "score.json", "w"), indent=1)
print("complete + short but says so / asked")
for c in ["list", "browse", "symbols", *NAV, *TOOLS]:
    print(f"{c:12}", *(f"{l} {a:3}+{b}/{a + b + w:<3}" for l, t in table.items() for a, b, w in [t.get(c, [0, 0, 0])]), sep="  ")
