#!/usr/bin/env python3
"""The hosted GCC lanes that build the whole tree link fast: no Jolt LTO, mold.

Issue 2623: `Linux / GCC` and `Diligent RHI / software GL` were cancelled at their
60-minute job limit on devel. Linking the test and tool executables took 14.5-19.4
of those minutes, and ccache cannot help with links. Jolt's own
INTERPROCEDURAL_OPTIMIZATION option (default ON) compiles libJolt.a to GCC LTO
bytecode, so every executable that links Jolt runs LTO code generation for it.
Relinking all 156 executables of a local Release build at -j3 took 922.8 s with
GNU ld and Jolt LTO, 1737.0 s with mold and Jolt LTO (mold runs the LTO plugin
over Jolt even for tests that GNU ld links in 0.3 s), 46.6 s with GNU ld and no
Jolt LTO, and 19.6 s with mold and no Jolt LTO. Both lanes therefore pass
-DINTERPROCEDURAL_OPTIMIZATION=OFF together with -fuse-ld=mold, and install mold
from their package list; without mold, CMake's compiler check fails the
configure, so a lane cannot silently fall back to GNU ld. The shared presets and
the Linux GCC qualification builder keep Jolt LTO and the default linker; only
the local `dev` and `debug` presets opt out (test_local_build_defaults.py).
"""

from __future__ import annotations

import json
from pathlib import Path
import re
import sys
import unittest

ROOT = Path(__file__).resolve().parents[2]
CI = ROOT / ".github" / "workflows" / "ci.yml"
PACKAGES = ROOT / "tools" / "ci" / "packages"
LINKER = "mold"
NO_JOLT_LTO = "-DINTERPROCEDURAL_OPTIMIZATION=OFF"
FLAGS = (NO_JOLT_LTO, *(f"-DCMAKE_{kind}_LINKER_FLAGS=-fuse-ld={LINKER}" for kind in ("EXE", "SHARED")))
# Job id -> name of the step that configures the whole-tree build.
LANES = {"linux": "Configure", "diligent-rhi": "Configure with Diligent RHI"}


def job_text(workflow: str, job_id: str) -> str:
    match = re.search(rf"^  {re.escape(job_id)}:\n(.*?)(?=^  [A-Za-z0-9_-]+:\n|\Z)", workflow, re.S | re.M)
    if match is None:
        raise AssertionError(f"job {job_id} not found")
    return match.group(1)


def steps(job: str) -> dict[str, str]:
    found = {}
    for block in re.split(r"(?m)^      - name: ", job)[1:]:
        name, _, body = block.partition("\n")
        found[name] = body
    return found


def read_list(relative: str) -> list[str]:
    return (PACKAGES / relative).read_text(encoding="utf-8").split()


def fast_linker_problems(workflow: str, packages=read_list) -> list[str]:
    problems = []
    for job_id, configure in LANES.items():
        job = steps(job_text(workflow, job_id))
        install = job.get("Install build and test dependencies", "")
        listed = re.search(r"^ +list: (apt/[a-z0-9-]+\.txt)$", install, re.M)
        if listed is None or LINKER not in packages(listed[1]):
            problems.append(f"{job_id}: the package list does not install {LINKER}")
        run = job.get(configure)
        if run is None:
            problems.append(f"{job_id}: no step named {configure!r}")
            continue
        for flag in FLAGS:
            if not re.search(rf"(?<!\S){re.escape(flag)}(?!\S)", run):
                problems.append(f"{job_id}: {configure!r} does not pass {flag}")
    return problems


class FastLinkerTests(unittest.TestCase):
    def test_whole_tree_gcc_lanes_link_with_mold_without_jolt_lto(self):
        self.assertEqual(fast_linker_problems(CI.read_text(encoding="utf-8")), [])

    def test_gnu_ld_lanes_are_refused(self):
        workflow = CI.read_text(encoding="utf-8")
        lto, exe, shared = FLAGS
        self.assertTrue(f" {lto} {exe} {shared}\n" in workflow, "ci.yml does not request the fast link")
        default = workflow.replace(f" {exe} {shared}", "")
        self.assertEqual(fast_linker_problems(default), [
            f"linux: 'Configure' does not pass {exe}",
            f"linux: 'Configure' does not pass {shared}",
            f"diligent-rhi: 'Configure with Diligent RHI' does not pass {exe}",
            f"diligent-rhi: 'Configure with Diligent RHI' does not pass {shared}"])
        gold = workflow.replace(f"-fuse-ld={LINKER}", "-fuse-ld=gold")
        self.assertEqual(len(fast_linker_problems(gold)), 4)
        without = fast_linker_problems(workflow, lambda relative: [p for p in read_list(relative) if p != LINKER])
        self.assertEqual(without, [f"linux: the package list does not install {LINKER}",
                                   f"diligent-rhi: the package list does not install {LINKER}"])

    def test_mold_with_jolt_lto_is_refused(self):
        # mold plus Jolt LTO measured slower than the GNU ld baseline.
        workflow = CI.read_text(encoding="utf-8")
        for variant in (workflow.replace(f" {NO_JOLT_LTO}", ""),
                        workflow.replace(NO_JOLT_LTO, "-DINTERPROCEDURAL_OPTIMIZATION=ON")):
            self.assertEqual(fast_linker_problems(variant), [
                f"linux: 'Configure' does not pass {NO_JOLT_LTO}",
                f"diligent-rhi: 'Configure with Diligent RHI' does not pass {NO_JOLT_LTO}"])

    def test_shared_presets_and_qualification_keep_jolt_lto_and_the_default_linker(self):
        presets = json.loads((ROOT / "CMakePresets.json").read_text(encoding="utf-8"))
        for preset in presets["configurePresets"]:
            if preset["name"] == "dev":  # local only; pinned by test_local_build_defaults.py
                continue
            for name, value in preset.get("cacheVariables", {}).items():
                for text in ("-fuse-ld", "INTERPROCEDURAL_OPTIMIZATION"):
                    self.assertNotIn(text, f"{name}={value}", preset["name"])
        # fast_local_link.cmake does nothing unless a local preset enables it.
        modules = [path for path in sorted((ROOT / "cmake").glob("*.cmake")) if path.name != "fast_local_link.cmake"]
        for path in [ROOT / "CMakeLists.txt", *modules,
                     ROOT / ".github" / "workflows" / "linux-gcc-qualification-build.yml"]:
            text = path.read_text(encoding="utf-8")
            self.assertNotIn("-fuse-ld", text, path.name)
            self.assertNotIn("INTERPROCEDURAL_OPTIMIZATION", text, path.name)


if __name__ == "__main__":
    sys.exit(unittest.main())
