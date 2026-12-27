#!/usr/bin/env python3
"""Staging copies exactly the recorded files and refuses anything altered."""

import hashlib
import json
import pathlib
import re
import sys
import tempfile
import unittest
import zipfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import stage_steam_audio as tool  # noqa: E402


def digest(data):
    return hashlib.sha256(data).hexdigest()


LINK_KEYWORDS = frozenset({"PUBLIC", "PRIVATE", "INTERFACE", "LINK_PUBLIC", "LINK_PRIVATE"})


def strip_cmake_comments(text):
    lines = []
    for line in text.splitlines():
        in_quote = False
        cut = len(line)
        for index, char in enumerate(line):
            if char == '"' and (index == 0 or line[index - 1] != "\\"):
                in_quote = not in_quote
            elif char == "#" and not in_quote:
                cut = index
                break
        lines.append(line[:cut])
    return "\n".join(lines)


def cmake_calls(text):
    """Yield (command_lower, tokens) with foreach(... IN ITEMS ...) blocks expanded."""
    cleaned = strip_cmake_comments(text)
    pattern = re.compile(r"\b([A-Za-z_][A-Za-z0-9_]*)\s*\(([^()]*)\)", re.S)
    raw = [(match.group(1).lower(), match.group(2).split()) for match in pattern.finditer(cleaned)]
    calls = []
    index = 0
    while index < len(raw):
        command, tokens = raw[index]
        if command == "foreach" and len(tokens) >= 4 and tokens[1] == "IN" and tokens[2] == "ITEMS":
            variable, items = tokens[0], tokens[3:]
            depth = 1
            body = []
            index += 1
            while index < len(raw) and depth > 0:
                inner_cmd, inner_tokens = raw[index]
                if inner_cmd == "foreach":
                    depth += 1
                elif inner_cmd == "endforeach":
                    depth -= 1
                    if depth == 0:
                        index += 1
                        break
                body.append((inner_cmd, inner_tokens))
                index += 1
            placeholder = f"${{{variable}}}"
            for item in items:
                for inner_cmd, inner_tokens in body:
                    calls.append(
                        (inner_cmd, [token.replace(placeholder, item) for token in inner_tokens]))
            continue
        calls.append((command, tokens))
        index += 1
    return calls


def project_audio_graph(texts):
    """Collect executables, link edges and luminumbra_deploy_steam_audio calls."""
    executables = set()
    links = {}
    deployed = set()
    for text in texts:
        for command, tokens in cmake_calls(text):
            if not tokens:
                continue
            if command == "add_executable":
                executables.add(tokens[0])
            elif command == "target_link_libraries":
                target = tokens[0]
                links.setdefault(target, set()).update(
                    token for token in tokens[1:] if token not in LINK_KEYWORDS)
            elif command == "luminumbra_deploy_steam_audio":
                deployed.add(tokens[0])
    return executables, links, deployed


def transitive_consumers(executables, links, roots):
    """Find every executable that reaches any target in roots through link edges."""
    providers = set(roots)
    changed = True
    while changed:
        changed = False
        for target, deps in links.items():
            if target not in providers and deps & providers:
                providers.add(target)
                changed = True
    return executables & providers


