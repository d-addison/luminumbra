#!/usr/bin/env python3
"""Tests for the Python floor check (#1968)."""

import contextlib
import functools
import importlib.util
import io
from pathlib import Path
import subprocess
import sys
import tempfile
import textwrap
import unittest

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("check_python_floor", ROOT / "tools/ci/check_python_floor.py")
assert SPEC is not None and SPEC.loader is not None
MODULE = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(MODULE)

FLOOR = (3, 10)

# The test as it first appeared in the #1865 review: sys.flags.safe_path exists
# only on Python 3.11+, so this fails on a supported 3.10 interpreter.
PRE_FIX_1865 = """
import sys
import unittest


class LauncherTests(unittest.TestCase):
    def test_break_launcher_preserves_safe_path(self):
        self.assertTrue(sys.flags.safe_path)
"""

# The accepted fix from the same review.
POST_FIX_1865 = """
import sys
import unittest


class LauncherTests(unittest.TestCase):
    @unittest.skipUnless(hasattr(sys.flags, "safe_path"), "sys.flags.safe_path needs Python 3.11")
    def test_break_launcher_preserves_safe_path(self):
        self.assertTrue(sys.flags.safe_path)
"""


def scan(source, floor=FLOOR):
    return MODULE.scan_source(textwrap.dedent(source), floor, "case.py")


@functools.cache
def scan_tree():
    """Scan the repository once: it parses about 700 files, and two tests read the result."""
    return MODULE.scan(ROOT)


class FloorSourceTests(unittest.TestCase):
    def test_floor_is_read_from_the_development_doc(self):
        self.assertEqual(MODULE.read_floor(ROOT), (3, 10))
        text = (ROOT / "docs/development.md").read_text(encoding="utf-8")
        self.assertIn("Python 3.10 or newer", text)

    def test_unreadable_floor_is_an_error(self):
        with tempfile.TemporaryDirectory() as directory:
            (Path(directory) / "docs").mkdir()
            (Path(directory) / "docs/development.md").write_text("No version here.\n", encoding="utf-8")
            with self.assertRaises(ValueError):
                MODULE.read_floor(Path(directory))

    def test_a_higher_floor_retires_the_entries_it_covers(self):
        self.assertEqual(scan(PRE_FIX_1865, (3, 11)), [])
        self.assertEqual(scan("import itertools\nitertools.batched\n", (3, 12)), [])
        self.assertEqual(len(scan("import itertools\nitertools.batched\n", (3, 11))), 1)


class TableTests(unittest.TestCase):
    def test_table_entries_are_well_formed_and_above_the_floor(self):
        required = ("sys.flags.safe_path", "tomllib", "asyncio.TaskGroup", "asyncio.timeout",
                    "typing.Self", "typing.LiteralString", "typing.Never", "typing.assert_never",
                    "typing.reveal_type", "enum.StrEnum", "datetime.UTC", "contextlib.chdir",
                    "hashlib.file_digest", "operator.call", "math.exp2", "math.cbrt",
                    "wsgiref.types", "itertools.batched", "typing.override",
                    "os.process_cpu_count", "copy.replace")
        for name in required:
            self.assertIn(name, MODULE.API)
        for name, version in MODULE.API.items():
            with self.subTest(name=name):
                self.assertRegex(name, r"^[A-Za-z_][A-Za-z_0-9]*(\.[A-Za-z_][A-Za-z_0-9]*)*$")
                self.assertEqual(len(version), 2)
                self.assertEqual(version[0], 3)
                self.assertGreater(version, FLOOR)
        for name, version in MODULE.BUILTINS.items():
            self.assertGreater(version, FLOOR, name)
        for name, (version, kind) in MODULE.METHODS.items():
            self.assertGreater(version, FLOOR, name)
            self.assertIn(kind, ("any", "self", "path"))

    def test_every_table_entry_is_found_as_an_attribute_and_as_an_import(self):
        for name in MODULE.API:
            root = name.split(".")[0]
            with self.subTest(name=name, form="attribute"):
                findings = scan(f"import {name.rsplit('.', 1)[0] if '.' in name else name}\n{name}\n")
                self.assertGreaterEqual(len(findings), 1, findings)
                self.assertIn(f"`{name}`", findings[-1])
            if "." in name:
                parent, leaf = name.rsplit(".", 1)
                with self.subTest(name=name, form="from-import"):
                    findings = scan(f"from {parent} import {leaf}\n")
                    self.assertEqual(len(findings), 1, findings)
                    self.assertIn(f"`{name}`", findings[0])
            del root

    def test_aliases_are_resolved(self):
        for source in ("import sys as s\ns.flags.safe_path\n",
                       "import datetime as dt\ndt.UTC\n",
                       "from enum import StrEnum as E\n",
                       "import typing as t\nt.Self\n"):
            with self.subTest(source=source):
                self.assertEqual(len(scan(source)), 1)

    def test_names_that_only_look_alike_are_quiet(self):
        for source in ("from datetime import datetime\ndatetime.UTC_OFFSET\n",
                       "import os\nos.walk('.')\n",
                       "import sys\nsys.flags.optimize\n",
                       "import typing\ntyping.TypeAlias\n",
                       "import itertools\nitertools.pairwise([1, 2])\n",
                       "class Self: pass\nSelf\n",
                       "x = {}\nx.walk\n",
                       "import sys\ngetattr(sys.flags, 'safe_path', False)\n"):
            with self.subTest(source=source):
                self.assertEqual(scan(source), [])

    def test_builtin_exception_groups(self):
        self.assertEqual(len(scan("raise ExceptionGroup('x', [ValueError()])\n")), 1)
        self.assertEqual(len(scan("try:\n    pass\nexcept BaseExceptionGroup:\n    pass\n")), 1)
        # A file that defines the name itself is not using the builtin.
        self.assertEqual(scan("class ExceptionGroup(Exception):\n    pass\nraise ExceptionGroup()\n"), [])
        self.assertEqual(scan("from exceptiongroup import ExceptionGroup\nExceptionGroup\n"), [])


