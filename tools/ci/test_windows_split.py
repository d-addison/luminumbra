#!/usr/bin/env python3
"""Offline regressions for the hosted/self-hosted Windows test split."""

import copy
import json
from pathlib import Path
import re
import sys
import tempfile
import unittest
import xml.etree.ElementTree as ET

sys.path.insert(0, str(Path(__file__).resolve().parent))
import ctest_shards as shards
import windows_handoff
import windows_split as split

ROOTS = {"build": "D:/a/r/build/release", "source": "D:/a/r"}
GL = split.GL_LOCK


def test(name, program="cpu_test", **properties):
    return {"name": name, "command": [f"C:/b/bin/{program}.exe", name],
            "properties": [{"name": key, "value": value} for key, value in properties.items()]}


def suite():
    """A synthetic full build: CPU cases above the MSVC floor plus every pinned kind."""
    tests = [test(f"Cpu.Case{index}") for index in range(shards.FLOORS["msvc"])]
    tests += [test(name, LABELS=["heavy"]) for name in sorted(shards.HEAVY_NAMES)]
    tests += [test(f"Gl.Case{index}", "render_smoke_test", RESOURCE_LOCK=[GL]) for index in range(20)]
    tests += [test(name, "common_tests") for name in sorted(split.TIMING_TESTS)]
    tests += [test("LoadPerf.Bound", "initial_world_loading_perf_test", RUN_SERIAL=True),
              test(split.DEBUGGER_PREFIX + "ReadsPdb", "render_measurement_test"),
              # Unpinned cases of a pinned program run hosted even though both lanes see them.
              test("Common.Plain", "common_tests"),
              *(test(name) for name in split.REQUIRED_TESTS)]
    return tests


def self_hosted_view(tests):
    """The same suite where only pinned programs were built."""
    kept = [case for case in tests if split.program(case) in split.PINNED_TARGETS]
    return kept + [{"name": "cpu_test" + split.NOT_BUILT, "properties": []}]


def junit(path, names, failed=()):
    root = ET.Element("testsuite", tests=str(len(names)), failures=str(len(failed)))
    for name in names:
        case = ET.SubElement(root, "testcase", name=name, status="fail" if name in failed else "run")
        if name in failed:
            ET.SubElement(case, "failure")
    ET.ElementTree(root).write(path, encoding="utf-8")


class WindowsSplitTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.directories = {lane: self.root / lane for lane in split.LANES}
        self.tests = suite()

    def produce(self, hosted=None, local=None, selection="full"):
        raws = {"hosted": self.tests if hosted is None else hosted,
                "self-hosted": self_hosted_view(self.tests) if local is None else local}
        for lane, raw in raws.items():
            for shard in split.LANES[lane]:
                target = self.directories[lane] / f"shard-{shard}"
                target.mkdir(parents=True, exist_ok=True)
                manifest = split.manifest_for(raw, lane, shard, selection, ROOTS)
                (target / "ctest.inventory.json").write_text(json.dumps({"tests": raw}), encoding="utf-8")
                (target / "ctest.all.json").write_text(json.dumps({"tests": raw}), encoding="utf-8")
                (target / "ctest.partition.json").write_text(json.dumps(manifest), encoding="utf-8")
                junit(target / "ctest.junit.xml", split.shard_names(manifest))

    def merge(self, selection="full"):
        output = self.root / "merged/ctest.junit.xml"
        split.merge(self.directories, output, selection)
        return [case.get("name") for case in ET.parse(output).getroot().iter("testcase")]

    def shard_report(self, lane, shard):
        path = self.directories[lane] / f"shard-{shard}/ctest.junit.xml"
        return path, [case.get("name") for case in ET.parse(path).getroot().iter("testcase")]

    def test_every_test_runs_in_exactly_one_lane(self):
        self.produce()
        merged = self.merge()
        self.assertEqual(sorted(merged), sorted(case["name"] for case in self.tests))
        local = {name for shard in split.LANES["self-hosted"] for name in self.shard_report("self-hosted", shard)[1]}
        self.assertEqual(local, {case["name"] for case in self.tests if case["name"].startswith(("Gl.", "LoadPerf."))
                                 or case["name"] in split.TIMING_TESTS
                                 or case["name"].startswith(split.DEBUGGER_PREFIX)})

    def test_light_selection_drops_only_the_heavy_roster(self):
        self.produce(selection="light")
        self.assertEqual(set(self.merge("light")), {case["name"] for case in self.tests} - shards.HEAVY_NAMES)
        with self.assertRaises(ValueError):
            self.merge("full")

    def test_a_dropped_test_is_refused_in_either_lane(self):
        for lane, ids in split.LANES.items():
            with self.subTest(lane=lane):
                self.produce()
                path, names = self.shard_report(lane, ids[0])
                junit(path, names[1:])
                with self.assertRaisesRegex(ValueError, "report differs from its partition"):
                    self.merge()

    def test_the_file_writer_contract_must_be_in_the_merged_report(self):
        self.tests = [case for case in self.tests if case["name"] not in split.REQUIRED_TESTS]
        self.produce()
        with self.assertRaisesRegex(ValueError, "required tests did not run: FarLadderOracleWriterContract"):
            self.merge()

    def check(self, hosted=None, local=None, ran_hosted=None, ran_local=None):
        hosted = self.tests if hosted is None else hosted
        local = self_hosted_view(self.tests) if local is None else local
        return split.check_split(
            hosted, hosted, local,
            split.lane_tests(hosted, "hosted")[1] if ran_hosted is None else ran_hosted,
            split.lane_tests(local, "self-hosted")[1] if ran_local is None else ran_local, "full")

    def test_the_union_check_names_lost_duplicated_and_misplaced_tests(self):
        hosted = split.lane_tests(self.tests, "hosted")[1]
        local = split.lane_tests(self_hosted_view(self.tests), "self-hosted")[1]
        self.check()
        with self.assertRaisesRegex(ValueError, "ran in no lane: Cpu.Case7$"):
            self.check(ran_hosted=[name for name in hosted if name != "Cpu.Case7"])
        with self.assertRaisesRegex(ValueError, "ran in no lane: Gl.Case3$"):
            self.check(ran_local=[name for name in local if name != "Gl.Case3"])
        with self.assertRaisesRegex(ValueError, "ran in both lanes: Common.Plain"):
            self.check(ran_local=[*local, "Common.Plain"])
        with self.assertRaisesRegex(ValueError, "wrong lane"):
            self.check(ran_hosted=[*hosted, "Gl.Case3"], ran_local=[name for name in local if name != "Gl.Case3"])

    def test_a_pinned_test_of_an_unlisted_program_is_refused(self):
        added = [*self.tests, test("NewGl.Case", "new_gl_test", RESOURCE_LOCK=[GL])]
        local = [*self_hosted_view(self.tests), {"name": "new_gl_test" + split.NOT_BUILT, "properties": []}]
        with self.assertRaisesRegex(ValueError, "add their program to PINNED_TARGETS: NewGl.Case"):
            self.check(hosted=added, local=local)
        # A plain add_test() is discovered without a command when its program is absent.
        local = [*self_hosted_view(self.tests), {"name": "NewGl.Case", "properties": [
            {"name": "RESOURCE_LOCK", "value": [GL]}]}]
        with self.assertRaisesRegex(ValueError, "add it to PINNED_TARGETS: NewGl.Case"):
            split.lane_tests(local, "self-hosted")

    def test_an_incomplete_build_is_refused(self):
        for lane, target in (("hosted", "cpu_test"), ("self-hosted", "render_smoke_test")):
            with self.subTest(lane=lane), self.assertRaisesRegex(ValueError, f"built|incomplete.*{target}"):
                split.lane_tests([*self.tests, {"name": target + split.NOT_BUILT, "properties": []}], lane)

    def test_tests_only_one_machine_discovers_are_refused(self):
        with self.assertRaisesRegex(ValueError, "hosted lane does not discover tests: Common.Plain"):
            self.check(hosted=[case for case in self.tests if case["name"] != "Common.Plain"])
        local = [*self_hosted_view(self.tests), {"name": "hidden_test" + split.NOT_BUILT, "properties": []}]
        with self.assertRaisesRegex(ValueError, "no lane discovered the tests of: hidden_test"):
            self.check(local=local)

    def test_a_renamed_timing_test_is_refused(self):
        renamed = copy.deepcopy(self.tests)
        name = min(split.TIMING_TESTS)
        next(case for case in renamed if case["name"] == name)["name"] = name + "Renamed"
        with self.assertRaisesRegex(ValueError, "timing test is gone or renamed"):
            self.check(hosted=renamed, local=self_hosted_view(renamed))

    def test_lanes_that_classify_differently_are_refused(self):
        local = self_hosted_view(self.tests)
        local = [test("Common.Plain", "common_tests", RESOURCE_LOCK=[GL]) if case["name"] == "Common.Plain" else case
                 for case in local]
        with self.assertRaisesRegex(ValueError, "classify a test differently: Common.Plain"):
            self.check(local=local)

    def test_failed_missing_or_edited_shard_evidence_is_refused(self):
        self.produce()
        path, names = self.shard_report("hosted", 4)
        junit(path, names, failed=names[:1])
        with self.assertRaisesRegex(ValueError, "failed or unevaluated"):
            self.merge()
        self.produce()
        manifest = self.directories["hosted"] / "shard-5/ctest.partition.json"
        document = json.loads(manifest.read_text(encoding="utf-8"))
        document["partitions"][2].pop()
        manifest.write_text(json.dumps(document), encoding="utf-8")
        with self.assertRaisesRegex(ValueError, "deterministic placement"):
            self.merge()
        self.produce()
        (self.directories["self-hosted"] / "shard-2/ctest.junit.xml").unlink()
        with self.assertRaises(FileNotFoundError):
            self.merge()

    def test_related_tests_follow_a_pinned_member(self):
        tests = [*self.tests, test("Pair.Setup", FIXTURES_SETUP=["pair"]),
                 test("Pair.Gl", "render_smoke_test", FIXTURES_REQUIRED=["pair"], RESOURCE_LOCK=[GL])]
        self.assertLessEqual({"Pair.Setup", "Pair.Gl"}, split.pinned_names(tests))

    def graph(self, targets):
        lines = ['digraph ninja {']
        for index, target in enumerate(targets):
            lines += [f'"n{index}" [label="bin/{target}.exe"]', f'"o{index}" [label="CMakeFiles/{target} a.dir/x.cpp.obj"]',
                      f'"o{index}" -> "n{index}"']
        return "\n".join([*lines, "}"])

    def test_build_targets_require_every_reviewed_program(self):
        self.assertEqual(split.build_targets(self.graph(split.PINNED_TARGETS)), list(split.PINNED_TARGETS))
        without = [name for name in split.PINNED_TARGETS if name not in split.OPTIONAL_TARGETS]
        self.assertEqual(split.build_targets(self.graph(without)), without)
        with self.assertRaisesRegex(ValueError, "do not exist: common_tests"):
            split.build_targets(self.graph([name for name in without if name != "common_tests"]))

    def test_object_build_compiles_only_pinned_objects(self):
        text, count = split.object_build(self.graph([*split.PINNED_TARGETS, "cpu_test"]))
        self.assertEqual(count, len(split.PINNED_TARGETS))
        self.assertTrue(text.startswith("include build.ninja\nbuild windows_pinned_objects: phony "))
        self.assertIn("CMakeFiles/common_tests$ a.dir/x.cpp.obj", text)
        self.assertNotIn("cpu_test", text)


