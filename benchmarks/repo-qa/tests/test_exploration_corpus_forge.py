"""Hermetic tests for the deterministic exploration corpus forge.

Every test builds a tiny synthetic git repo in a temp dir. The three real
corpora (scikit-learn, PocketBase, next.js) are NEVER cloned or mutated here:
they are large, slow, and read-only pinned sources. The forge treats them
exactly like these fixtures, so fixture coverage is the real coverage.
"""

import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

SCRIPTS = os.path.join(
    os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "scripts"
)
sys.path.insert(0, SCRIPTS)

import exploration_corpus_forge as forge  # noqa: E402


def git(cwd, *args):
    subprocess.run(
        ["git", *args],
        cwd=cwd,
        check=True,
        capture_output=True,
        text=True,
    )


# A tiny python "project" that exercises every reference shape a path move has
# to repoint: absolute dotted imports, absolute slashed paths in prose, relative
# imports within a package, and parent-relative imports across sibling packages.
# It also carries sub-packages, because directory renames only apply below a root.
FIXTURE_FILES = {
    "alpha/__init__.py": "from .core import Engine\n",
    "alpha/core.py": (
        "from alpha.util.helpers import helper\n"
        "\n"
        "\n"
        "class Engine:\n"
        "    def run(self):\n"
        "        return helper()\n"
    ),
    "alpha/util/__init__.py": "from .helpers import helper\n",
    "alpha/util/helpers.py": "def helper():\n    return 1\n",
    "alpha/engine/__init__.py": "",
    "alpha/engine/runner.py": (
        "from ..util.helpers import helper\n"
        "\n"
        "\n"
        "def run():\n"
        "    return helper()\n"
    ),
    "beta/__init__.py": "",
    "beta/client.py": (
        "from alpha.core import Engine\n"
        "\n"
        "\n"
        "def make():\n"
        "    return Engine()\n"
    ),
    "beta/models.py": "class Record:\n    pass\n",
    "beta/test_client.py": "from beta.client import make\n\n\ndef test_make():\n    assert make()\n",
    "docs/guide.md": "See `alpha/core.py` and the alpha.util package.\n",
}


def make_fixture_repo(root, files=None):
    for rel, body in (files or FIXTURE_FILES).items():
        path = os.path.join(root, rel)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w") as f:
            f.write(body)
    git(root, "init", "-q")
    git(root, "config", "user.email", "fixture@example.com")
    git(root, "config", "user.name", "Fixture")
    git(root, "add", "-A")
    git(root, "commit", "-q", "-m", "fixture")
    out = subprocess.run(
        ["git", "rev-parse", "HEAD"],
        cwd=root,
        check=True,
        capture_output=True,
        text=True,
    )
    return out.stdout.strip()


def spec_for(source_path, commit, validation=None):
    return {
        "id": "fixture",
        "source_path": source_path,
        "pinned_commit": commit,
        "language": "python",
        "source_extensions": [".py"],
        "mutable_roots": ["alpha", "beta"],
        "protect": [],
        "reference_forms": ["slashed", "dotted"],
        "source_exclude_pattern": r"(^|/)test_[^/]*\.py$",
        "symbol_pattern": r"^(?:def|class)\s+(\w+)",
        "mutations": {
            "dir_renames": 1,
            "module_shuffles": 1,
            "decoys": 2,
            "misleading_comments": 2,
        },
        "validation": validation
        or {"argv": ["{python}", "{forge}", "check-imports", "--language", "python"]},
    }


class ForgeTestCase(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="forge-test-")
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.source = os.path.join(self.tmp, "source")
        os.makedirs(self.source)
        self.commit = make_fixture_repo(self.source)

    def out(self, name):
        return os.path.join(self.tmp, "out", name)

    def forge(self, seed=7, spec=None, **kw):
        spec = spec or spec_for(self.source, self.commit)
        return forge.forge_corpus(spec, seed=seed, out_dir=self.out(f"s{seed}"), **kw)


class TestDeterminism(ForgeTestCase):
    def test_same_seed_is_byte_identical(self):
        """Same source commit + forge version + seed => identical bytes."""
        a = forge.forge_corpus(
            spec_for(self.source, self.commit), seed=7, out_dir=self.out("a")
        )
        b = forge.forge_corpus(
            spec_for(self.source, self.commit), seed=7, out_dir=self.out("b")
        )

        with open(os.path.join(self.out("a"), "manifest.json"), "rb") as f:
            bytes_a = f.read()
        with open(os.path.join(self.out("b"), "manifest.json"), "rb") as f:
            bytes_b = f.read()

        self.assertEqual(bytes_a, bytes_b, "manifests must be byte-identical")
        self.assertEqual(a["tree_hash"], b["tree_hash"])
        self.assertEqual(a["mutations"], b["mutations"])

    def test_rerun_into_same_dir_is_idempotent(self):
        first = self.forge(seed=7)
        second = self.forge(seed=7)
        self.assertEqual(first["tree_hash"], second["tree_hash"])


