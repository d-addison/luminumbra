#!/usr/bin/env python3
"""Vendored code generators must not fetch inputs from the network at build time.

glad 0.1.x downloads the latest gl.xml from the Khronos registry unless GLAD_REPRODUCIBLE is on.
A cut-short download (http.client.IncompleteRead) failed a required preview build, and the
generated loader followed whatever the registry held that day. With GLAD_REPRODUCIBLE on, glad
generates from the gl.xml packaged with the pinned release.

The offline host shader tools follow the same rule: four hash-pinned source archives staged in an
explicit input directory, verified before extraction, with no fetch step and no moving reference.
"""

from __future__ import annotations

import copy
import hashlib
import importlib.util
import io
import json
import re
import subprocess
import sys
import tarfile
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
STAGER = ROOT / "tools" / "ci" / "stage_shader_tools.py"
SHADER_LOCK = ROOT / "vendor" / "shader-tools.lock.json"
SHADER_CMAKE = ROOT / "cmake" / "shader-tools.cmake"
SETTING = re.compile(r"^\s*set\(\s*GLAD_REPRODUCIBLE\s+(\S+)\s+CACHE\s+BOOL\b[^)]*\bFORCE\s*\)", re.M | re.I)
DECLARE = re.compile(r"^\s*FetchContent_Declare\(\s*glad\b", re.M)


def glad_problems(vendor_cmake: Path) -> list[str]:
    text = vendor_cmake.read_text(encoding="utf-8")
    if not DECLARE.search(text):
        return []
    values = SETTING.findall(text)
    if not values:
        return ["glad is fetched but GLAD_REPRODUCIBLE is not forced; the build downloads gl.xml"]
    if any(value.upper() not in ("ON", "TRUE", "1", "YES") for value in values):
        return [f"GLAD_REPRODUCIBLE is forced to {values[-1]}; the build downloads gl.xml"]
    return []


def load_stager():
    spec = importlib.util.spec_from_file_location("stage_shader_tools_under_test", STAGER)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def fake_archive(project: dict) -> bytes:
    """A small stand-in for a codeload archive: one top directory, the retained licence files."""
    top = f"{project['name']}-{project['commit']}"
    buffer = io.BytesIO()
    with tarfile.open(fileobj=buffer, mode="w:gz", encoding="utf-8", format=tarfile.PAX_FORMAT,
                      pax_headers={"comment": project["commit"]}) as archive:
        members = {"README.md": b"readme\n", "CMakeLists.txt": b"project(stand_in)\n"}
        for retained in project["retain"]:
            members[retained.rstrip("/") + ("/LICENSE.txt" if retained.endswith("/") else "")] = b"licence text\n"
        for name, data in sorted(members.items()):
            info = tarfile.TarInfo(f"{top}/{name}")
            info.size = len(data)
            archive.addfile(info, io.BytesIO(data))
    return buffer.getvalue()


def fake_lock(live: dict, input_dir: Path) -> dict:
    """The live lock's projects and layout, re-pinned to freshly built stand-in archives."""
    lock = copy.deepcopy(live)
    for index, project in enumerate(lock["projects"]):
        project["commit"] = f"{index + 1:x}" * 40
        project["archive"] = f"{project['name']}-{project['commit']}.tar.gz"
        project["source_url"] = f"https://codeload.github.com/KhronosGroup/{project['name']}/tar.gz/{project['commit']}"
        data = fake_archive(project)
        (input_dir / project["archive"]).write_bytes(data)
        project["sha256"] = hashlib.sha256(data).hexdigest()
    return lock