class IssueFixtureTests(unittest.TestCase):
    def test_pre_fix_1865_text_is_flagged(self):
        findings = scan(PRE_FIX_1865)
        self.assertEqual(len(findings), 1, findings)
        self.assertIn("case.py:8:", findings[0])
        self.assertIn("`sys.flags.safe_path` needs Python 3.11+", findings[0])

    def test_post_fix_1865_text_is_quiet(self):
        self.assertEqual(scan(POST_FIX_1865), [])


class MethodTests(unittest.TestCase):
    def test_unittest_context_helpers_on_self(self):
        for method in ("enterContext", "enterClassContext", "enterAsyncContext"):
            with self.subTest(method=method):
                self.assertEqual(len(scan(f"class T:\n    def f(self):\n        self.{method}(x)\n")), 1)
        self.assertEqual(scan("def f(pool):\n    pool.enterContext(x)\n"), [])

    def test_add_note_on_any_receiver(self):
        self.assertEqual(len(scan("def f(error):\n    error.add_note('x')\n")), 1)

    def test_path_methods_need_a_visibly_pathlib_receiver(self):
        flagged = (
            "from pathlib import Path\nPath('.').walk()\n",
            "import pathlib\npathlib.Path.cwd().walk()\n",
            "from pathlib import Path\nROOT = Path(__file__).resolve().parents[1]\nROOT.walk()\n",
            "from pathlib import Path\nROOT = Path('.')\n(ROOT / 'a').walk()\n",
            "from pathlib import Path\ndef f(p: Path):\n    return p.is_junction()\n",
            "from pathlib import Path\nbase = Path('.')\nchild = base / 'x'\nchild.walk()\n",
            "from pathlib import Path\nPath('.').full_match('*')\n",
        )
        for source in flagged:
            with self.subTest(source=source):
                self.assertEqual(len(scan(source)), 1)
        quiet = (
            "import os\nos.walk('.')\n",
            "import ast\nast.walk(tree)\n",
            "def f(tree):\n    return tree.walk()\n",
            "from pathlib import Path\nPath('.').iterdir()\n",
        )
        for source in quiet:
            with self.subTest(source=source):
                self.assertEqual(scan(source), [])


# The child launch from the command cancellation test before the 3.10 floor job
# caught it: on 3.10 str(signal.SIGTERM) is "Signals.SIGTERM", which the child's
# int(sys.argv[4]) refuses, so every subtest failed before printing "ready".
PRE_FIX_SIGNAL_ARGV = """
import signal
import subprocess
import sys


def launch(script, root, mode):
    for signum in (signal.SIGTERM, signal.SIGINT):
        subprocess.Popen([sys.executable, str(script), str(root), mode, str(signum)])
"""

POST_FIX_SIGNAL_ARGV = PRE_FIX_SIGNAL_ARGV.replace("str(signum)", "str(int(signum))")