class WindowsSplitWorkflowTests(unittest.TestCase):
    """The workflow runs both lanes, gates on both and merges both."""

    def setUp(self):
        text = (Path(__file__).resolve().parents[2] / ".github/workflows/windows-build.yml").read_text(encoding="utf-8")
        starts = list(re.finditer(r"^  ([a-z0-9-]+):$", text, re.MULTILINE))
        self.jobs = {found[1]: text[found.start():following.start() if following else None]
                     for found, following in zip(starts, [*starts[1:], None])}

    def test_matrices_are_the_lanes(self):
        self.assertIn(f"shard: {list(split.LANES['hosted'])}", self.jobs["windows-msvc-hosted-tests"])
        self.assertIn(f"'{json.dumps(list(split.LANES['self-hosted'])).replace(' ', '')}'",
                      self.jobs["windows-msvc"].replace(" ", ""))
        shard_ids = list(range(1, windows_handoff.COMPILE_SHARDS + 1))
        self.assertIn(f"shard: {shard_ids}", self.jobs["windows-msvc-hosted-build"])

    def test_the_aggregate_gates_on_both_lanes_and_their_union(self):
        result = self.jobs["windows-msvc-result"]
        for job in ("windows-msvc", "windows-msvc-hosted-build", "windows-msvc-hosted-tests"):
            self.assertIn(f"SHARD_RESULT: ${{{{ needs.{job}.result }}}}", result)
            self.assertNotIn("\n    continue-on-error:", self.jobs[job])
        self.assertIn("windows_split.py merge --self-hosted build/msvc-shards --hosted build/msvc-hosted-shards", result)
        self.assertNotIn("windows-msvc-objects", result)

    def test_both_lanes_build_with_one_configuration(self):
        def flags(job):
            return set(re.findall(r"-D[A-Z_a-z0-9]+=\S+", self.jobs[job]))
        hosted = flags("windows-msvc-hosted-build")
        self.assertTrue(hosted)
        self.assertEqual(hosted, flags("windows-msvc-hosted-tests"))
        self.assertLessEqual(hosted, flags("windows-msvc"))
        self.assertLessEqual(hosted, flags("windows-msvc-objects"))


if __name__ == "__main__":
    unittest.main()
