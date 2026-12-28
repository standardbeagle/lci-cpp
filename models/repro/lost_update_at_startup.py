#!/usr/bin/env python3
"""Reproduce TLA+ finding IndexMatchesDiskWhenQuiescent (models/tla/as-built-updates.cfg).

The watcher starts only after the startup index build has published, so a file changed after
the scanner read it and before the watcher started is never re-read: with watch mode on, the
server keeps serving the old text with no further event to correct it.

Shortest path (from TLC): BulkBegin; BulkScan(a) reads version 1; Edit(a) writes version 2 while
nothing watches; the build publishes; the watcher starts; quiescent with index != disk.

Steps here: a root with a large corpus and watch mode on (no .lci.kdl); `lci server --daemon`;
while the index builds, rewrite target.go with a new version marker every 20 ms; stop writing
when /status says ready; wait well past the debounce; search for the markers.

Exit 0 when the index agrees with the disk (the bug is fixed), 1 when it holds an older version
(reproduced), 3 when the run could not decide.
"""
import os
import re
import sys
import time

from repro_common import Session, big_corpus, http_call

FILES = int(os.environ.get("REPRO_FILES", "3000"))


def main():
    s = Session()
    try:
        root = os.path.join(s.work, "root")
        big_corpus(root, FILES)
        target = os.path.join(root, "target.go")

        def write(v):
            with open(target, "w") as f:
                f.write(f"package corpus\n\n// LOSTMARKv{v} marks version {v}.\n")

        version = 1
        write(version)
        code, _out, err = s.lci.run("1", ["server", "--daemon", "-r", root])
        if code != 0:
            print("server did not start:", err.strip())
            return 3
        addr = s.address(root)
        while True:
            st = s.status(addr)
            if st and st.get("ready"):
                break
            version += 1
            write(version)
            time.sleep(0.02)
        time.sleep(3.0)  # ten times the default 300 ms debounce
        code, body = http_call(addr, "POST", "/search", {"pattern": "LOSTMARKv", "max_results": 50})
        if code != 200:
            print("search failed:", code, body)
            return 3
        seen = set()
        for r in body.get("results", []):
            text = r.get("match", "") + " " + " ".join(r.get("context", {}).get("lines", []))
            seen.update(int(m) for m in re.findall(r"LOSTMARKv(\d+)", text))
        print(f"disk holds version {version}; the index holds {sorted(seen) or 'nothing'} "
              f"({version - 1} writes during the startup build, {FILES} corpus files)")
        if seen == {version}:
            print("index agrees with disk: not reproduced")
            return 0
        print("REPRODUCED: an edit made during the startup index build was lost")
        return 1
    finally:
        s.close()


if __name__ == "__main__":
    sys.exit(main())
