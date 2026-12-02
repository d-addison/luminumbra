"""Child processes in tools and tests inherit the parent environment.

A literal ``env={...}`` passed to ``subprocess`` replaces the whole parent
environment. On Windows that drops ``SystemRoot`` and the child interpreter can
fail to start; in configured test environments it drops ``PYTHONPATH`` (#1618).
Spread ``os.environ`` and override only what the call needs:
``env={**os.environ, "NAME": "value"}``.

A ``**`` spread counts as inheriting only when its source is provably the parent
environment: ``os.environ``, ``dict(os.environ)``, ``os.environ.copy()``, or a
local name that every assignment in the same function binds to one of those.
Spreading a literal dict or any other mapping is refused, because it still drops
``SystemRoot`` and ``PYTHONPATH``. An env dict inherits when at least one of its
spreads is provable; further spreads are treated as overrides (for example
``{**os.environ, **overrides}``).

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
# A spread the detector cannot prove is the parent environment is refused unless it is listed
# here as (path, source text of the spread expression) -> the intended environment and why.
ALLOWED_SPREADS: dict = {}
SCOPES = (ast.FunctionDef, ast.AsyncFunctionDef, ast.Lambda, ast.Module)


def is_os_environ(node) -> bool:
    return (isinstance(node, ast.Attribute) and node.attr == "environ"
            and isinstance(node.value, ast.Name) and node.value.id == "os")


def scope_nodes(scope):
    """Yield the nodes of a scope without descending into nested functions or lambdas."""
    pending = list(ast.iter_child_nodes(scope))
    while pending:
        node = pending.pop()
        yield node
        if not isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef, ast.Lambda)):
            pending.extend(ast.iter_child_nodes(node))


def local_bindings(scope, name: str):
    """Return every value bound to ``name`` in the scope; None marks a binding with no single value."""
    values = []
    if isinstance(scope, (ast.FunctionDef, ast.AsyncFunctionDef, ast.Lambda)):
        arguments = scope.args
        parameters = arguments.posonlyargs + arguments.args + arguments.kwonlyargs
        parameters += [a for a in (arguments.vararg, arguments.kwarg) if a is not None]
        if any(parameter.arg == name for parameter in parameters):
            values.append(None)
    for node in scope_nodes(scope):
        if isinstance(node, ast.Assign):
            for target in node.targets:
                if isinstance(target, ast.Name) and target.id == name:
                    values.append(node.value)
                elif any(isinstance(n, ast.Name) and n.id == name and isinstance(n.ctx, ast.Store)
                         for n in ast.walk(target)):
                    values.append(None)
        elif isinstance(node, ast.AnnAssign):
            if isinstance(node.target, ast.Name) and node.target.id == name:
                values.append(node.value)
        elif isinstance(node, ast.AugAssign):
            if isinstance(node.target, ast.Name) and node.target.id == name \
                    and not isinstance(node.op, ast.BitOr):
                values.append(None)
        elif isinstance(node, ast.NamedExpr):
            if node.target.id == name:
                values.append(node.value)
        elif isinstance(node, (ast.Global, ast.Nonlocal)):
            if name in node.names:
                values.append(None)
        elif isinstance(node, (ast.Import, ast.ImportFrom)):
            if any((alias.asname or alias.name).split(".")[0] == name for alias in node.names):
                values.append(None)
        elif isinstance(node, (ast.For, ast.AsyncFor, ast.comprehension)):
            if any(isinstance(n, ast.Name) and n.id == name for n in ast.walk(node.target)):
                values.append(None)
        elif isinstance(node, ast.withitem):
            if node.optional_vars is not None and any(
                    isinstance(n, ast.Name) and n.id == name for n in ast.walk(node.optional_vars)):
                values.append(None)
        elif isinstance(node, ast.ExceptHandler):
            if node.name == name:
                values.append(None)
    return values


def is_parent_environment(node, scope, seen=frozenset()) -> bool:
    """True when ``node`` is provably a copy of (or is) the parent environment."""
    if is_os_environ(node):
        return True
    if isinstance(node, ast.Call):
        function = node.func
        if isinstance(function, ast.Name) and function.id == "dict":
            return bool(node.args) and is_parent_environment(node.args[0], scope, seen)
        if (isinstance(function, ast.Attribute) and function.attr == "copy"
                and not node.args and not node.keywords):
            return is_os_environ(function.value) or is_parent_environment(function.value, scope, seen)
        return False
    if isinstance(node, ast.Name) and node.id not in seen:
        values = local_bindings(scope, node.id)
        return bool(values) and all(
            value is not None and is_parent_environment(value, scope, seen | {node.id})
            for value in values)
    return False


def inherits_environment(env: ast.Dict, scope, relative: str) -> bool:
    for key, value in zip(env.keys, env.values):
        if key is None and (is_parent_environment(value, scope)
                            or (relative, ast.unparse(value)) in ALLOWED_SPREADS):
            return True
    return False


def flagged_calls(tree, relative: str):
    """Yield the line of each subprocess call whose literal env dict does not provably inherit."""
    def visit(node, scope):
        if isinstance(node, SCOPES):
            scope = node
        if (isinstance(node, ast.Call) and isinstance(node.func, ast.Attribute)
                and node.func.attr in CALLS and isinstance(node.func.value, ast.Name)
                and node.func.value.id == "subprocess"):
            for keyword in node.keywords:
                if (keyword.arg == "env" and isinstance(keyword.value, ast.Dict)
                        and not inherits_environment(keyword.value, scope, relative)):
                    yield node.lineno
        for child in ast.iter_child_nodes(node):
            yield from visit(child, scope)

    yield from visit(tree, tree)


def replaced_environments(root: Path):
    """Yield (path, line) for literal env dicts that do not provably spread the parent environment."""
    for top in SCANNED:
        for path in sorted((root / top).rglob("*.py")):
            relative = path.relative_to(root).as_posix()
            if relative in ALLOWED:
                continue
            try:
                tree = ast.parse(path.read_text(encoding="utf-8"), filename=relative)
            except (SyntaxError, UnicodeDecodeError):
                continue
            for line in sorted(flagged_calls(tree, relative)):
                yield relative, line


class SubprocessEnvironmentTests(unittest.TestCase):
    def test_subprocess_calls_inherit_the_parent_environment(self):
        found = [f"{path}:{line}" for path, line in replaced_environments(ROOT)]
        self.assertEqual(found, [], "subprocess env= replaces the parent environment; "
                                    "use env={**os.environ, ...} (#1618, #1631)")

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

    def flagged(self, source: str, allowed_spreads=None):
        import tempfile
        from unittest import mock
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "tools").mkdir()
            (root / "test").mkdir()
            (root / "tools" / "case.py").write_text(source, encoding="utf-8")
            with mock.patch.dict(ALLOWED_SPREADS, allowed_spreads or {}):
                return [line for _, line in replaced_environments(root)]

    def test_detector_refuses_a_spread_that_is_not_the_parent_environment(self):
        refused = {
            "literal dict": "env={**{'PATH': '/bin'}}",
            "literal dict with override": "env={**{'PATH': '/bin'}, 'A': '1'}",
            "arbitrary mapping": "env={**settings}",
            "call result": "env={**load_env()}",
            "attribute": "env={**config.env}",
            "dict of arbitrary mapping": "env={**dict(settings)}",
            "copy of arbitrary mapping": "env={**settings.copy()}",
            "other environ": "env={**other.environ}",
        }
        for label, env in refused.items():
            with self.subTest(label):
                self.assertEqual(
                    self.flagged(f"import subprocess\nsubprocess.run(['x'], {env})\n"), [2])

    def test_detector_refuses_a_local_name_it_cannot_prove(self):
        setups = {
            "assigned from a literal": "base = {'PATH': '/bin'}",
            "assigned from a call": "base = build()",
            "unassigned": "pass",
            "one unprovable assignment": "base = os.environ.copy()\n    base = {'PATH': '/bin'}",
            "loop target": "for base in items:\n        pass",
            "tuple target": "base, other = os.environ.copy(), {}",
            "context manager": "with open_env() as base:\n        pass",
        }
        for label, setup in setups.items():
            with self.subTest(label):
                source = ("import os, subprocess\ndef run():\n"
                          f"    {setup}\n    subprocess.run(['x'], env={{**base}})\n")
                self.assertEqual(len(self.flagged(source)), 1, source)
        with self.subTest("parameter"):
            source = "import subprocess\ndef run(base):\n    subprocess.run(['x'], env={**base})\n"
            self.assertEqual(len(self.flagged(source)), 1, source)
        with self.subTest("module level name used in a function"):
            source = ("import os, subprocess\nbase = os.environ.copy()\ndef run():\n"
                      "    subprocess.run(['x'], env={**base})\n")
            self.assertEqual(len(self.flagged(source)), 1, source)
        with self.subTest("name from an enclosing function"):
            source = ("import os, subprocess\ndef outer():\n    base = os.environ.copy()\n"
                      "    def inner():\n        subprocess.run(['x'], env={**base})\n")
            self.assertEqual(len(self.flagged(source)), 1, source)

    def test_detector_accepts_a_spread_of_the_parent_environment(self):
        accepted = {
            "os.environ": "env={**os.environ, 'A': '1'}",
            "os.environ alone": "env={**os.environ}",
            "dict(os.environ)": "env={**dict(os.environ)}",
            "os.environ.copy()": "env={**os.environ.copy(), 'A': '1'}",
            "environ then overrides": "env={**os.environ, **{'A': '1'}}",
            "overrides then environ": "env={**{'A': '1'}, **os.environ}",
            "environ and a named override mapping": "env={**os.environ, **overrides}",
        }
        for label, env in accepted.items():
            with self.subTest(label):
                self.assertEqual(
                    self.flagged(f"import os, subprocess\nsubprocess.run(['x'], {env})\n"), [])

    def test_detector_accepts_a_local_name_assigned_from_the_parent_environment(self):
        bodies = {
            "os.environ.copy()": "base = os.environ.copy()",
            "dict(os.environ)": "base = dict(os.environ)",
            "os.environ": "base = os.environ",
            "annotated": "base: dict = os.environ.copy()",
            "chained": "first = os.environ.copy()\n    base = dict(first)",
            "reassigned from the environment": (
                "base = os.environ.copy()\n    base['A'] = '1'\n    base = dict(os.environ)"),
            "updated in place": "base = os.environ.copy()\n    base |= {'A': '1'}",
        }
        for label, body in bodies.items():
            with self.subTest(label):
                source = (f"import os, subprocess\ndef run():\n    {body}\n"
                          "    subprocess.run(['x'], env={**base, 'B': '2'})\n")
                self.assertEqual(self.flagged(source), [])

    def test_detector_still_flags_a_dict_without_any_spread(self):
        self.assertEqual(
            self.flagged("import subprocess\nsubprocess.run(['x'], env={'A': '1'})\n"), [2])

    def test_detector_accepts_a_documented_allowlisted_spread(self):
        source = "import subprocess\nsubprocess.run(['x'], env={**scrubbed_env()})\n"
        self.assertEqual(self.flagged(source), [2])
        self.assertEqual(
            self.flagged(source, {("tools/case.py", "scrubbed_env()"): "minimal env by design"}), [])

    def test_allowed_entries_still_exist(self):
        for relative in ALLOWED:
            self.assertTrue((ROOT / relative).is_file(), relative)
        for relative, expression in ALLOWED_SPREADS:
            self.assertTrue((ROOT / relative).is_file(), relative)
            self.assertTrue(ALLOWED_SPREADS[(relative, expression)], "name the intended environment")


if __name__ == "__main__":
    sys.exit(unittest.main())
