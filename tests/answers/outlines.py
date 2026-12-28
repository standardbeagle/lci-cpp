#!/usr/bin/env python3
"""Compares the outline of every file in the truth with `lci browse`: functions and types only.

Usage: outlines.py <lci binary> <truth dir> <repository dir> [language...]
The truth is made by `FILES=100000 SYMBOLS=0 oracle.py`.
"""
import collections, json, pathlib, re, subprocess, sys

LCI, TRUTH, REPOS = sys.argv[1], *(pathlib.Path(p).resolve() for p in sys.argv[2:4])
FUNCTIONS = {"function", "method", "constructor"}
TYPES = {"class", "interface", "struct", "enum"}


def bare(name): return name.split("::")[-1].split(".")[-1].lstrip("~").split("(")[0].split("<")[0].strip()


for lang in sys.argv[4:] or ["cs", "ts", "svelte", "go", "py", "cpp"]:
    root, asked, missed, unsaid, silent, warned = REPOS / lang, collections.Counter(), collections.defaultdict(list), 0, 0, 0
    for f, syms in json.load(open(TRUTH / f"{lang}.json"))["files"].items():
        out = subprocess.run([LCI, "-r", str(root), "browse", f, "--json", "--locals", "--max", "100000"], capture_output=True, text=True).stdout
        try: j = json.loads(out)
        except json.JSONDecodeError: print(lang, "no answer for", f); continue
        have = collections.defaultdict(list)
        for s in j["symbols"]: have[bare(s["name"])].append(s["line"])
        text = (root / f).read_text(errors="replace").replace("\r", "").split("\n")
        without, before = 0, sum(map(len, missed.values()))
        for s in syms:
            if s["local"] or s["kind"] not in FUNCTIONS | TYPES: continue
            kind = "function" if s["kind"] in FUNCTIONS else "type"
            asked[kind] += 1
            if any(abs(n - s["line"]) <= 1 for n in have[bare(s["name"])]): continue
            head = re.split(r"\n\s*\n", "\n".join(text[s["line"] - 1:s["line"] + 12]))[0]
            if lang in ("cpp", "ts", "svelte") and re.match(r"[^{;]*;", head): without += 1
            else: missed[kind].append(f"{f}:{s['line']} {s['kind']} {s['name']} | {text[s['line'] - 1].strip()[:90]}")
        says = bool(j.get("unread_parts") or j.get("symbols_unknown"))
        warned += says
        if not says: silent += sum(map(len, missed.values())) - before
        if without > j.get("declarations_without_body", 0): unsaid += 1; print("  unsaid", f, without, j.get("declarations_without_body", 0))
    subprocess.run([LCI, "-r", str(root), "shutdown"], capture_output=True)
    print(f"== {lang}", *(f"{k}s {n - len(missed[k])}/{n}" for k, n in sorted(asked.items())), "missed without a word:", silent, "files with a warning:", warned, "files that count too few without a body:", unsaid)
    for k in missed:
        for m in missed[k][:: max(1, len(missed[k]) // 12)]: print("  ", m)
