"""Host layout contracts and the v1 input for the linked shader block fixture."""

from pathlib import Path
import struct
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import generate_shader_layouts as generator
from compile_shaders import ShaderError


def member(name, spelling, offset, *, count=1, stride=0, matrix=0, major="column"):
    return dict(name=name, type=spelling, offset=offset, count=count, array_stride=stride,
                matrix_stride=matrix, major=major if matrix else "none", required=True, reason="")


def fixture():
    # The driver supplies no initializers. Include matrix/array padding and the unused tail.
    params = struct.pack("<3f4x3f4x3f4xIf8xf12xf12x", 1, 2, 3, 4, 5, 6, 7, 8, 9, 1, 11, 5, 0)
    samples = struct.pack("<8f", 1, 2, 3, 4, 1, 2, 3, 4)
    common = dict(binding=0, gl_slot=2, count=1, stages=["frag"], access="read", required=True, reason="")
    return dict(schema="luminumbra.shader_layout.v1", program="shader_block", variant="",
                stages=["vert", "frag"],
                io=[dict(name="pixel", stage="frag", direction="out", location=0, type="uvec4",
                         count=1, interpolation="smooth", required=True, reason="")],
                resources=[
                    dict(common, name="Params", kind="uniform_block", set=1, block_size=len(params),
                         default_bytes=list(params), members=[
                             member("basis", "mat3", 0, matrix=16),
                             member("enabled", "bool", 48),
                             member("gain", "float", 52),
                             member("weights", "float", 64, count=2, stride=16)]),
                    dict(common, name="Samples", kind="storage_block", set=3, block_size=len(samples),
                         default_bytes=list(samples), members=[
                             member("transform", "mat2", 0, matrix=8),
                             member("values", "float", 16, count=4, stride=4)])])


class ShaderLayoutTests(unittest.TestCase):
    def test_linked_fixture_uses_generated_declarations(self):
        path = Path(__file__).resolve().parents[2] / "test/fixtures/shaders/shader_block.frag"
        self.assertIn(generator.generate(fixture(), glsl_stage="frag"), path.read_text(encoding="utf-8"))
        self.assertEqual(generator.generate(fixture(), glsl_stage="vert"), "")

    def test_generated_layout(self):
        source = generator.generate(fixture())
        self.assertEqual(source, generator.generate(fixture()))
        self.assertIn("std::uint32_t enabled", source)
        self.assertIn("offsetof(Params, gain) == 52", source)
        self.assertIn("sizeof(Params) == 96", source)
        self.assertIn("sizeof(Samples) == 32", source)

    def test_reject_misaligned_column(self):
        layout = fixture()
        layout["resources"][0]["members"][0]["matrix_stride"] = 12
        with self.assertRaisesRegex(ShaderError, "basis.*matrix_stride"):
            generator.generate(layout)

    def test_reject_one_byte_boolean(self):
        layout = fixture()
        layout["resources"][0]["members"][2]["offset"] = 49
        with self.assertRaisesRegex(ShaderError, "gain.*offset"):
            generator.generate(layout)

    def test_row_major_matrix_array(self):
        layout = fixture()
        block = layout["resources"][1]
        block.update(members=[member("transforms", "mat3x2", 0, count=2, stride=32,
                                     matrix=16, major="row")],
                     block_size=64, default_bytes=[0] * 64)
        header = generator.generate(layout)
        self.assertIn("sizeof(Samples::transforms[0]) == 32", header)
        self.assertIn("sizeof(Samples::transforms[0][0]) == 16", header)
        self.assertIn("layout(row_major) mat3x2 transforms[2];",
                      generator.generate(layout, glsl_stage="frag"))
        block["members"][0]["major"] = "column"
        with self.assertRaisesRegex(ShaderError, "transforms.*stride"):
            generator.generate(layout)

    def test_arrays_and_padding(self):
        for index, field, value in [(0, "array_stride", 4), (1, "array_stride", 8)]:
            with self.subTest(index=index):
                layout = fixture()
                layout["resources"][index]["members"][-1][field] = value
                with self.assertRaisesRegex(ShaderError, "array_stride|block_size"):
                    generator.generate(layout)
        for key in ("block_size", "default_bytes"):
            with self.subTest(key=key):
                layout = fixture()
                block = layout["resources"][0]
                if key == "default_bytes":
                    block[key].pop()
                else:
                    block[key] -= 4
                    del block["default_bytes"][-4:]
                with self.assertRaisesRegex(ShaderError, key):
                    generator.generate(layout)


if __name__ == "__main__":
    if sys.argv[1:2] == ["--generate-fixture"]:
        generator.write_layout(fixture(), Path(sys.argv[2]))
    else:
        unittest.main()
