#!/usr/bin/env python3
"""A query against a server that is still building its index fails instead of waiting.

Found by the statewalk model server-lifecycle.kdl, transition query1 Indexing1 -> Ready1: README
says any command that needs an index starts a server and uses it; a query that has to start the
server waits for its index (ensure_server_running's two-phase wait). A query that finds the
server already running returns at once (src/cli/server.cpp, ensure_server_running: a live
server of the same build is returned without wait_for_ready), so the search gets HTTP 503
"index not ready - still indexing" and the command fails. Two agents starting in one root, or a
query right after `lci server --daemon`, hit it.

Shortest path: serve (`lci server --daemon`), then query1 (`lci search <pattern>`).

Exit 0 when the query waits and answers (fixed), 1 when it fails with 503 (reproduced),
3 undecided.
"""
import os
import sys

from repro_common import Session


def main():
    s = Session()
    try:
        root = os.path.join(s.work, "root")
        os.makedirs(root)
        with open(os.path.join(root, "a.go"), "w") as f:
            f.write("package a\n\nfunc Hello() {}\n")
        code, _o, err = s.lci.run("1", ["server", "--daemon", "-r", root],
                                  extra_env={"LCI_DEBUG_INDEX_DELAY_MS": "3000"})
        if code != 0:
            print("server did not start:", err.strip())
            return 3
        s.address(root)
        code, out, err = s.lci.run("1", ["search", "Hello", "-r", root])
        print(f"`lci search Hello` while the server indexes: exit {code}: "
              f"{(err or out).strip()[:200]}")
        if code == 0 and "Hello" in out:
            print("the query waited for the index: not reproduced")
            return 0
        if "503" in err or "not ready" in err:
            print("REPRODUCED: the query failed instead of waiting for the index")
            return 1
        return 3
    finally:
        s.close()


if __name__ == "__main__":
    sys.exit(main())
