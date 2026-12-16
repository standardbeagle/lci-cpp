"""Shared setup for the reproductions of the TLA+ findings (models/tla).

Every lci process runs with a private XDG_RUNTIME_DIR (see models/driver/lci_driver.py), so the
servers a reproduction starts are its own and are stopped when it ends.
"""
from __future__ import annotations

import os
import shutil
import signal
import sys
import tempfile
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "driver"))
from lci_driver import Lci, http_call  # noqa: E402  (path set above)


def big_corpus(root, files):
    """Enough Go files that a full index takes seconds, so its windows can be hit."""
    os.makedirs(root, exist_ok=True)
    body = "".join(
        f"\nfunc Helper{{i}}_{j}(x int) int {{\n\tif x > {j} {{\n\t\treturn x - {j}\n\t}}\n"
        f"\treturn Helper{{i}}_{j}(x + 1)\n}}\n" for j in range(12))
    for i in range(files):
        with open(os.path.join(root, f"gen{i}.go"), "w") as f:
            f.write("package corpus\n" + body.replace("{i}", str(i)))


class Session:
    def __init__(self):
        self.work = tempfile.mkdtemp(prefix="lcirp-", dir="/tmp")
        os.environ.pop("LCI_BIN_NEXT", None)
        self.lci = Lci(self.work)
        # A stopped run still stops its servers (the `finally: close()` in each script).
        signal.signal(signal.SIGTERM, lambda *_: sys.exit(143))

    def close(self):
        self.lci.stop_all()
        shutil.rmtree(self.work, ignore_errors=True)

    def address(self, root, wait=30.0):
        deadline = time.monotonic() + wait
        while time.monotonic() < deadline:
            s = self.lci.server_for(root)
            if s:
                return s["address"]
            time.sleep(0.05)
        raise RuntimeError("the server never appeared in `lci servers`")

    def status(self, addr):
        try:
            code, body = http_call(addr, "GET", "/status", timeout=10)
        except OSError:
            return None
        return body if code == 200 else None

    def wait_idle_ready(self, addr, wait=300.0):
        deadline = time.monotonic() + wait
        while time.monotonic() < deadline:
            st = self.status(addr)
            if st and st.get("ready") and not st.get("indexing_active"):
                return True
            time.sleep(0.05)
        return False


class Hammer:
    """Clients sharing one server: each thread searches in a loop and records every answer
    (the files returned) or error until stopped."""

    def __init__(self, addr, pattern, threads=4):
        import threading
        self.addr, self.pattern = addr, pattern
        self.answers, self.errors = [], []
        self.done = threading.Event()
        self.threads = [threading.Thread(target=self.run, daemon=True) for _ in range(threads)]

    def run(self):
        while not self.done.is_set():
            try:
                code, body = http_call(self.addr, "POST", "/search", {"pattern": self.pattern},
                                       timeout=10)
                if code == 200:
                    self.answers.append(sorted(os.path.basename(r["path"])
                                               for r in (body or {}).get("results", [])))
            except OSError as e:
                self.errors.append(type(e).__name__)
                time.sleep(0.05)

    def __enter__(self):
        for t in self.threads:
            t.start()
        return self

    def __exit__(self, *exc):
        self.done.set()
        for t in self.threads:
            t.join()


def server_alive(lci, root):
    """Whether the root's listed server still answers /ping."""
    s = lci.server_for(root)
    return bool(s) and lci.ping(s["address"]) is not None
