#!/usr/bin/env python3
"""Tests for the json versus std::string_view comparison lint (MSVC C2666)."""

import contextlib
import importlib.util
import io
from pathlib import Path
import re
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("check_json_string_view_compare",
                                              ROOT / "tools/ci/check_json_string_view_compare.py")
MODULE = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(MODULE)

HEADER = ("#include <nlohmann/json.hpp>\n#include <string_view>\nusing Json = nlohmann::json;\n"
          "inline constexpr std::string_view kSchema = \"a.v1\";\n")


def lines_of(source, known=frozenset()):
    return [finding.line for finding in MODULE.scan_text(HEADER + source, known)]


def body(statement):
    return f"bool f(const Json& doc, const Json* ptr) {{\n    return {statement};\n}}\n"


class FlaggedTests(unittest.TestCase):
    def test_json_at_and_subscript_against_a_constant_are_flagged(self):
        for statement in (
            'doc.at("schema") == kSchema',
            'doc.at("schema") != kSchema',
            'ptr->at("schema") == kSchema',
            'doc["schema"] == kSchema',
            'kSchema == doc.at("schema")',
            'kSchema != doc["schema"]',
            'doc.at("a").at("b") == kSchema',
            'doc.at("schema") == ns::kSchema',
        ):
            with self.subTest(statement=statement):
                self.assertEqual(lines_of(body(statement), {"kSchema"}), [6])

    def test_other_string_view_spellings_are_flagged(self):
        for statement in (
            'doc.at("schema") == std::string_view("x")',
            'doc.at("schema") == std::string_view{"x"}',
            'doc.at("schema") == "x"sv',
        ):
            with self.subTest(statement=statement):
                self.assertEqual(lines_of(body(statement)), [6])

    def test_local_view_parameters_and_json_variables_are_flagged(self):
        source = ('bool f(const Json& doc, std::string_view preset) {\n'
                  '    return doc.at(key) != preset;\n}\n')
        self.assertEqual(lines_of(source), [6])
        source = ('bool f(const Json& doc, std::string_view preset) {\n'
                  '    return doc.at("preset") != preset;\n}\n')
        self.assertEqual(lines_of(source), [6])
        source = ('bool f(const Json& doc, std::string_view preset) {\n'
                  '    const auto& entry = doc.at("entry");\n'
                  '    return entry == preset;\n}\n')
        self.assertEqual(lines_of(source), [7])
        source = ('bool f(const Json& doc, std::string_view preset) {\n'
                  '    return doc == preset;\n}\n')
        self.assertEqual(lines_of(source), [6])

    def test_array_elements_of_string_views_are_flagged(self):
        source = ('constexpr std::array<std::string_view, 2> kNames{"a", "b"};\n'
                  'bool f(const Json& doc, int i) {\n    return doc.at("n") == kNames[i];\n}\n')
        self.assertEqual(lines_of(source), [7])

    def test_elements_of_a_c_array_of_string_views_are_flagged(self):
        source = ('bool f(const Json& doc, int i) {\n'
                  '    constexpr std::string_view kNames[3] = {"a", "b", "c"};\n'
                  '    return doc.at("n") == kNames[i];\n}\n')
        self.assertEqual(lines_of(source), [7])

    def test_findings_inside_a_multi_line_condition_report_the_operator_line(self):
        source = ('void f(const Json& doc) {\n    if (doc.is_object() &&\n'
                  '        doc.at("schema") == kSchema) {\n    }\n}\n')
        self.assertEqual(lines_of(source), [7])
        self.assertEqual(lines_of(body('doc . at ( "schema" )\n        == kSchema')), [7])