def verify_steam_audio_deployment(files):
    """Verify the shared Steam Audio copy and every consumer call in both projects."""
    module = strip_cmake_comments(files["cmake/steam-audio.cmake"])
    if "POST_BUILD" in module:
        raise ValueError("cmake/steam-audio.cmake must not use POST_BUILD")
    parts = module.split("function(luminumbra_deploy_steam_audio target)")
    if len(parts) != 2:
        raise ValueError("missing luminumbra_deploy_steam_audio function")
    configure, deploy = parts
    if "add_custom_target(luminumbra_steam_audio_files DEPENDS" not in configure:
        raise ValueError("missing shared luminumbra_steam_audio_files target")
    if "${runtime_dir}/steam-audio/notices/${notice}" not in configure:
        raise ValueError("missing shared notice deployment path")
    if "add_dependencies(${target} luminumbra_steam_audio_files)" not in deploy:
        raise ValueError("luminumbra_deploy_steam_audio must depend on luminumbra_steam_audio_files")

    for name in ("CMakeLists.txt", "tools/audio/qualification/CMakeLists.txt"):
        cleaned = strip_cmake_comments(files[name])
        split = cleaned.split("luminumbra_configure_steam_audio()")
        if len(split) != 2 or "set(CMAKE_RUNTIME_OUTPUT_DIRECTORY " not in split[0]:
            raise ValueError(f"{name}: CMAKE_RUNTIME_OUTPUT_DIRECTORY must precede configuration")

    # Main project: client executables in src/ and audio consumers in test/.
    src_exes, src_links, src_deployed = project_audio_graph([files["src/CMakeLists.txt"]])
    if "luminumbra_steam_audio" not in src_links.get("luminumbra_client_engine", set()):
        raise ValueError("src/CMakeLists.txt: luminumbra_client_engine must link luminumbra_steam_audio")
    src_consumers = transitive_consumers(src_exes, src_links, {"luminumbra_steam_audio"})
    if not src_consumers:
        raise ValueError("src/CMakeLists.txt: expected Steam Audio client executables")
    missing_src = sorted(src_consumers - src_deployed)
    if missing_src:
        raise ValueError(f"src/CMakeLists.txt: missing luminumbra_deploy_steam_audio for {missing_src}")

    test_exes, test_links, test_deployed = project_audio_graph([files["test/CMakeLists.txt"]])
    if "luminumbra_steam_audio" not in test_links.get("acoustic_space_test_support", set()):
        raise ValueError("test/CMakeLists.txt: acoustic_space_test_support must link luminumbra_steam_audio")
    test_consumers = transitive_consumers(test_exes, test_links, {"luminumbra_steam_audio"})
    if not test_consumers:
        raise ValueError("test/CMakeLists.txt: expected Steam Audio test consumers")
    missing_test = sorted(test_consumers - test_deployed)
    if missing_test:
        raise ValueError(f"test/CMakeLists.txt: missing luminumbra_deploy_steam_audio for {missing_test}")

    # Standalone qualification project: every SDK-linked executable must call deployment.
    qual_exes, qual_links, qual_deployed = project_audio_graph(
        [files["tools/audio/qualification/CMakeLists.txt"]])
    qual_consumers = transitive_consumers(qual_exes, qual_links, {"luminumbra_steam_audio"})
    if not qual_consumers:
        raise ValueError("tools/audio/qualification/CMakeLists.txt: expected Steam Audio consumers")
    missing_qual = sorted(qual_consumers - qual_deployed)
    if missing_qual:
        raise ValueError(
            f"tools/audio/qualification/CMakeLists.txt: missing luminumbra_deploy_steam_audio for {missing_qual}")

    return {"main": src_consumers | test_consumers, "qualification": qual_consumers}


class Deployment(unittest.TestCase):
    FILES = (
        "cmake/steam-audio.cmake",
        "CMakeLists.txt",
        "src/CMakeLists.txt",
        "test/CMakeLists.txt",
        "tools/audio/qualification/CMakeLists.txt",
    )

    def load_cmake_files(self):
        root = pathlib.Path(__file__).resolve().parents[2]
        return {rel: (root / rel).read_text(encoding="utf-8") for rel in self.FILES}

    def test_programs_depend_on_one_runtime_copy(self):
        consumers = verify_steam_audio_deployment(self.load_cmake_files())
        self.assertEqual(
            consumers["main"],
            {
                "luminumbra_engine_graphical",
                "luminumbra_client_app",
                "luminumbra_client_qa_app",
                "headless_audio_harness_test",
                "acoustic_paths_test",
                "acoustic_spatializer_test",
                "soundscape_space_test",
                "soundscape_render",
            },
        )
        self.assertEqual(consumers["qualification"], {"acoustic_spatializer_test"})

    def test_disconnected_consumer_fails_in_both_projects(self):
        baseline = self.load_cmake_files()
        mutations = [
            ("src/CMakeLists.txt",
             "luminumbra_deploy_steam_audio(luminumbra_engine_graphical)",
             "",
             "luminumbra_engine_graphical"),
            ("src/CMakeLists.txt",
             "luminumbra_deploy_steam_audio(${CLIENT_EXE_TARGET})",
             "# luminumbra_deploy_steam_audio(${CLIENT_EXE_TARGET})",
             "luminumbra_client_app"),
            ("src/CMakeLists.txt",
             "foreach(CLIENT_EXE_TARGET IN ITEMS luminumbra_client_app luminumbra_client_qa_app)",
             "foreach(CLIENT_EXE_TARGET IN ITEMS luminumbra_client_app)",
             "luminumbra_client_qa_app"),
            ("test/CMakeLists.txt",
             "luminumbra_deploy_steam_audio(headless_audio_harness_test)",
             "",
             "headless_audio_harness_test"),
            ("test/CMakeLists.txt",
             "luminumbra_deploy_steam_audio(${target})",
             "# luminumbra_deploy_steam_audio(${target})",
             "acoustic_spatializer_test"),
            ("test/CMakeLists.txt",
             "luminumbra_deploy_steam_audio(soundscape_space_test)",
             "",
             "soundscape_space_test"),
            ("test/CMakeLists.txt",
             "luminumbra_deploy_steam_audio(soundscape_render)",
             "",
             "soundscape_render"),
            ("tools/audio/qualification/CMakeLists.txt",
             "luminumbra_deploy_steam_audio(acoustic_spatializer_test)",
             "# luminumbra_deploy_steam_audio(acoustic_spatializer_test)",
             "acoustic_spatializer_test"),
        ]
        for path, old, new, missing in mutations:
            with self.subTest(path=path, missing=missing):
                self.assertIn(old, baseline[path])
                mutated = dict(baseline)
                mutated[path] = baseline[path].replace(old, new, 1)
                with self.assertRaisesRegex(ValueError, missing):
                    verify_steam_audio_deployment(mutated)

        # Adding a new SDK-linked consumer without calling deployment must also fail.
        for path, lib in (("test/CMakeLists.txt", "acoustic_space_test_support"),
                          ("tools/audio/qualification/CMakeLists.txt", "acoustic_space_steam")):
            with self.subTest(added_to=path):
                mutated = dict(baseline)
                mutated[path] = (
                    baseline[path]
                    + "\nadd_executable(new_audio_probe probe.cpp)\n"
                    + f"target_link_libraries(new_audio_probe PRIVATE {lib})\n"
                )
                with self.assertRaisesRegex(ValueError, "new_audio_probe"):
                    verify_steam_audio_deployment(mutated)