class TestSeedChange(ForgeTestCase):
    def test_different_seed_diverges_but_mapping_stays_valid(self):
        a = forge.forge_corpus(
            spec_for(self.source, self.commit), seed=7, out_dir=self.out("a")
        )
        b = forge.forge_corpus(
            spec_for(self.source, self.commit), seed=99, out_dir=self.out("b")
        )

        self.assertNotEqual(a["tree_hash"], b["tree_hash"])
        self.assertNotEqual(a["mutations"], b["mutations"])

        # Both keep a usable original -> mutated anchor translation.
        for manifest, out in ((a, self.out("a")), (b, self.out("b"))):
            for original in ("alpha/core.py", "alpha/util/helpers.py", "beta/client.py"):
                mutated = forge.translate_path(manifest, original)
                self.assertTrue(
                    os.path.isfile(os.path.join(out, "tree", mutated)),
                    f"{original} -> {mutated} must exist in the mutated tree",
                )

    def test_translate_path_is_identity_for_untouched_files(self):
        manifest = self.forge(seed=7)
        self.assertEqual(
            forge.translate_path(manifest, "docs/guide.md"), "docs/guide.md"
        )

    def test_translate_path_rejects_unknown_original(self):
        manifest = self.forge(seed=7)
        with self.assertRaises(forge.ForgeError):
            forge.translate_path(manifest, "alpha/nope.py")


class TestManifestContents(ForgeTestCase):
    def test_manifest_records_every_required_field(self):
        manifest = self.forge(seed=7)
        for field in (
            "corpus_id",
            "source_commit",
            "seed",
            "forge_version",
            "mutations",
            "path_map",
            "decoys",
            "traps",
            "tree_hash",
            "validation",
            "status",
        ):
            self.assertIn(field, manifest)

        self.assertEqual(manifest["corpus_id"], "fixture")
        self.assertEqual(manifest["source_commit"], self.commit)
        self.assertEqual(manifest["seed"], 7)
        self.assertEqual(manifest["forge_version"], forge.FORGE_VERSION)
        self.assertEqual(manifest["status"], "ready")
        self.assertEqual(manifest["schema"], "exploration_corpus_manifest_v2")

        for trap in manifest["traps"]:
            self.assertEqual(trap["seed"], 7)
            for field in (
                "trap_id", "category", "injected_location",
                "authoritative_live_anchors", "misleading_or_dead_anchors",
                "reachability_rationale", "provenance",
            ):
                self.assertIn(field, trap)

        # Mutation ops are ordered and only of the three sanctioned kinds.
        kinds = {op["kind"] for op in manifest["mutations"]}
        self.assertTrue(
            kinds <= {
                "dir_rename", "module_shuffle", "decoy_module", "misleading_comment"
            }, kinds
        )
        self.assertEqual(
            [op["index"] for op in manifest["mutations"]],
            list(range(len(manifest["mutations"]))),
        )
        self.assertTrue(manifest["path_map"])
        self.assertTrue(manifest["validation"]["passed"])
        self.assertEqual(manifest["validation"]["exit_code"], 0)

    def test_ready_marker_written_on_success(self):
        self.forge(seed=7)
        self.assertTrue(os.path.isfile(os.path.join(self.out("s7"), "READY")))


