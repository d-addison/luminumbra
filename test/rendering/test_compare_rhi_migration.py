"""Negative controls for the per-case RHI migration comparator."""

from pathlib import Path
import runpy
import tempfile
import unittest
import xml.etree.ElementTree as ET


compare = runpy.run_path(str(Path(__file__).with_name("compare_rhi_migration.py")))["compare"]
CASE = "RhiMigration.Probe"
PLANES = ["color", "depth"]


class CompareMigration(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.before, self.after = (Path(temp.name) / name for name in ("a.xml", "b.xml"))
        self.xml = ET.fromstring(
            '<testsuites><testsuite><testcase classname="RhiMigration" name="Probe" '
            'status="run" result="completed"><properties/></testcase></testsuite></testsuites>')
        self.test = self.xml.find(".//testcase")
        self.properties = self.test.find("properties")
        for key, value in {
            "renderer": "llvmpipe", "driver": "Mesa", "errors": "0",
            "draws": "2", "dispatches": "0", "exit_state": "ready",
            "plane.color": "2 3 RGBA8 0 0 8", "plane.depth": "2 3 D32F 0 0 8",
        }.items():
            ET.SubElement(self.properties, "property", name=key, value=value)
        for path in self.before, self.after:
            ET.ElementTree(self.xml).write(path)
            self.directory = Path(str(path) + ".planes")
            self.directory.mkdir()
            for label in PLANES:
                (self.directory / (label + ".bin")).write_bytes(bytes(range(24)))
        self.depth = self.directory / "depth.bin"

    def reject(self, planes=PLANES):
        ET.ElementTree(self.xml).write(self.after)
        with self.assertRaises(ValueError):
            compare(self.before, self.after, CASE, planes)

    def test_exact(self):
        compare(self.before, self.after, CASE, PLANES)

    def test_truncated_extra_and_flipped_byte(self):
        data = self.depth.read_bytes()
        for output in data[:-1], data + b"x", data[:-1] + bytes([data[-1] ^ 1]):
            with self.subTest(output=output):
                self.depth.write_bytes(output)
                self.reject()

    def test_missing_or_extra_plane(self):
        self.depth.rename(self.directory / "extra.bin")
        self.reject()
        self.depth.write_bytes(bytes(range(24)))
        self.reject()
        self.depth.unlink()
        (self.directory / "extra.bin").unlink()
        self.reject()

    def test_both_omit_required_plane(self):
        self.properties.remove(self.properties.find("property[@name='plane.depth']"))
        ET.ElementTree(self.xml).write(self.before)
        for path in self.before, self.after:
            (Path(str(path) + ".planes") / "depth.bin").unlink()
        self.reject()

    def test_duplicate_inventory_or_xml_property(self):
        self.reject(PLANES + ["color"])
        self.properties.append(self.properties[-1])
        self.reject()

    def test_extra_property(self):
        ET.SubElement(self.properties, "property", name="plane.extra", value="2 3 R8 0 0 2")
        self.reject()

    def test_duplicate_case(self):
        self.xml.find("testsuite").append(self.test)
        self.reject()

    def test_inconsistent_test_count(self):
        self.xml.set("tests", "2")
        self.reject()

    def test_properties_outside_testcase(self):
        self.test.remove(self.properties)
        self.xml.find("testsuite").append(self.properties)
        self.reject()

    def test_skipped_failed_or_wrong_test(self):
        for tag in "skipped", "failure", "error":
            child = ET.SubElement(self.test, tag)
            self.reject()
            self.test.remove(child)
        for key, value in (("status", "notrun"), ("result", "skipped"), ("name", "Other")):
            old = self.test.get(key)
            self.test.set(key, value)
            self.reject()
            self.test.set(key, old)

    def test_renderer_shape_and_state_must_match(self):
        for key, value in (("renderer", "other"), ("driver", "new"),
                           ("plane.color", "3 2 RGBA8 0 0 12"), ("plane.depth", "2 3 D32F 1 0 8"),
                           ("draws", "1"), ("exit_state", "dirty")):
            prop = self.properties.find(f"property[@name='{key}']")
            old = prop.get("value")
            prop.set("value", value)
            self.reject()
            prop.set("value", old)

    def test_inactive_even_when_identical(self):
        self.properties.find("property[@name='draws']").set("value", "0")
        ET.ElementTree(self.xml).write(self.before)
        self.reject()


if __name__ == "__main__":
    unittest.main()
