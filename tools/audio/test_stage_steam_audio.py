#!/usr/bin/env python3
"""Staging copies exactly the recorded files and refuses anything altered."""

import functools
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
TOKEN = re.compile(r'"((?:[^"\\]|\\.)*)"|([^\s"]+)')
VARIABLE = re.compile(r"\$\{([^${}]+)\}")
GENERATOR_NAME = re.compile(r"[A-Za-z_][A-Za-z0-9_:+.-]*")
AUDIO_LIBRARY = "luminumbra_steam_audio"
# The client engine objects link the audio library for every program that embeds the client.
ENGINE_OBJECTS = "luminumbra_client_engine"
MAIN_FILES = ("CMakeLists.txt", "src/CMakeLists.txt", "test/CMakeLists.txt", "tools/CMakeLists.txt")
QUALIFICATION_FILES = ("tools/audio/qualification/CMakeLists.txt",)
SHARED_EDGE = "add_dependencies(luminumbra_steam_audio luminumbra_steam_audio_files)"


def cmake_commands(text):
    """Whole commands, balanced across nested parentheses, quotes and comments."""
    sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1] / "ci"))
    from test_containment_link_closure import cmake_commands as read
    return read(text)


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


@functools.lru_cache(maxsize=None)
def cmake_calls(text):
    """Return (command_lower, tokens) with foreach blocks expanded and variables substituted.

    Reads foreach over ITEMS, LISTS and bare items, nested loops and set()/list(APPEND) lists.
    Branches are all read, so each platform's targets count. Function and macro bodies run
    only when called, so they are skipped.
    """
    variables = {}
    calls = []

    def tokens_of(argument):
        found = []
        for quoted, bare in TOKEN.findall(argument):
            value = quoted or bare
            for _ in range(20):
                value = VARIABLE.sub(lambda match: variables.get(match[1], match[0]), value)
                if not VARIABLE.search(value) or all(m[1] not in variables for m in VARIABLE.finditer(value)):
                    break
            found.append(value)
        return found

    def matching_end(commands, index, opener, closer):
        depth = 1
        while index < len(commands):
            name = commands[index][0]
            depth += (name == opener) - (name == closer)
            index += 1
            if not depth:
                return index
        raise ValueError(f"unterminated CMake {opener}")

    def foreach_values(args):
        rest = args[1:]
        if rest[:1] in (["RANGE"],) or "ZIP_LISTS" in rest:
            return None
        if rest[:1] != ["IN"]:
            return rest
        values, mode = [], None
        for token in rest[1:]:
            if token in ("ITEMS", "LISTS"):
                mode = token
            elif mode == "ITEMS":
                values.append(token)
            elif mode == "LISTS":
                values.append(variables.get(token, ""))
            else:
                raise ValueError(f"unsupported CMake foreach: {rest}")
        return values

    def run(commands):
        index = 0
        while index < len(commands):
            command, argument = commands[index]
            index += 1
            if command in ("function", "macro"):
                index = matching_end(commands, index, command, "end" + command)
                continue
            args = tokens_of(argument)
            if command == "foreach":
                end = matching_end(commands, index, "foreach", "endforeach")
                body = commands[index:end - 1]
                index = end
                values = foreach_values(args)
                if values is None:
                    run(body)
                    continue
                previous = variables.get(args[0])
                for value in (item for entry in values for item in entry.split(";") if item):
                    variables[args[0]] = value
                    run(body)
                variables.pop(args[0], None)
                if previous is not None:
                    variables[args[0]] = previous
                continue
            if command == "set" and args:
                values = args[1:]
                if "CACHE" in values:
                    values = values[:values.index("CACHE")]
                variables[args[0]] = ";".join(v for v in values if v != "PARENT_SCOPE")
            elif command == "list" and args[:1] == ["APPEND"] and len(args) > 1:
                variables[args[1]] = ";".join(filter(None, [variables.get(args[1], ""), *args[2:]]))
            calls.append((command, [part for token in args for part in token.split(";") if part]))

    run(cmake_commands(strip_cmake_comments(text)))
    return tuple(calls)