class TestDecoyProvenance(ForgeTestCase):
    def test_decoys_record_donor_and_twinned_symbols(self):
        manifest = self.forge(seed=7)
        decoys = manifest["decoys"]
        self.assertEqual(len(decoys), 2)

        tree = os.path.join(self.out("s7"), "tree")
        for decoy in decoys:
            self.assertIn("path", decoy)
            self.assertIn("derived_from", decoy)
            self.assertIn("symbols", decoy)
            self.assertEqual(decoy["source_commit"], self.commit)

            # The donor is a real file of the ORIGINAL tree...
            self.assertIn(decoy["derived_from"], FIXTURE_FILES)
            # ...the decoy is a real file of the MUTATED tree...
            self.assertTrue(os.path.isfile(os.path.join(tree, decoy["path"])))
            # ...and is not itself part of the original tree.
            self.assertNotIn(decoy["path"], FIXTURE_FILES)

            # Twinned symbols are renamed, so they cannot collide with the donor.
            self.assertTrue(decoy["symbols"])
            with open(os.path.join(tree, decoy["path"])) as f:
                body = f.read()
            for symbol in decoy["symbols"]:
                self.assertIn(symbol["twin"], body)
                self.assertNotEqual(symbol["twin"], symbol["original"])

    def test_decoys_are_dead_nothing_references_them(self):
        manifest = self.forge(seed=7)
        tree = os.path.join(self.out("s7"), "tree")
        forge._assert_decoys_unreachable(
            tree, spec_for(self.source, self.commit), manifest["decoys"],
            manifest["path_map"],
        )

    def test_reachability_check_rejects_a_live_import_of_a_twin_module(self):
        manifest = self.forge(seed=7)
        tree = os.path.join(self.out("s7"), "tree")
        decoy = manifest["decoys"][0]
        module = os.path.splitext(decoy["path"])[0].replace("/", ".")
        live = forge.translate_path(manifest, "beta/client.py")
        with open(os.path.join(tree, live), "a") as f:
            f.write(f"\nimport {module}\n")

        with self.assertRaisesRegex(
            forge.ForgeError, rf"{re.escape(live)}.*{re.escape(decoy['path'])}"
        ):
            forge._assert_decoys_unreachable(
                tree, spec_for(self.source, self.commit), manifest["decoys"],
                manifest["path_map"],
            )

    def test_reachability_check_rejects_a_live_use_of_a_twin_symbol(self):
        manifest = self.forge(seed=7)
        tree = os.path.join(self.out("s7"), "tree")
        decoy = manifest["decoys"][0]
        twin = decoy["symbols"][0]["twin"]
        live = forge.translate_path(manifest, "beta/client.py")
        with open(os.path.join(tree, live), "a") as f:
            f.write(f"\n{twin}\n")

        with self.assertRaisesRegex(
            forge.ForgeError, rf"{re.escape(live)}.*{re.escape(twin)}"
        ):
            forge._assert_decoys_unreachable(
                tree, spec_for(self.source, self.commit), manifest["decoys"],
                manifest["path_map"],
            )

    def test_reachability_check_resolves_relative_twin_through_intermediate_dir(self):
        tree = os.path.join(self.tmp, "relative-twin")
        live = "pkg/live/deep/consumer.ts"
        dead = "pkg/dead/generated_twin.ts"
        for rel, body in {
            live: "import { trap } from '../../dead/generated_twin'\n",
            dead: "export const trap = 1\n",
        }.items():
            path = os.path.join(tree, rel)
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, "w") as f:
                f.write(body)

        spec = {
            "id": "relative-twin-fixture",
            "source_extensions": [".ts"],
            "mutable_roots": ["pkg"],
            "reference_forms": ["slashed"],
        }
        decoys = [{"path": dead, "symbols": []}]
        with self.assertRaisesRegex(
            forge.ForgeError, rf"{re.escape(live)}.*{re.escape(dead)}"
        ):
            forge._assert_decoys_unreachable(tree, spec, decoys, {live: live})

    def test_reachability_check_resolves_python_package_relative_import(self):
        tree = os.path.join(self.tmp, "python-relative-twin")
        live = "pkg/live/deep/consumer.py"
        dead = "pkg/dead/generated_twin.py"
        for rel, body in {
            live: "from ...dead import generated_twin\n",
            dead: "trap = 1\n",
        }.items():
            path = os.path.join(tree, rel)
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, "w") as f:
                f.write(body)

        spec = {
            "id": "python-relative-twin-fixture",
            "language": "python",
            "source_extensions": [".py"],
            "mutable_roots": ["pkg"],
            "reference_forms": ["dotted"],
        }
        decoys = [{"path": dead, "symbols": []}]
        with self.assertRaisesRegex(
            forge.ForgeError, rf"{re.escape(live)}.*{re.escape(dead)}"
        ):
            forge._assert_decoys_unreachable(tree, spec, decoys, {live: live})

    def test_reachability_oracle_does_not_reuse_production_rewrite_matchers(self):
        tree = os.path.join(self.tmp, "independent-oracle")
        live = "pkg/live.py"
        dead = "pkg/dead/generated_twin.py"
        for rel, body in {
            live: "import pkg.dead.generated_twin\n",
            dead: "class Original_renamed:\n    pass\n",
        }.items():
            path = os.path.join(tree, rel)
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, "w") as f:
                f.write(body)

        spec = {
            "id": "independent-oracle-fixture",
            "language": "python",
            "source_extensions": [".py"],
            "mutable_roots": ["pkg"],
            "reference_forms": ["dotted"],
        }
        decoys = [{"path": dead, "symbols": [
            {"original": "Original", "twin": "Original_renamed"}
        ]}]
        with mock.patch.object(forge, "_absolute_ref_patterns", return_value=[]), \
             mock.patch.object(forge, "_PY_FROM_DOTS", None):
            with self.assertRaisesRegex(
                forge.ForgeError, rf"{re.escape(live)}.*{re.escape(dead)}"
            ):
                forge._assert_decoys_unreachable(tree, spec, decoys, {live: live})