class Stage(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = pathlib.Path(temporary.name)
        self.archives = self.root / "archives"
        self.archives.mkdir()
        (self.root / "vendor").mkdir()
        (self.root / "vendor/NOTICE.txt").write_text("notice", encoding="utf-8")
        self.entry = {"name": "Steam Audio SDK", "version": "1", "obtained": "release",
                      "notices": ["vendor/NOTICE.txt"],
                      "platforms": {"any": {"include/a.h": {"member": "x/a.h", "sha256": digest(b"header")}},
                                    "linux-x64": {"lib/a.so": {"member": "x/a.so", "sha256": digest(b"linux")}},
                                    "windows-x64": {"bin/a.dll": {"member": "x/a.dll", "sha256": digest(b"dll")}}}}
        self.path = self.archives / tool.archive_name(self.entry)
        self.write_archive()

    def write_archive(self, header=b"header"):
        with zipfile.ZipFile(self.path, "w") as archive:
            for name, data in (("x/a.h", header), ("x/a.so", b"linux"), ("x/a.dll", b"dll"),
                               ("x/other", b"unrecorded")):
                archive.writestr(name, data)
        data = self.path.read_bytes()
        self.entry["archive"] = {"url": "https://invalid.example/a.zip", "bytes": len(data),
                                 "sha256": digest(data)}

    def stage(self, platform="linux-x64"):
        (self.root / "vendor/audio-dependencies.json").write_text(
            json.dumps({"libraries": [self.entry], "data": []}), encoding="utf-8")
        output = self.root / "out"
        tool.stage(self.root, self.archives, output, platform)
        return sorted(p.relative_to(output).as_posix() for p in output.rglob("*") if p.is_file())

    def refused(self, message):
        with self.assertRaisesRegex(tool.StageError, message):
            self.stage()
        self.assertEqual([p.name for p in self.root.iterdir() if p.name.startswith("out")], [])

    def test_only_recorded_files_of_the_platform(self):
        self.assertEqual(self.stage(), ["include/a.h", "lib/a.so", "notices/NOTICE.txt"])

    def test_windows_platform(self):
        self.assertEqual(self.stage("windows-x64"), ["bin/a.dll", "include/a.h", "notices/NOTICE.txt"])

    def test_altered_archive_is_refused(self):
        data = bytearray(self.path.read_bytes())
        data[40] ^= 1
        self.path.write_bytes(data)
        self.refused("recorded size and sha256")

    def test_altered_member_is_refused(self):
        self.write_archive(header=b"changed")
        self.refused("include/a.h does not match")

    def test_missing_archive_is_not_downloaded(self):
        self.path.unlink()
        self.refused("is missing")


if __name__ == "__main__":
    unittest.main()
