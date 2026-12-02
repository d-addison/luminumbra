"""Child processes in tools and tests inherit the parent environment.

A literal ``env={...}`` passed to ``subprocess`` replaces the whole parent
environment. On Windows that drops ``SystemRoot`` and the child interpreter can
fail to start; in configured test environments it drops ``PYTHONPATH`` (#1618).
Spread ``os.environ`` and override only what the call needs:
``env={**os.environ, "NAME": "value"}``.

A ``**`` spread counts as inheriting only when its source is provably the parent
environment: ``os.environ``, ``dict(os.environ)``, ``os.environ.copy()``, or a
local name that every assignment in the same function binds to one of those.
``os`` must be the imported module: a parameter, assignment, alias or other
rebinding of ``os`` makes ``os.environ`` unprovable. A local name stops being
provable when keys are removed from it anywhere in the function (``clear``,
``pop``, ``popitem``, ``del``). Comprehension targets and nested class bodies
are separate scopes and never count as bindings of the enclosing function.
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
from typing import NamedTuple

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
SCOPES = (ast.FunctionDef, ast.AsyncFunctionDef, ast.Lambda, ast.ClassDef, ast.Module)
FUNCTIONS = (ast.FunctionDef, ast.AsyncFunctionDef, ast.Lambda)
COMPREHENSIONS = (ast.ListComp, ast.SetComp, ast.DictComp, ast.GeneratorExp)
# Mapping methods that remove keys. Item assignment, ``|=`` and ``update`` only add or override
# keys, which is what an override of an inherited environment is.
DESTRUCTIVE_METHODS = {"clear", "pop", "popitem", "__delitem__"}
OS_MODULE = object()  # binding produced by a plain ``import os``


class Resolution(NamedTuple):
    """Where an expression is evaluated, which decides what its names refer to."""
    chain: tuple  # lexical scopes, innermost last; class scopes only when directly in the class body
    shadowed: frozenset  # names bound by comprehensions that enclose the expression
    os_rebound: bool  # the file declares ``global os`` or ``nonlocal os`` somewhere


def os_is_module(resolution: Resolution) -> bool:
    """True when the name ``os`` refers to the imported ``os`` module at this point."""
    if resolution.os_rebound or "os" in resolution.shadowed:
        return False
    for scope in reversed(resolution.chain):
        values = local_bindings(scope, "os")
        if values:
            return all(value is OS_MODULE for value in values)
    return False


def is_os_environ(node, resolution: Resolution) -> bool:
    return (isinstance(node, ast.Attribute) and node.attr == "environ"
            and isinstance(node.value, ast.Name) and node.value.id == "os"
            and os_is_module(resolution))


def scope_nodes(scope):
    """Yield the nodes of a scope without descending into nested functions, lambdas or classes.

    A nested class is yielded (it binds its own name) but only its decorators, bases and keywords,
    which are evaluated in this scope, are searched. Its body is a separate scope.
    """
    pending = list(scope.body) if isinstance(scope, ast.ClassDef) else list(ast.iter_child_nodes(scope))
    while pending:
        node = pending.pop()
        yield node
        if isinstance(node, ast.ClassDef):
            pending.extend(node.decorator_list + node.bases + node.keywords)
        elif not isinstance(node, FUNCTIONS):
            pending.extend(ast.iter_child_nodes(node))


def pattern_names(node):
    """Yield the names a ``match`` pattern binds."""
    for child in ast.walk(node):
        for attribute in ("name", "rest"):
            bound = getattr(child, attribute, None)
            if isinstance(child, (ast.MatchAs, ast.MatchStar, ast.MatchMapping)) and isinstance(bound, str):
                yield bound


def local_bindings(scope, name: str):
    """Return every value bound to ``name`` in the scope; None marks a binding with no single value.

    Comprehension targets are not bindings of the scope: a comprehension has its own scope.
    """
    values = []
    if isinstance(scope, FUNCTIONS):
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
        elif isinstance(node, ast.Import):
            for alias in node.names:
                if (alias.asname or alias.name.split(".")[0]) != name:
                    continue
                # ``import os`` and ``import os.path`` bind the module; ``import os.path as os`` does not.
                module = (alias.asname is None and alias.name.split(".")[0] == "os") \
                    or (alias.asname == "os" and alias.name == "os")
                values.append(OS_MODULE if module and name == "os" else None)
        elif isinstance(node, ast.ImportFrom):
            if any((alias.asname or alias.name) == name for alias in node.names):
                values.append(None)
        elif isinstance(node, (ast.For, ast.AsyncFor)):
            if any(isinstance(n, ast.Name) and n.id == name for n in ast.walk(node.target)):
                values.append(None)
        elif isinstance(node, ast.withitem):
            if node.optional_vars is not None and any(
                    isinstance(n, ast.Name) and n.id == name for n in ast.walk(node.optional_vars)):
                values.append(None)
        elif isinstance(node, ast.ExceptHandler):
            if node.name == name:
                values.append(None)
        elif isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef, ast.ClassDef)):
            if node.name == name:
                values.append(None)
        elif isinstance(node, ast.Delete):
            if any(isinstance(n, ast.Name) and n.id == name for target in node.targets
                   if not isinstance(target, ast.Subscript) for n in ast.walk(target)):
                values.append(None)
        elif isinstance(node, ast.match_case):
            if name in set(pattern_names(node.pattern)):
                values.append(None)
    return values


def is_destructively_mutated(scope, name: str) -> bool:
    """True when ``name`` has keys removed anywhere in the scope, including nested functions.

    The search is deliberately order-blind and ignores shadowing: a mutation that might touch the
    alias makes it unprovable.
    """
    for node in ast.walk(scope):
        if (isinstance(node, ast.Call) and isinstance(node.func, ast.Attribute)
                and node.func.attr in DESTRUCTIVE_METHODS
                and isinstance(node.func.value, ast.Name) and node.func.value.id == name):
            return True
        if isinstance(node, ast.Delete):
            for target in node.targets:
                if isinstance(target, ast.Subscript):
                    target = target.value
                if isinstance(target, ast.Name) and target.id == name:
                    return True
    return False


def is_parent_environment(node, resolution: Resolution, seen=frozenset()) -> bool:
    """True when ``node`` is provably a copy of (or is) the parent environment."""
    if is_os_environ(node, resolution):
        return True
    if isinstance(node, ast.Call):
        function = node.func
        if isinstance(function, ast.Name) and function.id == "dict":
            return bool(node.args) and is_parent_environment(node.args[0], resolution, seen)
        if (isinstance(function, ast.Attribute) and function.attr == "copy"
                and not node.args and not node.keywords):
            return is_parent_environment(function.value, resolution, seen)
        return False
    if isinstance(node, ast.Name) and node.id not in seen and node.id not in resolution.shadowed:
        scope = resolution.chain[-1]
        if is_destructively_mutated(scope, node.id):
            return False
        # The values are evaluated where they are assigned, outside any comprehension at the call.
        assigned = resolution._replace(shadowed=frozenset())
        values = local_bindings(scope, node.id)
        return bool(values) and all(
            value is not None and is_parent_environment(value, assigned, seen | {node.id})
            for value in values)
    return False


def inherits_environment(env: ast.Dict, resolution: Resolution, relative: str) -> bool:
    for key, value in zip(env.keys, env.values):
        if key is None and (is_parent_environment(value, resolution)
                            or (relative, ast.unparse(value)) in ALLOWED_SPREADS):
            return True
    return False


def flagged_calls(tree, relative: str):
    """Yield the line of each subprocess call whose literal env dict does not provably inherit."""
    os_rebound = any(isinstance(node, (ast.Global, ast.Nonlocal)) and "os" in node.names
                     for node in ast.walk(tree))

    def visit(node, chain, shadowed):
        if isinstance(node, FUNCTIONS):
            chain = tuple(s for s in chain if not isinstance(s, ast.ClassDef)) + (node,)
        elif isinstance(node, ast.ClassDef):
            chain = chain + (node,)
        elif isinstance(node, COMPREHENSIONS):
            # The first iterable is evaluated in the enclosing scope; the rest sees the targets.
            inner = shadowed | frozenset(
                n.id for generator in node.generators for n in ast.walk(generator.target)
                if isinstance(n, ast.Name))
            for child in ast.iter_child_nodes(node):
                if child is node.generators[0]:
                    for part in ast.iter_child_nodes(child):
                        yield from visit(part, chain, shadowed if part is child.iter else inner)
                else:
                    yield from visit(child, chain, inner)
            return
        if (isinstance(node, ast.Call) and isinstance(node.func, ast.Attribute)
                and node.func.attr in CALLS and isinstance(node.func.value, ast.Name)
                and node.func.value.id == "subprocess"):
            resolution = Resolution(chain, shadowed, os_rebound)
            for keyword in node.keywords:
                if (keyword.arg == "env" and isinstance(keyword.value, ast.Dict)
                        and not inherits_environment(keyword.value, resolution, relative)):
                    yield node.lineno
        for child in ast.iter_child_nodes(node):
            yield from visit(child, chain, shadowed)

    yield from visit(tree, (tree,), frozenset())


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

    def spread_source(self, setup: str, spread: str = "{**base}") -> str:
        return ("import os, subprocess\ndef run():\n"
                f"    {setup}\n    subprocess.run(['x'], env={spread})\n")

    def test_detector_ignores_comprehension_targets_when_collecting_bindings(self):
        accepted = {
            "unrelated comprehension target": "base = os.environ.copy()\n    [base for base in names]",
            "set comprehension": "base = os.environ.copy()\n    {base for base in names}",
            "dict comprehension": "base = os.environ.copy()\n    {base: 1 for base in names}",
            "generator": "base = os.environ.copy()\n    list(base for base in names)",
            "nested comprehension": "base = os.environ.copy()\n    [[base for base in a] for a in b]",
            "walrus inside a comprehension": "[(base := os.environ.copy()) for _ in names]",
        }
        for label, setup in accepted.items():
            with self.subTest(label):
                self.assertEqual(self.flagged(self.spread_source(setup)), [])
        with self.subTest("first iterable is evaluated in the function"):
            source = self.spread_source("base = os.environ.copy()\n    [x for x in base]")
            self.assertEqual(self.flagged(source), [])

    def test_detector_refuses_a_spread_of_a_comprehension_target(self):
        cases = {
            "list comprehension": "[subprocess.run(['x'], env={**base}) for base in envs]",
            "generator": "list(subprocess.run(['x'], env={**base}) for base in envs)",
            "dict(base) in the element": "[subprocess.run(['x'], env={**dict(base)}) for base in envs]",
            "tuple target": "[subprocess.run(['x'], env={**base}) for key, base in envs]",
            "condition": "[1 for base in envs if subprocess.run(['x'], env={**base})]",
            "later generator": "[1 for a in x for base in a if subprocess.run(['x'], env={**base})]",
            "os as comprehension target": "[subprocess.run(['x'], env={**os.environ}) for os in fakes]",
        }
        for label, call in cases.items():
            with self.subTest(label):
                source = ("import os, subprocess\ndef run():\n    base = os.environ.copy()\n"
                          f"    {call}\n")
                self.assertEqual(self.flagged(source), [4], source)

    def test_detector_refuses_an_alias_after_a_destructive_mutation(self):
        setups = {
            "clear": "base = os.environ.copy()\n    base.clear()",
            "pop": "base = os.environ.copy()\n    base.pop('PYTHONPATH')",
            "popitem": "base = os.environ.copy()\n    base.popitem()",
            "dunder delitem": "base = os.environ.copy()\n    base.__delitem__('PATH')",
            "del item": "base = os.environ.copy()\n    del base['SystemRoot']",
            "del item among others": "base = os.environ.copy()\n    del other['A'], base['B']",
            "clear after the spread source is built": "base = dict(os.environ)\n    base.clear()",
            "clear of the os.environ alias": "base = os.environ\n    base.clear()",
            "clear of an alias the name was copied from": (
                "first = os.environ.copy()\n    base = dict(first)\n    first.clear()"),
            "clear of an alias the name is bound to": (
                "first = os.environ.copy()\n    base = first\n    first.clear()"),
            "clear in a nested function": (
                "base = os.environ.copy()\n    def scrub():\n        base.clear()\n    scrub()"),
            "pop in a branch": "base = os.environ.copy()\n    if flag:\n        base.pop('A')",
        }
        for label, setup in setups.items():
            with self.subTest(label):
                source = self.spread_source(setup)
                self.assertEqual(len(self.flagged(source)), 1, source)

    def test_detector_accepts_an_alias_that_is_only_extended(self):
        setups = {
            "item assignment": "base = os.environ.copy()\n    base['A'] = '1'",
            "update": "base = os.environ.copy()\n    base.update({'A': '1'})",
            "setdefault": "base = os.environ.copy()\n    base.setdefault('A', '1')",
            "clear of an unrelated mapping": "base = os.environ.copy()\n    other = {}\n    other.clear()",
            "pop of an unrelated mapping": "base = os.environ.copy()\n    other = {}\n    other.pop('A', None)",
            "del of an unrelated name": "base = os.environ.copy()\n    other = {}\n    del other['A']",
        }
        for label, setup in setups.items():
            with self.subTest(label):
                self.assertEqual(self.flagged(self.spread_source(setup)), [])

    def test_detector_refuses_a_spread_when_os_is_not_the_imported_module(self):
        direct = "subprocess.run(['x'], env={**os.environ, 'A': '1'})\n"
        cases = {
            "parameter": f"import os, subprocess\ndef run(os):\n    {direct}",
            "keyword only parameter": f"import os, subprocess\ndef run(*, os):\n    {direct}",
            "local assignment": f"import os, subprocess\ndef run():\n    os = fake()\n    {direct}",
            "local import of another module": (
                f"import os, subprocess\ndef run():\n    import fake as os\n    {direct}"),
            "local from import": (
                f"import os, subprocess\ndef run():\n    from fake import os\n    {direct}"),
            "local function": (
                f"import os, subprocess\ndef run():\n    def os(): pass\n    {direct}"),
            "local class": f"import os, subprocess\ndef run():\n    class os: pass\n    {direct}",
            "loop target": f"import os, subprocess\ndef run():\n    for os in fakes:\n        {direct}",
            "with target": (
                f"import os, subprocess\ndef run():\n    with fake() as os:\n        {direct}"),
            "module rebinding after the import": f"import os, subprocess\nos = fake()\n{direct}",
            "module rebinding from a function": (
                "import os, subprocess\ndef swap():\n    global os\n    os = fake()\n"
                f"def run():\n    {direct}"),
            "module level alias only": f"import os as o, subprocess\n{direct}",
            "os.path imported under the name os": f"import os.path as os, subprocess\n{direct}",
            "from import at module level": f"from fake import os\nimport subprocess\n{direct}",
            "conditional rebinding": (
                f"import subprocess\ntry:\n    import os\nexcept ImportError:\n    os = None\n{direct}"),
            "never imported": f"import subprocess\n{direct}",
            "enclosing function parameter": (
                "import os, subprocess\ndef outer(os):\n    def inner():\n"
                f"        {direct}"),
            "match capture": (
                f"import os, subprocess\ndef run():\n    match fake():\n        case os:\n            pass\n"
                f"    {direct}"),
            "deleted": f"import os, subprocess\ndef run():\n    del os\n    {direct}",
        }
        for label, source in cases.items():
            with self.subTest(label):
                self.assertEqual(len(self.flagged(source)), 1, source)
        with self.subTest("shadowed os through a local alias"):
            source = ("import os, subprocess\ndef run(os):\n    base = os.environ.copy()\n"
                      "    subprocess.run(['x'], env={**base})\n")
            self.assertEqual(len(self.flagged(source)), 1, source)

    def test_detector_accepts_os_that_resolves_to_the_imported_module(self):
        direct = "subprocess.run(['x'], env={**os.environ, 'A': '1'})\n"
        cases = {
            "module import": f"import os, subprocess\ndef run():\n    {direct}",
            "module import at the call": f"import os, subprocess\n{direct}",
            "import of a submodule": f"import os.path, subprocess\ndef run():\n    {direct}",
            "import inside the function": f"import subprocess\ndef run():\n    import os\n    {direct}",
            "explicit self alias": f"import os as os, subprocess\ndef run():\n    {direct}",
            "enclosing function import": (
                "import subprocess\ndef outer():\n    import os\n    def inner():\n"
                f"        {direct}"),
            "a parameter of another function": (
                f"import os, subprocess\ndef other(os):\n    return os\ndef run():\n    {direct}"),
            "a comprehension target elsewhere": (
                f"import os, subprocess\ndef run():\n    [1 for os in fakes]\n    {direct}"),
        }
        for label, source in cases.items():
            with self.subTest(label):
                self.assertEqual(self.flagged(source), [], source)

    def test_detector_does_not_use_nested_class_bodies_as_function_bindings(self):
        refused = {
            "class attribute at module level": (
                "import os, subprocess\nclass Holder:\n    base = os.environ.copy()\n"
                "subprocess.run(['x'], env={**base})\n"),
            "class attribute in a function": (
                "import os, subprocess\ndef run():\n    class Holder:\n"
                "        base = os.environ.copy()\n    subprocess.run(['x'], env={**base})\n"),
            "class attribute next to a literal": (
                "import os, subprocess\ndef run():\n    base = {'PATH': '/bin'}\n    class Holder:\n"
                "        base = os.environ.copy()\n    subprocess.run(['x'], env={**base})\n"),
            "method scope does not see the class attribute": (
                "import os, subprocess\nclass Holder:\n    base = os.environ.copy()\n"
                "    def run(self):\n        subprocess.run(['x'], env={**base})\n"),
            "class named like the alias": (
                "import os, subprocess\ndef run():\n    base = os.environ.copy()\n"
                "    class base: pass\n    subprocess.run(['x'], env={**base})\n"),
        }
        for label, source in refused.items():
            with self.subTest(label):
                self.assertEqual(len(self.flagged(source)), 1, source)
        accepted = {
            "class literal does not spoil a proven function alias": (
                "import os, subprocess\ndef run():\n    base = os.environ.copy()\n    class Holder:\n"
                "        base = {'PATH': '/bin'}\n    subprocess.run(['x'], env={**base})\n"),
            "mutation in a class body does not spoil a function alias": (
                "import os, subprocess\ndef run():\n    base = os.environ.copy()\n    class Holder:\n"
                "        other = {}\n        other.clear()\n    subprocess.run(['x'], env={**base})\n"),
            "call in the class body uses the class binding": (
                "import os, subprocess\nclass Holder:\n    base = os.environ.copy()\n"
                "    subprocess.run(['x'], env={**base})\n"),
            "method with its own binding": (
                "import os, subprocess\nclass Holder:\n    def run(self):\n"
                "        base = os.environ.copy()\n        subprocess.run(['x'], env={**base})\n"),
            "class base expression binds in the function": (
                "import os, subprocess\ndef run():\n    class Holder((base := os.environ.copy()).__class__):\n"
                "        pass\n    subprocess.run(['x'], env={**base})\n"),
        }
        for label, source in accepted.items():
            with self.subTest(label):
                self.assertEqual(self.flagged(source), [], source)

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
