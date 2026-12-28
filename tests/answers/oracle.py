#!/usr/bin/env python3
"""Asks a language server about a random sample of symbols and stores the answers.

The stored answers are the independent source that compare.py holds lci against.
Usage: oracle.py <language> <repository> <out.json> -- <server command...>
"""
import json, os, pathlib, queue, random, re, subprocess, sys, threading, time
from urllib.parse import quote, unquote, urlparse

EXT = {"cs": [".cs"], "ts": [".ts", ".tsx"], "svelte": [".svelte"], "go": [".go"],
       "py": [".py"], "cpp": [".cc", ".cpp", ".h", ".hpp"]}
LANG_ID = {".cs": "csharp", ".ts": "typescript", ".tsx": "typescriptreact", ".svelte": "svelte",
           ".go": "go", ".py": "python", ".cc": "cpp", ".cpp": "cpp", ".h": "cpp", ".hpp": "cpp"}
KIND = {1: "file", 5: "class", 6: "method", 7: "property", 8: "field", 9: "constructor", 10: "enum", 11: "interface",
        12: "function", 13: "variable", 14: "constant", 22: "enum_member", 23: "struct", 24: "event",
        25: "operator", 3: "namespace", 2: "module", 26: "type_parameter", 4: "package"}
CALLABLE = {"function", "method", "constructor"}
FILES, SYMBOLS = int(os.environ.get("FILES", 14)), int(os.environ.get("SYMBOLS", 30))


class Server:
    def __init__(self, cmd, root):
        self.p = subprocess.Popen(cmd, cwd=root, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=open(os.environ.get("LSP_LOG", "/dev/null"), "wb"))
        self.n, self.replies, self.active, self.last = 0, queue.Queue(), set(), time.time()
        self.root = root
        threading.Thread(target=self.read, daemon=True).start()
        self.ask("initialize", {
            "processId": os.getpid(), "rootUri": uri(root), "rootPath": str(root),
            "workspaceFolders": [{"uri": uri(root), "name": "r"}],
            "capabilities": {
                "window": {"workDoneProgress": True},
                "workspace": {"configuration": True, "workspaceFolders": True},
                "textDocument": {"documentSymbol": {"hierarchicalDocumentSymbolSupport": True},
                                 "callHierarchy": {}, "references": {}, "definition": {}}}}, 120)
        self.tell("initialized", {})

    def write(self, m):
        b = json.dumps({"jsonrpc": "2.0", **m}).encode()
        self.p.stdin.write(b"Content-Length: %d\r\n\r\n" % len(b) + b)
        self.p.stdin.flush()

    def read(self):
        f = self.p.stdout
        while True:
            n = 0
            while (line := f.readline().strip()):
                if line.lower().startswith(b"content-length:"): n = int(line.split(b":")[1])
            if not n: return
            m = json.loads(f.read(n))
            if "method" in m and "id" in m:
                r = [None] * len(m["params"]["items"]) if m["method"] == "workspace/configuration" else None
                self.write({"id": m["id"], "result": r})
            elif m.get("method") == "$/progress":
                v, t = m["params"]["value"], str(m["params"]["token"])
                self.last = time.time()
                if v.get("kind") == "begin": self.active.add(t)
                if v.get("kind") == "end": self.active.discard(t)
            elif "id" in m:
                self.replies.put(m)

    def tell(self, method, params): self.write({"method": method, "params": params})

    def ask(self, method, params, timeout=90):
        self.n += 1
        self.write({"id": self.n, "method": method, "params": params})
        end = time.time() + timeout
        while time.time() < end:
            try: m = self.replies.get(timeout=max(0.1, end - time.time()))
            except queue.Empty: break
            if m["id"] == self.n:
                if "error" in m: raise RuntimeError(f"{method}: {m['error'].get('message')}")
                return m["result"]
        raise TimeoutError(method)

    def open(self, path):
        self.tell("textDocument/didOpen", {"textDocument": {
            "uri": uri(path), "languageId": LANG_ID[path.suffix], "version": 1,
            "text": path.read_text(errors="replace")}})

    def settle(self, quiet=15, most=600):
        start = time.time()
        while time.time() - start < most:
            time.sleep(1)
            if not self.active and time.time() - max(self.last, start) > quiet: return


def uri(p): return "file://" + quote(str(p))
def rel(u, root):
    p = unquote(urlparse(u).path)
    return os.path.relpath(p, root) if p.startswith(str(root) + "/") else None


def plain(name):
    """The bare name: servers add receivers, parameters and type arguments."""
    name = re.sub(r"^\(.*?\)\.", "", name)
    if "operator" not in name: name = re.sub(r"\(.*|<.*", "", name)
    return name.split("::")[-1].split(".")[-1].strip("'\"")


HOLDERS = {None, "file", "class", "interface", "struct", "enum", "namespace", "module", "package"}


