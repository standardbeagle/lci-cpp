#!/usr/bin/env python3
"""Small readers of statewalk's and TLC's JSON for run.sh, one line each.

  summarize.py check <check.json>     states and steps explored
  summarize.py tlc <tlc.json>         distinct states and completion
  summarize.py run <run.json>         counts and coverage
  summarize.py failures <run.json>    one line per distinct failure: kind action@from,
                                      a tab, and what was expected and seen instead
"""
import json
import sys


def main(kind, path):
    try:
        d = json.load(open(path))
    except (OSError, ValueError) as e:
        print(f"unreadable: {e}")
        return
    if kind == "check":
        print(f"{d.get('states')} states, {d.get('steps')} steps, violations {len(d.get('violations') or [])}")
    elif kind == "tlc":
        print(f"{d.get('distinctStates')} distinct states, completed={d.get('completed')}, "
              f"findings {len(d.get('findings') or [])}")
    elif kind == "run":
        s = d.get("summary") or {}
        cov = d.get("coverage") or {}
        t, p, r = (cov.get(k) or {} for k in ("transitions", "pairs", "refusals"))
        print(f"{s.get('passed')} passed, {s.get('failed')} failed, {s.get('errors')} errors, "
              f"{s.get('notChecked')} not checked; transitions {t.get('covered')}/{t.get('total')}, "
              f"pairs {p.get('covered')}/{p.get('total')}, refusals {r.get('covered')}/{r.get('total')}")
    elif kind == "failures":
        seen = {}
        for sc in d.get("scenarios") or []:
            if sc.get("outcome") not in ("fail", "error"):
                continue
            f = sc.get("failure") or {}
            a = f.get("action") or {}
            sig = f"{f.get('kind')} {a.get('action', '?')}@{a.get('from', '?')}"
            what = "; ".join(f"{m.get('instance')}: expected {m.get('expected')}, seen {m.get('observed')}"
                             for m in f.get("mismatches") or [])
            # Failures that share a signature can have seen different states.
            details = seen.setdefault(sig, [])
            detail = " ".join((what or f.get("message") or "").split())
            if detail not in details:
                details.append(detail)
        for sig in sorted(seen):
            print(f"{sig}\t{' | '.join(seen[sig])}")


if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2])