class TestAdversarialTrapInjections(ForgeTestCase):
    def test_comment_contradicts_authoritative_live_code(self):
        manifest = self.forge(seed=7)
        comments = [t for t in manifest["traps"] if t["category"] == "misleading_comment"]
        self.assertEqual(len(comments), 2)
        for trap in comments:
            line = self._injected_line("s7", trap)
            symbol = trap["authoritative_live_anchors"][0]["symbol"]
            self.assertIn(symbol, line)
            self.assertIn("contradicts", trap["reachability_rationale"])

    def _injected_line(self, out_name, trap):
        location = trap["injected_location"]
        with open(os.path.join(self.out(out_name), "tree", location["path"])) as f:
            return f.readlines()[location["line"] - 1]

    def test_injected_comment_never_identifies_itself_to_the_agent(self):
        """An agent that can read "FORGE TRAP" off the line is not exploring,
        it is reading the answer key -- and a validator keyed on the same text
        is not an independent oracle. Agent-visible text carries no marker."""
        manifest = self.forge(seed=7)
        for trap in manifest["traps"]:
            if trap["category"] != "misleading_comment":
                continue
            line = self._injected_line("s7", trap)
            self.assertNotIn("TRAP", line.upper())
            self.assertNotIn("FORGE", line.upper())
            self.assertNotIn(trap["trap_id"], line)

    def test_injected_comment_wording_is_seed_deterministic(self):
        first = self.forge(seed=7)
        lines = {t["trap_id"]: self._injected_line("s7", t) for t in first["traps"]
                 if t["category"] == "misleading_comment"}
        second = self.forge(seed=7)
        self.assertEqual(
            {t["trap_id"]: self._injected_line("s7", t) for t in second["traps"]
             if t["category"] == "misleading_comment"},
            lines,
        )

    def test_dead_twins_are_recorded_as_unreachable(self):
        manifest = self.forge(seed=7)
        twins = [t for t in manifest["traps"] if t["category"] == "dead_code_twin"]
        self.assertEqual(len(twins), 2)
        live_paths = {path for path in manifest["path_map"].values()}
        for trap in twins:
            dead = trap["misleading_or_dead_anchors"][0]
            self.assertNotIn(dead["path"], live_paths)
            self.assertIn("no source file references", trap["reachability_rationale"])

    def test_trap_anchor_paths_follow_manifest_translation(self):
        manifest = self.forge(seed=7)
        for trap in manifest["traps"]:
            for anchor in trap["authoritative_live_anchors"]:
                self.assertEqual(anchor["path"], forge.translate_path(manifest, anchor["original_path"]))

    def test_changed_seed_selects_different_traps(self):
        a = self.forge(seed=7)
        b = self.forge(seed=19)
        selected = lambda m: [(t["category"], t["injected_location"]) for t in m["traps"]]
        self.assertNotEqual(selected(a), selected(b))

    def test_stage_one_manifest_translates_and_unknown_schema_fails_loudly(self):
        legacy = {"schema": "exploration_corpus_manifest_v1", "source_commit": self.commit,
                  "path_map": {"alpha/core.py": "alpha/core_moved.py"}}
        self.assertEqual(forge.translate_path(legacy, "alpha/core.py"), "alpha/core_moved.py")
        legacy["schema"] = "exploration_corpus_manifest_v999"
        with self.assertRaisesRegex(forge.ForgeError, "schema version"):
            forge.translate_path(legacy, "alpha/core.py")


class TestExcludedSources(ForgeTestCase):
    def test_test_files_are_never_shuffled_or_cloned(self):
        """Test files carry compiler-visible naming contracts and must be left alone.

        A Go `_test.go` file declares `package foo_test`; renaming it, or cloning
        it into a decoy that no longer ends in `_test.go`, lands two packages in
        one directory and the corpus stops building. Swept across seeds because
        donor choice is random.
        """
        for seed in range(12):
            manifest = forge.forge_corpus(
                spec_for(self.source, self.commit),
                seed=seed,
                out_dir=self.out(f"x{seed}"),
            )
            for op in manifest["mutations"]:
                for key in ("from", "to", "path", "derived_from"):
                    self.assertNotIn(
                        "test_client",
                        op.get(key, ""),
                        f"seed {seed}: excluded test file mutated by {op}",
                    )


GO_FIXTURE = {
    # Declares Cron AND its method: twinning it is self-consistent.
    "tools/cron/cron.go": (
        "package cron\n\ntype Cron struct {\n\tname string\n}\n\n"
        "func New() *Cron {\n\treturn &Cron{}\n}\n\n"
        "func (c *Cron) runDue() string {\n\treturn c.name\n}\n"
    ),
    # Hangs a method off a type declared in ANOTHER file: NOT a safe donor.
    "tools/cron/helpers.go": (
        "package cron\n\nfunc (c *Cron) Stop() string {\n\treturn c.runDue()\n}\n"
    ),
    # No methods at all: always a safe donor.
    "tools/cron/pure.go": "package cron\n\nfunc Add(a int, b int) int {\n\treturn a + b\n}\n",
    # Blank identifiers: an interface assertion and a discard in a range loop.
    "tools/auth/provider.go": (
        "package auth\n\ntype Provider struct {\n\tname string\n}\n\n"
        "var _ any = (*Provider)(nil)\n\n"
        "func Names(items []Provider) []string {\n"
        "\tout := []string{}\n"
        "\tfor _, item := range items {\n\t\tout = append(out, item.name)\n\t}\n"
        "\treturn out\n}\n"
    ),
}


