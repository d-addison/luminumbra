#!/usr/bin/env python3
"""Offline regressions for handing hosted Windows build outputs to test jobs."""

import json
from pathlib import Path
import shutil
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import windows_handoff as handoff

REVISION = "a" * 40
PARTITION = [["one_test"], ["two_test"]]


def graph(targets, shared=3):
    lines = ['"all" [label="all"]']
    for index, target in enumerate(targets):
        lines += [f'"t{index}" [label="{target}"]', f'"t{index}" -> "all"']
        for source in [f"own{index}.obj", *(f"shared{item}.obj" for item in range(shared))]:
            lines += [f'"{source}" [label="{source}"]', f'"{source}" -> "t{index}"']
    return "\n".join(lines)


class WindowsHandoffTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.build, self.parts = self.root / "build", self.root / "parts"
        self.parts.mkdir()

    def write(self, relative, text):
        path = self.build / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")

    def configure(self):
        shutil.rmtree(self.build, ignore_errors=True)
        self.write("CMakeCache.txt", "configured")
        self.write("CTestTestfile.cmake", "configured")

    def produce(self):
        for shard, name in ((1, "one"), (2, "two")):
            self.configure()
            before = handoff.tree_state(self.build)
            self.write(f"bin/{name}_test.exe", name)
            self.write(f"{name}_tests.cmake", name)
            self.write("bin/shared.dll", f"linked in shard {shard}")
            self.write(f"CMakeFiles/{name}.obj", "object")
            self.write(f"bin/{name}_test.pdb", "symbols")
            self.write(".ninja_log", "log")
            handoff.pack(self.build, before, self.parts / f"part-{shard}", shard, REVISION, PARTITION)
        self.configure()

    def unpack(self, revision=REVISION, partition=PARTITION):
        return handoff.unpack(self.parts, self.build, revision, partition)

    def test_outputs_of_every_shard_are_restored_without_intermediates(self):
        self.produce()
        owners = self.unpack()
        self.assertEqual(set(owners), {"bin/one_test.exe", "bin/two_test.exe", "bin/shared.dll",
                                       "one_tests.cmake", "two_tests.cmake"})
        self.assertEqual((self.build / "bin/two_test.exe").read_text(encoding="utf-8"), "two")
        # A target linked twice comes from its lowest shard in every test job.
        self.assertEqual((self.build / "bin/shared.dll").read_text(encoding="utf-8"), "linked in shard 1")
        self.assertEqual((self.build / "CMakeCache.txt").read_text(encoding="utf-8"), "configured")

    def assert_refused_unchanged(self, message, **arguments):
        before = handoff.tree_state(self.build)
        with self.assertRaisesRegex(ValueError, message):
            self.unpack(**arguments)
        self.assertEqual(handoff.tree_state(self.build), before)

    def test_missing_foreign_and_repartitioned_shards_are_refused(self):
        self.produce()
        self.assert_refused_unchanged("revision differs", revision="b" * 40)
        self.assert_refused_unchanged("partition differs", partition=[["one_test"], ["other_test"]])
        shutil.rmtree(self.parts / "part-2")
        self.assert_refused_unchanged("missing or unexpected compile shard")
        shutil.copytree(self.parts / "part-1", self.parts / "part-1-again")
        self.assert_refused_unchanged("duplicate compile shard")

    def test_altered_extra_and_absent_files_are_refused(self):
        self.produce()
        program = self.parts / "part-2/files/bin/two_test.exe"
        program.write_text("TWO", encoding="utf-8")
        self.assert_refused_unchanged("digest mismatch: bin/two_test.exe")
        program.unlink()
        self.assert_refused_unchanged("differ from the manifest in shard 2")
        self.produce_again()
        (self.parts / "part-1/files/extra.exe").write_text("x", encoding="utf-8")
        self.assert_refused_unchanged("differ from the manifest in shard 1")

    def produce_again(self):
        shutil.rmtree(self.parts)
        self.parts.mkdir()
        self.produce()

    def test_unsafe_manifest_paths_are_refused(self):
        self.produce()
        path = self.parts / "part-1/handoff.json"
        document = json.loads(path.read_text(encoding="utf-8"))
        for relative in ("../escape.exe", "/abs.exe", "C:/abs.exe", "a\\b.exe", "a//b.exe", "bin/late.obj", ""):
            with self.subTest(relative=relative):
                path.write_text(json.dumps({**document, "files": {relative: "0"}}), encoding="utf-8")
                self.assert_refused_unchanged("unsafe handoff path")

    def test_an_empty_build_is_refused(self):
        self.configure()
        with self.assertRaisesRegex(ValueError, "no outputs"):
            handoff.pack(self.build, handoff.tree_state(self.build), self.parts / "p", 1, REVISION, PARTITION)

    def test_partition_covers_every_leaf_once_and_is_deterministic(self):
        targets = [f"target{index}" for index in range(37)]
        parts, objects = handoff.leaf_partition(graph(targets))
        self.assertEqual(len(parts), handoff.COMPILE_SHARDS)
        self.assertEqual(sorted(name for part in parts for name in part), sorted(targets))
        self.assertEqual((parts, objects), handoff.leaf_partition(graph(targets)))
        with self.assertRaisesRegex(ValueError, "leaf target count"):
            handoff.leaf_partition(graph(targets[:2]))

    def jobs(self, **changed):
        rows = [{"name": f"build / {handoff.SHARD_JOB}{shard}/4", "status": "completed", "conclusion": "success"}
                for shard in range(1, 5)]
        rows[2].update(changed)
        return [*rows, {"name": "build / Windows / MSVC shard 1", "status": "in_progress", "conclusion": None}]

    def artifacts(self, attempts=(1, 1, 1, 1), revisions=(REVISION,) * 4):
        return [{"name": f"hosted-msvc-shard-{shard}-{revision}-77-{attempt}", "expired": False}
                for shard, (attempt, revision) in enumerate(zip(attempts, revisions), 1)]

    def test_identity_needs_every_shard_green_at_one_revision(self):
        identity = lambda jobs, artifacts, attempt=1: handoff.shard_identity(jobs, artifacts, 77, attempt)
        self.assertEqual(identity(self.jobs(), self.artifacts()), REVISION)
        self.assertIsNone(identity(self.jobs(status="in_progress", conclusion=None), self.artifacts()))
        self.assertIsNone(identity([], self.artifacts()))
        for conclusion in ("failure", "cancelled", "skipped"):
            with self.assertRaisesRegex(ValueError, "did not pass: 3/4"):
                identity(self.jobs(conclusion=conclusion), self.artifacts())
        # A skipped matrix job keeps its unexpanded name.
        with self.assertRaisesRegex(ValueError, "did not pass"):
            identity([{"name": f"build / {handoff.SHARD_JOB}${{{{ matrix.shard }}}}/4", "status": "completed",
                       "conclusion": "skipped"}], [])
        with self.assertRaisesRegex(ValueError, "no identity artifact"):
            identity(self.jobs(), self.artifacts()[:3])
        with self.assertRaisesRegex(ValueError, "different revisions"):
            identity(self.jobs(), self.artifacts(revisions=(REVISION, REVISION, "b" * 40, REVISION)))

    def test_identity_uses_the_latest_attempt_of_a_rerun_shard(self):
        old = self.artifacts(revisions=("b" * 40,) * 4)
        rows = [*self.artifacts(attempts=(2, 2, 2, 2)), *old]
        self.assertEqual(handoff.shard_identity(self.jobs(), rows, 77, 2), REVISION)
        self.assertEqual(handoff.shard_identity(self.jobs(), rows, 77, 1), "b" * 40)


if __name__ == "__main__":
    unittest.main()
