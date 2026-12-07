"""AST detector, baseline, refusal, and repository encoding contracts."""

import contextlib
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_python_text_encoding as check


class TextEncodingTests(unittest.TestCase):
    def test_implicit_text_calls_and_unknown_modes_are_detected(self):
        for source in ("p.read_text()", "p.write_text('data')", "open('p')", "p.open()",
                       "open('p', 'w')", "p.open(mode='a+')", "open('p', mode=mode)",
                       "p.open(mode)", "p.read_text(encoding=None)", "open('p', encoding=None)",
                       "Path.open(p)", "pathlib.Path.read_text(p)",
                       "Path.write_text(p, 'data')", "open('p', **options)"):
            with self.subTest(source=source):
                self.assertEqual(len(check.findings(source)), 1)

    def test_explicit_keyword_positional_and_binary_calls_are_allowed(self):
        for source in ("p.read_text(encoding='utf-8')", "p.read_text('utf-8')",
                       "p.write_text('data', 'utf-8')", "p.write_text('data', encoding='utf-8')",
                       "open('p', encoding='utf-8')", "open('p', 'r', -1, 'utf-8')",
                       "p.open('w', -1, 'utf-8')", "p.open(encoding='utf-8')",
                       "Path.open(p, 'w', -1, 'utf-8')", "Path.read_text(p, 'utf-8')",
                       "pathlib.Path.write_text(p, 'data', 'utf-8')",
                       "open('p', 'rb')", "p.open(mode='wb')", "open('p', mode='ab+')",
                       "os.open('p', os.O_RDONLY)", "p.read_bytes()", "p.write_bytes(b'data')",
                       "# p.read_text()\ns = 'open(\"p\")'", ""):
            with self.subTest(source=source):
                self.assertEqual(check.findings(source), [])

    def test_own_open_helpers_are_not_text_io(self):
        # A fixture's self.open() takes no encoding; demanding one broke the
        # authoring prefab tests with TypeError. Path-like owners still count.
        for source in ("self.open()", "cls.open('w')", "self.open(encoding=None)"):
            with self.subTest(source=source):
                self.assertEqual(check.findings(source), [])
        self.assertEqual(check.findings("self.path.open('w')"), [(1, "open")])

    def test_import_aliases_preserve_call_signatures(self):
        source = """import builtins as b
import pathlib as paths
import os as operating
from builtins import open as text_open
from pathlib import Path as File
from io import open as io_open
b.open('p')
text_open('p')
io_open('p')
File.open(p)
paths.Path.open(p)
operating.open('p', operating.O_RDONLY)
b.open('p', 'r', -1, 'utf-8')
File.open(p, 'r', -1, 'utf-8')
paths.Path.read_text(p, 'utf-8')
"""
        self.assertEqual(check.findings(source), [(7, "open"), (8, "open"), (9, "open"),
                                                   (10, "open"), (11, "open")])

    def test_new_files_start_at_zero_and_existing_files_cannot_grow(self):
        allowed = check.Counter({"tools/a.py": 2})
        self.assertEqual(check.compare(check.Counter({"tools/a.py": 1}), allowed), [])
        self.assertEqual(check.compare(check.Counter(), allowed), [])
        self.assertEqual(len(check.compare(check.Counter({"tools/a.py": 3, "test/new.py": 1}), allowed)), 2)

    def test_invalid_baselines_fail_closed(self):
        for source in ('[]', '{', '{"schema":true,"files":{}}', '{"schema":2,"files":{}}',
                       '{"schema":1,"files":[],"extra":0}',
                       '{"schema":1,"files":{"tools/a.py":1,"tools/a.py":2}}'):
            with self.subTest(source=source), self.assertRaises(ValueError):
                check.parse_baseline(source)
        for name, count in (("", 1), ("../tools/a.py", 1), ("tools/../a.py", 1),
                            ("tools//a.py", 1), ("tools\\a.py", 1), ("else/a.py", 1),
                            ("tools/a.txt", 1), ("tools/a.py", -1), ("tools/a.py", True),
                            ("tools/a.py", "1")):
            with self.subTest(name=name, count=count), self.assertRaises(ValueError):
                check.parse_baseline(json.dumps({"schema": 1, "files": {name: count}}))
        with self.assertRaises(ValueError):
            check.parse_baseline('{"schema":1,"files":{"tools/z.py":1,"tools/a.py":1}}')
        self.assertEqual(check.parse_baseline('{"schema":1,"files":{}}'), {})

    def test_scan_covers_both_roots_new_files_and_deleted_tracked_files(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            for name in ("tools/a.py", "test/b.py"):
                (root / name).parent.mkdir(exist_ok=True)
                (root / name).write_text("p.read_text()\n", encoding="utf-8")
            inventory = b"tools/a.py\0test/b.py\0tools/a.py\0test/deleted.py\0tools/data.txt\0"
            with patch.object(check.subprocess, "check_output", return_value=inventory) as listing:
                self.assertEqual(check.scan(root), {"test/b.py": 1, "tools/a.py": 1})
            self.assertEqual(listing.call_args.args[0][-2:], ["tools", "test"])
            with patch.object(check.subprocess, "check_output", return_value=b""):
                self.assertEqual(check.scan(root), {})
            (root / "test/b.py").write_text("invalid python !", encoding="utf-8")
            with patch.object(check.subprocess, "check_output", return_value=inventory), self.assertRaises(SyntaxError):
                check.scan(root)

    def test_bounded_reader_refuses_missing_invalid_oversized_and_nonregular_inputs(self):
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "source.py"
            with self.assertRaises(FileNotFoundError):
                check.read_source(path)
            path.write_bytes(b"\xff")
            with self.assertRaises(UnicodeError):
                check.read_source(path)
            path.write_bytes(b"content")
            with patch.object(check, "MAX_INPUT", len(b"content")):
                self.assertEqual(check.read_source(path), "content")
            with patch.object(check, "MAX_INPUT", 1), self.assertRaises(ValueError):
                check.read_source(path)
            with patch.object(check.os, "fstat", return_value=type("Info", (), {"st_mode": 0, "st_size": 0})()), \
                    self.assertRaises(ValueError):
                check.read_source(path)
            with patch.object(check.os, "open", side_effect=PermissionError("denied")), \
                    self.assertRaises(PermissionError):
                check.read_source(path)
            # Metadata understates the bytes read: growth still cannot bypass the bound.
            with patch.object(check, "MAX_INPUT", 1), \
                    patch.object(check.os, "fstat", return_value=os.stat_result((0o100600, 0, 0, 0, 0, 0, 0, 0, 0, 0))), \
                    self.assertRaises(ValueError):
                check.read_source(path)

    def test_main_reports_growth_and_input_failures(self):
        baseline = '{"schema":1,"files":{"tools/a.py":1}}'
        for committed, observed, expected in ((None, {"tools/a.py": 1}, 0),
                                               ({}, {}, 1), (None, {"tools/a.py": 2}, 1)):
            with self.subTest(committed=committed, observed=observed), \
                    patch.object(check, "read_source", return_value=baseline), \
                    patch.object(check, "committed_baseline", return_value=check.Counter(committed) if committed is not None else None), \
                    patch.object(check, "scan", return_value=check.Counter(observed)), \
                    contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(check.main([]), expected)
        for error in (PermissionError("denied"), ValueError("invalid baseline"),
                      SyntaxError("invalid source"), subprocess.CalledProcessError(1, "git")):
            with self.subTest(error=error), patch.object(check, "read_source", side_effect=error), \
                    contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(check.main([]), 2)

    def test_committed_baseline_absent_present_or_unreadable(self):
        with patch.object(check.subprocess, "check_output", return_value=b""):
            self.assertIsNone(check.committed_baseline(check.ROOT))
        with patch.object(check.subprocess, "check_output", side_effect=[b"entry", b'{"schema":1,"files":{}}']):
            self.assertEqual(check.committed_baseline(check.ROOT), {})
        for replies in ([subprocess.CalledProcessError(1, "git")],
                        [b"entry", subprocess.CalledProcessError(1, "git")], [b"entry", b"partial"]):
            with self.subTest(replies=replies), \
                    patch.object(check.subprocess, "check_output", side_effect=replies), \
                    self.assertRaises((subprocess.CalledProcessError, ValueError)):
                check.committed_baseline(check.ROOT)

    def test_repository_does_not_exceed_committed_allowances(self):
        self.assertEqual(check.main([]), 0)
        allowed = check.parse_baseline(check.read_source(check.ROOT / check.BASELINE))
        for name in ("tools/ci/test_self_hosted_admission.py", "tools/ci/test_ci_paths.py",
                     "tools/perf/test_capture_active_regions.py"):
            with self.subTest(name=name):
                self.assertEqual(allowed[name], 0)
                self.assertEqual(check.findings(check.read_source(check.ROOT / name)), [])


if __name__ == "__main__":
    unittest.main()
