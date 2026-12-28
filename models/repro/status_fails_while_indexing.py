#!/usr/bin/env python3
"""`lci status` fails while the server is building its index.

Found by the statewalk model server-lifecycle.kdl: after `serve`, the model's Indexing1 state
is told apart by `lci status --json` reporting ready=false. Instead `lci status` exits 1 with
"failed to get server stats: server error (HTTP 503): index not ready - still indexing":
run_status (src/cli/status.cpp) asks /stats before /status, and /stats answers 503 until the
index is ready (require_ready). Its own "Status: Indexing (x% complete)" branch is unreachable.

Shortest path: `serve` (`lci server --daemon`, with LCI_DEBUG_INDEX_DELAY_MS holding the build
back), then `lci status --json`.

Exit 0 when status reports the indexing server (fixed), 1 when it fails (reproduced), 3 undecided.
"""
import os
import sys
import time

from repro_common import Session

def main():
    s = Session()
    try:
        root = os.path.join(s.work, "root")
        os.makedirs(root)
        with open(os.path.join(root, "a.go"), "w") as f:
            f.write("package a\n\nfunc Hello() {}\n")
        code, _o, err = s.lci.run("1", ["server", "--daemon", "-r", root],
                                  extra_env={"LCI_DEBUG_INDEX_DELAY_MS": "5000"})
        if code != 0:
            print("server did not start:", err.strip())
            return 3
        s.address(root)
        time.sleep(0.3)
        code, out, err = s.lci.run("1", ["status", "--json", "-r", root])
        print(f"lci status --json while indexing: exit {code}: {(out or err).strip()[:300]}")
        if code == 0 and '"ready": false' in out:
            print("status reports the indexing server: not reproduced")
            return 0
        print("REPRODUCED: lci status fails while the server indexes")
        return 1
    finally:
        s.close()


if __name__ == "__main__":
    sys.exit(main())
