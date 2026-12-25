#!/usr/bin/env python3
"""Configure, and on request build, the engine from a tree that has no game in it.

The tree holds the repository's files minus the game: every game-owned file, every source
that only a game target compiles, the tests and the content folders. The default run
configures it and asks Ninja whether each input exists. --build also compiles the engine
targets and runs the headless host, which is the proof that no header is missing.
"""

import argparse
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
BOUNDARY = runpy.run_path(str(ROOT / "tools/ci/test_engine_game_boundary.py"))
CMAKE = BOUNDARY["CMAKE"]
GAME_TARGETS = ("luminumbra_common", "luminumbra_client", "luminumbra_client_qa", "luminumbra_client_main",
                "luminumbra_client_shipping", "luminumbra_client_app", "luminumbra_client_qa_app",
                "luminumbra_server_app")
ENGINE_TARGETS = ("luminumbra_engine_headless", "luminumbra_engine_host", "luminumbra_engine_graphical",
                  "luminumbra_server_engine")
CONTENT = ("assets/", "data/", "docs/", "res/", "test/", "worlds/", "config/game-asset-packs.json")
MANIFESTS = ("src/CMakeLists.txt", "src/luminumbra_common/CMakeLists.txt")
OPTIONS = argparse.Namespace(build_dir=None, build=False, jobs=1, work=None)


def game_only_sources(root):
    """Sources that a game target compiles and no engine target does."""
    game, engine = set(), set()
    for manifest in MANIFESTS:
        for target, details in CMAKE["targets_in"](root, root / manifest, strict_sources=True).items():
            (game if target in GAME_TARGETS else engine).update(path.as_posix() for path in details["sources"])
    if not game or not engine:
        raise ValueError("empty game or engine source inventory")
    return game - engine


def engine_files(root):
    listed = subprocess.run(["git", "ls-files", "-z", "--cached", "--others", "--exclude-standard",
                             "--", ".", ":!logs", ":!.claude"],
                            cwd=root, check=True, capture_output=True).stdout.decode("utf-8")
    dropped = game_only_sources(root)
    return [path for path in listed.split("\0")
            if path and not path.startswith(CONTENT) and path not in dropped
            and not BOUNDARY["game_owned"](path) and (root / path).is_file()]


def copy_engine(root, destination):
    files = engine_files(root)
    for path in files:
        target = destination / path
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(root / path, target)
    return files


def inherited_settings(build_dir):
    """Reuse the parent build's compiler and its already fetched dependencies."""
    entries = dict(re.findall(r"^([A-Za-z0-9_]+):[A-Z]+=(.*)$",
                              (build_dir / "CMakeCache.txt").read_text(encoding="utf-8"), re.MULTILINE))
    keep = {name: entries[name] for name in (
        "CMAKE_C_COMPILER", "CMAKE_CXX_COMPILER", "CMAKE_C_COMPILER_LAUNCHER", "CMAKE_CXX_COMPILER_LAUNCHER",
        "CMAKE_BUILD_TYPE", "CMAKE_MAKE_PROGRAM", "GLAD_REPRODUCIBLE") if entries.get(name)}
    for source in sorted(Path(entries.get("FETCHCONTENT_BASE_DIR") or build_dir / "_deps").glob("*-src")):
        if not source.name.startswith("rmlui"):  # its own step refuses an override
            keep["FETCHCONTENT_SOURCE_DIR_" + source.name[:-4].upper()] = str(source)
    keep.update({name: value for name, value in entries.items()
                 if name.startswith("FETCHCONTENT_SOURCE_DIR_") and value and not name.endswith("_RMLUI")})
    return [f"-D{name}={value}" for name, value in sorted(keep.items())]


