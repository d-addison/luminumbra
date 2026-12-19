"""The static preview SDK installs every shader its installed shaders include.

The Shader class resolves `#include "x"` relative to the including file on disk, so an
installed shader whose include is not installed beside it cannot load from the SDK.
The source identity hash must cover the same shader set as the install list.
"""
from pathlib import Path
import re
import sys
import unittest

ROOT = Path(__file__).resolve().parents[2]
CMAKE = ROOT / "tools/static_preview/CMakeLists.txt"
SHADERS = ROOT / "res/shaders"
SHADER_DESTINATION = "share/luminumbra-static/res/shaders"
INSTALL_FILES = re.compile(r"install\(FILES(?P<files>.*?)DESTINATION\s+(?P<dest>\S+)", re.S)
INSTALLED_SHADER = re.compile(r'"\$\{STATIC_PREVIEW_ROOT\}/res/shaders/([^"/]+)"')
IDENTITY_LOOP = re.compile(
    r"foreach\(shader IN ITEMS (?P<names>[^)]*)\)\s*list\(APPEND PREVIEW_IDENTITY_INPUTS")
INCLUDE = re.compile(r'^\s*#\s*include\s+"([^"]+)"', re.M)


def installed_shaders(cmake_text):
    names = []
    for match in INSTALL_FILES.finditer(cmake_text):
        if match.group("dest") == SHADER_DESTINATION:
            names.extend(INSTALLED_SHADER.findall(match.group("files")))
    return names


def identity_shaders(cmake_text):
    match = IDENTITY_LOOP.search(cmake_text)
    return match.group("names").split() if match else []


def missing_includes(installed, read_shader):
    """(including shader, include) pairs reachable from the installed set but not installed."""
    present = set(installed)
    missing = []
    pending = list(installed)
    seen = set()
    while pending:
        name = pending.pop()
        if name in seen:
            continue
        seen.add(name)
        text = read_shader(name)
        if text is None:
            continue
        for include in INCLUDE.findall(text):
            if include not in present:
                missing.append((name, include))
            pending.append(include)
    return sorted(set(missing))


def read_repo_shader(name):
    path = SHADERS / name
    return path.read_text(encoding="utf-8") if path.is_file() else None


class ShaderInstallClosureTests(unittest.TestCase):
    def test_every_include_of_an_installed_shader_is_installed(self):
        installed = installed_shaders(CMAKE.read_text(encoding="utf-8"))
        self.assertIn("lighting_pass.frag", installed)
        self.assertEqual(missing_includes(installed, read_repo_shader), [])

    def test_identity_hash_covers_exactly_the_installed_shaders(self):
        text = CMAKE.read_text(encoding="utf-8")
        self.assertEqual(sorted(identity_shaders(text)), sorted(installed_shaders(text)))

    def test_detector_reports_an_uninstalled_include(self):
        # Fixture bodies are synthetic; the names are real shaders so reference checks resolve them.
        top, middle, leaf = "lighting_pass.frag", "far_world_position.glsl", "config_constants.gen.glsl"
        sources = {top: f'#version 330\n#include "{middle}"\n', middle: f'#include "{leaf}"\n', leaf: "// leaf\n"}
        self.assertEqual(missing_includes([top], sources.get), [(middle, leaf), (top, middle)])
        self.assertEqual(missing_includes([top, middle, leaf], sources.get), [])

    def test_parser_reads_only_the_shader_install_block(self):
        first, second = "static_asset.vert", "static_asset.frag"
        text = ('install(FILES "${STATIC_PREVIEW_ROOT}/include/x/H.h"\n    DESTINATION include/x)\n'
                f'install(FILES "${{STATIC_PREVIEW_ROOT}}/res/shaders/{first}"\n'
                f'              "${{STATIC_PREVIEW_ROOT}}/res/shaders/{second}"\n'
                f'    DESTINATION {SHADER_DESTINATION} COMPONENT StaticPreview)\n'
                f'foreach(shader IN ITEMS {first} {second})\n'
                '    list(APPEND PREVIEW_IDENTITY_INPUTS "${STATIC_PREVIEW_ROOT}/res/shaders/${shader}")\n')
        self.assertEqual(installed_shaders(text), [first, second])
        self.assertEqual(identity_shaders(text), [first, second])


if __name__ == "__main__":
    sys.exit(0 if unittest.main(exit=False).result.wasSuccessful() else 1)
