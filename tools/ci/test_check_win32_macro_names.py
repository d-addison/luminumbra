"""Regressions for the <windows.h> A/W macro-name check."""

import importlib.util
from pathlib import Path
import tempfile
import unittest

HERE = Path(__file__).parent
ROOT = HERE.parents[1]
spec = importlib.util.spec_from_file_location("check_win32_macro_names", HERE / "check_win32_macro_names.py")
check = importlib.util.module_from_spec(spec)
spec.loader.exec_module(check)


class FindingTests(unittest.TestCase):
    def test_member_function_named_like_a_macro_is_refused(self):
        text = "struct Parts {\n    static bool LoadLibrary(const char* path);\n};\n"
        self.assertEqual(check.findings_for_text(text), [(2, "LoadLibrary")])

    def test_qualified_call_is_refused(self):
        self.assertEqual(check.findings_for_text("ok = Parts::LoadLibrary(root);\n"), [(1, "LoadLibrary")])

    def test_explicit_wide_and_narrow_calls_are_allowed(self):
        text = 'h = ::LoadLibraryW(L"a.dll");\nh = ::LoadLibraryA("b.dll");\nLoadLibraryExW(p, nullptr, 0);\n'
        self.assertEqual(check.findings_for_text(text), [])

    def test_comments_and_strings_are_ignored(self):
        text = (
            "// never LoadLibrary'd uninvited\n"
            "/* CreateFile\n   GetObject */\n"
            'const char* s = "LoadLibrary failed";\n'
            'auto r = R"x(SendMessage)x";\n'
            "int n = 1'000; // MessageBox\n"
        )
        self.assertEqual(check.findings_for_text(text), [])

    def test_name_without_call_parenthesis_is_allowed(self):
        text = "FILE_DISPOSITION_INFO disposition{.DeleteFile = TRUE};\n"
        self.assertEqual(check.findings_for_text(text), [])

    def test_call_parenthesis_on_next_line_is_refused(self):
        self.assertEqual(check.findings_for_text("bool ok = CreateFile\n    (path);\n"), [(1, "CreateFile")])

    def test_undef_line_is_allowed(self):
        self.assertEqual(check.findings_for_text("#undef LoadLibrary\n"), [])

    def test_longer_identifiers_are_not_matched(self):
        self.assertEqual(check.findings_for_text("bool LoadLibraryManifest();\nint GetObjectCount();\n"), [])

    def test_scan_reports_relative_path_and_line(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "src").mkdir()
            (root / "src" / "a.h").write_text("void f();\nbool LoadLibrary();\n", encoding="utf-8")
            (root / "vendor").mkdir()
            (root / "vendor" / "b.h").write_text("bool LoadLibrary();\n", encoding="utf-8")
            problems = check.scan(root)
        self.assertEqual(len(problems), 1)
        self.assertTrue(problems[0].startswith("src/a.h:2: 'LoadLibrary'"), problems[0])


class TreeTests(unittest.TestCase):
    def test_first_party_tree_is_clean(self):
        self.assertEqual(check.scan(ROOT), [])


if __name__ == "__main__":
    unittest.main()
