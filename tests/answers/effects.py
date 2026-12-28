"""effects.py LCI REPOS OUT: every function's side effects, one row for each, by file.
effects.py --diff BEFORE AFTER: how many functions gained or lost each category."""
import collections, json, subprocess, sys
from pathlib import Path


def dump(lci, repos, out):
    from mcp import Mcp
    rows = {}
    for root in sorted(Path(repos).resolve().iterdir()):
        files = subprocess.run([lci, "-r", str(root), "list"], capture_output=True, text=True).stdout.splitlines()
        mcp = Mcp(lci, root)
        for f in files:
            f = f.strip().removeprefix(str(root) + "/")
            j = mcp.call("side_effects", mode="file", file_path=f, max_results=100000, include_transitive=True)
            for r in j.get("results", []) if isinstance(j, dict) else []:
                rows[f"{root.name}|{f}|{r['symbol_name']}|{r.get('end_line')}"] = (
                    [f"local {c}" for c in r.get("local_categories", [])]
                    + [f"transitive {c}" for c in r.get("transitive_categories", [])] + ((["pure"] if not r.get("unknown_calls") else ["pure, calls unknown"]) if r["is_pure"] else []))
        mcp.close()
        subprocess.run([lci, "-r", str(root), "shutdown"], capture_output=True)
    json.dump(rows, open(out, "w"))


def diff(before, after):
    a, b = json.load(open(before)), json.load(open(after))
    print("functions", len(a), "->", len(b), "gone", len(a.keys() - b.keys()), "new", len(b.keys() - a.keys()))
    for k in sorted(a.keys() - b.keys())[:12]: print("  gone", k, a[k])
    for lang in sorted({k.split("|")[0] for k in b}):
        gained, lost = collections.defaultdict(list), collections.defaultdict(list)
        for k in a.keys() & b.keys():
            if not k.startswith(lang + "|"): continue
            for c in set(b[k]) - set(a[k]): gained[c].append(k)
            for c in set(a[k]) - set(b[k]): lost[c].append(k)
        for way, t in (("gained", gained), ("lost", lost)):
            for c, ks in sorted(t.items()): print(lang, way, c, len(ks), sorted(ks)[:4])


diff(*sys.argv[2:]) if sys.argv[1] == "--diff" else dump(*sys.argv[1:])
