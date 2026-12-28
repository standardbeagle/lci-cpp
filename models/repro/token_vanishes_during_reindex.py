#!/usr/bin/env python3
"""Reproduce TLA+ finding TokenNeverVanishes (models/tla/as-built-reads.cfg).

During a bulk index run (POST /reindex) the scanner loads every file's new bytes into the
content store, which publishes at once, while the trigram, postings and symbol stores stay
staged until the run commits. A search narrows with the old trigrams and verifies against the
new bytes, so text that moved from one file to another is found in neither.

Shortest path (from TLC): the index holds a.go with the token; the token moves on disk from
a.go to b.go; a bulk run scans a.go (new bytes, no token, published); a query pins the old file
map, narrows to a.go with the old trigrams, verifies against the new bytes: nothing, though the
token is on disk and in both the old and the new generation.

Steps: a root with a large corpus and `watch_mode false` (only the reindex changes the index);
a.go holds VANISHTOKEN; start the server; move the token to b.go; POST /reindex while four
clients search for the token; wait for the run to commit.

Every answer is one of: [a.go] (the old generation), [b.go] (the new one), or [] (neither:
the defect). Exit 0 when no answer was empty, 1 when one was (reproduced), 3 when the run could
not decide (including the server dying: see server_crashes_on_search_during_reindex.py).
"""
import os
import sys
import time
from collections import Counter

from repro_common import Hammer, Session, big_corpus, http_call, server_alive

FILES = int(os.environ.get("REPRO_FILES", "3000"))
TOKEN = "VANISHTOKEN"


def main():
    s = Session()
    try:
        root = os.path.join(s.work, "root")
        big_corpus(root, FILES)
        with open(os.path.join(root, ".lci.kdl"), "w") as f:
            f.write("index {\n    watch_mode false\n}\n")
        a, b = os.path.join(root, "a.go"), os.path.join(root, "b.go")
        with open(a, "w") as f:
            f.write(f"package corpus\n\n// {TOKEN} lives here.\n")
        code, _out, err = s.lci.run("1", ["search", TOKEN, "-r", root])
        if code != 0:
            print("server did not start:", err.strip())
            return 3
        addr = s.address(root)
        with open(a, "w") as f:
            f.write("package corpus\n\n// the token moved away.\n")
        with open(b, "w") as f:
            f.write(f"package corpus\n\n// {TOKEN} lives here now.\n")

        with Hammer(addr, TOKEN) as h:
            code, body = http_call(addr, "POST", "/reindex", {}, timeout=60)
            time.sleep(0.2)
            s.wait_idle_ready(addr, 60)
        counts = Counter(tuple(x) for x in h.answers)
        print(f"answers during the reindex: {dict(counts)}; errors: {dict(Counter(h.errors))}")
        empty = counts.get((), 0)
        if empty:
            print(f"REPRODUCED: {empty} searches found the token in no file")
            return 1
        if not server_alive(s.lci, root) or not h.answers:
            print("undecided: the server stopped answering")
            return 3
        print("no search came back empty: not reproduced")
        return 0
    finally:
        s.close()


if __name__ == "__main__":
    sys.exit(main())
