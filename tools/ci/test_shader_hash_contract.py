"""Ratchet on sine-based hashes in the shipping shaders.

A fract(sin(x) * big) hash amplifies any rounding in its input into an unrelated
value. Value noise reads every lattice corner from both neighbouring cells, so on a
GPU driver that rounds the two paths differently the cells disagree along their
shared edge and the noise shows straight seams (issue 1536, the sky dome clouds).
New shader noise must hash integer lattice coordinates instead. The existing sine
hashes below are a reviewed seed; the count per file may only go down.
"""

import importlib.util
from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[2]
SHADERS = ROOT / "res/shaders"

# Reviewed seed: shader file -> number of sine hashes it may still contain.
SINE_HASH_SEED = {
    "caustics_generator.frag": 1,
    "loading_visual.frag": 1,
    "water.frag": 1,
    "weather_system.frag": 2,
}

# The sky dome clouds and their projected ground shadows must stay registered,
# so these copies of the cloud lattice hash must be integer hashes with one body.
CLOUD_HASHES = (
    ("enhanced_skybox.frag", "hash"),
    ("lighting_pass.frag", "cloud_hash"),
    ("foliage.frag", "fol_cloud_hash"),
)

SINE_HASH = re.compile(r"fract\s*\(\s*sin\s*\(|\bsin\s*\([^;]*\)\s*\)?\s*\*\s*4375\d")


def uncommented(text):
    return re.sub(r"//[^\n]*|/\*.*?\*/", "", text, flags=re.DOTALL)


def sine_hashes(text):
    return len(SINE_HASH.findall(uncommented(text)))


def function_body(text, name):
    match = re.search(r"\bfloat\s+" + re.escape(name) + r"\s*\(\s*vec2\s+\w+\s*\)\s*\{",
                      uncommented(text))
    if match is None:
        return None
    body, depth = uncommented(text)[match.end():], 1
    for index, char in enumerate(body):
        depth += {"{": 1, "}": -1}.get(char, 0)
        if depth == 0:
            return re.sub(r"\s+", " ", body[:index]).strip()
    return None


class ShaderHashContract(unittest.TestCase):
    def test_detector_flags_the_sine_hash_forms(self):
        self.assertEqual(sine_hashes("return fract(sin(dot(p, vec2(127.1, 311.7))) * 43758.5);"), 1)
        self.assertEqual(sine_hashes("float h = fract( sin(n) * 43758.5453 );"), 1)
        self.assertEqual(sine_hashes("float s = sin(dot(p, k)) * 43758.5453; return fract(s);"), 1)
        self.assertEqual(sine_hashes("// fract(sin(dot(p, k)) * 43758.5)\nfloat a = sin(t) * 2.0;"),
                         0)
        self.assertEqual(sine_hashes("uvec2 v = uvec2(ivec2(floor(p))); v = v * 1664525u;"), 0)

    def test_sine_hash_count_only_goes_down(self):
        found = {}
        for path in sorted(SHADERS.rglob("*")):
            if path.suffix in {".frag", ".vert", ".comp", ".glsl", ".geom", ".tesc", ".tese"}:
                count = sine_hashes(path.read_text(encoding="utf-8"))
                if count:
                    found[path.relative_to(SHADERS).as_posix()] = count
        for name, count in found.items():
            self.assertIn(name, SINE_HASH_SEED,
                          f"{name} adds a fract(sin()) hash; hash integer lattice "
                          "coordinates instead (see issue 1536)")
            self.assertLessEqual(count, SINE_HASH_SEED[name],
                                 f"{name} adds a fract(sin()) hash beyond the seed")
        for name, count in SINE_HASH_SEED.items():
            self.assertEqual(found.get(name, 0), count,
                             f"{name} dropped a sine hash; lower its seed in this file")

    def test_sky_cloud_hash_copies_are_identical_integer_hashes(self):
        bodies = []
        for name, function in CLOUD_HASHES:
            body = function_body((SHADERS / name).read_text(encoding="utf-8"), function)
            self.assertIsNotNone(body, f"{name} has no float {function}(vec2)")
            self.assertEqual(sine_hashes(body), 0, f"{name} {function} is a sine hash")
            self.assertIn("floor(", body, f"{name} {function} must hash the lattice cell")
            bodies.append(body)
        self.assertEqual(len(set(bodies)), 1, "the sky cloud hash copies diverged")

    def test_shader_changes_run_this_registered_suite(self):
        spec = importlib.util.spec_from_file_location("hash_ci_paths", ROOT / "tools/ci/ci_paths.py")
        gate = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(gate)
        self.assertIn("tools/ci/test_shader_hash_contract.py", gate.PYTHON_TESTS)
        self.assertTrue(gate.needs_python("res/shaders/water.frag"))
        cmake = re.sub(r"\s+", " ", (ROOT / "tools/CMakeLists.txt").read_text(encoding="utf-8"))
        self.assertIn('NAME ShaderHashContract COMMAND "${Python3_EXECUTABLE}" -I -B '
                      '"${CMAKE_CURRENT_SOURCE_DIR}/ci/test_shader_hash_contract.py"', cmake)


if __name__ == "__main__":
    unittest.main()
