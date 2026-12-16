"""Exercise the literal-size array gate on a small source tree."""
from contextlib import redirect_stderr, redirect_stdout
import io
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_literal_arrays as gate


class LiteralArrays(unittest.TestCase):
    def setUp(self):
        workspace = tempfile.TemporaryDirectory()
        self.addCleanup(workspace.cleanup)
        self.root = Path(workspace.name)
        self.write(gate.BASELINE, "")
        # The fixtures stay short; the default table threshold has its own test.
        threshold = patch.object(gate, "MIN_ENTRIES", 1)
        threshold.start()
        self.addCleanup(threshold.stop)

    def write(self, name, text):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")

    def check(self, expected, *args):
        output = io.StringIO()
        with redirect_stdout(output), redirect_stderr(output):
            code = gate.main(["--root", str(self.root), *args])
        self.assertEqual(code, expected, output.getvalue())
        return output.getvalue()

    def test_early_scan_header_template(self):
        self.write("src/core/Version.h.in", r'''
            inline constexpr std::array<std::string_view, 3> options = {
                "--one", /* "} ," */ "--two,three", R"tag("},")tag",
            };
        ''')
        red = self.check(1)
        self.assertIn("src/core/Version.h.in options", red)
        self.assertIn("std::to_array", red)

    def test_direct_initialization_and_nested_commas(self):
        self.write("include/Options.hpp", '''
            std::array<std::pair<int, int>, 2U> pairs{{
                {call(1, 2), 3}, {4, 5},
            }};
            std::array<int, 2> values{make<int, long>(1, 2), [x, y] { return x + y; }()};
        ''')
        self.write("test/input.cpp", "std::array<char, 0x2> chars = {',', '}'};")
        red = self.check(1)
        for entry in ("include/Options.hpp pairs", "include/Options.hpp values", "test/input.cpp chars"):
            self.assertIn(entry, red)

    def test_shared_type_and_generated_header(self):
        self.write("include/Scene.h", "std::array<double, 2> offset{0, 0}, scale{1, 1};")
        self.write("src/Lut.gen.h", "std::array<int, 2> lookup{4, 5};")
        self.write(gate.BASELINE, "include/Scene.h offset\ninclude/Scene.h scale\n")
        self.assertEqual(self.check(0), "")

    def test_deduced_symbolic_partial_and_empty_arrays_are_quiet(self):
        self.write("src/Options.cpp", r'''
            auto options = std::to_array<int>({1, 2});
            std::array<int, kCount> symbolic{1, 2};
            std::array<int, 1 + 1> expression{1, 2};
            std::array<int, 4> partial{1, 2};
            std::array<int, 4> a{};
            std::array<int, 0> empty = {/* reserved */};
            // std::array<int, 1> comment{1};
            auto text = R"(std::array<int, 1> example{1};)";
        ''')
        for directory in ("vendor", "src/vendor", "test/generated", "include/build", "other"):
            self.write(directory + "/Ignore.h", "std::array<int, 1> ignored{1};")
        self.assertEqual(self.check(0), "")

    def test_same_name_in_two_scopes_and_stale_entry(self):
        one = "namespace a { std::array<int, 1> x{1}; }\n"
        self.write("test/T.cc", one)
        self.write(gate.BASELINE, "test/T.cc x\n")
        self.assertEqual(self.check(0), "")
        self.write("test/T.cc", one + "namespace b { std::array<int, 1> x{2}; }")
        self.assertIn("std::to_array", self.check(1))
        self.write("test/T.cc", "auto x = std::to_array({1});")
        self.assertIn("lower " + gate.BASELINE, self.check(1))
        self.write(gate.BASELINE, "")
        self.assertEqual(self.check(0), "")

    def test_two_additions_with_the_same_size_bump_break_the_old_allowance(self):
        self.write(gate.BASELINE, "src/Scan.h.in options\n")
        for new_flag in ('"--a"', '"--b"'):
            self.write("src/Scan.h.in", 'std::array<std::string_view, 2> options = {"--old", ' + new_flag + '};')
            self.assertEqual(self.check(0), "")
        flags = '{"--old", "--a", "--b"}'
        self.write("src/Scan.h.in", "std::array<std::string_view, 2> options = " + flags + ";")
        self.assertIn("size mismatch", self.check(1))
        self.write("src/Scan.h.in", "auto options = std::to_array<std::string_view>(" + flags + ");")
        self.write(gate.BASELINE, "")
        self.assertEqual(self.check(0), "")

    def test_default_threshold_skips_short_values_and_keeps_tables(self):
        self.write("src/Values.cpp", "std::array<float, 3> colour{1, 0, 0};\n"
                   "std::array<int, 8> table{1, 2, 3, 4, 5, 6, 7, 8};\n")
        with patch.object(gate, "MIN_ENTRIES", 8):
            red = self.check(1)
        self.assertIn("src/Values.cpp table", red)
        self.assertNotIn("colour", red)

    def test_swapping_a_baseline_entry_for_a_new_name_is_refused(self):
        self.write("test/T.cc", "std::array<int, 1> added{1};")
        self.write(gate.BASELINE, "test/T.cc added\n")
        with patch.object(gate.subprocess, "check_output", return_value="test/T.cc old\n"):
            self.assertIn("baseline increase", self.check(1, "--base-ref", "base"))


if __name__ == "__main__":
    unittest.main()