class SignalEnumStringTests(unittest.TestCase):
    def test_pre_fix_signal_argv_is_flagged(self):
        findings = scan(PRE_FIX_SIGNAL_ARGV)
        self.assertEqual(len(findings), 1, findings)
        self.assertIn("case.py:9:", findings[0])
        self.assertIn("signal enum member", findings[0])
        self.assertIn("int(signum)", findings[0])

    def test_post_fix_signal_argv_is_quiet(self):
        self.assertEqual(scan(POST_FIX_SIGNAL_ARGV), [])

    def test_visible_signal_members_in_string_conversions(self):
        flagged = (
            "import signal\nstr(signal.SIGTERM)\n",
            "import signal as s\nstr(s.SIGINT)\n",
            "from signal import SIGTERM\nstr(SIGTERM)\n",
            "import signal\nstr(signal.SIG_DFL)\n",
            "import signal\nsig = signal.SIGTERM\nstr(sig)\n",
            "import signal\nfirst = signal.SIGTERM\nsecond = first\nstr(second)\n",
            "import signal\nfor sig in [signal.SIGTERM, signal.SIGHUP]:\n    str(sig)\n",
            "import signal\n[str(s) for s in (signal.SIGTERM, signal.SIGINT)]\n",
            "import signal\nf'{signal.SIGTERM!s}'\n",
            "import signal\n'{!s}'.format(signal.SIGTERM)\n",
            "import signal\n'%s' % signal.SIGTERM\n",
            "import signal\n'%s %s' % ('x', signal.SIGTERM)\n",
        )
        for source in flagged:
            with self.subTest(source=source):
                self.assertEqual(len(scan(source)), 1, scan(source))

    def test_numeric_and_named_forms_and_unknown_values_are_quiet(self):
        quiet = (
            "import signal\nstr(int(signal.SIGTERM))\n",
            "import signal\nstr(signal.SIGTERM.value)\n",
            "import signal\nstr(signal.SIGTERM.name)\n",
            # format() already uses the integer on 3.10.
            "import signal\nf'{signal.SIGTERM}'\n",
            "import signal\n'{}'.format(signal.SIGTERM)\n",
            "import signal\n'%d' % signal.SIGTERM\n",
            "import signal\nf'{signal.SIGTERM!r}'\n",
            # Not visibly a member: no data flow beyond literal bindings.
            "def f(signum):\n    return str(signum)\n",
            "import signal\nfor sig in (signal.SIGTERM, 9):\n    str(sig)\n",
            "import signal\nstr(signal.Signals)\n",
            "import signal\nstr(signal.signal)\n",
            "SIGTERM = 15\nstr(SIGTERM)\n",
        )
        for source in quiet:
            with self.subTest(source=source):
                self.assertEqual(scan(source), [])

    def test_version_guard_quiets_and_a_higher_floor_retires_the_rule(self):
        guarded = "import signal, sys\nif sys.version_info >= (3, 11):\n    str(signal.SIGTERM)\n"
        self.assertEqual(scan(guarded), [])
        self.assertEqual(scan(PRE_FIX_SIGNAL_ARGV, (3, 11)), [])

class SyntaxTests(unittest.TestCase):
    def test_syntax_newer_than_the_floor_is_flagged_and_cannot_be_guarded(self):
        cases = {
            "except*": "try:\n    pass\nexcept* ValueError:\n    pass\n",
            "type alias": "type Pair = tuple[int, int]\n",
            "generic def": "def first[T](items: list[T]) -> T:\n    return items[0]\n",
            "generic class": "class Box[T]:\n    pass\n",
            "subscript unpack": "Shape = tuple[*Ts]\n",
            "annotation unpack": "def f(*args: *Ts):\n    pass\n",
        }
        for name, source in cases.items():
            with self.subTest(name=name):
                self.assertEqual(len(scan(source)), 1, scan(source))
                guarded = "import sys\nif sys.version_info >= (3, 12):\n" + textwrap.indent(source, "    ")
                self.assertEqual(len(scan(guarded)), 1, scan(guarded))

    def test_syntax_findings_are_per_construct_and_name_the_construct(self):
        findings = scan("type A = int\ntype B = str\n")
        if sys.version_info >= (3, 12):
            self.assertEqual(len(findings), 2)
            self.assertIn("type X = ...", findings[0])
        else:
            # Older parsers reject the module outright: one finding for the whole file.
            self.assertEqual(len(findings), 1, findings)
            self.assertIn("does not parse", findings[0])

    def test_unparseable_text_is_a_finding(self):
        findings = scan("def (:\n")
        self.assertEqual(len(findings), 1)
        self.assertIn("does not parse", findings[0])


