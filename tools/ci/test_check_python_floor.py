"""Deterministic Python floor syntax, API and guard regressions."""
import importlib.util
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

SPEC = importlib.util.spec_from_file_location("python_floor", Path(__file__).with_name("check_python_floor.py"))
floor = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(floor)


class PythonFloorTests(unittest.TestCase):
    def test_explicit_apis_and_aliases_are_refused(self):
        required = {"sys.flags.safe_path", "tomllib", "ExceptionGroup", "typing.Self",
                    "datetime.UTC", "hashlib.file_digest", "asyncio.TaskGroup",
                    "enum.StrEnum", "contextlib.chdir"}
        self.assertTrue(required <= floor.APIS.keys())
        for api in floor.APIS:
            module, _, member = api.partition(".")
            source = f"import {module}\n{api}\n" if member else f"import {api}\n"
            with self.subTest(api=api):
                self.assertTrue(floor.findings(source))
        for source in ("import sys as s\ns.flags.safe_path\n",
                       "from typing import Self as S\nvalue: S\n",
                       "from asyncio import TaskGroup\nTaskGroup()\n",
                       "ExceptionGroup('errors', [])\n"):
            self.assertTrue(floor.findings(source), source)

    def test_guards_are_specific_and_only_protect_their_body(self):
        guards = (
            "sys.version_info >= (3, 11)",
            "sys.version_info[:2] > (3, 10)",
            "(3, 11) <= sys.version_info",
            "hasattr(sys.flags, 'safe_path')",
            "getattr(sys.flags, 'safe_path', False)",
        )
        for guard in guards:
            with self.subTest(guard=guard):
                self.assertEqual(floor.findings(f"import sys\nif {guard}:\n    sys.flags.safe_path\n"), [])
                self.assertTrue(floor.findings(f"import sys\nif {guard}:\n    pass\nsys.flags.safe_path\n"))
                self.assertTrue(floor.findings(f"import sys\nif {guard}:\n    pass\nelse:\n    sys.flags.safe_path\n"))
        for guard in ("hasattr(sys, 'other')", "sys.version_info >= (3, 9)",
                      "hasattr(sys.flags, 'safe_path') or unknown", "unknown"):
            self.assertTrue(floor.findings(f"import sys\nif {guard}:\n    sys.flags.safe_path\n"))
        self.assertEqual(floor.findings("import sys\nif sys.version_info < (3, 11):\n    pass\nelse:\n    sys.flags.safe_path\n"), [])
        self.assertEqual(floor.findings("import sys\ngetattr(sys.flags, 'safe_path', False)\n"), [])
        self.assertTrue(floor.findings("import sys\ngetattr(sys.flags, 'safe_path')\n"))

    def test_exception_guards_only_cover_the_try_body(self):
        for exception in ("AttributeError", "(ImportError, AttributeError)"):
            self.assertEqual(floor.findings(f"import sys\ntry:\n    sys.flags.safe_path\nexcept {exception}:\n    pass\n"), [])
        self.assertEqual(floor.findings("try:\n    import tomllib\nexcept ImportError:\n    pass\n"), [])
        for source in ("try:\n    import tomllib\nexcept ValueError:\n    pass\n",
                       "import sys\ntry:\n    pass\nexcept AttributeError:\n    sys.flags.safe_path\n",
                       "import sys\ntry:\n    pass\nexcept AttributeError:\n    pass\nelse:\n    sys.flags.safe_path\n"):
            self.assertTrue(floor.findings(source))

    def test_unittest_skip_guards(self):
        for decorator in ("unittest.skipUnless(hasattr(sys.flags, 'safe_path'), 'requires API')",
                          "unittest.skipIf(sys.version_info < (3, 11), 'requires API')"):
            source = f"import sys, unittest\n@{decorator}\ndef test_feature():\n    return sys.flags.safe_path\n"
            self.assertEqual(floor.findings(source), [])
            self.assertTrue(floor.findings(source + "sys.flags.safe_path\n"))
        self.assertTrue(floor.findings("import sys, unittest\n@unittest.skipIf(False, '')\ndef test_feature():\n    return sys.flags.safe_path\n"))

    def test_guards_do_not_protect_deferred_execution_or_class_initialization(self):
        for source in (
                "import sys\ntry:\n    def later():\n        return sys.flags.safe_path\nexcept AttributeError:\n    pass\nlater()\n",
                "import sys, unittest\n@unittest.skipUnless(hasattr(sys.flags, 'safe_path'), '')\n"
                "class TestFeature(unittest.TestCase):\n    value = sys.flags.safe_path\n",
                "import sys, unittest\n@unittest.skipUnless(hasattr(sys.flags, 'safe_path'), '')\n"
                "class TestFeature(unittest.TestCase):\n    def test_feature(self, value=sys.flags.safe_path):\n        pass\n"):
            self.assertTrue(floor.findings(source), source)
        self.assertEqual(floor.findings(
            "import sys, unittest\n@unittest.skipUnless(hasattr(sys.flags, 'safe_path'), '')\n"
            "class TestFeature(unittest.TestCase):\n    def test_feature(self):\n        return sys.flags.safe_path\n"), [])

    def test_imports_in_other_scopes_cannot_hide_or_rebind_apis(self):
        for source in (
                "import sys as s\ndef helper():\n    import unrelated as s\ns.flags.safe_path\n",
                "from typing import Self as S\ndef helper():\n    from unrelated import S\nvalue: S\n"):
            self.assertTrue(floor.findings(source), source)
        self.assertEqual(floor.findings("import sys\ndef helper():\n    import unrelated as sys\n"
                                        "    return sys.flags.safe_path\n"), [])

    def test_builtin_absence_and_guarded_module_fallback(self):
        self.assertTrue(floor.findings("try:\n    ExceptionGroup('x', [])\nexcept AttributeError:\n    pass\n"))
        self.assertTrue(floor.findings("import builtins\nbuiltins.ExceptionGroup('x', [])\n"))
        for expression in ("builtins.ExceptionGroup", "getattr(builtins, 'ExceptionGroup')"):
            with self.subTest(expression=expression):
                self.assertEqual(floor.findings("import builtins\ntry:\n    " + expression +
                                                "\nexcept AttributeError:\n    pass\n"), [])
                self.assertTrue(floor.findings("import builtins\ntry:\n    " + expression +
                                               "\nexcept NameError:\n    pass\n"))
        self.assertEqual(floor.findings("try:\n    ExceptionGroup('x', [])\nexcept NameError:\n    pass\n"), [])
        self.assertEqual(floor.findings("import builtins\nif hasattr(builtins, 'ExceptionGroup'):\n"
                                        "    ExceptionGroup('x', [])\n"), [])
        self.assertEqual(floor.findings("try:\n    import tomllib\nexcept ImportError:\n"
                                        "    import fallback_toml as tomllib\ntomllib.loads('')\n"), [])

    def test_floor_configuration_and_cli_refuse_invalid_inputs(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "cmake").mkdir()
            path = root / "cmake/jolt_startup.cmake"
            for text in ("", "find_package(Python3 3.10 REQUIRED)\n" * 2):
                path.write_text(text, encoding="utf-8")
                with self.assertRaisesRegex(ValueError, "expected one Python floor"):
                    floor.python_floor(root)
            path.write_text("find_package(Python3 3.10 REQUIRED)\n", encoding="utf-8")
            self.assertEqual(floor.python_floor(root), (3, 10))
            fixture = root / "fixture.py"
            for payload in (None, b"\xff", b"if partial:"):
                if payload is not None:
                    fixture.write_bytes(payload)
                result = subprocess.run([sys.executable, "-I", "-B", str(Path(floor.__file__)), str(fixture)],
                                        capture_output=True, text=True, encoding="utf-8", check=False)
                self.assertEqual(result.returncode, 1)
                self.assertIn("Python floor", result.stdout + result.stderr)

    def test_version_guard_must_exclude_every_floor_patch(self):
        for guard in ("sys.version_info > (3, 10, 1)",
                      "sys.version_info == (3, 10, 5, 'final', 0)",
                      "sys.version_info[2] == 12", "sys.version_info >= [3, 11]"):
            with self.subTest(guard=guard):
                self.assertTrue(floor.findings(f"import sys\nif {guard}:\n    sys.flags.safe_path\n"))
        self.assertEqual(floor.findings("import sys\nif sys.version_info >= (3, 11, 0):\n"
                                        "    sys.flags.safe_path\n"), [])

    def test_deferred_expression_errors_escape_an_enclosing_try(self):
        for expression in ("lambda: sys.flags.safe_path", "(sys.flags.safe_path for item in [1])"):
            with self.subTest(expression=expression):
                self.assertTrue(floor.findings("import sys\ntry:\n    later = " + expression +
                                               "\nexcept AttributeError:\n    pass\n"))
        self.assertEqual(floor.findings("import sys\ntry:\n    later = (item for item in sys.flags.safe_path)\n"
                                        "except AttributeError:\n    pass\n"), [])

    def test_syntax_is_parsed_at_floor_even_inside_a_guard(self):
        for source in ("try:\n    pass\nexcept* ValueError:\n    pass\n",
                       "type Alias = int\n"):
            self.assertTrue(floor.findings(source))
        self.assertEqual(floor.findings("match value:\n    case 1: pass\n"), [])

    def test_local_names_strings_and_comments_are_quiet(self):
        self.assertEqual(floor.findings("# sys.flags.safe_path\ntext = 'typing.Self'\n"
                                        "def file_digest(): pass\nfile_digest()\n"), [])

    def test_repository_and_floor_source_of_truth(self):
        self.assertEqual(floor.python_floor(), (3, 10))
        self.assertEqual(floor.scan(floor.ROOT), [])
        result = subprocess.run([sys.executable, "-I", "-B", str(Path(floor.__file__)), "--print-floor"],
                                capture_output=True, text=True, encoding="utf-8", check=False)
        self.assertEqual((result.returncode, result.stdout.strip()), (0, "3.10"))

    def test_cli_refuses_unguarded_read_and_accepts_getattr(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "fixture.py"
            for source, expected in (("import sys\nsys.flags.safe_path\n", 1),
                                     ("import sys\ngetattr(sys.flags, 'safe_path', False)\n", 0)):
                path.write_text(source, encoding="utf-8")
                result = subprocess.run([sys.executable, "-I", "-B", str(Path(floor.__file__)), str(path)],
                                        capture_output=True, text=True, encoding="utf-8", check=False)
                self.assertEqual(result.returncode, expected, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
