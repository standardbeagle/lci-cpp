"""The benchmark gate, driven as a program with stand-ins for the benchmark programs."""

import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

SCRIPT = Path(__file__).resolve().parents[2] / "scripts" / "bench_compare.py"

# Stands in for lci_benchmarks. The machine's speed is a file that every run
# changes, so a program's time depends on when it runs, as on a real machine.
FAKE = """#!{python}
import json, re, sys
only = next(a.split("=", 1)[1] for a in sys.argv if a.startswith("--benchmark_filter="))
out = next(a.split("=", 1)[1] for a in sys.argv if a.startswith("--benchmark_out="))
times, state, speeds, per_round = {times!r}, {state!r}, {speeds!r}, {per_round!r}
n = int(open(state).read())
own = {own!r}
open(state, "w").write(str(n + 1))
slow = speeds[(n // per_round) % len(speeds)] * own[(n // per_round) % len(own)]
json.dump({{"benchmarks": [{{"name": k, "real_time": v * slow, "time_unit": "ns"}}
                           for k, v in times.items()
                           if only[0] == "-" or re.search(only, k)]}}, open(out, "w"))
sys.exit({code})
"""


class BenchCompare(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.dir = Path(tmp.name)
        self.state = self.dir / "runs"
        self.state.write_text("0")

    def program(self, name, times, speeds=(1.0,), per_round=3, code=0, own=(1.0,)):
        path = self.dir / name
        path.write_text(FAKE.format(python=sys.executable, times=times, state=str(self.state),
                                    speeds=list(speeds), per_round=per_round, code=code,
                                    own=list(own)))
        path.chmod(0o755)
        return str(path)

    def gate(self, current, previous, release=None, stored=None, load="0.5", rounds=5):
        cmd = [sys.executable, str(SCRIPT), "--current", current,
               "--against", f"previous={previous}", "--against", f"v1={release or previous}",
               "--out", str(self.dir / "out"), "--rounds", str(rounds)]
        if stored is not None:
            path = self.dir / "stored.json"
            path.write_text(json.dumps({"format": 1, "benchmarks": stored}))
            cmd += ["--stored", str(path)]
        env = {k: v for k, v in os.environ.items() if k not in ("GITHUB_ACTIONS", "BENCH_GATE_MAX_LOAD")}
        p = subprocess.run(cmd, capture_output=True, text=True, env={**env, "BENCH_GATE_LOAD": load})
        return p.returncode, p.stdout + p.stderr

    def test_the_same_speed_passes(self):
        a = self.program("a", {"BM_A": 100, "BM_B": 7})
        code, out = self.gate(a, a)
        self.assertEqual(code, 0, out)
        self.assertIn("bench_compare: OK", out)

    def test_the_limit(self):
        old = self.program("old", {"BM_A": 1000, "BM_B": 7})
        code, out = self.gate(self.program("new", {"BM_A": 1490, "BM_B": 7}), old)
        self.assertEqual(code, 0, out)
        code, out = self.gate(self.program("new", {"BM_A": 1510, "BM_B": 7}), old)
        self.assertEqual(code, 1, out)
        self.assertIn("BM_A: 1.51x of previous", out)

    def test_small_slowdowns_add_up_against_the_release(self):
        code, out = self.gate(self.program("new", {"BM_A": 160}), self.program("old", {"BM_A": 130}),
                              release=self.program("rel", {"BM_A": 100}))
        self.assertEqual(code, 1, out)
        self.assertIn("BM_A: 1.60x of v1", out)
        self.assertNotIn("of previous\n", out)

    def test_a_machine_that_changes_its_speed_between_rounds(self):
        speeds = (1.0, 3.0, 1.5, 4.0, 2.0)
        old = self.program("old", {"BM_A": 100}, speeds)
        code, out = self.gate(self.program("new", {"BM_A": 100}, speeds), old)
        self.assertEqual(code, 0, out)
        self.state.write_text("0")
        code, out = self.gate(self.program("new", {"BM_A": 160}, speeds), old)
        self.assertEqual(code, 1, out)
        self.assertIn("BM_A: 1.60x of previous", out)

    def test_rounds_are_judged_one_by_one(self):
        # Slower in three rounds of five. The medians of all times are equal.
        speeds = (1, 1, 10, 5, 5)
        code, out = self.gate(self.program("new", {"BM_A": 100}, speeds, own=(1.6, 1.6, 1.6, 1, 1)),
                              self.program("old", {"BM_A": 100}, speeds))
        self.assertEqual(code, 1, out)
        self.assertIn("BM_A: 1.60x of previous", out)

    def test_a_slow_first_measurement_must_be_confirmed(self):
        # Two programs, five rounds each time: slow in the first five rounds only.
        slow_once = (1.6,) * 5 + (1.0,) * 5
        old = self.program("old", {"BM_A": 100, "BM_B": 7})
        code, out = self.gate(self.program("new", {"BM_A": 100, "BM_B": 7}, own=slow_once), old)
        self.assertEqual(code, 0, out)
        self.assertIn("BM_A: 1.60x of previous, then 1.00x  not confirmed", out)
        self.assertIn("bench_compare: OK", out)

    def test_a_slow_second_measurement_fails(self):
        # The first time says 1.6, the second 1.7: the second is reported.
        code, out = self.gate(self.program("new", {"BM_A": 100}, own=(1.6,) * 5 + (1.7,) * 5),
                              self.program("old", {"BM_A": 100}))
        self.assertEqual(code, 1, out)
        self.assertIn("BM_A: 1.70x of previous", out)

    def test_only_the_benchmarks_beyond_the_limit_are_measured_again(self):
        new = self.program("new", {"BM_A/10": 200, "BM_A/100": 100, "BM_B<int>(x)": 200})
        old = self.program("old", {"BM_A/10": 100, "BM_A/100": 100, "BM_B<int>(x)": 100})
        code, out = self.gate(new, old)
        self.assertEqual(code, 1, out)
        again = json.loads((self.dir / "out" / "current-5.json").read_text())["benchmarks"]
        self.assertEqual([b["name"] for b in again], ["BM_A/10", "BM_B<int>(x)"])

    def test_results_of_an_earlier_run_are_not_used(self):
        a = self.program("a", {"BM_A": 1})
        self.assertEqual(self.gate(a, a)[0], 0)
        silent = self.dir / "silent"
        silent.write_text("#!/bin/sh\nexit 0\n")
        silent.chmod(0o755)
        code, out = self.gate(str(silent), a)
        self.assertEqual(code, 2, out)
        self.assertNotIn("OK", out)

    def test_stored_times_are_only_reported(self):
        a = self.program("a", {"BM_A": 300})
        code, out = self.gate(a, a, stored={"BM_A": 100})
        self.assertEqual(code, 0, out)
        self.assertIn("BM_A: 3.00x", out)

    def test_a_benchmark_cannot_disappear_unseen(self):
        a = self.program("a", {"BM_A": 1})
        code, out = self.gate(a, a, stored={"BM_A": 1, "BM_GONE": 1})
        self.assertEqual(code, 1, out)
        self.assertIn("BM_GONE", out)

    def test_a_new_benchmark_is_named_as_not_compared(self):
        code, out = self.gate(self.program("new", {"BM_A": 1, "BM_NEW": 1}),
                              self.program("old", {"BM_A": 1}), stored={"BM_A": 1, "BM_NEW": 1})
        self.assertEqual(code, 0, out)
        self.assertRegex(out, r"BM_NEW\s+not in previous: not compared")

    def test_a_program_that_fails_fails_the_gate(self):
        a = self.program("a", {"BM_A": 1})
        code, out = self.gate(a, self.program("old", {"BM_A": 1}, code=3))
        self.assertEqual(code, 1, out)
        self.assertIn("previous ended with 3", out)

    def test_a_loaded_machine_reports_and_enforces_nothing(self):
        code, out = self.gate(self.program("new", {"BM_A": 200}), self.program("old", {"BM_A": 100}),
                              load="6.1")
        self.assertEqual(code, 0, out)
        self.assertIn("SKIPPED", out)
        self.assertNotIn("bench_compare: OK", out)

    def test_the_usual_load_of_the_shared_runner_is_judged(self):
        code, out = self.gate(self.program("new", {"BM_A": 200}), self.program("old", {"BM_A": 100}),
                              load="5.9")
        self.assertEqual(code, 1, out)


if __name__ == "__main__":
    unittest.main()