class GuardFormTests(unittest.TestCase):
    """Per guard form: a bare use is a finding, the guarded use is quiet."""

    def assert_pair(self, bare, guarded):
        with self.subTest(form="bare"):
            self.assertEqual(len(scan(bare)), 1, scan(bare))
        with self.subTest(form="guarded"):
            self.assertEqual(scan(guarded), [])

    def test_version_info_if(self):
        self.assert_pair("import sys\nx = sys.flags.safe_path\n",
                         "import sys\nif sys.version_info >= (3, 11):\n    x = sys.flags.safe_path\n")

    def test_version_info_if_needs_a_high_enough_version(self):
        findings = scan("import itertools, sys\nif sys.version_info >= (3, 11):\n    itertools.batched\n")
        self.assertEqual(len(findings), 1)
        self.assertEqual(scan("import itertools, sys\nif sys.version_info >= (3, 12):\n    itertools.batched\n"), [])
        self.assertEqual(scan("import itertools, sys\nif sys.version_info >= (3, 13, 1):\n    itertools.batched\n"), [])

    def test_version_info_else_branch_of_less_than(self):
        self.assert_pair("import sys\nx = sys.flags.safe_path\n",
                         "import sys\nif sys.version_info < (3, 11):\n    x = None\nelse:\n    x = sys.flags.safe_path\n")

    def test_version_info_wrong_branch_is_still_a_finding(self):
        source = "import sys\nif sys.version_info < (3, 11):\n    x = sys.flags.safe_path\n"
        self.assertEqual(len(scan(source)), 1)
        source = "import sys\nif sys.version_info >= (3, 11):\n    pass\nelse:\n    x = sys.flags.safe_path\n"
        self.assertEqual(len(scan(source)), 1)

    def test_version_info_slice_and_hexversion_and_combinations(self):
        for test in ("sys.version_info[:2] >= (3, 11)", "sys.hexversion >= 0x030B0000",
                     "sys.version_info >= (3, 11) and ok", "ok and sys.version_info >= (3, 11)",
                     "not sys.version_info < (3, 11)"):
            with self.subTest(test=test):
                self.assertEqual(scan(f"import sys\nok = True\nif {test}:\n    sys.flags.safe_path\n"), [])
        for test in ("sys.version_info >= (3, 11) or ok", "sys.version_info > (3, 10)",
                     "sys.version_info >= (3,)", "sys.version_info[0] >= 3"):
            with self.subTest(test=test):
                self.assertEqual(len(scan(f"import sys\nok = True\nif {test}:\n    sys.flags.safe_path\n")), 1)

    def test_conditional_expression_and_boolean_chain(self):
        self.assertEqual(scan("import sys\nx = sys.flags.safe_path if sys.version_info >= (3, 11) else None\n"), [])
        self.assertEqual(scan("import sys\nx = sys.version_info >= (3, 11) and sys.flags.safe_path\n"), [])
        self.assertEqual(len(scan("import sys\nx = sys.flags.safe_path if sys.version_info < (3, 11) else None\n")), 1)

    def test_early_exit_guards_the_rest_of_the_block(self):
        self.assert_pair("import sys\nx = sys.flags.safe_path\n",
                         "import sys\nif sys.version_info < (3, 11):\n    sys.exit('needs 3.11')\n"
                         "x = sys.flags.safe_path\n")
        self.assertEqual(scan("import sys\ndef f():\n    if sys.version_info < (3, 11):\n        return None\n"
                              "    return sys.flags.safe_path\n"), [])
        self.assertEqual(scan("import sys\nclass T:\n    def f(self):\n        if not hasattr(sys.flags, 'safe_path'):\n"
                              "            self.skipTest('no safe_path')\n        return sys.flags.safe_path\n"), [])
        # The exit only guards its own block, and only when the body really leaves.
        self.assertEqual(len(scan("import sys\ndef f():\n    if sys.version_info < (3, 11):\n        print('old')\n"
                                  "    return sys.flags.safe_path\n")), 1)
        self.assertEqual(len(scan("import sys\ndef f():\n    if sys.version_info < (3, 11):\n        return None\n"
                                  "def g():\n    return sys.flags.safe_path\n")), 1)

    def test_try_except_import_error(self):
        self.assert_pair("import tomllib\n",
                         "try:\n    import tomllib\nexcept ImportError:\n    tomllib = None\n")
        for name in ("ModuleNotFoundError", "(ValueError, ImportError)"):
            with self.subTest(handler=name):
                self.assertEqual(scan(f"try:\n    import tomllib\nexcept {name}:\n    tomllib = None\n"), [])
        self.assertEqual(scan("import sys\ntry:\n    x = sys.flags.safe_path\nexcept AttributeError:\n    x = False\n"), [])
        self.assertEqual(scan("try:\n    raise ExceptionGroup('x', [])\nexcept NameError:\n    pass\n"), [])

    def test_try_handler_must_catch_the_failure_of_the_guarded_lookup(self):
        # A missing attribute raises AttributeError, a missing module ModuleNotFoundError, a missing name in an
        # existing module ImportError and a missing builtin NameError; any other listed handler is no guard.
        self.assertEqual(len(scan("import sys\ntry:\n    x = sys.flags.safe_path\nexcept ImportError:\n"
                                  "    x = False\n")), 1)
        self.assertEqual(len(scan("try:\n    import tomllib\nexcept AttributeError:\n    tomllib = None\n")), 1)
        self.assertEqual(len(scan("try:\n    from math import cbrt\nexcept ModuleNotFoundError:\n    pass\n")), 1)
        self.assertEqual(scan("try:\n    from math import cbrt\nexcept ImportError:\n    pass\n"), [])
        self.assertEqual(len(scan("try:\n    raise ExceptionGroup('x', [])\nexcept AttributeError:\n    pass\n")), 1)
        self.assertEqual(scan("import sys\ntry:\n    x = sys.flags.safe_path\nexcept (ImportError, AttributeError):\n"
                              "    x = False\n"), [])

    def test_try_guard_needs_a_matching_handler_and_covers_only_the_body(self):
        self.assertEqual(len(scan("try:\n    import tomllib\nexcept ValueError:\n    pass\n")), 1)
        self.assertEqual(len(scan("try:\n    import tomllib\nexcept:\n    pass\n")), 1)
        self.assertEqual(len(scan("try:\n    pass\nexcept ImportError:\n    import tomllib\n")), 1)

    def test_hasattr_guard_on_the_same_attribute(self):
        self.assert_pair("import sys\nx = sys.flags.safe_path\n",
                         "import sys\nif hasattr(sys.flags, 'safe_path'):\n    x = sys.flags.safe_path\n")
        self.assertEqual(scan("import math\nx = math.cbrt(8) if hasattr(math, 'cbrt') else 2.0\n"), [])
        self.assertEqual(scan("import math\nx = hasattr(math, 'cbrt') and math.cbrt(8)\n"), [])
        self.assertEqual(scan("import math\nif hasattr(math, 'cbrt'):\n    from math import cbrt\n"), [])

    def test_hasattr_guard_for_a_different_attribute_or_base_is_a_finding(self):
        self.assertEqual(len(scan("import math\nif hasattr(math, 'exp2'):\n    math.cbrt\n")), 1)
        self.assertEqual(len(scan("import math, sys\nif hasattr(sys, 'cbrt'):\n    math.cbrt\n")), 1)

    def test_skip_decorators_on_functions_and_classes(self):
        self.assert_pair("import sys, unittest\nclass T(unittest.TestCase):\n    def test_a(self):\n"
                         "        sys.flags.safe_path\n",
                         "import sys, unittest\nclass T(unittest.TestCase):\n"
                         "    @unittest.skipUnless(sys.version_info >= (3, 11), 'x')\n    def test_a(self):\n"
                         "        sys.flags.safe_path\n")
        for decorator in ("unittest.skipUnless(hasattr(sys.flags, 'safe_path'), 'x')",
                          "unittest.skipIf(sys.version_info < (3, 11), 'x')",
                          "unittest.skipIf(not hasattr(sys.flags, 'safe_path'), 'x')",
                          "pytest.mark.skipif(sys.version_info < (3, 11), reason='x')"):
            with self.subTest(decorator=decorator):
                source = (f"import sys, unittest\n@{decorator}\nclass T(unittest.TestCase):\n"
                          "    def test_a(self):\n        sys.flags.safe_path\n")
                self.assertEqual(scan(source), [])

    def test_skip_decorator_with_the_wrong_polarity_is_a_finding(self):
        for decorator in ("unittest.skipIf(sys.version_info >= (3, 11), 'x')",
                          "unittest.skipUnless(sys.version_info < (3, 11), 'x')",
                          "unittest.skip('x')"):
            with self.subTest(decorator=decorator):
                source = f"import sys, unittest\n@{decorator}\ndef test_a():\n    sys.flags.safe_path\n"
                self.assertEqual(len(scan(source)), 1)

    def test_type_checking_block_exempts_imports(self):
        self.assert_pair("from typing import Self\n",
                         "from typing import TYPE_CHECKING\nif TYPE_CHECKING:\n    from typing import Self\n")
        self.assertEqual(scan("import typing\nif typing.TYPE_CHECKING:\n    from typing import Self\n"), [])
        # Runtime use outside the block is not exempted by the block.
        self.assertEqual(len(scan("import typing\nif typing.TYPE_CHECKING:\n    pass\nx = typing.Self\n")), 1)

    def test_future_annotations_exempt_annotations_only(self):
        header = "from __future__ import annotations\nimport typing\n"
        self.assertEqual(scan(header + "def f(self) -> typing.Self:\n    return self\n"), [])
        self.assertEqual(scan(header + "def f(x: typing.Never):\n    pass\n"), [])
        self.assertEqual(scan(header + "x: typing.Self\n"), [])
        self.assertEqual(len(scan(header + "x = typing.Self\n")), 1)
        # Without the future import the annotation is evaluated at definition time.
        self.assertEqual(len(scan("import typing\ndef f(self) -> typing.Self:\n    return self\n")), 1)
        # A string annotation is never evaluated and never parsed.
        self.assertEqual(scan("import typing\ndef f(self) -> 'typing.Self':\n    return self\n"), [])

    def test_guards_do_not_leak_past_their_block(self):
        source = ("import sys\nif sys.version_info >= (3, 11):\n    sys.flags.safe_path\n"
                  "sys.flags.safe_path\n")
        findings = scan(source)
        self.assertEqual(len(findings), 1)
        self.assertIn("case.py:4:", findings[0])


