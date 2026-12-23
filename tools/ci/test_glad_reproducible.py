#!/usr/bin/env python3
"""Keep GLAD generation on the specification packaged with its pinned release."""

import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest
import xml.etree.ElementTree as ElementTree


sys.path.insert(0, str(Path(__file__).resolve().parent))
from check_workflow_trusted_checkout import load_yaml, workflow_files  # noqa: E402
from hang_guard import CMAKE_CONFIGURE_GUARD_SECONDS, HANG_GUARD_SECONDS  # noqa: E402

ROOT = Path(__file__).resolve().parents[2]


class GladReproducibleContract(unittest.TestCase):
    def test_reproducible_is_cache_forced_before_fetchcontent(self):
        source = (ROOT / "vendor/CMakeLists.txt").read_text(encoding="utf-8")
        setting = re.search(
            r'^set\(GLAD_REPRODUCIBLE\s+ON\s+CACHE\s+BOOL\s+"[^"\n]*"\s+FORCE\s*\)',
            source, re.MULTILINE)
        self.assertIsNotNone(setting, "GLAD_REPRODUCIBLE must be cache-forced ON")
        self.assertLess(setting.start(), source.index("FetchContent_Declare(glad"))
        self.assertLess(setting.start(), source.index("FetchContent_MakeAvailable("))

    def test_generator_uses_the_bootstrap_python_and_reads_a_bom_without_a_preset(self):
        source = (ROOT / "vendor/CMakeLists.txt").read_text(encoding="utf-8")
        setup = source.split('include("${CMAKE_CURRENT_LIST_DIR}/../cmake/rmlui_source.cmake")')[0]
        setup = setup.split("add_library(glad ")[0]
        with tempfile.TemporaryDirectory(prefix="glad probe ") as directory:
            root = Path(directory)
            # Model the pinned project's independent FindPython call. No download,
            # C compiler or installed glad package is needed for this probe.
            (root / "CMakeLists.txt").write_text(
                'cmake_minimum_required(VERSION 3.20)\nproject(Probe LANGUAGES NONE)\n'
                'foreach(dep FREETYPE ENTT GLM GLFW GLAD NLOHMANN_JSON JOLTPHYSICS)\n'
                '  set(FETCHCONTENT_SOURCE_DIR_${dep} "${CMAKE_CURRENT_SOURCE_DIR}/empty")\n'
                'endforeach()\nset(FETCHCONTENT_SOURCE_DIR_GLAD "${CMAKE_CURRENT_SOURCE_DIR}/upstream")\n'
                + setup, encoding="utf-8")
            (root / "empty").mkdir()
            upstream = root / "upstream"
            upstream.mkdir()
            package = upstream / "glad"
            package.mkdir()
            (upstream / "CMakeLists.txt").write_text(
                'find_package(Python)\nadd_custom_target(glad-generate-files\n'
                '  COMMAND "${Python_EXECUTABLE}" -m glad --reproducible\n'
                '  WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")\nadd_library(glad INTERFACE)\n',
                encoding="utf-8")
            (package / "files").mkdir()
            (package / "files/gl.xml").write_bytes(b'\xef\xbb\xbf<registry/>')
            (package / "files/khrplatform.h").touch()
            (package / "__main__.py").write_text(
                'import pathlib, sys, xml.etree.ElementTree as ET\n'
                f'assert pathlib.Path(sys.executable).samefile({sys.executable!r})\n'
                'assert "--reproducible" in sys.argv\n'
                'with open("glad/files/gl.xml") as stream:\n'
                '    assert ET.parse(stream).getroot().tag == "registry"\n'
                'assert sys.flags.utf8_mode == 1\n', encoding="utf-8")
            for index, cached in enumerate((sys.executable, root / "stale")):
                build = root / f"build{index}"
                with self.subTest(cached=cached):
                    configure = ["cmake", "-S", str(root), "-B", str(build), "-G", "Ninja",
                                 f"-DPython3_EXECUTABLE={sys.executable}",
                                 f"-DPython_EXECUTABLE={cached}"]
                    generate = ["cmake", "--build", str(build), "--target",
                                "glad-generate-files", "--parallel", "1"]
                    for command, timeout in ((configure, CMAKE_CONFIGURE_GUARD_SECONDS),
                                             (generate, HANG_GUARD_SECONDS)):
                        result = subprocess.run(
                            command, env={**os.environ, "PYTHONUTF8": "0", "LC_ALL": "C",
                                          "PYTHONCOERCECLOCALE": "0"},
                            capture_output=True, text=True, encoding="utf-8", timeout=timeout)
                        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_effective_setting_overrides_stale_cache(self):
        source = (ROOT / "vendor/CMakeLists.txt").read_text(encoding="utf-8")
        # Evaluate the real dependency setup up to its first population call.
        # Declarations do not fetch; no dependency or native compiler is needed.
        setup = source.split("FetchContent_MakeAvailable(", 1)[0]
        with tempfile.TemporaryDirectory(prefix="glad-reproducible-") as directory:
            root = Path(directory)
            probe = root / "CMakeLists.txt"
            probe.write_text(
                'cmake_minimum_required(VERSION 3.20)\n'
                'project(GladReproducibleProbe LANGUAGES NONE)\n' + setup + '\n'
                'get_property(kind CACHE GLAD_REPRODUCIBLE PROPERTY TYPE)\n'
                'get_property(value CACHE GLAD_REPRODUCIBLE PROPERTY VALUE)\n'
                'if(NOT kind STREQUAL "BOOL" OR NOT value STREQUAL "ON"\n'
                '   OR NOT GLAD_REPRODUCIBLE)\n'
                '  message(FATAL_ERROR "GLAD_REPRODUCIBLE must be BOOL ON before population")\n'
                'endif()\n', encoding="utf-8")
            for cached in (None, "OFF", "ON"):
                with self.subTest(cached=cached):
                    arguments = [] if cached is None else [f"-DGLAD_REPRODUCIBLE:BOOL={cached}"]
                    result = subprocess.run(
                        ["cmake", "-G", "Ninja", *arguments, "-S", str(root),
                         "-B", str(root / str(cached))],
                        capture_output=True, text=True, encoding="utf-8", check=False,
                        timeout=CMAKE_CONFIGURE_GUARD_SECONDS)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


