"""A client for `lci mcp` over stdio."""
import json, subprocess


class Mcp:
    def __init__(self, lci, root):
        self.p = subprocess.Popen([lci, "-r", str(root), "mcp"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=subprocess.DEVNULL, text=True, cwd=root)
        self.n = 0
        self.ask("initialize", {"protocolVersion": "2024-11-05", "capabilities": {}, "clientInfo": {"name": "check", "version": "1"}})

    def ask(self, method, params):
        self.n += 1
        self.p.stdin.write(json.dumps({"jsonrpc": "2.0", "id": self.n, "method": method, "params": params}) + "\n")
        self.p.stdin.flush()
        while line := self.p.stdout.readline():
            m = json.loads(line)
            if m.get("id") == self.n: return m
        raise RuntimeError("lci mcp ended")

    def call(self, tool, **args):
        """The answer as JSON, or as text where it is none."""
        m = self.ask("tools/call", {"name": tool, "arguments": args})
        text = "".join(c.get("text", "") for c in m.get("result", {}).get("content", [])) or json.dumps(m.get("error"))
        try: return json.loads(text)
        except json.JSONDecodeError: return text

    def close(self):
        self.p.stdin.close()
        self.p.wait(30)
