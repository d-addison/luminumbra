"""Disk cache contracts using compile_unit with hermetic compiler and validator processes."""

from dataclasses import replace
import hashlib
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent))
import compile_shaders as shaders
from shader_module_cache import ShaderModuleCache


TOOLS = shaders.HostTools("glslangValidator", "spirv-val", ("compiler", "validator", "reflector"))


def fixture(offset="1", location=0):
    source = shaders.expand_source("vertex", {
        "vertex": '#version 450\n#include "offset"\nvoid main() { gl_Position = vec4(offset); }\n',
        "offset": f"const float offset = {offset}.0;\n",
    }, set())
    vertex = shaders.Unit("vertex", "vert", (), source)
    color = f"#version 450\nlayout(location = {location}) out vec4 color;\nvoid main() {{ color = vec4(1); }}\n"
    fragment = shaders.Unit("fragment", "frag", (), shaders.raw_source("fragment", color))
    return shaders.Program("point", (vertex, fragment), targets=(shaders.VULKAN,), layout_id="point")


class ShaderModuleCacheTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.program = fixture()
        self.events = []
        self.reject = False
        runner = patch.object(shaders.subprocess, "run", side_effect=self.tool_result)
        runner.start()
        self.addCleanup(runner.stop)

    def tool_result(self, command, **kwargs):
        data = kwargs["input"]
        if command[0] == TOOLS.validator:
            self.events.append(("validate", data))
            return subprocess.CompletedProcess(command, int(self.reject), b"invalid module")
        self.assertEqual(command[0], TOOLS.compiler)
        self.assertIn("-V", command)
        self.events.append(("compile", data))
        payload = b"\x03\x02#\x07" + hashlib.sha256(data.encode()).digest()
        (Path(kwargs["cwd"]) / "vert.spv").write_bytes(payload)
        return subprocess.CompletedProcess(command, 0, "")

    def check_rebuild(self, program, tools=TOOLS):
        """Observe validation and the old and new files at the actual publication boundary."""
        cache = ShaderModuleCache(self.root)
        before = {p: p.read_bytes() for p in cache.directory.iterdir()}
        publish = os.replace
        self.events.clear()

        def observe(source, destination):
            source, destination = Path(source), Path(destination)
            self.assertEqual(source.parent, cache.directory)
            self.assertEqual(destination.parent, cache.directory)
            self.assertNotEqual(source, destination)
            if before:
                self.assertEqual({destination: destination.read_bytes()}, before)
            self.events.append(("replace", source.read_bytes()))
            publish(source, destination)

        unit = program.units[0]
        with patch.object(os, "replace", side_effect=observe):
            cold = cache.compile_unit(unit, tools, program=program)
        self.assertEqual(cold.key, shaders.artifact_key(unit, program, tools, shaders.VULKAN))
        entry, = cache.directory.iterdir()
        self.assertEqual(self.events, [("compile", unit.source.text), ("validate", cold.payload),
                                       ("replace", entry.read_bytes())])
        self.events.clear()
        warm = ShaderModuleCache(self.root).compile_unit(unit, tools, program=program)
        self.assertEqual(self.events, [("validate", cold.payload)])
        self.assertEqual(warm, cold)
        return cold

    def test_cache_identity_and_atomic_rebuild(self):
        program = self.program
        cold = self.check_rebuild(program)
        cache = ShaderModuleCache(self.root)
        self.assertEqual(cache.directory.parent, self.root)
        entry, = cache.directory.iterdir()
        original = entry.read_bytes()
        for case, damaged in (
                ("corrupt", original[:-1] + bytes([original[-1] ^ 1])),
                ("truncated", original[:-4]),
                ("short header", original[:4]),
                ("schema", bytes([original[0] ^ 1]) + original[1:])):
            with self.subTest(case=case):
                entry.write_bytes(damaged)
                self.assertEqual(self.check_rebuild(program), cold)
                self.assertEqual(entry.read_bytes(), original)

        changes = [
            ("included byte", fixture(offset="2"), TOOLS),
            ("layout hash", fixture(location=1), TOOLS),
            ("layout ID", replace(program, layout_id="other"), TOOLS),
            ("feedback", replace(program, feedback=("gl_Position",)), TOOLS),
        ]
        for index, name in enumerate(TOOLS.builds):
            builds = list(TOOLS.builds)
            builds[index] += " v2"
            changes.append((name, program, replace(TOOLS, builds=tuple(builds))))
        for case, changed, tools in changes:
            with self.subTest(case=case):
                entry.write_bytes(original)
                rebuilt = self.check_rebuild(changed, tools)
                self.assertNotEqual(cold.key, rebuilt.key)
                if case == "included byte":
                    self.assertNotEqual(cold.payload, rebuilt.payload)

        # T3 fixes the Vulkan environment and flags. Vary each key field alone
        # so a second, correlated change cannot mask a missing identity check.
        for field, value in (
                ("target", "vulkan1.2"), ("options", (*cold.key.options, "-g")),
                ("validation_options", (*cold.key.validation_options, "--scalar-block-layout")),
                ("defines", ("A", "B")), ("stage", "geom"), ("entry", "other"),
                ("linked_inputs", (cold.key.source_sha256,))):
            key = replace(cold.key, **{field: value})
            with self.subTest(case=field), patch.object(shaders, "artifact_key", return_value=key):
                entry.write_bytes(original)
                self.assertEqual(self.check_rebuild(program).key, key)

        entry.write_bytes(original)
        changed = fixture(offset="2")
        size = len(original)
        limited = ShaderModuleCache(self.root, max_bytes=size)
        other = replace(changed, name="second")
        for operation, candidate in (("fsync", changed), ("replace", changed), ("replace", other)):
            with self.subTest(case="interrupted", operation=operation, program=candidate.name):
                with patch.object(os, operation, side_effect=InterruptedError), self.assertRaises(InterruptedError):
                    limited.compile_unit(candidate.units[0], TOOLS, program=candidate)
                self.assertEqual(list(cache.directory.iterdir()), [entry])
                self.assertEqual(entry.read_bytes(), original)
                self.assertEqual(limited.compile_unit(program.units[0], TOOLS, program=program), cold)

        with self.subTest(case="abandoned temporary"):
            # A terminated writer cannot run its cleanup. Recover on the next open.
            (cache.directory / ".lspv-partial.tmp").write_bytes(original[:10])
            limited = ShaderModuleCache(self.root, max_bytes=size)
            self.assertEqual(list(cache.directory.iterdir()), [entry])
            self.assertEqual(entry.read_bytes(), original)

        with self.subTest(case="byte cap"):
            module = limited.compile_unit(other.units[0], TOOLS, program=other)
            self.assertFalse(entry.exists())
            self.assertEqual(sum(p.stat().st_size for p in cache.directory.iterdir()), size)
            self.events.clear()
            self.assertEqual(limited.compile_unit(other.units[0], TOOLS, program=other), module)
            self.assertEqual(self.events, [("validate", module.payload)])

        with self.subTest(case="oversized"):
            small = ShaderModuleCache(self.root / "small", max_bytes=size - 1)
            self.assertEqual(small.compile_unit(program.units[0], TOOLS, program=program), cold)
            self.assertEqual(list(small.directory.iterdir()), [])

    def test_validation_failure_keeps_last_good_generation(self):
        cold = self.check_rebuild(self.program)
        cache = ShaderModuleCache(self.root)
        entry, = cache.directory.iterdir()
        original = entry.read_bytes()
        self.reject = True
        self.events.clear()
        unit = self.program.units[0]
        with self.assertRaisesRegex(shaders.ShaderError, "spirv-val failed"):
            cache.compile_unit(unit, TOOLS, program=self.program)
        self.assertEqual(self.events, [("validate", cold.payload), ("compile", unit.source.text),
                                       ("validate", cold.payload)])
        self.assertEqual(entry.read_bytes(), original)

    def test_hits_respect_compiler_admission_and_misses_require_the_requested_key(self):
        cold = self.check_rebuild(self.program)
        cache = ShaderModuleCache(self.root)
        unit = self.program.units[0]
        changed = fixture(offset="2")
        for invalid in (replace(self.program, targets=(shaders.DESKTOP,)), changed):
            with self.subTest(program=invalid.name), self.assertRaises(shaders.ShaderError):
                cache.compile_unit(unit, TOOLS, program=invalid)
        with patch.object(shaders, "compile_unit", return_value=cold), self.assertRaises(shaders.ShaderError):
            cache.compile_unit(changed.units[0], TOOLS, program=changed)
        self.assertEqual(cache.compile_unit(unit, TOOLS, program=self.program), cold)


if __name__ == "__main__":
    unittest.main()
