#!/usr/bin/env python3
"""A second `lci server --daemon` for a served root reports success and orphans the live server.

Found by the statewalk model server-lifecycle.kdl's refusal probe "serve while Ready1": the model
expects the start refused (`already_serving`). Instead:

1. the command prints "Index server starting in background" and exits 0 (the daemon child's
   refusal goes only to the socket log);
2. the child's failed start runs IndexServer::shutdown_locked, which removes the socket file
   when `bound_socket_ino_ == 0` (it never bound one), so it unlinks the LIVE server's socket;
3. the live server keeps running, unreachable: `lci servers` reaps its registry entry as dead,
   `lci shutdown -r <root>` says no server is running, and the next command starts a second
   server for the same root beside it (the orphan still holds the start lock, so the new one
   waits out the 2 s zombie grace and starts unguarded).

Shortest path: query1 (any query starts the server), then serve.

Exit 0 when the live server is still reachable afterwards (fixed), 1 when it was orphaned
(reproduced), 3 undecided. The orphan is killed by pid before exit.
"""
import os
import sys
import time

from repro_common import Session, server_alive

def main():
    s = Session()
    try:
        root = os.path.join(s.work, "root")
        os.makedirs(root)
        with open(os.path.join(root, "a.go"), "w") as f:
            f.write("package a\n\nfunc Hello() {}\n")
        code, _o, err = s.lci.run("1", ["search", "Hello", "-r", root])
        if code != 0:
            print("server did not start:", err.strip())
            return 3
        live = s.lci.server_for(root)
        code, out, err = s.lci.run("1", ["server", "--daemon", "-r", root])
        print(f"second `lci server --daemon`: exit {code}: {(out or err).strip()[:200]}")
        time.sleep(1.5)
        listed = s.lci.server_for(root)
        code2, _o2, err2 = s.lci.run("1", ["shutdown", "-r", root])
        orphans = s.lci.orphans(root)
        print(f"live server pid {live['pid']}; listed afterwards: {bool(listed)}; "
              f"`lci shutdown -r` exit {code2} {err2.strip()[:120]}; "
              f"server processes still running for the root: {orphans}")
        if listed and code2 == 0:
            print("the live server stayed reachable: not reproduced")
            return 0
        if live["pid"] in orphans:
            print("REPRODUCED: the live server was orphaned (running, unreachable, unlisted)")
            return 1
        return 3
    finally:
        s.close()


if __name__ == "__main__":
    sys.exit(main())