def project_audio_graph(files):
    """Read {path: text}: executables with their file, link edges and deployment calls."""
    declared = {}
    links = {}
    deployed = set()
    for name, text in files.items():
        for command, tokens in cmake_calls(text):
            if not tokens:
                continue
            if command in ("add_executable", "target_link_libraries", "luminumbra_deploy_steam_audio") \
                    and ("${" in tokens[0] or "$<" in tokens[0]):
                raise ValueError(f"{name}: unresolved target in {command}({tokens[0]} ...)")
            if command == "add_executable" and "IMPORTED" not in tokens and "ALIAS" not in tokens:
                declared[tokens[0]] = name
            elif command == "add_library" and tokens[1:2] == ["ALIAS"] and len(tokens) == 3:
                links.setdefault(tokens[0], set()).add(tokens[2])
            elif command == "target_link_libraries":
                found = links.setdefault(tokens[0], set())
                for token in tokens[1:]:
                    if token in LINK_KEYWORDS:
                        continue
                    if "$<" in token:
                        found.update(GENERATOR_NAME.findall(token))
                    else:
                        found.add(token)
            elif command == "luminumbra_deploy_steam_audio":
                deployed.add(tokens[0])
    return declared, links, deployed


def transitive_consumers(executables, links, roots, *, without=()):
    """Find every executable that reaches any target in roots through link edges.

    Edges listed in without as (target, dependency) are not followed.
    """
    providers = set(roots)
    changed = True
    while changed:
        changed = False
        for target, deps in links.items():
            deps = {dep for dep in deps if (target, dep) not in without}
            if target not in providers and deps & providers:
                providers.add(target)
                changed = True
    return set(executables) & providers


def verify_audio_project(files, label, *, shipped_directory=None):
    """Check one CMake project and return its executables that reach the audio library.

    Every program that names the audio library itself deploys explicitly, and so does every
    program declared under shipped_directory. A program that only embeds the client engine is
    served by the shared files dependency that luminumbra_steam_audio carries.
    """
    declared, links, deployed = project_audio_graph(files)
    consumers = transitive_consumers(declared, links, {AUDIO_LIBRARY})
    if not consumers:
        raise ValueError(f"{label}: expected Steam Audio consumers")
    direct = transitive_consumers(declared, links, {AUDIO_LIBRARY},
                                  without={(ENGINE_OBJECTS, AUDIO_LIBRARY),
                                           (ENGINE_OBJECTS, "luminumbra_audio"),
                                           ("luminumbra_client", "luminumbra_audio")})
    explicit = set(direct)
    if shipped_directory:
        explicit |= {name for name in consumers if declared[name].startswith(shipped_directory)}
    missing = sorted(explicit - deployed)
    if missing:
        raise ValueError(f"{label}: missing luminumbra_deploy_steam_audio for {missing}")
    stale = sorted(deployed - set(declared))
    if stale:
        raise ValueError(f"{label}: luminumbra_deploy_steam_audio names no program: {stale}")
    return links, consumers


def verify_steam_audio_deployment(files):
    """Verify the shared Steam Audio copy and the consumers of both projects."""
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
    if SHARED_EDGE not in re.sub(r"\s+", " ", configure):
        raise ValueError("luminumbra_steam_audio must depend on luminumbra_steam_audio_files, "
                         "so every program that links it builds after the copy")

    for name in ("CMakeLists.txt", "tools/audio/qualification/CMakeLists.txt"):
        cleaned = strip_cmake_comments(files[name])
        split = cleaned.split("luminumbra_configure_steam_audio()")
        if len(split) != 2 or "set(CMAKE_RUNTIME_OUTPUT_DIRECTORY " not in split[0]:
            raise ValueError(f"{name}: CMAKE_RUNTIME_OUTPUT_DIRECTORY must precede configuration")

    links, main = verify_audio_project({name: files[name] for name in MAIN_FILES}, "main project",
                                       shipped_directory="src/")
    if AUDIO_LIBRARY not in links.get(ENGINE_OBJECTS, set()):
        raise ValueError(f"{ENGINE_OBJECTS} must link {AUDIO_LIBRARY}")
    if AUDIO_LIBRARY not in links.get("acoustic_space_test_support", set()):
        raise ValueError(f"acoustic_space_test_support must link {AUDIO_LIBRARY}")
    _, qualification = verify_audio_project(
        {name: files[name] for name in QUALIFICATION_FILES}, "qualification project")
    return {"main": main, "qualification": qualification}


