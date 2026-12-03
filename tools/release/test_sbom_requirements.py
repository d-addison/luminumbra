#!/usr/bin/env python3
"""Pin that every SBOM validator requirement installs from a wheel on the workflow Python.

verify-release.yml installs requirements-sbom.txt with the repository's Windows
Python and no Rust toolchain. A compiled package pinned below its first wheel
for that Python makes pip fall back to a source build that fails on the runner
(#1672 review: rpds-py==0.20.0 has no cp314 win_amd64 wheel). This test is
offline: it checks the pins against wheel floors recorded from PyPI.
"""

import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
REQUIREMENTS = ROOT / "tools/release/requirements-sbom.txt"
WORKFLOWS = (
    ROOT / ".github/workflows/verify-release.yml",
    ROOT / ".github/workflows/release.yml",
)

# Pure-Python packages publish py3-none-any wheels that install on any Python.
PURE_PYTHON = {"attrs", "jsonschema", "jsonschema-specifications", "referencing"}

# First release that publishes a CPython wheel for Windows x64 and Linux x86_64,
# per Python minor version (recorded from PyPI on 2026-12-02).
COMPILED_WHEEL_FLOORS = {
    "rpds-py": {"3.12": (0, 22, 0), "3.13": (0, 22, 1), "3.14": (0, 26, 0)},
}

PIN = re.compile(r"^([A-Za-z0-9][A-Za-z0-9._-]*)==([0-9]+(?:\.[0-9]+)*)$")
PYTHON_VERSION = re.compile(r"^\s*python-version:\s*['\"]?([0-9]+\.[0-9]+)(?:\.[0-9]+)?['\"]?\s*$", re.MULTILINE)


def parse_pins(text):
    pins = {}
    for raw in text.splitlines():
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        match = PIN.match(line)
        if match is None:
            raise ValueError("requirement is not an exact pin: " + line)
        pins[match.group(1).lower().replace("_", "-")] = tuple(int(part) for part in match.group(2).split("."))
    return pins


def workflow_pythons():
    minors = set()
    for workflow in WORKFLOWS:
        text = workflow.read_text(encoding="utf-8")
        if "requirements-sbom.txt" in text:
            minors.update(PYTHON_VERSION.findall(text))
    return minors


def wheel_gaps(pins, minors):
    gaps = []
    for name, version in sorted(pins.items()):
        if name in PURE_PYTHON:
            continue
        floors = COMPILED_WHEEL_FLOORS.get(name)
        if floors is None:
            gaps.append(f"{name}: unclassified; record it as pure Python or add its wheel floors")
            continue
        for minor in sorted(minors):
            floor = floors.get(minor)
            if floor is None:
                gaps.append(f"{name}: no wheel floor recorded for Python {minor}")
            elif version < floor:
                gaps.append(
                    f"{name}=={'.'.join(map(str, version))}: no Python {minor} wheel before "
                    + ".".join(map(str, floor))
                )
    return gaps


class SbomRequirementWheelTests(unittest.TestCase):
    def test_requirements_install_from_wheels_on_workflow_python(self):
        minors = workflow_pythons()
        self.assertIn("3.14", minors)
        self.assertEqual(wheel_gaps(parse_pins(REQUIREMENTS.read_text(encoding="utf-8")), minors), [])

    def test_compiled_pin_below_its_wheel_floor_is_reported(self):
        pins = parse_pins("attrs==24.2.0\nrpds-py==0.20.0\n")
        self.assertEqual(
            wheel_gaps(pins, {"3.14"}),
            ["rpds-py==0.20.0: no Python 3.14 wheel before 0.26.0"],
        )

    def test_unknown_compiled_package_and_unrecorded_python_are_reported(self):
        self.assertEqual(
            wheel_gaps(parse_pins("pydantic-core==2.27.0\n"), {"3.14"}),
            ["pydantic-core: unclassified; record it as pure Python or add its wheel floors"],
        )
        self.assertEqual(
            wheel_gaps(parse_pins("rpds-py==0.30.0\n"), {"3.15"}),
            ["rpds-py: no wheel floor recorded for Python 3.15"],
        )

    def test_loose_requirement_is_refused(self):
        with self.assertRaisesRegex(ValueError, "exact pin"):
            parse_pins("rpds-py>=0.26\n")


if __name__ == "__main__":
    unittest.main()
