"""Every header template must follow the strict ratchet's generated-header convention.

The strict ratchet replays compile commands without Ninja's regeneration rule, so it requires
each header template below src/, include/, test/ or tools/ to be configured into the build's
generated/ tree next to a .sha256 stamp of the template and the header (EngineVersion.h.in in
cmake/engine_version.cmake is the reference). A template configured anywhere else makes the
Fast compile job stop with "stale generated header" long after the PR was pushed; this test
finds it in the policy suite instead.
"""

from pathlib import Path
import os
import unittest


ROOT = Path(__file__).resolve().parents[2]
OWNED_TOP_LEVELS = ("src", "include", "test", "tools")
SKIPPED = {".git", "node_modules", "third_party", "vendor"}
HEADER_SUFFIXES = {".h", ".hh", ".hpp", ".hxx", ".inl"}


def templates():
    for top in OWNED_TOP_LEVELS:
        for directory, children, files in os.walk(ROOT / top):
            children[:] = sorted(c for c in children if c not in SKIPPED)
            for name in sorted(files):
                if name.endswith(".in") and Path(name[:-3]).suffix in HEADER_SUFFIXES:
                    yield Path(directory, name).relative_to(ROOT)


def cmake_sources():
    skipped = SKIPPED | {"build", "scratch"}
    for directory, children, files in os.walk(ROOT):
        children[:] = sorted(c for c in children if c not in skipped)
        for name in sorted(files):
            if name == "CMakeLists.txt" or name.endswith(".cmake"):
                yield Path(directory, name)


def configuring_files(template):
    for path in cmake_sources():
        text = path.read_text(encoding="utf-8", errors="replace")
        if template.name in text and "configure_file" in text:
            yield path, text


class GeneratedHeaderTemplates(unittest.TestCase):
    def test_templates_exist(self):
        self.assertIn(Path("src/luminumbra_common/core/EngineVersion.h.in"), list(templates()))

    def test_each_template_is_configured_into_generated_with_a_stamp(self):
        problems = []
        for template in templates():
            sites = list(configuring_files(template))
            if not sites:
                problems.append(f"{template.as_posix()}: no CMake file configures it")
                continue
            for path, text in sites:
                header = template.name[:-3]
                if "/generated/" not in text or ".sha256" not in text or header not in text:
                    problems.append(
                        f"{template.as_posix()}: {path.relative_to(ROOT).as_posix()} must configure "
                        f"it into ${{CMAKE_BINARY_DIR}}/generated/ and write {header}.sha256")
        self.assertEqual(problems, [], "\n".join(problems))


if __name__ == "__main__":
    unittest.main()
