"""Refuse GL object-name scans bounded by a freshly generated name in rendering tests.

OpenGL guarantees only that glGen* returns unused names, not that they increase in
allocation order. A loop such as `for (id = 1; id <= probe; ++id)` that treats a
later-generated `probe` as an upper bound for earlier names can miss objects on a
conforming driver, and runs for as long as the largest name is large. Tests must
query the handles the code under test actually owns (a documented test seam or a
captured handle) instead of scanning a numeric range.
"""

from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parents[2]
READBACK_RING_HEADER = ROOT / "src/luminumbra_client/rendering/rhi/AsyncReadbackRing.h"
RENDERING_TESTS = ROOT / "test/rendering"
SMOKE_TEST = RENDERING_TESTS / "render_smoke_test.cpp"


def mask_cpp(text):
    """Preserve offsets and line breaks while masking comments, quoted literals and C++ raw strings."""
    return re.sub(
        r'//[^\n]*|/\*.*?\*/|R"(?P<delimiter>[^ ()\\\t\r\n]{0,16})\(.*?\)(?P=delimiter)"|'
        r'"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'',
        lambda match: re.sub(r"[^\n]", " ", match.group()), text, flags=re.S,
    )


GENERATED_NAME = re.compile(
    r"\bglGen\w+\s*\(\s*[^,()]+,\s*&\s*(?P<gen>\w+)\s*\)|"
    r"\b(?P<create>\w+)\s*=\s*glCreate\w+\s*\("
)
NUMERIC_SCAN = re.compile(
    r"\bfor\s*\(\s*(?:[\w:<>]+\s+)*(?P<var>\w+)\s*=\s*[01]u?\s*;"
    r"\s*(?P=var)\s*<=?\s*(?P<bound>\w+)\s*;"
)


def numeric_name_scans(source):
    """Return (line, bound) for loops counting up to a GL name generated in this file."""
    masked = mask_cpp(source)
    generated = {match.group("gen") or match.group("create") for match in GENERATED_NAME.finditer(masked)}
    findings = []
    for match in NUMERIC_SCAN.finditer(masked):
        if match.group("bound") in generated:
            findings.append((masked.count("\n", 0, match.start()) + 1, match.group("bound")))
    return findings


class GlNameScanWiring(unittest.TestCase):
    def test_detector_flags_the_probe_bounded_scan(self):
        source = """
            GLuint probe = 0;
            glGenBuffers(1, &probe);
            for (std::uint64_t candidate = 1; candidate <= probe; ++candidate) {
                if (glIsBuffer(static_cast<GLuint>(candidate)) == GL_FALSE) { continue; }
            }
        """
        self.assertEqual(numeric_name_scans(source), [(4, "probe")])
        created = "GLuint last = glCreateShader(GL_VERTEX_SHADER);\nfor (GLuint id = 1; id < last; ++id) {}"
        self.assertEqual(numeric_name_scans(created), [(2, "last")])

    def test_detector_ignores_commented_and_unrelated_loops(self):
        source = """
            GLuint probe = 0;
            glGenBuffers(1, &probe);
            // for (int id = 1; id <= probe; ++id) {}
            const char* text = "for (int id = 1; id <= probe; ++id) {}";
            for (int index = 0; index < slot_count; ++index) {}
            for (int index = 1; index <= kSlotCount; ++index) {}
        """
        self.assertEqual(numeric_name_scans(source), [])

    def test_rendering_tests_do_not_scan_gl_names_by_numeric_range(self):
        sources = sorted(RENDERING_TESTS.glob("*.cpp"))
        self.assertIn(SMOKE_TEST, sources)
        for path in sources:
            with self.subTest(path=path.name):
                findings = numeric_name_scans(path.read_text(encoding="utf-8"))
                self.assertEqual(
                    findings, [],
                    "scan the handles the code under test owns instead of a numeric range",
                )

    def test_readback_ring_label_test_uses_the_slot_handle_seam(self):
        masked = mask_cpp(SMOKE_TEST.read_text(encoding="utf-8"))
        start = masked.index("AsyncReadbackRingBuffersCarryLabels")
        end = masked.index("\nTEST(", start)
        body = masked[start:end]
        self.assertIn("AsyncReadbackRingTestPeer::SlotBufferNames(", body)
        self.assertNotIn("glGenBuffers", body)


def public_members(header_source, class_name):
    """Return the masked text of every `public:` region of the named class."""
    masked = mask_cpp(header_source)
    start = masked.index(f"class {class_name} {{")
    # Depth-track braces so nested types and inline bodies stay inside the class.
    depth, end = 0, start
    for index in range(masked.index("{", start), len(masked)):
        if masked[index] == "{":
            depth += 1
        elif masked[index] == "}":
            depth -= 1
            if depth == 0:
                end = index
                break
    body = masked[masked.index("{", start) + 1:end]
    regions, access = [], "private"
    for part in re.split(r"^\s*(public|protected|private)\s*:", body, flags=re.M):
        if part in ("public", "protected", "private"):
            access = part
        elif access == "public":
            regions.append(part)
    return "\n".join(regions)


BACKEND_BUFFER_EXPOSURE = re.compile(
    r"_for_test(?:ing)?\b|\bForTest(?:ing)?\b|\bGLuint\b|"
    r"(?:std::vector\s*<\s*unsigned(?:\s+int)?\s*>|\bunsigned(?:\s+int)?)\s*[&*]?\s+\w+\s*\([^)]*\)\s*const"
)


def backend_buffer_exposure(header_source, class_name):
    return [m.group().strip() for m in BACKEND_BUFFER_EXPOSURE.finditer(public_members(header_source, class_name))]


class ReadbackRingPublicApi(unittest.TestCase):
    def test_detector_flags_a_public_buffer_name_accessor(self):
        source = """
        class Ring {
        public:
            int depth() const { return 1; }
            std::vector<unsigned int> slot_buffer_names_for_testing() const;
            unsigned int handle() const;
        private:
            unsigned int hidden() const;
        };
        """
        self.assertEqual(len(backend_buffer_exposure(source, "Ring")), 2)

    def test_detector_ignores_private_members_and_plain_inputs(self):
        source = """
        class Ring {
        public:
            void copy_region(unsigned int src_buffer, int off);
        private:
            friend struct RingTestPeer;
            std::vector<unsigned int> names() const;
        };
        """
        self.assertEqual(backend_buffer_exposure(source, "Ring"), [])

    def test_ring_public_api_does_not_expose_its_gl_buffer_names(self):
        source = READBACK_RING_HEADER.read_text(encoding="utf-8")
        self.assertEqual(
            backend_buffer_exposure(source, "AsyncReadbackRing"), [],
            "the ring owns its GL buffers; tests reach them through AsyncReadbackRingTestPeer",
        )
        self.assertIn("friend struct Rendering::AsyncReadbackRingTestPeer;", mask_cpp(source))


if __name__ == "__main__":
    unittest.main()
