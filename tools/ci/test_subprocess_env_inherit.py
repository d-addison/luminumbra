"""Child processes in tools and tests inherit the parent environment.

A literal ``env={...}`` passed to ``subprocess`` replaces the whole parent
environment. On Windows that drops ``SystemRoot`` and the child interpreter can
fail to start; in configured test environments it drops ``PYTHONPATH`` (#1618).
Spread ``os.environ`` and override only what the call needs:
``env={**os.environ, "NAME": "value"}``.

A deliberately minimal environment is allowed only where it is part of a
security contract and is listed in ``ALLOWED`` with its reason.
"""

import ast
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCANNED = ("tools", "test")
CALLS = {"run", "Popen", "check_output", "check_call", "call"}
ALLOWED = {
    # The self-hosted admission child runs with a scrubbed PATH/LANG on purpose.
    "tools/ci/self_hosted_admission.py",
}


def replaced_environments(root: Path):
    """Yield (path, line) for subprocess calls whose env is a literal dict without a ** spread."""
    for top in SCANNED:
        for path in sorted((root / top).rglob("*.py")):
            relative = path.relative_to(root).as_posix()
            if relative in ALLOWED:
                continue
            try:
                tree = ast.parse(path.read_text(encoding="utf-8"), filename=relative)
            except (SyntaxError, UnicodeDecodeError):
                continue
            for node in ast.walk(tree):
                if not (isinstance(node, ast.Call) and isinstance(node.func, ast.Attribute)
                        and node.func.attr in CALLS and isinstance(node.func.value, ast.Name)
                        and node.func.value.id == "subprocess"):
                    continue
                for keyword in node.keywords:
                    if (keyword.arg == "env" and isinstance(keyword.value, ast.Dict)
                            and None not in keyword.value.keys):
                        yield relative, node.lineno


class SubprocessEnvironmentTests(unittest.TestCase):
    def test_subprocess_calls_inherit_the_parent_environment(self):
        found = [f"{path}:{line}" for path, line in replaced_environments(ROOT)]
        self.assertEqual(found, [], "subprocess env= replaces the parent environment; "
                                    "use env={**os.environ, ...} (#1618)")

    def test_detector_flags_a_replacement_and_accepts_a_spread(self):
        import tempfile
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "tools").mkdir()
            (root / "test").mkdir()
            (root / "tools" / "bad.py").write_text(
                "import subprocess\nsubprocess.run(['x'], env={'A': '1'})\n", encoding="utf-8")
            (root / "test" / "good.py").write_text(
                "import os, subprocess\nsubprocess.run(['x'], env={**os.environ, 'A': '1'})\n",
                encoding="utf-8")
            self.assertEqual(list(replaced_environments(root)), [("tools/bad.py", 2)])

    def test_allowed_entries_still_exist(self):
        for relative in ALLOWED:
            self.assertTrue((ROOT / relative).is_file(), relative)


if __name__ == "__main__":
    sys.exit(unittest.main())