class GladUtf8BuildEnvironmentContract(unittest.TestCase):
    """GLAD opens its packaged gl.xml in text mode with the locale encoding.

    The file starts with a UTF-8 byte order mark. Windows locales such as cp1252
    decode it as three Latin-1 characters, so the parser stops at line 1, column 1
    and every Windows build fails at "Generating GLAD". Python's UTF-8 mode makes
    the default encoding UTF-8 and the same file parses. Keep the preset and
    workflow defaults as well as the direct generator's explicit -X utf8.
    """

    DOCUMENT = "\ufeff<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<registry/>\n"

    def parse_text_mode(self, encoding):
        with tempfile.TemporaryDirectory(prefix="glad-bom-") as directory:
            path = Path(directory) / "gl.xml"
            path.write_bytes(self.DOCUMENT.encode("utf-8"))
            with open(path, encoding=encoding) as stream:
                return ElementTree.parse(stream).getroot().tag

    def test_mechanism_locale_decoding_breaks_the_bom_and_utf8_mode_does_not(self):
        self.assertEqual(self.parse_text_mode("utf-8"), "registry")
        with self.assertRaisesRegex(ElementTree.ParseError, "line 1, column 1"):
            self.parse_text_mode("cp1252")

    def test_every_build_preset_forces_python_utf8(self):
        presets = json.loads((ROOT / "CMakePresets.json").read_text(encoding="utf-8"))
        by_name = {preset["name"]: preset for preset in presets["buildPresets"]}

        def environment(preset):
            merged = {}
            for parent in ([preset["inherits"]] if isinstance(preset.get("inherits"), str)
                           else preset.get("inherits", [])):
                merged.update(environment(by_name[parent]))
            merged.update(preset.get("environment", {}))
            return merged

        self.assertTrue(by_name)
        for name, preset in by_name.items():
            with self.subTest(preset=name):
                self.assertEqual(environment(preset).get("PYTHONUTF8"), "1")

    def test_windows_cmake_builds_without_a_preset_force_python_utf8(self):
        checked = 0
        for path in workflow_files(ROOT):
            workflow = load_yaml(path.read_text(encoding="utf-8"))
            for job_name, job in workflow.get("jobs", {}).items():
                runner = str(job.get("runs-on", "")).lower()
                if not (path.name.startswith("windows-") or "windows" in runner):
                    continue
                for step in job.get("steps", []):
                    builds = [line for line in str(step.get("run", "")).splitlines()
                              if "cmake --build" in line and "--preset" not in line]
                    if not builds:
                        continue
                    checked += 1
                    forced = [scope.get("env", {}).get("PYTHONUTF8")
                              for scope in (step, job, workflow)]
                    with self.subTest(workflow=path.name, job=job_name, step=step.get("name")):
                        self.assertIn("1", [str(value) for value in forced if value is not None])
        self.assertGreater(checked, 0, "no Windows cmake --build step was examined")


if __name__ == "__main__":
    unittest.main()
