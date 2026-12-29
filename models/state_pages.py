#!/usr/bin/env python3
"""The state page beside each model in statewalk/: its diagram, as `statewalk check` draws it.

  state_pages.py            write the pages
  state_pages.py --check    write nothing; exit 1 when a page is missing or behind its model
"""
import argparse
import subprocess
import sys
import tempfile
from pathlib import Path

MODELS = Path(__file__).resolve().parent / "statewalk"


def page(model):
    with tempfile.TemporaryDirectory() as out:
        subprocess.run(["statewalk", "check", str(model), "--out", out], check=True, stdout=subprocess.DEVNULL)
        [diagram] = Path(out).glob("*.mmd")
        # One diagram per machine; a Mermaid block holds one.
        machines = diagram.read_text(encoding="utf-8").split("stateDiagram-v2\n")[1:]
    blocks = "".join(f"\n```mermaid\nstateDiagram-v2\n{m.rstrip()}\n```\n" for m in machines)
    return (f"# States: {model.stem}\n\n"
            f"Generated from [`{model.name}`]({model.name}) by `models/state_pages.py`. "
            f"Change the model, not this page.\n{blocks}")


def main(check):
    behind = []
    for model in sorted(MODELS.glob("*.kdl")):
        path, text = model.with_suffix(".md"), page(model)
        if not check:
            path.write_text(text, encoding="utf-8")
        elif not path.exists() or path.read_text(encoding="utf-8") != text:
            behind.append(path.name)
    if behind:
        sys.exit(f"missing or behind their model: {', '.join(behind)}. Run models/state_pages.py and commit the pages.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--check", action="store_true")
    main(parser.parse_args().check)