class Deployment(unittest.TestCase):
    FILES = ("cmake/steam-audio.cmake", *MAIN_FILES, *QUALIFICATION_FILES)

    def load_cmake_files(self):
        root = pathlib.Path(__file__).resolve().parents[2]
        return {rel: (root / rel).read_text(encoding="utf-8") for rel in self.FILES}

    def test_programs_depend_on_one_runtime_copy(self):
        consumers = verify_steam_audio_deployment(self.load_cmake_files())
        # Other branches add programs; these must stay found, so a broken reader cannot pass.
        self.assertLessEqual(
            {"luminumbra_engine_graphical", "luminumbra_client_app", "luminumbra_client_qa_app",
             "headless_audio_harness_test", "acoustic_paths_test", "acoustic_spatializer_test",
             "soundscape_space_test", "soundscape_render",
             # Harnesses that embed the client through luminumbra_client.
             "render_smoke_test", "frame_audio_state_test"},
            consumers["main"])
        self.assertLessEqual({"acoustic_spatializer_test"}, consumers["qualification"])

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

        # A new program that names the audio library itself must deploy.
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

    def test_client_harnesses_rely_on_the_shared_dependency(self):
        baseline = self.load_cmake_files()
        harness = (
            "\nadd_executable(new_client_harness probe.cpp)\n"
            "target_link_libraries(new_client_harness PRIVATE gtest_main luminumbra_client)\n")
        # Tests and tools that embed the client need no call of their own.
        for path in ("test/CMakeLists.txt", "tools/CMakeLists.txt"):
            with self.subTest(path=path):
                mutated = dict(baseline)
                mutated[path] = baseline[path] + harness
                self.assertIn("new_client_harness", verify_steam_audio_deployment(mutated)["main"])
        # In a production program it would still need the explicit call.
        mutated = dict(baseline)
        mutated["src/CMakeLists.txt"] = baseline["src/CMakeLists.txt"] + harness
        with self.assertRaisesRegex(ValueError, "new_client_harness"):
            verify_steam_audio_deployment(mutated)
        # Without the shared dependency those harnesses would run without the copied files.
        self.assertIn(SHARED_EDGE, baseline["cmake/steam-audio.cmake"])
        mutated = dict(baseline)
        mutated["cmake/steam-audio.cmake"] = baseline["cmake/steam-audio.cmake"].replace(SHARED_EDGE, "", 1)
        with self.assertRaisesRegex(ValueError, "luminumbra_steam_audio must depend"):
            verify_steam_audio_deployment(mutated)

    def test_cmake_reader_follows_loops_lists_and_nesting(self):
        text = """
        set(PAIR a_test b_test)
        foreach(name IN LISTS PAIR)
          add_executable(${name} x.cpp)
          target_link_libraries(${name} PRIVATE "$<$<BOOL:ON>:luminumbra_steam_audio>" (ignored))
        endforeach()
        foreach(name c_test d_test)
          foreach(other IN ITEMS 1 2)
            luminumbra_deploy_steam_audio(${name}_${other})
          endforeach()
        endforeach()
        function(helper)
          add_executable(never_called x.cpp)
        endfunction()
        """
        calls = cmake_calls(text)
        self.assertEqual([tokens[0] for command, tokens in calls if command == "add_executable"],
                         ["a_test", "b_test"])
        self.assertEqual([tokens[0] for command, tokens in calls
                          if command == "luminumbra_deploy_steam_audio"],
                         ["c_test_1", "c_test_2", "d_test_1", "d_test_2"])
        declared, links, _ = project_audio_graph({"x": text.replace("(ignored)", "")})
        self.assertEqual(sorted(transitive_consumers(declared, links, {AUDIO_LIBRARY})),
                         ["a_test", "b_test"])
        with self.assertRaisesRegex(ValueError, "unresolved target"):
            project_audio_graph({"x": "add_executable(${missing} x.cpp)"})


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