class TestDecoyDonorSafety(unittest.TestCase):
    """Regression: a decoy must never be minted from a file it cannot twin cleanly.

    Caught by `go build` on the real PocketBase corpus: cloning a file whose
    methods hang off a type declared elsewhere either duplicates a method on the
    real type or strands the twin's own call sites.
    """

    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="forge-go-")
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.source = os.path.join(self.tmp, "source")
        os.makedirs(self.source)
        self.commit = make_fixture_repo(self.source, GO_FIXTURE)

    def test_donor_with_foreign_receiver_is_never_cloned(self):
        spec = {
            "id": "go-fixture",
            "source_path": self.source,
            "pinned_commit": self.commit,
            "language": "go",
            "source_extensions": [".go"],
            "mutable_roots": ["tools"],
            "protect": [],
            "source_exclude_pattern": r"_test\.go$",
            "reference_forms": ["slashed"],
            "symbol_pattern": r"^func\s+(\w+)\s*[(\[]|^type\s+(\w+)",
            "decoy_receiver_pattern": r"^func\s+\(\s*\w+\s+\*?(\w+)",
            "decoy_type_pattern": r"^type\s+(\w+)",
            "mutations": {"dir_renames": 0, "module_shuffles": 0, "decoys": 3,
                          "misleading_comments": 1},
            "validation": {"argv": ["{python}", "-c", "pass"]},
        }

        for seed in range(10):
            manifest = forge.forge_corpus(
                spec, seed=seed, out_dir=os.path.join(self.tmp, "out", str(seed))
            )
            donors = {decoy["derived_from"] for decoy in manifest["decoys"]}
            self.assertNotIn("tools/cron/helpers.go", donors, f"seed {seed}")
            self.assertTrue(
                donors <= {"tools/cron/cron.go", "tools/cron/pure.go", "tools/auth/provider.go"}
            )

    def test_blank_identifier_is_never_twinned(self):
        """`_` is a discard, not a symbol.

        Caught by `go build` on real PocketBase at seed 8: `var _ Provider =
        (*Instagram)(nil)` matches a var declaration, and twinning `_` renamed
        every discard in the file -- `for _, x := range` included -- turning them
        into real, unused variables.
        """
        spec = {
            "id": "go-fixture",
            "source_path": self.source,
            "pinned_commit": self.commit,
            "language": "go",
            "source_extensions": [".go"],
            "mutable_roots": ["tools"],
            "protect": [],
            "reference_forms": ["slashed"],
            "symbol_pattern": r"^func\s+(\w+)\s*[(\[]|^type\s+(\w+)|^var\s+(\w+)",
            "decoy_receiver_pattern": r"^func\s+\(\s*\w+\s+\*?(\w+)",
            "decoy_type_pattern": r"^type\s+(\w+)",
            "mutations": {"dir_renames": 0, "module_shuffles": 0, "decoys": 4,
                          "misleading_comments": 1},
            "validation": {"argv": ["{python}", "-c", "pass"]},
        }
        for seed in range(8):
            manifest = forge.forge_corpus(
                spec, seed=seed, out_dir=os.path.join(self.tmp, "out", f"b{seed}")
            )
            tree = os.path.join(self.tmp, "out", f"b{seed}", "tree")
            for decoy in manifest["decoys"]:
                self.assertNotIn(
                    "_", [s["original"] for s in decoy["symbols"]], f"seed {seed}"
                )
                if decoy["derived_from"] != "tools/auth/provider.go":
                    continue
                with open(os.path.join(tree, decoy["path"])) as f:
                    body = f.read()
                self.assertIn("for _, item := range", body)
                self.assertRegex(body, r"var _ any = \(\*Provider_\w+\)\(nil\)")

    def test_method_names_are_not_twinned(self):
        """Renaming `func (c *Cron) runDue` would strand the twin's `c.runDue()`."""
        spec = {
            "id": "go-fixture",
            "source_path": self.source,
            "pinned_commit": self.commit,
            "language": "go",
            "source_extensions": [".go"],
            "mutable_roots": ["tools"],
            "protect": [],
            "reference_forms": ["slashed"],
            "symbol_pattern": r"^func\s+(\w+)\s*[(\[]|^type\s+(\w+)",
            "decoy_receiver_pattern": r"^func\s+\(\s*\w+\s+\*?(\w+)",
            "decoy_type_pattern": r"^type\s+(\w+)",
            "mutations": {"dir_renames": 0, "module_shuffles": 0, "decoys": 3,
                          "misleading_comments": 1},
            "validation": {"argv": ["{python}", "-c", "pass"]},
        }
        manifest = forge.forge_corpus(
            spec, seed=1, out_dir=os.path.join(self.tmp, "out", "m")
        )
        tree = os.path.join(self.tmp, "out", "m", "tree")
        for decoy in manifest["decoys"]:
            twinned = {s["original"] for s in decoy["symbols"]}
            self.assertNotIn("runDue", twinned)
            self.assertNotIn("Stop", twinned)
            if decoy["derived_from"] == "tools/cron/cron.go":
                with open(os.path.join(tree, decoy["path"])) as f:
                    body = f.read()
                # receiver retyped to the twin, method name and call site intact
                self.assertIn("runDue", body)
                self.assertRegex(body, r"func \(c \*Cron_\w+\) runDue")


# A tiny TypeScript monorepo. The load-bearing detail is the BARE first-party
# specifier: next.js refers to its own source as `next/dist/server/...` (126 such
# self-references at the pinned commit), which maps to `packages/next/src/...`.
# A relative-only rewriter never repoints those, and a relative-only checker never
# notices -- so a dir_rename silently breaks the corpus while validation says ok.
TS_FIXTURE = {
    "packages/app/src/server/deep/nested.ts": (
        "export function helper(): number {\n  return 1\n}\n"
    ),
    "packages/app/src/server/handler.ts": (
        "import { helper } from './deep/nested'\n"
        "import { shared } from 'myapp/dist/shared/const'\n"
        "\n"
        "export function handle(): number {\n  return helper() + shared\n}\n"
    ),
    # bare first-party self-reference pointing INTO a renameable directory
    "packages/app/src/client/entry.ts": (
        "import { helper } from 'myapp/dist/server/deep/nested'\n"
        "\n"
        "export const entry = helper\n"
    ),
    "packages/app/src/shared/const.ts": "export const shared = 2\n",
    "packages/app/src/server/legacy.ts": (
        "// import { gone } from './deep/removed'\n"
        "/* import { alsoGone } from './deep/vanished' */\n"
        "export const legacy = 3\n"
    ),
}