def flatten(nodes, owner=None, local=False):
    """`local` holds for all that is not a member of the file or of a type: locals and keys of object literals."""
    for s in nodes or []:
        kind = KIND.get(s["kind"], str(s["kind"]))
        # The outline of TypeScript has an entry for each callback: `test("x") callback`.
        if s["name"].endswith(" callback") or s["name"] == "<function>": continue
        s["name"] = plain(s["name"])
        r, sel = (s["range"], s["selectionRange"]) if "range" in s else (s["location"]["range"],) * 2
        yield {"name": s["name"], "kind": kind, "line": sel["start"]["line"] + 1, "col": sel["start"]["character"],
               "start": r["start"]["line"] + 1, "end": r["end"]["line"] + 1, "end_col": r["end"]["character"],
               "owner": owner, "local": local}
        yield from flatten(s.get("children"), s["name"], local or (kind not in HOLDERS and s["name"] != "script"))


def main():
    lang, root, out = sys.argv[1], pathlib.Path(sys.argv[2]).resolve(), sys.argv[3]
    files = [root / f for f in subprocess.run(["git", "-C", root, "ls-files"], capture_output=True, text=True,
                                              check=True).stdout.splitlines()
             if pathlib.Path(f).suffix in EXT[lang] and "third_party" not in f and not f.endswith(".d.ts")]
    rnd = random.Random(20261227)
    rnd.shuffle(files)
    srv = Server(sys.argv[5:], root)
    # Every file is open, so that a server without a project file knows them all.
    for f in files if len(files) <= 1500 else files[:FILES]: srv.open(f)
    srv.settle()
    doc = {"language": lang, "commit": subprocess.run(["git", "-C", root, "rev-parse", "HEAD"], capture_output=True,
                                                      text=True).stdout.strip(), "files": {}, "symbols": [], "errors": []}
    pool = []
    for f in files[:max(400, FILES)]:
        if len(doc["files"]) == FILES and sum(x[1]["kind"] in CALLABLE for x in pool) >= 60: break
        text = f.read_text(errors="replace").split("\n")
        # A name that a macro makes is not in the text and nobody asks for it.
        syms = [x for x in flatten(srv.ask("textDocument/documentSymbol", {"textDocument": {"uri": uri(f)}}))
                if x["name"] and x["name"] in text[x["line"] - 1]]
        name = str(f.relative_to(root))
        if len(doc["files"]) < FILES and len([x for x in syms if not x["local"]]) >= 3: doc["files"][name] = syms
        found = [(name, x) for x in syms if not x["local"] and x["name"].replace("_", "a").isalnum() and x["name"] in text[x["line"] - 1]
                 and x["kind"] in CALLABLE | {"class", "interface", "struct", "enum"} and x["kind"] != "constructor"]
        rnd.shuffle(found)
        pool += found[:8]
    rnd.shuffle(pool)
    calls = [x for x in pool if x[1]["kind"] in CALLABLE][:max(0, SYMBOLS - 8)]
    for f, s in calls + [x for x in pool if x[1]["kind"] not in CALLABLE][:min(8, SYMBOLS)]:
        at = {"textDocument": {"uri": uri(root / f)}, "position": {"line": s["line"] - 1, "character": s["col"]}}
        e = {"file": f, **s}
        try:
            refs = srv.ask("textDocument/references", {**at, "context": {"includeDeclaration": False}}) or []
            found = srv.ask("textDocument/definition", at) or []
            e["defs"] = sorted({(p, d.get("targetSelectionRange", d.get("range"))["start"]["line"] + 1)
                                for d in (found if isinstance(found, list) else [found]) if (p := rel(d.get("targetUri", d.get("uri")), root))})
            e["refs"] = sorted({(p, r["range"]["start"]["line"] + 1) for r in refs if (p := rel(r["uri"], root))})
            if s["kind"] in CALLABLE:
                items = srv.ask("textDocument/prepareCallHierarchy", at) or []
                e["callers"], e["callees"] = [], []
                for it in items[:1]:
                    for c in srv.ask("callHierarchy/incomingCalls", {"item": it}) or []:
                        if (p := rel(c["from"]["uri"], root)):
                            e["callers"].append([p, c["from"]["name"], sorted(r["start"]["line"] + 1 for r in c["fromRanges"])])
                    try:
                        for c in srv.ask("callHierarchy/outgoingCalls", {"item": it}) or []:
                            if (p := rel(c["to"]["uri"], root)):
                                e["callees"].append([p, c["to"]["name"], c["to"]["selectionRange"]["start"]["line"] + 1])
                    except RuntimeError as x: e["callees"] = None; doc["errors"].append(str(x))
        except (RuntimeError, TimeoutError) as x:
            doc["errors"].append(f"{f}:{s['name']}: {x}"); continue
        doc["symbols"].append(e)
    json.dump(doc, open(out, "w"), indent=1)
    print(lang, "files", len(doc["files"]), "symbols", len(doc["symbols"]),
          "with refs", sum(bool(e["refs"]) for e in doc["symbols"]),
          "with callers", sum(bool(e.get("callers")) for e in doc["symbols"]),
          "with callees", sum(bool(e.get("callees")) for e in doc["symbols"]), "errors", doc["errors"][:4])
    srv.p.kill()


main()
