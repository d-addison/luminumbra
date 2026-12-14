"""Reject global names that no binding in their module defines.

A name that is used but never bound only fails when its line runs. Blender
scripts run headless inside Blender, so a branch taken only for a rare scene or
asset (a degenerate mesh, a missing pass) ships the NameError to that one run.
The scan finds them statically with the standard library's symtable: in every
scope, a referenced global must be bound at module level, by a global
declaration in some function, or as a builtin or module attribute.

A module with a star import, or one that assigns names through globals() or
vars(), cannot be resolved this way and is skipped as a whole.
"""

import ast
import builtins
from pathlib import Path
import subprocess
import symtable
import unittest


ROOT = Path(__file__).resolve().parents[2]

MODULE_ATTRIBUTES = frozenset({
    "__annotations__", "__builtins__", "__cached__", "__doc__", "__file__", "__loader__",
    "__name__", "__package__", "__path__", "__spec__",
})
KNOWN = frozenset(dir(builtins)) | MODULE_ATTRIBUTES

# (path, name): uses that are defined at run time in a way the scan cannot see.
# Keep it empty unless that is true, and say why next to the entry.
ALLOWED = frozenset()


def _unresolvable(tree):
    for node in ast.walk(tree):
        if isinstance(node, ast.ImportFrom) and any(alias.name == "*" for alias in node.names):
            return True
        if (isinstance(node, ast.Call) and isinstance(node.func, ast.Name)
                and node.func.id in {"globals", "vars"}):
            return True
    return False


def _tables(table):
    yield table
    for child in table.get_children():
        yield from _tables(child)


def undefined_names(source, filename="<sample>"):
    """Return sorted (line, name) pairs for globals no binding defines."""
    tree = ast.parse(source, filename)
    if _unresolvable(tree):
        return []
    top = symtable.symtable(source, filename, "exec")
    bound = set(KNOWN)
    for table in _tables(top):
        for symbol in table.get_symbols():
            if table is top:
                if symbol.is_assigned() or symbol.is_imported() or symbol.is_namespace():
                    bound.add(symbol.get_name())
            elif symbol.is_declared_global() and (symbol.is_assigned() or symbol.is_imported()):
                bound.add(symbol.get_name())
    missing = set()
    for table in _tables(top):
        for symbol in table.get_symbols():
            if not symbol.is_referenced() or symbol.get_name() in bound:
                continue
            # Free names (an enclosing function binds them) are never global.
            if table is top or symbol.is_global():
                missing.add(symbol.get_name())
    found = set()
    for node in ast.walk(tree):
        if isinstance(node, ast.Name) and isinstance(node.ctx, ast.Load) and node.id in missing:
            found.add((node.lineno, node.id))
    return sorted(found)


def tracked_python_files():
    result = subprocess.run(["git", "ls-files", "-z", "--", "*.py"], cwd=ROOT, check=True,
                            capture_output=True, timeout=60)
    return [name for name in result.stdout.decode("utf-8").split("\0") if name]


class UndefinedNames(unittest.TestCase):
    def assertFinds(self, source, expected):
        self.assertEqual(undefined_names(source), expected)

    def test_rare_branch_name_is_reported(self):
        self.assertFinds(
            "def area_share(tris):\n"
            "    if not tris:\n"
            "        return degenerate_share\n"
            "    return 1.0\n",
            [(3, "degenerate_share")])

    def test_names_in_comprehensions_lambdas_and_class_bodies_are_reported(self):
        self.assertFinds(
            "values = [scale * x for x in range(3)]\n"
            "pick = lambda item: item[offset]\n"
            "class Pass:\n"
            "    kind = pass_kind\n"
            "    def run(self):\n"
            "        return kind\n",
            [(1, "scale"), (2, "offset"), (4, "pass_kind"), (6, "kind")])

    def test_module_level_use_before_any_binding_is_reported(self):
        self.assertFinds("print(missing_setting)\n", [(1, "missing_setting")])

    def test_ordinary_bindings_are_quiet(self):
        self.assertFinds(
            "import os\n"
            "from pathlib import Path as P\n"
            "try:\n"
            "    import bpy\n"
            "except ImportError:\n"
            "    bpy = None\n"
            "if os.name == 'nt':\n"
            "    SEP = '\\\\'\n"
            "else:\n"
            "    SEP = '/'\n"
            "def setup():\n"
            "    global STATE, Image\n"
            "    STATE = {}\n"
            "    from PIL import Image\n"
            "def use():\n"
            "    return STATE, SEP, P(__file__), bpy, len([]), Image\n"
            "class Node:\n"
            "    size = 2\n"
            "    double = size * 2\n"
            "    def grow(self):\n"
            "        return Node, helper()\n"
            "def helper():\n"
            "    total = 0\n"
            "    def add(n):\n"
            "        nonlocal total\n"
            "        total += n\n"
            "    if (count := 3):\n"
            "        add(count)\n"
            "    for index, (a, b) in enumerate([(1, 2)]):\n"
            "        total += a + b + index\n"
            "    with open(__file__) as handle:\n"
            "        handle.read()\n"
            "    try:\n"
            "        pass\n"
            "    except OSError as error:\n"
            "        raise RuntimeError(error)\n"
            "    return total\n"
            "del SEP\n",
            [])

    def test_star_imports_and_dynamic_globals_skip_the_module(self):
        self.assertFinds("from math import *\nprint(pi, unknown)\n", [])
        self.assertFinds("globals()['late'] = 1\nprint(late)\n", [])

    def test_tracked_python_binds_every_global_it_uses(self):
        offenders = []
        files = tracked_python_files()
        self.assertGreater(len(files), 100)
        for name in files:
            source = (ROOT / name).read_text(encoding="utf-8")
            for line, missing in undefined_names(source, name):
                if (name, missing) not in ALLOWED:
                    offenders.append(f"{name}:{line}: {missing}")
        self.assertEqual(offenders, [], "these names are never bound; the line raises NameError "
                                        "when it runs (see this module's docstring)")

    def test_allowed_uses_still_exist(self):
        # A stale allowance would silently hide a later real defect under the same name.
        for name, missing in ALLOWED:
            source = (ROOT / name).read_text(encoding="utf-8")
            self.assertIn(missing, [found for _, found in undefined_names(source, name)])


if __name__ == "__main__":
    unittest.main()