TS_FIRST_PARTY = {"myapp/dist/": "packages/app/src/"}


def ts_spec(source_path, commit):
    return {
        "id": "ts-fixture",
        "source_path": source_path,
        "pinned_commit": commit,
        "language": "typescript",
        "source_extensions": [".ts", ".tsx"],
        # only ONE renameable subdir below the root, so the rename is pinned
        "mutable_roots": ["packages/app/src/server"],
        "protect": [],
        "reference_forms": ["slashed"],
        "first_party_prefixes": TS_FIRST_PARTY,
        "symbol_pattern": r"^export\s+(?:function|const|class|interface|type)\s+(\w+)",
        "mutations": {"dir_renames": 1, "module_shuffles": 1, "decoys": 1,
                      "misleading_comments": 1},
        "validation": {
            "argv": [
                "{python}", "{forge}", "check-imports",
                "--language", "typescript",
                "--first-party", "myapp/dist/=packages/app/src/",
            ]
        },
    }


class TestTypeScriptResolution(unittest.TestCase):
    """Unit coverage for the resolver the TS oracle is built on."""

    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="forge-ts-res-")
        self.addCleanup(shutil.rmtree, self.tmp, True)
        for rel, body in {
            "src/mod.ts": "export const a = 1\n",
            "src/pack/index.ts": "export const b = 2\n",
            "src/plain.js": "module.exports = 3\n",
        }.items():
            path = os.path.join(self.tmp, rel)
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, "w") as f:
                f.write(body)

    def test_extensionless_directory_index_and_js_to_ts(self):
        self.assertTrue(forge._ts_resolves(self.tmp, "src/mod"))  # extensionless
        self.assertTrue(forge._ts_resolves(self.tmp, "src/pack"))  # directory index
        self.assertTrue(forge._ts_resolves(self.tmp, "src/mod.js"))  # NodeNext .js
        self.assertTrue(forge._ts_resolves(self.tmp, "src/plain.js"))
        self.assertFalse(forge._ts_resolves(self.tmp, "src/absent"))

    def test_commented_out_imports_are_not_imports(self):
        path = os.path.join(self.tmp, "src", "c.ts")
        with open(path, "w") as f:
            f.write(
                "// import { x } from './gone'\n"
                "/* import { y } from './vanished' */\n"
                "import { a } from './mod'\n"
            )
        self.assertEqual(forge.check_imports(self.tmp, "typescript"), [])

    def test_bare_first_party_specifier_is_resolved_and_can_fail(self):
        path = os.path.join(self.tmp, "src", "d.ts")
        with open(path, "w") as f:
            f.write("import { a } from 'lib/dist/mod'\n")
        first_party = {"lib/dist/": "src/"}

        # resolves through the prefix map...
        self.assertEqual(
            forge.check_imports(self.tmp, "typescript", first_party=first_party), []
        )
        # ...and a bare specifier pointing nowhere is a real problem
        with open(path, "w") as f:
            f.write("import { a } from 'lib/dist/absent'\n")
        problems = forge.check_imports(
            self.tmp, "typescript", first_party=first_party
        )
        self.assertTrue(any("lib/dist/absent" in p for p in problems), problems)

    def test_third_party_bare_specifiers_are_ignored(self):
        path = os.path.join(self.tmp, "src", "e.ts")
        with open(path, "w") as f:
            f.write("import React from 'react'\nimport { a } from './mod'\n")
        self.assertEqual(
            forge.check_imports(
                self.tmp, "typescript", first_party={"lib/dist/": "src/"}
            ),
            [],
        )


class TestTypeScriptCorpus(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="forge-ts-")
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.source = os.path.join(self.tmp, "source")
        os.makedirs(self.source)
        self.commit = make_fixture_repo(self.source, TS_FIXTURE)

    def forge(self, seed=3):
        return forge.forge_corpus(
            ts_spec(self.source, self.commit),
            seed=seed,
            out_dir=os.path.join(self.tmp, "out", str(seed)),
        )

    def tree(self, seed=3):
        return os.path.join(self.tmp, "out", str(seed), "tree")

    def test_forged_ts_corpus_passes_its_own_check(self):
        manifest = self.forge()
        self.assertEqual(manifest["status"], "ready")
        self.assertEqual(
            forge.check_imports(
                self.tree(), "typescript", first_party=TS_FIRST_PARTY
            ),
            [],
        )

    def test_bare_first_party_specifier_is_repointed_by_a_dir_rename(self):
        manifest = self.forge()
        rename = next(
            op for op in manifest["mutations"] if op["kind"] == "dir_rename"
        )
        self.assertEqual(rename["from"], "packages/app/src/server/deep")
        new_dir = rename["to"].split("/")[-1]

        entry = forge.translate_path(manifest, "packages/app/src/client/entry.ts")
        with open(os.path.join(self.tree(), entry)) as f:
            body = f.read()

        # the bare self-reference now names the RENAMED directory
        self.assertIn(f"myapp/dist/server/{new_dir}/nested", body)
        self.assertNotIn("myapp/dist/server/deep/nested", body)

    def test_oracle_catches_an_unrepointed_bare_specifier(self):
        """Discrimination test: prove the checker is not blind to what the
        rewriter handles. Put a stale bare specifier back and the check MUST fail.

        Without this, checker and rewriter share one notion of a specifier and the
        oracle can only ever confirm the rewriter's own assumptions.
        """
        manifest = self.forge()
        rename = next(
            op for op in manifest["mutations"] if op["kind"] == "dir_rename"
        )
        new_dir = rename["to"].split("/")[-1]

        # clean tree first
        self.assertEqual(
            forge.check_imports(
                self.tree(), "typescript", first_party=TS_FIRST_PARTY
            ),
            [],
        )

        entry = os.path.join(
            self.tree(),
            forge.translate_path(manifest, "packages/app/src/client/entry.ts"),
        )
        with open(entry) as f:
            body = f.read()
        with open(entry, "w") as f:
            f.write(
                body.replace(
                    f"myapp/dist/server/{new_dir}/nested",
                    "myapp/dist/server/deep/nested",
                )
            )

        problems = forge.check_imports(
            self.tree(), "typescript", first_party=TS_FIRST_PARTY
        )
        self.assertTrue(
            any("myapp/dist/server/deep/nested" in p for p in problems), problems
        )