class TreeTests(unittest.TestCase):
    def test_the_current_tree_is_clean(self):
        findings, scanned = scan_tree()
        self.assertEqual(findings, [])
        self.assertGreater(scanned, 100)

    def test_tracked_listing_covers_tools_and_test(self):
        files = {path.relative_to(ROOT).as_posix() for path in MODULE.tracked_python(ROOT)}
        self.assertIn("tools/ci/ci_paths.py", files)
        self.assertTrue(any(name.startswith("test/") for name in files))

    def test_command_line_reports_and_exits_nonzero(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "docs").mkdir()
            (root / "docs/development.md").write_text("Python 3.10 or newer\n", encoding="utf-8")
            (root / "tools").mkdir()
            (root / "tools/bad.py").write_text(PRE_FIX_1865, encoding="utf-8")
            (root / "tools/good.py").write_text(POST_FIX_1865, encoding="utf-8")
            for paths, code in ((["tools/bad.py"], 1), (["tools/good.py"], 0), ([], 1)):
                out, err = io.StringIO(), io.StringIO()
                with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                    status = MODULE.main(["--root", str(root), *paths])
                self.assertEqual(status, code, (paths, out.getvalue(), err.getvalue()))
            self.assertIn("tools/bad.py:8:", err.getvalue())

    def test_missing_floor_document_exits_two(self):
        with tempfile.TemporaryDirectory() as directory:
            err = io.StringIO()
            with contextlib.redirect_stderr(err):
                self.assertEqual(MODULE.main(["--root", directory]), 2)

    def test_script_runs_standalone_on_given_files(self):
        result = subprocess.run([sys.executable, "-B", str(ROOT / "tools/ci/check_python_floor.py"),
                                 "tools/ci/check_python_floor.py", "tools/ci/ci_paths.py"],
                                cwd=ROOT, capture_output=True, text=True, check=False)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("python floor ok", result.stdout)


class RegistrationTests(unittest.TestCase):
    def test_check_is_registered_in_the_python_lane(self):
        spec = importlib.util.spec_from_file_location("ci_paths", ROOT / "tools/ci/ci_paths.py")
        assert spec is not None and spec.loader is not None
        ci_paths = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(ci_paths)
        self.assertIn("tools/ci/test_check_python_floor.py", ci_paths.PYTHON_TESTS)
        self.assertIn("tools/ci/check_python_floor.py", ci_paths.PYTHON_MODULES)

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
        self.assertEqual(floor.ROOT, ROOT)
        self.assertEqual(scan_tree()[0], [])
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
