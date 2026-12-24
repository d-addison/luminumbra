#!/usr/bin/env python3
"""Local presets link fast by default; release and capture builds do not change.

Jolt's INTERPROCEDURAL_OPTIMIZATION option (default ON) acts on Release builds
only. It makes every executable that links Jolt run a parallel LTO code
generation step that `ninja -j` does not bound. The `dev` preset turns it off
and links with mold; `debug` (never LTO) only selects mold. Every other preset,
and every configure without a preset (release packaging), must keep its flags.
"""

from __future__ import annotations

import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
MODULE = ROOT / "cmake" / "fast_local_link.cmake"
LTO = "INTERPROCEDURAL_OPTIMIZATION"
MOLD = "LUMINUMBRA_PREFER_MOLD"
FLAG = "-fuse-ld=mold"


def resolved_presets(kind: str = "configurePresets") -> dict[str, dict]:
    raw = {p["name"]: p for p in json.loads((ROOT / "CMakePresets.json").read_text(encoding="utf-8"))[kind]}

    def variables(name: str) -> dict:
        preset = raw[name]
        parents = preset.get("inherits", [])
        merged: dict = {}
        for parent in reversed([parents] if isinstance(parents, str) else parents):
            merged.update(variables(parent))
        return {**merged, **preset.get("cacheVariables", {})}

    return {name: variables(name) for name in raw}


class PresetTests(unittest.TestCase):
    def test_dev_is_release_without_jolt_lto_or_pch(self):
        presets = resolved_presets()
        self.assertIn("dev", presets, "no local optimized preset")
        self.assertEqual(presets["dev"], {**presets["release"], LTO: "OFF", MOLD: "ON",
                                          "CMAKE_DISABLE_PRECOMPILE_HEADERS": "ON"})

    def test_only_local_presets_change_the_link(self):
        presets = resolved_presets()
        self.assertEqual({name for name, v in presets.items() if v.get(MOLD) == "ON"}, {"dev", "debug"})
        self.assertEqual({name for name, v in presets.items() if LTO in v}, {"dev"})

    def test_dev_tests_run_four_at_a_time(self):
        tests = {p["name"]: p for p in json.loads(
            (ROOT / "CMakePresets.json").read_text(encoding="utf-8"))["testPresets"]}
        self.assertEqual(tests.get("dev", {}).get("execution", {}).get("jobs"), 4)

    def test_root_project_applies_the_module_before_any_target(self):
        source = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
        include = source.find("include(cmake/fast_local_link.cmake)")
        self.assertGreaterEqual(include, 0, "the root project does not include the module")
        self.assertLess(include, source.index("\nadd_subdirectory("))


@unittest.skipUnless(sys.platform.startswith("linux"), "the module only acts on Linux")
class ModuleTests(unittest.TestCase):
    """Configure a small project through compilers that do or do not know mold."""

    def setUp(self):
        self.assertTrue(MODULE.is_file(), f"missing {MODULE.relative_to(ROOT)}")
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        (self.root / "main.cpp").write_text("int main() {}\n", encoding="utf-8")
        (self.root / "CMakeLists.txt").write_text(
            "cmake_minimum_required(VERSION 3.20)\nproject(Probe LANGUAGES CXX)\n"
            "if(PROBE_SYSTEM)\n  set(CMAKE_SYSTEM_NAME ${PROBE_SYSTEM})\nendif()\n"
            f'include("{MODULE.as_posix()}")\nadd_executable(probe main.cpp)\n', encoding="utf-8")
        compiler = shutil.which("c++") or self.fail("no C++ compiler")
        # Neither compiler needs an installed mold: one drops the flag, one refuses it.
        for name, action in (("with-mold", "continue"), ("without-mold", "exit 1")):
            script = self.root / name
            script.write_text(
                "#!/bin/bash\nargs=()\nfor arg in \"$@\"; do\n"
                f"  if [ \"$arg\" = {FLAG} ]; then {action}; fi\n  args+=(\"$arg\")\ndone\n"
                f"exec {compiler} \"${{args[@]}}\"\n", encoding="utf-8")
            script.chmod(0o755)

    def link_line(self, *args: str, compiler: str = "with-mold", ldflags: str = "") -> str:
        build = self.root / "build"
        env = {**os.environ, "LDFLAGS": ldflags}
        result = subprocess.run(
            ["cmake", "-S", str(self.root), "-B", str(build), "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
             f"-DCMAKE_CXX_COMPILER={self.root / compiler}", *args],
            env=env, capture_output=True, text=True, encoding="utf-8")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        lines = (build / "build.ninja").read_text(encoding="utf-8").splitlines()
        return "\n".join(line for line in lines if line.startswith("  LINK_FLAGS"))

    def test_mold_is_used_when_the_compiler_can_link_with_it(self):
        self.assertIn(FLAG, self.link_line(f"-D{MOLD}=ON", f"-D{LTO}=OFF"))

    def test_missing_mold_falls_back_even_in_a_configured_tree(self):
        args = (f"-D{MOLD}=ON", f"-D{LTO}=OFF")
        self.assertNotIn(FLAG, self.link_line(*args, compiler="without-mold"))
        # An earlier success must not outlive the linker.
        shutil.rmtree(self.root / "build")
        self.assertIn(FLAG, self.link_line(*args))
        shutil.copy(self.root / "without-mold", self.root / "with-mold")
        self.assertNotIn(FLAG, self.link_line(*args))

    def test_default_configure_is_unchanged(self):
        self.assertNotIn(FLAG, self.link_line())

    def test_release_lto_and_explicit_linkers_win(self):
        on, off = f"-D{MOLD}=ON", f"-D{LTO}=OFF"
        for name, args, ldflags in (
                ("lto", (f"-D{LTO}=ON",), ""),
                ("lto by default", (), ""),
                ("exe flags", ("-DCMAKE_EXE_LINKER_FLAGS=-fuse-ld=bfd", off), ""),
                ("compile flags", ("-DCMAKE_CXX_FLAGS=-fuse-ld=bfd", off), ""),
                ("linker type", ("-DCMAKE_LINKER_TYPE=BFD", off), ""),
                ("LDFLAGS", (off,), "-fuse-ld=bfd"),
                ("Windows", ("-DPROBE_SYSTEM=Windows", off), "")):
            with self.subTest(name):
                shutil.rmtree(self.root / "build", ignore_errors=True)
                self.assertNotIn(FLAG, self.link_line(on, *args, ldflags=ldflags))


if __name__ == "__main__":
    sys.exit(unittest.main())