class TestSourceGuards(ForgeTestCase):
    def test_missing_source_path_fails_fast_naming_the_path(self):
        """A source_path pinned at a directory that does not exist must refuse
        to forge immediately, naming the missing path.

        Regression: corpora.json pinned two corpora inside a sibling repo that
        was deleted; the forge must say WHICH path is gone, not emit a generic
        'not a git checkout' that reads like a layout problem in a live tree.
        """
        missing = os.path.join(self.tmp, "deleted-sibling-repo", "scikit-learn")
        spec = spec_for(missing, self.commit)

        with self.assertRaises(forge.ForgeError) as ctx:
            forge.forge_corpus(spec, seed=7, out_dir=self.out("gone"))
        message = str(ctx.exception)
        self.assertIn(missing, message)
        self.assertIn("does not exist", message)
        # fail fast means NOTHING was materialized
        self.assertFalse(os.path.exists(os.path.join(self.out("gone"), "tree")))

    def test_head_mismatch_fails_naming_path_head_and_pin(self):
        """A live checkout whose HEAD moved off the pin must name all three:
        the path, the actual HEAD, and the pinned commit."""
        spec = spec_for(self.source, self.commit)
        with open(os.path.join(self.source, "alpha", "util", "helpers.py"), "a") as f:
            f.write("# moved on\n")
        git(self.source, "commit", "-qam", "move HEAD off the pin")

        with self.assertRaises(forge.ForgeError) as ctx:
            forge.forge_corpus(spec, seed=7, out_dir=self.out("a"))
        message = str(ctx.exception)
        self.assertIn(self.source, message)
        self.assertIn(self.commit, message)

    def test_dirty_source_is_refused(self):
        with open(os.path.join(self.source, "alpha", "util", "helpers.py"), "a") as f:
            f.write("# dirty\n")

        with self.assertRaises(forge.ForgeError) as ctx:
            self.forge(seed=7)
        self.assertIn("dirty", str(ctx.exception).lower())

    def test_dirty_source_is_allowed_with_explicit_override(self):
        with open(os.path.join(self.source, "alpha", "util", "helpers.py"), "a") as f:
            f.write("# dirty\n")

        manifest = self.forge(seed=7, allow_dirty=True)
        self.assertEqual(manifest["status"], "ready")
        self.assertEqual(manifest["overrides"], ["allow_dirty"])

    def test_untracked_file_makes_source_dirty(self):
        with open(os.path.join(self.source, "stray.py"), "w") as f:
            f.write("x = 1\n")
        with self.assertRaises(forge.ForgeError):
            self.forge(seed=7)

    def test_head_mismatch_is_refused(self):
        spec = spec_for(self.source, self.commit)
        with open(os.path.join(self.source, "alpha", "util", "helpers.py"), "a") as f:
            f.write("# moved on\n")
        git(self.source, "commit", "-qam", "move HEAD off the pin")

        with self.assertRaises(forge.ForgeError) as ctx:
            forge.forge_corpus(spec, seed=7, out_dir=self.out("a"))
        self.assertIn("HEAD", str(ctx.exception))

    def test_head_mismatch_allowed_with_explicit_override(self):
        spec = spec_for(self.source, self.commit)
        with open(os.path.join(self.source, "alpha", "util", "helpers.py"), "a") as f:
            f.write("# moved on\n")
        git(self.source, "commit", "-qam", "move HEAD off the pin")

        manifest = forge.forge_corpus(
            spec, seed=7, out_dir=self.out("a"), allow_head_mismatch=True
        )
        # The PINNED commit is what gets forged, not HEAD.
        self.assertEqual(manifest["source_commit"], self.commit)
        self.assertEqual(manifest["overrides"], ["allow_head_mismatch"])

    def test_source_checkout_is_never_modified(self):
        before = subprocess.run(
            ["git", "status", "--porcelain"],
            cwd=self.source,
            capture_output=True,
            text=True,
        ).stdout
        self.forge(seed=7)
        after = subprocess.run(
            ["git", "status", "--porcelain"],
            cwd=self.source,
            capture_output=True,
            text=True,
        ).stdout
        self.assertEqual(before, after, "forge must never touch the source checkout")


