"""Source contract: vertex attributes use formats that every GPU driver supports.

D3D12, Metal and many Vulkan drivers have no three-component 8-bit or 16-bit
vertex format. An OpenGL driver layered on them converts the whole vertex
buffer on the CPU for every draw. Pad such attributes to four components.
"""

from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[2]
UNSUPPORTED = re.compile(r"\b3\s*,\s*GL_(?:(?:UNSIGNED_)?(?:SHORT|BYTE)|HALF_FLOAT)\b")


def unsupported(text):
    text = re.sub(r"//[^\n]*", "", text)
    return [text.count("\n", 0, match.start()) + 1 for match in UNSUPPORTED.finditer(text)]


class VertexFormatContract(unittest.TestCase):
    def test_detector_flags_only_three_component_small_formats(self):
        self.assertEqual(unsupported("Format(vao, 0,\n 3,\n GL_UNSIGNED_SHORT, 0);"), [2])
        self.assertEqual(unsupported("Pointer(0, 3, GL_HALF_FLOAT, 0);"), [1])
        self.assertEqual(unsupported("Pointer(0, 3, GL_BYTE, 0);"), [1])
        for text in ("Pointer(0, 4, GL_UNSIGNED_SHORT, 0);", "Pointer(0, 3, GL_FLOAT, 0);",
                     "IPointer(3, 1, GL_UNSIGNED_SHORT, 0);", "// 3, GL_BYTE"):
            self.assertEqual(unsupported(text), [])

    def test_client_uses_supported_vertex_formats(self):
        found = []
        for path in sorted((ROOT / "src/luminumbra_client").rglob("*")):
            if path.suffix in {".cpp", ".h"}:
                lines = unsupported(path.read_text(encoding="utf-8-sig"))
                found += [f"{path.relative_to(ROOT).as_posix()}:{line}" for line in lines]
        self.assertEqual(found, [], "pad three-component 8/16-bit attributes to four")


if __name__ == "__main__":
    unittest.main()
