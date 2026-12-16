#!/usr/bin/env python3
"""Searches running while a POST /reindex commits crash the server (SIGSEGV).

Found while driving the TLA+ trace for TokenNeverVanishes against a real server: with four
clients searching, the server died at the end of a reindex. Under gdb the faulting thread is a
search: IndexServer::handle_search -> SearchEngine::search -> MasterIndex::load_snapshot.
handle_search loads the raw `SearchEngine*` from `search_engine_` and calls it with no lock and
no reference; the reindex thread's commit replaces `owned_search_engine_` (a unique_ptr) under
`mu_`, which destroys the engine a search may still be inside.

Steps: a root with a large corpus; start the server; four clients search in a loop; POST
/reindex up to five times, waiting for each to commit; after each, check the server still
answers.

Exit 0 when the server survived every reindex, 1 when it died (reproduced), 3 undecided.
"""
import os
import sys
import time

from repro_common import Hammer, Session, big_corpus, http_call, server_alive

FILES = int(os.environ.get("REPRO_FILES", "3000"))
ROUNDS = int(os.environ.get("REPRO_ROUNDS", "5"))


def main():
    s = Session()
    try:
        root = os.path.join(s.work, "root")
        big_corpus(root, FILES)
        code, _out, err = s.lci.run("1", ["search", "Helper1_1", "-r", root])
        if code != 0:
            print("server did not start:", err.strip())
            return 3
        addr = s.address(root)
        with Hammer(addr, "Helper1_") as h:
            for i in range(ROUNDS):
                try:
                    http_call(addr, "POST", "/reindex", {}, timeout=60)
                except OSError as e:
                    print(f"reindex {i + 1}: {type(e).__name__}")
                time.sleep(0.2)
                s.wait_idle_ready(addr, 30)
                if not server_alive(s.lci, root):
                    print(f"REPRODUCED: the server died during reindex {i + 1} of {ROUNDS} "
                          f"({len(h.answers)} searches answered before it)")
                    return 1
        print(f"the server survived {ROUNDS} reindexes under {len(h.answers)} searches: "
              f"not reproduced")
        return 0
    finally:
        s.close()


if __name__ == "__main__":
    sys.exit(main())