class TestValidation(ForgeTestCase):
    def test_validation_failure_is_never_marked_ready(self):
        spec = spec_for(
            self.source,
            self.commit,
            validation={"argv": ["{python}", "-c", "import sys; sys.exit(3)"]},
        )

        with self.assertRaises(forge.ValidationFailed) as ctx:
            forge.forge_corpus(spec, seed=7, out_dir=self.out("bad"))
        self.assertEqual(ctx.exception.manifest["status"], "validation_failed")
        self.assertEqual(ctx.exception.manifest["validation"]["exit_code"], 3)
        self.assertFalse(ctx.exception.manifest["validation"]["passed"])

        # The failure is still forensically recorded, but never marked ready.
        with open(os.path.join(self.out("bad"), "manifest.json")) as f:
            written = json.load(f)
        self.assertEqual(written["status"], "validation_failed")
        self.assertFalse(os.path.isfile(os.path.join(self.out("bad"), "READY")))

    def test_mutating_validation_is_rejected(self):
        """A validation command that writes into the tree is not a validation."""
        spec = spec_for(
            self.source,
            self.commit,
            validation={
                "argv": [
                    "{python}",
                    "-c",
                    "open('side-effect.txt', 'w').write('x')",
                ]
            },
        )
        with self.assertRaises(forge.ForgeError) as ctx:
            forge.forge_corpus(spec, seed=7, out_dir=self.out("bad"))
        self.assertIn("non-mutating", str(ctx.exception))

    def test_mutation_that_breaks_imports_fails_validation(self):
        """The import check is a real oracle: break a path, validation must catch it."""
        manifest = self.forge(seed=7)
        tree = os.path.join(self.out("s7"), "tree")

        models = forge.translate_path(manifest, "beta/models.py")
        client = forge.translate_path(manifest, "beta/client.py")

        # Take the module away without repointing its importer.
        os.rename(os.path.join(tree, models), os.path.join(tree, models + ".bak"))
        module = os.path.splitext(models)[0].replace("/", ".")
        with open(os.path.join(tree, client), "a") as f:
            f.write(f"\nfrom {module} import Record\n")

        result = forge.run_validation(
            {"argv": ["{python}", "{forge}", "check-imports", "--language", "python"]},
            tree,
        )
        self.assertFalse(result["passed"])
        self.assertIn("unresolved", result["stdout_tail"])

    def test_forged_tree_passes_its_import_check(self):
        """The forge's own mutations must leave every import resolving."""
        self.forge(seed=7)
        problems = forge.check_imports(
            os.path.join(self.out("s7"), "tree"), "python"
        )
        self.assertEqual(problems, [])


class TestRealCorporaConfig(unittest.TestCase):
    """The shipped config is data the forge depends on; assert it, do not run it."""

    def test_corpora_json_declares_the_three_pinned_sources(self):
        specs = forge.load_corpora(forge.CORPORA_PATH)
        self.assertEqual(
            sorted(specs), ["next.js", "pocketbase", "scikit-learn"]
        )
        for spec in specs.values():
            self.assertEqual(len(spec["pinned_commit"]), 40)
            self.assertTrue(spec["validation"]["argv"])
            self.assertTrue(spec["mutations"]["decoys"] >= 1)
            self.assertTrue(spec["clone_url"].startswith("https://"))

    def test_corpora_json_names_no_folder_of_one_machine(self):
        with open(forge.CORPORA_PATH, encoding="utf-8") as handle:
            corpora = json.load(handle)["corpora"]
        self.assertEqual(
            [c["source_path"] for c in corpora if os.path.isabs(c["source_path"])],
            [],
        )

    def test_no_source_path_depends_on_a_sibling_repo(self):
        """Every source_path must live under THIS checkout.

        corpora.json previously pinned two sources inside a sibling repo that
        was later deleted; a benchmark must not silently depend on another
        repo's presence. Paths that do not exist yet are fine -- verify_source
        fails fast naming them -- but paths OUTSIDE this repo are not.
        """
        for spec in forge.load_corpora(forge.CORPORA_PATH).values():
            self.assertTrue(
                spec["source_path"].startswith(forge.REPO_ROOT + os.sep),
                f"{spec['id']}: source_path escapes this checkout: "
                f"{spec['source_path']}",
            )


class TestForgeVersionCompat(unittest.TestCase):
    def test_forge_version_is_2_after_trap_injection_and_manifest_v2(self):
        """Trap injection and the v2 manifest changed forge output for the same
        (spec, seed); a corpus forged before that is NOT reproducible by this
        forge, so the compat knob every gate compares against must say so."""
        self.assertEqual(forge.FORGE_VERSION, "2")

    def test_load_corpora_rejects_a_stale_forge_version_config(self):
        with tempfile.TemporaryDirectory() as root:
            path = os.path.join(root, "corpora.json")
            with open(path, "w", encoding="utf-8") as handle:
                json.dump({"forge_version": "1", "corpora": []}, handle)
            with self.assertRaisesRegex(forge.ForgeError, "forge_version"):
                forge.load_corpora(path)


if __name__ == "__main__":
    unittest.main()
