"""The state pages' check, driven as a program with a stand-in for statewalk."""

import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

SCRIPT = Path(__file__).resolve().parents[2] / "models" / "state_pages.py"

# Stands in for `statewalk check <model> --out <dir>`: the diagram is the model's own text.
FAKE = """#!{python}
import pathlib, sys
model, out = pathlib.Path(sys.argv[2]), pathlib.Path(sys.argv[4])
text = model.read_text()
if text == "broken":
    sys.exit("does not load")
out.mkdir(parents=True, exist_ok=True)
(out / "named-inside.mmd").write_text("stateDiagram-v2\\n    [*] --> " + text + "\\n")
"""


class StatePages(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        self.models = root / "models" / "statewalk"
        self.models.mkdir(parents=True)
        self.script = shutil.copy(SCRIPT, root / "models")
        fake = root / "bin" / "statewalk"
        fake.parent.mkdir()
        fake.write_text(FAKE.format(python=sys.executable))
        fake.chmod(0o755)
        self.env = {**os.environ, "PATH": f"{fake.parent}{os.pathsep}{os.environ['PATH']}"}
        (self.models / "door.kdl").write_text("Open")
        self.page = self.models / "door.md"

    def pages(self, *args):
        return subprocess.run([sys.executable, self.script, *args], env=self.env, capture_output=True, text=True)

    def test_a_written_page_shows_the_diagram_and_is_current(self):
        self.assertEqual(self.pages().returncode, 0)
        self.assertIn("```mermaid\nstateDiagram-v2\n    [*] --> Open\n```", self.page.read_text())
        self.assertEqual(self.pages("--check").returncode, 0)

    def test_a_missing_page_fails_and_is_not_written(self):
        result = self.pages("--check")
        self.assertEqual(result.returncode, 1)
        self.assertIn("door.md", result.stderr)
        self.assertFalse(self.page.exists())

    def test_a_page_behind_its_model_fails(self):
        self.pages()
        (self.models / "door.kdl").write_text("Closed")
        result = self.pages("--check")
        self.assertEqual(result.returncode, 1)
        self.assertIn("door.md", result.stderr)

    def test_a_page_edited_by_hand_fails(self):
        self.pages()
        self.page.write_text(self.page.read_text() + "more\n")
        self.assertEqual(self.pages("--check").returncode, 1)

    def test_a_model_that_does_not_load_fails(self):
        self.pages()
        (self.models / "door.kdl").write_text("broken")
        result = self.pages("--check")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("does not load", result.stderr)


if __name__ == "__main__":
    unittest.main()