class VendorHermeticTests(unittest.TestCase):
    def test_glad_generates_from_its_packaged_spec(self):
        self.assertEqual(glad_problems(ROOT / "vendor" / "CMakeLists.txt"), [])

    def test_detector_flags_a_missing_or_disabled_setting(self):
        declare = "FetchContent_Declare(glad GIT_REPOSITORY https://example.invalid/glad.git GIT_TAG v0.1.36)\n"
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "CMakeLists.txt"
            path.write_text(declare, encoding="utf-8")
            self.assertEqual(len(glad_problems(path)), 1)
            path.write_text('set(GLAD_REPRODUCIBLE OFF CACHE BOOL "" FORCE)\n' + declare, encoding="utf-8")
            self.assertEqual(len(glad_problems(path)), 1)
            path.write_text('set(GLAD_REPRODUCIBLE ON CACHE BOOL "" FORCE)\n' + declare, encoding="utf-8")
            self.assertEqual(glad_problems(path), [])

    def stage_cli(self, lock: Path, inputs: Path, stage: Path, *extra: str):
        return subprocess.run([sys.executable, "-B", str(STAGER), "--lock", str(lock), "--input-dir", str(inputs),
                               "--stage-dir", str(stage), *extra], capture_output=True, encoding="utf-8", check=False)

    def test_shader_tools_disconnected(self):
        stager = load_stager()
        live = json.loads(SHADER_LOCK.read_text(encoding="utf-8"))
        self.assertEqual(stager.lock_problems(live), [])
        self.assertEqual([project["name"] for project in live["projects"]],
                         ["glslang", "SPIRV-Tools", "SPIRV-Headers", "SPIRV-Cross"])

        # A moving reference, a loose hash or an archive name that is not its identity fails the lock itself.
        for field, bad in (("commit", "main"), ("commit", "v15.1.0"), ("commit", "refs/heads/main"),
                           ("commit", "1062752"), ("commit", "1062752A891C95B2BFEED9E356562D88F9DF84AC"),
                           ("sha256", ""), ("sha256", "46a05bba"), ("archive", "glslang-main.tar.gz"),
                           ("source_url", "https://codeload.github.com/KhronosGroup/glslang/tar.gz/main"),
                           ("source_url", "https://github.com/KhronosGroup/glslang.git")):
            mutated = copy.deepcopy(live)
            mutated["projects"][0][field] = bad
            self.assertTrue(stager.lock_problems(mutated), f"{field}={bad!r} must fail the lock")
        for moving in ("main", "master", "v15.1.0", "refs/tags/15.1.0"):
            # Even when the name, archive and URL all agree with the moving reference.
            mutated = copy.deepcopy(live)
            mutated["projects"][0].update(commit=moving, archive=f"glslang-{moving}.tar.gz",
                                          source_url=f"https://codeload.github.com/KhronosGroup/glslang/tar.gz/{moving}")
            self.assertTrue(stager.lock_problems(mutated), f"consistent moving ref {moving!r} must fail the lock")
        for mutation in ("drop", "duplicate"):
            mutated = copy.deepcopy(live)
            mutated["projects"] = mutated["projects"][1:] if mutation == "drop" else mutated["projects"] + mutated["projects"][:1]
            self.assertTrue(stager.lock_problems(mutated), f"{mutation} of a project must fail the lock")

        with tempfile.TemporaryDirectory() as temporary:
            base = Path(temporary)
            inputs = base / "inputs"
            inputs.mkdir()
            lock = fake_lock(live, inputs)
            lock_path = base / "lock.json"
            lock_path.write_text(json.dumps(lock), encoding="utf-8")
            self.assertEqual(stager.lock_problems(lock), [])

            # The passing case: every archive present and matching, sources land at their lock layout.
            staged = base / "staged"
            done = self.stage_cli(lock_path, inputs, staged)
            self.assertEqual(done.returncode, 0, done.stderr)
            for project in lock["projects"]:
                self.assertTrue((staged / "src" / project["extract_to"] / "CMakeLists.txt").is_file(), project["name"])
                self.assertTrue((staged / "licenses" / project["name"]).is_dir(), project["name"])
            self.assertEqual(self.stage_cli(lock_path, inputs, staged).returncode, 0, "a second stage is a no-op")

            # Each failure happens before anything is extracted, with a nonzero exit.
            victim = lock["projects"][1]
            archive_path = inputs / victim["archive"]
            original = archive_path.read_bytes()

            archive_path.unlink()
            missing = base / "missing"
            result = self.stage_cli(lock_path, inputs, missing)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("missing", result.stderr)
            self.assertFalse((missing / "src").exists(), "nothing is extracted when an archive is missing")

            archive_path.write_bytes(original + b"\0")
            changed = base / "changed"
            result = self.stage_cli(lock_path, inputs, changed)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("sha256", result.stderr)
            self.assertFalse((changed / "src").exists(), "nothing is extracted when a hash changed")

            archive_path.write_bytes(original)
            moving = copy.deepcopy(lock)
            moving["projects"][0]["commit"] = "main"
            (base / "moving.json").write_text(json.dumps(moving), encoding="utf-8")
            result = self.stage_cli(base / "moving.json", inputs, base / "moving")
            self.assertNotEqual(result.returncode, 0)
            self.assertFalse((base / "moving" / "src").exists(), "a moving ref is refused before any archive is read")

            # The lock-only check needs no archives at all.
            self.assertEqual(self.stage_cli(lock_path, base / "absent", base / "unused", "--check-lock").returncode, 0)
            self.assertNotEqual(self.stage_cli(base / "moving.json", base / "absent", base / "unused",
                                               "--check-lock").returncode, 0)

        # The committed lock is what the stager accepts, and the CMake module drives it from configure.
        self.assertEqual(self.stage_cli(SHADER_LOCK, ROOT / "no-such-inputs", ROOT / "no-such-stage",
                                        "--check-lock").returncode, 0)
        self.assertEqual(shader_tool_cmake_problems(ROOT), [])

    def test_shader_tool_cmake_detector_flags_network_and_links(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            (root / "cmake").mkdir()
            (root / "vendor").mkdir()
            (root / "src").mkdir()
            good = ('execute_process(COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_SOURCE_DIR}/tools/ci/stage_shader_tools.py"\n'
                    '  --lock x COMMAND_ERROR_IS_FATAL ANY)\n'
                    'ExternalProject_Add(luminumbra_shader_tools_build SOURCE_DIR "${s}" DOWNLOAD_COMMAND "")\n'
                    'add_custom_target(luminumbra_shader_tools)\n')
            (root / "vendor" / "CMakeLists.txt").write_text('include("${CMAKE_CURRENT_LIST_DIR}/../cmake/shader-tools.cmake")\n',
                                                            encoding="utf-8")
            (root / "src" / "CMakeLists.txt").write_text("add_executable(app main.cpp)\n", encoding="utf-8")

            def problems(module_text: str, consumer: str = "") -> list[str]:
                (root / "cmake" / "shader-tools.cmake").write_text(module_text, encoding="utf-8")
                (root / "src" / "CMakeLists.txt").write_text("add_executable(app main.cpp)\n" + consumer, encoding="utf-8")
                return shader_tool_cmake_problems(root)

            self.assertEqual(problems(good), [])
            self.assertTrue(problems(good.replace("COMMAND_ERROR_IS_FATAL ANY", "")), "a failed stage must be fatal")
            self.assertTrue(problems("ExternalProject_Add(a URL https://example.invalid/x.tar.gz)\n" + good))
            self.assertTrue(problems("ExternalProject_Add(a GIT_REPOSITORY https://example.invalid/x.git)\n" + good))
            self.assertTrue(problems('file(DOWNLOAD https://example.invalid/x "${f}")\n' + good))
            self.assertTrue(problems("FetchContent_Declare(tools URL https://example.invalid/x)\n" + good))
            self.assertTrue(problems(good.replace("execute_process", "message", 1)), "the stager must run at configure")
            self.assertTrue(problems(good.split("\n", 2)[2] + good.split("\n", 2)[0] + good.split("\n", 2)[1]),
                            "staging must precede the sub-build declaration")
            self.assertTrue(problems(good, "target_link_libraries(app PRIVATE luminumbra_shader_tools)\n"))
            self.assertTrue(problems(good, "add_dependencies(app luminumbra_shader_tools)\n"))
            self.assertEqual(problems(good, "# luminumbra_shader_tools is build-only\n"), [])


def shader_tool_cmake_problems(root: Path) -> list[str]:
    """The tools module must stage from the lock at configure, never fetch, and never reach a product target."""
    module = root / "cmake" / "shader-tools.cmake"
    if not module.is_file():
        return ["cmake/shader-tools.cmake is missing"]
    found: list[str] = []
    text = "\n".join(line.split("#", 1)[0] for line in module.read_text(encoding="utf-8").splitlines())
    for network in (r"\bFetchContent_\w+", r"\bGIT_REPOSITORY\b", r"\bGIT_TAG\b", r"\bURL\b", r"\bfile\(\s*DOWNLOAD\b",
                    r"\bfile\(\s*UPLOAD\b", r"https?://"):
        if re.search(network, text, re.I):
            found.append(f"shader-tools.cmake reaches for the network ({network})")
    stage = re.search(r"execute_process\([^)]*stage_shader_tools\.py[^)]*\)", text, re.S)
    if not stage:
        found.append("shader-tools.cmake does not run stage_shader_tools.py at configure")
    else:
        if "COMMAND_ERROR_IS_FATAL" not in stage.group(0):
            found.append("a failed stage_shader_tools.py run does not stop configure")
        project = re.search(r"\bExternalProject_Add\(", text)
        if project and project.start() < stage.start():
            found.append("the sub-build is declared before the inputs are staged")
    vendor = root / "vendor" / "CMakeLists.txt"
    if not vendor.is_file() or "shader-tools.cmake" not in vendor.read_text(encoding="utf-8"):
        found.append("vendor/CMakeLists.txt does not include shader-tools.cmake")
    link = re.compile(r"\b(target_link_libraries|add_dependencies|target_link_options|link_libraries)\([^#)]*\bluminumbra_shader_tools\b", re.S)
    candidates = [root / "CMakeLists.txt"]
    for directory in ("src", "test", "tools", "vendor", "cmake"):
        base = root / directory
        if base.is_dir():
            candidates.extend(base.rglob("CMakeLists.txt"))
            candidates.extend(base.rglob("*.cmake"))
    for path in candidates:
        if path == module or not path.is_file():
            continue
        if link.search(path.read_text(encoding="utf-8", errors="replace")):
            found.append(f"{path.relative_to(root).as_posix()} links or depends on luminumbra_shader_tools")
    return found


if __name__ == "__main__":
    unittest.main()