class EngineOnlyBuild(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if OPTIONS.build_dir is None:
            raise AssertionError("--build-dir must name the configured build to take the compiler from")
        work = OPTIONS.work
        if work is None:
            temporary = tempfile.TemporaryDirectory(prefix="engine-only-")
            cls.addClassCleanup(temporary.cleanup)
            work = Path(temporary.name)
        cls.source, cls.build = work / "source", work / "build"
        shutil.rmtree(cls.source, ignore_errors=True)
        cls.files = copy_engine(ROOT, cls.source)
        cls.settings = inherited_settings(OPTIONS.build_dir)
        configured = cls.configure()
        if configured.returncode:
            raise AssertionError("engine-only configure failed\n" + configured.stdout[-6000:])

    @classmethod
    def configure(cls, *extra, build=None):
        build = build or cls.build
        shutil.rmtree(build, ignore_errors=True)
        owned = subprocess.run([sys.executable, "-I", "-B", str(cls.source / "tools/ci/rmlui_source.py"),
                                "init", "--root", str(build)],
                               stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        if owned.returncode:
            raise AssertionError("cannot prepare the RmlUi source\n" + owned.stdout[-3000:])
        return subprocess.run(["cmake", "-G", "Ninja", "-S", str(cls.source), "-B", str(build),
                               *cls.settings, f"-DPython3_EXECUTABLE={sys.executable}",
                               "-DLUMINUMBRA_ENGINE_ONLY=ON", *extra],
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)

    def ninja(self, *arguments):
        return subprocess.run(["cmake", "--build", str(self.build), *arguments],
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)

    @unittest.skipUnless(sys.platform == "linux", "ELF shared libraries only")
    def test_shared_host_dependencies_are_position_independent(self):
        # The shared host fails to link if any static library in it was built without -fPIC.
        statements = re.split(r"\n(?=build )", (self.build / "build.ninja").read_text(encoding="utf-8"))
        host = [part for part in statements if re.match(r"build \S*libluminumbra_engine_host\.so\S*: CXX_SHARED_LIBRARY", part)]
        self.assertEqual(len(host), 1)
        archives = set(re.findall(r"\S+\.a\b", host[0]))
        self.assertTrue(archives)
        flags = {part.split(":", 1)[0][len("build "):].strip(): part for part in statements
                 if re.match(r"build \S+\.o:", part)}
        checked = 0
        for part in statements:
            output = part.split(":", 1)[0][len("build "):].strip()
            if output not in archives:
                continue
            for item in re.findall(r"\S+\.o\b", part.split("\n", 1)[0].split(":", 1)[1]):
                self.assertIn("-fPIC", flags[item], f"{output}: {item}")
                checked += 1
        self.assertTrue(checked)

    def test_tree_has_no_game(self):
        self.assertFalse([path for path in self.files if BOUNDARY["game_owned"](path)])
        for absent in ("src/luminumbra_client/main_client.cpp", "src/luminumbra_server/main_server.cpp",
                       "src/luminumbra_server/modes/SessionModes.cpp", "data", "worlds", "test"):
            self.assertFalse((self.source / absent).exists(), absent)
        self.assertTrue((self.source / "src/luminumbra_server/modes/ServerModes.cpp").is_file())

    def test_every_input_exists_and_no_game_target_does(self):
        planned = self.ninja("--", "-n")
        self.assertEqual(planned.returncode, 0, planned.stdout[-3000:])
        listed = self.ninja("--target", "help").stdout
        names = set(re.findall(r"^([A-Za-z0-9_]+): phony", listed, re.MULTILINE))
        self.assertLessEqual(set(ENGINE_TARGETS), names)
        self.assertTrue(names.isdisjoint(GAME_TARGETS), names.intersection(GAME_TARGETS))

    def test_a_game_source_in_the_engine_is_refused(self):
        manifest = self.source / "src/luminumbra_common/sources.cmake"
        original = manifest.read_text(encoding="utf-8")
        seeded = "luminumbra_common/persistence/SessionAuthority.cpp"
        self.assertTrue((ROOT / "src" / seeded).is_file())
        try:
            manifest.write_text(original + "\nlist(APPEND COMMON_ENGINE_SOURCES "
                                f'"${{CMAKE_SOURCE_DIR}}/src/{seeded}")\n', encoding="utf-8")
            refused = self.configure(build=self.build.with_name("seeded"))
        finally:
            manifest.write_text(original, encoding="utf-8")
        self.assertNotEqual(refused.returncode, 0)
        self.assertIn("SessionAuthority.cpp", refused.stdout)

    def test_game_options_are_refused(self):
        refused = self.configure("-DENABLE_BINARY_RELEASES=ON", build=self.build.with_name("release"))
        self.assertNotEqual(refused.returncode, 0)
        self.assertIn("LUMINUMBRA_ENGINE_ONLY cannot be combined with ENABLE_BINARY_RELEASES",
                      " ".join(refused.stdout.split()))

    @unittest.skipUnless("--build" in sys.argv, "--build compiles the engine")
    def test_engine_builds_and_starts(self):
        built = self.ninja("-j", str(OPTIONS.jobs), "--target", *ENGINE_TARGETS)
        self.assertEqual(built.returncode, 0, built.stdout[-6000:])
        host = next((self.build / "bin").glob("luminumbra_engine_headless*"))
        started = subprocess.run([sys.executable, "-I", "-B", str(ROOT / "test/sdk/test_engine_headless.py"),
                                  str(host)],
                                 stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        self.assertEqual(started.returncode, 0, started.stdout[-3000:])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument("--build-dir", type=lambda value: Path(value).resolve())
    parser.add_argument("--build", action="store_true")
    parser.add_argument("--jobs", type=int, default=1)
    parser.add_argument("--work", type=lambda value: Path(value).resolve(),
                        help="keep the tree and build here instead of in a temporary folder")
    _, remaining = parser.parse_known_args(namespace=OPTIONS)
    unittest.main(argv=[sys.argv[0], *remaining])