class QuietTests(unittest.TestCase):
    def test_the_shared_helper_and_other_operand_types_are_quiet(self):
        for statement in (
            'JsonEquals(doc.at("schema"), kSchema)',
            '!JsonEquals(doc.at("schema"), kSchema)',
            'doc.at("schema") == "text"',
            'doc.at("schema") == std::string("x")',
            'doc.at("schema").get<std::string>() == kSchema',
            'doc.at("schema").get_ref<const std::string&>() == kSchema',
            'doc.at("schema") == Json(kSchema)',
            'doc.at("schema") == Json(std::string(kSchema))',
            'doc.at("count") == 3',
            'doc.at("count").size() == 3',
            'doc.value("schema", "") == kSchema',
            'kSchema == other',
            'kSchema.size() == 5',
            'doc.at("schema") <= kSchema',
            'doc.at("schema") = kSchema',
        ):
            with self.subTest(statement=statement):
                self.assertEqual(lines_of(body(statement), {"kSchema"}), [])

    def test_a_non_json_at_or_a_reused_name_is_quiet(self):
        source = ('bool f(const std::vector<std::string_view>& rows) {\n'
                  '    return rows.at(0) == kSchema;\n}\n')
        self.assertEqual(lines_of(source), [])
        source = ('bool g(std::string_view value) { return value.empty(); }\n'
                  'bool f(const Json& doc, double value) {\n'
                  '    return doc.at("n") == value;\n}\n')
        self.assertEqual(lines_of(source), [])
        source = ('bool g(std::string_view value) { return value.empty(); }\n'
                  'bool f(const Json& doc) {\n'
                  '    for (const auto& [key, value] : table) {\n'
                  '        if (doc.at(key) == value) return true;\n    }\n    return false;\n}\n')
        self.assertEqual(lines_of(source), [])

    def test_comments_and_string_literals_are_ignored(self):
        self.assertEqual(lines_of('// doc.at("schema") == kSchema\n'), [])
        self.assertEqual(lines_of('/* doc.at("schema") == kSchema */\n'), [])
        self.assertEqual(lines_of('const char* s = "doc.at(\\"schema\\") == kSchema";\n'), [])

    def test_the_exempt_marker_on_the_line_or_the_line_above_is_honoured(self):
        marker = MODULE.EXEMPT
        self.assertEqual(lines_of(f'bool f(const Json& doc) {{\n    // {marker}\n'
                                  '    return doc.at("schema") == kSchema;\n}\n'), [])
        self.assertEqual(lines_of(body(f'doc.at("schema") == kSchema // {marker}')), [])


class CommandLineTests(unittest.TestCase):
    def run_main(self, *argv):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            status = MODULE.main(list(argv))
        return status, out.getvalue(), err.getvalue()

    def tree(self, files):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        root = Path(directory.name)
        for name, text in files.items():
            (root / name).parent.mkdir(parents=True, exist_ok=True)
            (root / name).write_text(text, encoding="utf-8")
        return root

    def test_a_constant_declared_in_a_header_is_known_in_other_files(self):
        root = self.tree({
            "src/a.h": "inline constexpr std::string_view kShared = \"x\";\n",
            "src/a.cpp": "using Json = nlohmann::json;\nbool f(const Json& d) {\n"
                         "    return d.at(\"s\") == kShared;\n}\n",
            "test/b.cpp": "using Json = nlohmann::json;\nbool f(const Json& d) {\n"
                          "    return d.at(\"s\") == JsonEquals(d, kShared);\n}\n",
        })
        status, _, err = self.run_main("--root", str(root))
        self.assertEqual(status, 1)
        self.assertIn("src/a.cpp:3:", err)
        self.assertNotIn("test/b.cpp", err)
        self.assertIn("JsonEquals", err)

    def test_a_clean_tree_passes_and_reports_the_count(self):
        root = self.tree({"src/a.cpp": "int main() { return 0; }\n"})
        status, out, _ = self.run_main("--root", str(root))
        self.assertEqual((status, out), (0, "json string_view compare ok: 1 files scanned, 0 findings\n"))

    def test_a_missing_path_is_an_input_error(self):
        root = self.tree({"src/a.cpp": "int x;\n"})
        self.assertEqual(self.run_main("--root", str(root), "nope")[0], 2)


class RegistrationTests(unittest.TestCase):
    def test_the_check_runs_in_the_python_lane_and_ctest(self):
        spec = importlib.util.spec_from_file_location("json_sv_ci_paths", ROOT / "tools/ci/ci_paths.py")
        gate = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(gate)
        self.assertEqual(gate.PYTHON_TESTS.count("tools/ci/test_check_json_string_view_compare.py"), 1)
        self.assertIn("tools/ci/check_json_string_view_compare.py", gate.PYTHON_MODULES)
        self.assertIn(("tools/ci/test_check_json_string_view_compare.py",), gate.python_test_commands(ROOT))
        # A C++-only change skips the Python lane, so CTest must run the scan too.
        cmake = re.sub(r"\s+", " ", (ROOT / "test/CMakeLists.txt").read_text(encoding="utf-8"))
        self.assertIn('add_test(NAME JsonStringViewCompareContract COMMAND "${Python3_EXECUTABLE}" -I -B '
                      "${CMAKE_SOURCE_DIR}/tools/ci/test_check_json_string_view_compare.py)", cmake)


class LiveRepositoryTests(unittest.TestCase):
    def test_the_tree_never_compares_json_with_a_string_view(self):
        findings, scanned = MODULE.scan(ROOT)
        self.assertEqual(findings, [])
        self.assertGreater(scanned, 500)

    def test_the_shared_helper_is_present_and_names_its_scan(self):
        text = (ROOT / "src/luminumbra_common/core/JsonCompare.h").read_text(encoding="utf-8")
        self.assertIn("JsonEquals", text)
        self.assertIn("check_json_string_view_compare.py", text)
        self.assertIn("get_ref<const std::string&>", text)


if __name__ == "__main__":
    unittest.main()
