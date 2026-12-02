"""Child processes in tools and tests inherit the parent environment.

A literal ``env={...}`` passed to ``subprocess`` replaces the whole parent
environment. On Windows that drops ``SystemRoot`` and the child interpreter can
fail to start; in configured test environments it drops ``PYTHONPATH`` (#1618).
Spread ``os.environ`` and override only what the call needs:
``env={**os.environ, "NAME": "value"}``.

The detector FAILS CLOSED. It does not model Python name resolution (class,
comprehension and walrus scopes, ``global``/``nonlocal``, aliases): three review
rounds each found another hole in that model (#1637, #1661, #1677). A ``**``
spread is accepted only in the shapes listed in ``ACCEPTED_SHAPES``, each checked
with a name-based test that needs no scope model. Everything else is refused, and
a later review that finds a hole extends the refusals, never the accepted shapes.

Accepted spread sources:

* ``os.environ`` itself, when ``os`` is the module imported by a top-level
  ``import os`` and is bound nowhere else in the file, and every use of
  ``os.environ`` in the file is a read, an item assignment, ``update``,
  ``setdefault``, a spread or ``dict(os.environ)``. Any other use (``pop``,
  ``clear``, ``popitem``, ``del``, ``__delitem__``, assigning or passing
  ``os.environ`` somewhere, an ``os.unsetenv`` call) refuses every spread of it.
* ``dict(os.environ)`` and ``os.environ.copy()`` written inline, under the same
  conditions, with ``dict`` the builtin: no binding of the name ``dict`` anywhere in
  the file and no ``builtins`` access.
* A plain local name ``base`` of the function that contains the call, when ``base``
  is bound exactly once anywhere inside that function, by a plain ``base = ...``
  statement in the function's own scope whose value is ``os.environ.copy()`` or
  ``dict(os.environ)``, and every other use of ``base`` there is an item read or
  write, ``get``/``setdefault``/``update``/``copy``/``keys``/``values``/``items``
  or the spread itself. Passing ``base`` anywhere else (aliasing), ``clear``,
  ``pop``, ``del``, augmented assignment, loop or ``with`` targets, walrus,
  ``global``/``nonlocal`` and comprehension targets all refuse it.

Spreads inside comprehensions, class bodies, lambdas and at module level are never
accepted through a local name, and a spread of anything else is refused. An env dict
inherits when at least one of its spreads is accepted; further spreads are treated as
overrides (for example ``{**os.environ, **overrides}``).

Only a literal ``env={...}`` dict is inspected; ``env=name`` and ``env=dict(...)`` calls are not.

A deliberately minimal environment is allowed only where it is part of a
security contract and is listed in ``ALLOWED`` with its reason. A file that removes keys
from ``os.environ`` on purpose lists its spread in ``ALLOWED_SPREADS`` with its reason;
a test pins that list so it only grows by review.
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
ALLOWED_SPREADS: dict = {
    # The broker removes the adapter token from its own environment on purpose, so none of its
    # children (this service, the exporter) inherit the parent's secret. The spread is the
    # parent environment minus that token, plus the new author token.
    ("tools/blender/authoring/extension/broker.py", "os.environ"):
        "parent environment without the adapter token it popped, plus the new author token",
    # main() sets CCACHE_NAMESPACE for the ccache children it runs and restores the caller's
    # value on exit, removing it when the caller had none. The git helper spreads that environment.
    ("tools/ci/changed_tus.py", "os.environ"):
        "parent environment, with CCACHE_NAMESPACE set for the run and restored afterwards",
}
# The whole list of spread shapes the detector accepts, with one example of each. A pin in the
# tests keeps it exact: new review findings add refusals, they do not add accepted shapes.
ACCEPTED_SHAPES = (
    ("os.environ", "{**os.environ}"),
    ("dict(os.environ)", "{**dict(os.environ)}"),
    ("os.environ.copy()", "{**os.environ.copy()}"),
    ("function-local name bound once to os.environ.copy()", "base = os.environ.copy()"),
    ("function-local name bound once to dict(os.environ)", "base = dict(os.environ)"),
)
ADVICE = ("write env={**os.environ, ...} directly, or bind one local copy in the same function "
          "(env = os.environ.copy()) and spread only that name")
FUNCTIONS = (ast.FunctionDef, ast.AsyncFunctionDef)
SCOPES = FUNCTIONS + (ast.Lambda, ast.ClassDef, ast.ListComp, ast.SetComp, ast.DictComp,
                      ast.GeneratorExp)
# Mapping methods that never remove keys. Anything not listed (pop, clear, popitem,
# __delitem__ and every unknown method) is treated as destructive.
SAFE_METHODS = {"get", "setdefault", "update", "copy", "keys", "values", "items"}
PARAMETER_BINDERS = tuple(getattr(ast, n) for n in ("TypeVar", "ParamSpec", "TypeVarTuple")
                          if hasattr(ast, n))


def binders(tree, name: str):
    """Return every node that binds, rebinds, deletes or declares ``name``, in any scope.

    The search is name-based and ignores scopes on purpose: a binding anywhere in the
    searched tree makes the name unprovable.
    """
    found = []
    for node in ast.walk(tree):
        if isinstance(node, ast.Name):
            if node.id == name and isinstance(node.ctx, (ast.Store, ast.Del)):
                found.append(node)
        elif isinstance(node, ast.arg):
            if node.arg == name:
                found.append(node)
        elif isinstance(node, FUNCTIONS + (ast.ClassDef, ast.ExceptHandler) + PARAMETER_BINDERS):
            if node.name == name:
                found.append(node)
        elif isinstance(node, (ast.Import, ast.ImportFrom)):
            for alias in node.names:
                if isinstance(node, ast.Import):
                    bound = alias.asname or alias.name.split(".")[0]
                else:
                    bound = alias.asname or alias.name
                if bound in (name, "*"):
                    found.append(node)
        elif isinstance(node, (ast.MatchAs, ast.MatchStar)):
            if node.name == name:
                found.append(node)
        elif isinstance(node, ast.MatchMapping):
            if node.rest == name:
                found.append(node)
        elif isinstance(node, (ast.Global, ast.Nonlocal)):
            if name in node.names:
                found.append(node)
    return found


def is_name(node, name: str) -> bool:
    return isinstance(node, ast.Name) and node.id == name


def is_environ_attribute(node) -> bool:
    return isinstance(node, ast.Attribute) and node.attr == "environ" and is_name(node.value, "os")


class FileFacts:
    """File-wide facts about ``os`` and ``dict``, computed once per parsed file."""

    def __init__(self, tree):
        self.tree = tree
        self.parents = {child: parent for parent in ast.walk(tree)
                        for child in ast.iter_child_nodes(parent)}
        self.os_reason = self.check_os()
        self.dict_reason = self.check_dict()
        self.environ_reason = self.os_reason or self.check_environ_uses()

    def check_os(self):
        bound = binders(self.tree, "os")
        if not bound:
            return "os is not imported at the top level of the file"
        for node in bound:
            top_level = isinstance(node, ast.Import) and node in self.tree.body
            if not top_level:
                return "os is bound somewhere other than a top-level 'import os'"
            for alias in node.names:
                if (alias.asname or alias.name.split(".")[0]) != "os":
                    continue
                if not (alias.asname is None and alias.name.split(".")[0] == "os"
                        or alias.asname == "os" and alias.name == "os"):
                    return "os is bound to something other than the os module"
        for node in ast.walk(self.tree):
            if isinstance(node, ast.Import):
                for alias in node.names:
                    if alias.name == "os" and alias.asname not in (None, "os"):
                        return "the os module is also imported under another name"
            elif isinstance(node, ast.ImportFrom) and node.module == "os" and any(
                    alias.name in ("environ", "*") for alias in node.names):
                return "os.environ is also imported under another name"
        return None

    def check_dict(self):
        if binders(self.tree, "dict"):
            return "the name dict is bound in this file, so it may not be the builtin"
        for node in ast.walk(self.tree):
            if is_name(node, "__builtins__") or (isinstance(node, ast.Import) and any(
                    alias.name == "builtins" for alias in node.names)) or (
                    isinstance(node, ast.ImportFrom) and node.module == "builtins"):
                return "the builtins module is reachable from this file"
        return None

    def check_environ_uses(self):
        for node in ast.walk(self.tree):
            if isinstance(node, ast.Attribute) and node.attr == "unsetenv" and is_name(node.value, "os"):
                return "os.unsetenv is used in this file"
            if is_environ_attribute(node) and not self.is_safe_use(node):
                return f"os.environ is used in a way that may remove keys (line {node.lineno})"
        return None

    def is_safe_use(self, node) -> bool:
        parent = self.parents[node]
        if isinstance(parent, ast.Subscript) and parent.value is node:
            return isinstance(parent.ctx, (ast.Load, ast.Store))
        if isinstance(parent, ast.Attribute) and parent.value is node:
            call = self.parents[parent]
            return (parent.attr in SAFE_METHODS and isinstance(call, ast.Call)
                    and call.func is parent)
        if isinstance(parent, ast.Dict):
            return any(key is None and value is node for key, value in zip(parent.keys, parent.values))
        if isinstance(parent, ast.Call):
            return (is_name(parent.func, "dict") and self.dict_reason is None
                    and bool(parent.args) and parent.args[0] is node)
        if isinstance(parent, ast.Compare):
            return node in parent.comparators and all(
                isinstance(op, (ast.In, ast.NotIn)) for op in parent.ops)
        return False

    def own_scope(self, node):
        """Return the function whose own scope evaluates ``node``, or None for any other scope."""
        child, parent = node, self.parents.get(node)
        while parent is not None:
            if isinstance(parent, FUNCTIONS):
                return parent if child in parent.body else None
            if isinstance(parent, (ast.Module, ast.arguments)) or isinstance(parent, SCOPES):
                return None
            child, parent = parent, self.parents.get(parent)
        return None


def is_parent_environment_expression(node, facts: FileFacts):
    """Return None when ``node`` is ``os.environ`` or an inline copy of it, else the reason."""
    if is_environ_attribute(node):
        return facts.environ_reason
    if isinstance(node, ast.Call):
        function = node.func
        if (is_name(function, "dict") and len(node.args) == 1 and not node.keywords
                and is_environ_attribute(node.args[0])):
            return facts.dict_reason or facts.environ_reason
        if (isinstance(function, ast.Attribute) and function.attr == "copy" and not node.args
                and not node.keywords and is_environ_attribute(function.value)):
            return facts.environ_reason
    return "the spread is not os.environ or a copy of it"


def local_copy_reason(name: ast.Name, call, facts: FileFacts):
    """Return None when ``name`` is a function-local copy of the environment that is bound once."""
    function = facts.own_scope(call)
    if function is None:
        return "a spread of a name is accepted only directly in a function body"
    bound = binders(function, name.id)
    if len(bound) != 1:
        return f"{name.id} is not bound exactly once in the function"
    assignment = facts.parents.get(bound[0])
    if not (isinstance(bound[0], ast.Name) and isinstance(assignment, (ast.Assign, ast.AnnAssign))
            and assignment.value is not None
            and (assignment.targets == [bound[0]] if isinstance(assignment, ast.Assign)
                 else assignment.target is bound[0])
            and facts.own_scope(assignment) is function):
        return f"{name.id} is not bound by a plain assignment in the function's own scope"
    if not isinstance(assignment.value, ast.Call):
        return f"{name.id} is not bound to os.environ.copy() or dict(os.environ)"
    reason = is_parent_environment_expression(assignment.value, facts)
    if reason:
        return reason
    for node in ast.walk(function):
        if is_name(node, name.id) and isinstance(node.ctx, ast.Load):
            parent = facts.parents[node]
            safe = (
                (isinstance(parent, ast.Dict) and any(
                    key is None and item is node for key, item in zip(parent.keys, parent.values)))
                or (isinstance(parent, ast.Subscript) and parent.value is node
                    and isinstance(parent.ctx, (ast.Load, ast.Store)))
                or (isinstance(parent, ast.Attribute) and parent.value is node
                    and parent.attr in SAFE_METHODS and isinstance(facts.parents[parent], ast.Call)
                    and facts.parents[parent].func is parent))
            if not safe:
                return f"{name.id} is used in a way that may alias or empty it (line {node.lineno})"
    return None


def spread_reason(value, call, facts: FileFacts, relative: str):
    """Return None when the spread of ``value`` provably inherits the parent environment."""
    if (relative, ast.unparse(value)) in ALLOWED_SPREADS:
        return None
    if isinstance(value, ast.Name):
        return local_copy_reason(value, call, facts)
    return is_parent_environment_expression(value, facts)


def refusal_for(env: ast.Dict, call, facts: FileFacts, relative: str):
    """Return None when the env dict inherits, else why none of its spreads is accepted."""
    reasons = [spread_reason(value, call, facts, relative)
               for key, value in zip(env.keys, env.values) if key is None]
    if any(reason is None for reason in reasons):
        return None
    return (reasons[0] if reasons else "a literal env dict replaces the parent environment") \
        + "; " + ADVICE


def flagged_calls(tree, relative: str):
    """Yield (line, reason) for each subprocess call whose literal env dict is not accepted."""
    facts = FileFacts(tree)
    for node in ast.walk(tree):
        if (isinstance(node, ast.Call) and isinstance(node.func, ast.Attribute)
                and node.func.attr in CALLS and is_name(node.func.value, "subprocess")):
            for keyword in node.keywords:
                if keyword.arg == "env" and isinstance(keyword.value, ast.Dict):
                    reason = refusal_for(keyword.value, node, facts, relative)
                    if reason is not None:
                        yield node.lineno, reason


def replaced_environments(root: Path):
    """Yield (path, line, reason) for literal env dicts that do not provably spread the parent environment."""
    for top in SCANNED:
        for path in sorted((root / top).rglob("*.py")):
            relative = path.relative_to(root).as_posix()
            if relative in ALLOWED:
                continue
            try:
                tree = ast.parse(path.read_text(encoding="utf-8"), filename=relative)
            except (SyntaxError, UnicodeDecodeError):
                continue
            for line, reason in sorted(flagged_calls(tree, relative)):
                yield relative, line, reason


class SubprocessEnvironmentTests(unittest.TestCase):
    def test_subprocess_calls_inherit_the_parent_environment(self):
        found = [f"{path}:{line}: {reason}" for path, line, reason in replaced_environments(ROOT)]
        self.assertEqual(found, [], "subprocess env= replaces the parent environment (#1618, #1631)")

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
            found = list(replaced_environments(root))
            self.assertEqual([(path, line) for path, line, _ in found], [("tools/bad.py", 2)])
            self.assertIn(ADVICE, found[0][2])

    def results(self, source: str, allowed_spreads=None):
        import tempfile
        from unittest import mock
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "tools").mkdir()
            (root / "test").mkdir()
            (root / "tools" / "case.py").write_text(source, encoding="utf-8")
            with mock.patch.dict(ALLOWED_SPREADS, allowed_spreads or {}):
                return [(line, reason) for _, line, reason in replaced_environments(root)]

    def flagged(self, source: str, allowed_spreads=None):
        return [line for line, _ in self.results(source, allowed_spreads)]

    def assertRefused(self, source: str, count: int = 1):
        results = self.results(source)
        self.assertEqual(len(results), count, source)
        for _, reason in results:
            self.assertIn(ADVICE, reason)

    def assertAccepted(self, source: str):
        self.assertEqual(self.results(source), [], source)

    def spread_source(self, setup: str, spread: str = "{**base}") -> str:
        return ("import os, subprocess\ndef run():\n"
                f"    {setup}\n    subprocess.run(['x'], env={spread})\n")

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
            "dict of environ with an override": "env={**dict(os.environ, A='1')}",
            "dict of a copy": "env={**dict(os.environ.copy())}",
        }
        for label, env in refused.items():
            with self.subTest(label):
                self.assertEqual(
                    self.flagged(f"import os, subprocess\nsubprocess.run(['x'], {env})\n"), [2])

    def test_detector_refuses_a_local_name_it_cannot_prove(self):
        setups = {
            "assigned from a literal": "base = {'PATH': '/bin'}",
            "assigned from a call": "base = build()",
            "unassigned": "pass",
            "one unprovable assignment": "base = os.environ.copy()\n    base = {'PATH': '/bin'}",
            "assigned twice from the environment": "base = os.environ.copy()\n    base = dict(os.environ)",
            "loop target": "for base in items:\n        pass",
            "tuple target": "base, other = os.environ.copy(), {}",
            "chained assignment": "other = base = os.environ.copy()",
            "context manager": "with open_env() as base:\n        pass",
            "bound to os.environ itself": "base = os.environ",
            "copy of another copy": "first = os.environ.copy()\n    base = dict(first)",
            "dict comprehension": "base = {k: v for k, v in os.environ.items()}",
            "augmented assignment": "base = os.environ.copy()\n    base |= {'A': '1'}",
            "annotation without a value": "base: dict",
            "deleted": "base = os.environ.copy()\n    del base",
            "global declaration": "global base\n    base = os.environ.copy()",
            "except target": "base = os.environ.copy()\n    try:\n        pass\n    except Exception as base:\n        pass",
            "import binding": "base = os.environ.copy()\n    import json as base",
            "function named like the name": "base = os.environ.copy()\n    def base(): pass",
            "class named like the name": "base = os.environ.copy()\n    class base: pass",
            "match capture": "base = os.environ.copy()\n    match 1:\n        case base:\n            pass",
        }
        for label, setup in setups.items():
            with self.subTest(label):
                self.assertRefused(self.spread_source(setup))
        with self.subTest("parameter"):
            self.assertRefused(
                "import subprocess\ndef run(base):\n    subprocess.run(['x'], env={**base})\n")
        with self.subTest("module level name used in a function"):
            self.assertRefused("import os, subprocess\nbase = os.environ.copy()\ndef run():\n"
                               "    subprocess.run(['x'], env={**base})\n")
        with self.subTest("module level name used at module level"):
            self.assertRefused("import os, subprocess\nbase = os.environ.copy()\n"
                               "subprocess.run(['x'], env={**base})\n")
        with self.subTest("name from an enclosing function"):
            self.assertRefused("import os, subprocess\ndef outer():\n    base = os.environ.copy()\n"
                               "    def inner():\n        subprocess.run(['x'], env={**base})\n")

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
                self.assertAccepted(f"import os, subprocess\nsubprocess.run(['x'], {env})\n")

    def test_detector_accepts_a_local_name_assigned_from_the_parent_environment(self):
        bodies = {
            "os.environ.copy()": "base = os.environ.copy()",
            "dict(os.environ)": "base = dict(os.environ)",
            "annotated": "base: dict = os.environ.copy()",
            "item assignment": "base = os.environ.copy()\n    base['A'] = '1'",
            "update": "base = os.environ.copy()\n    base.update({'A': '1'})",
            "setdefault": "base = os.environ.copy()\n    base.setdefault('A', '1')",
            "item read": "base = os.environ.copy()\n    value = base['A']\n    value = base.get('B')",
            "copy of the copy": "base = os.environ.copy()\n    value = base.copy()",
            "unrelated mapping cleared": "base = os.environ.copy()\n    other = {}\n    other.clear()",
            "assignment in a branch": "if flag:\n        base = os.environ.copy()\n    else:\n        raise SystemExit",
            "an unrelated name used by a comprehension": (
                "base = os.environ.copy()\n    [item for item in names]"),
            "a different spread name in another function": (
                "base = os.environ.copy()\n    def other():\n        base2 = {}\n        base2.clear()"),
        }
        for label, body in bodies.items():
            with self.subTest(label):
                self.assertAccepted(self.spread_source(body, "{**base, 'B': '2'}"))
        with self.subTest("method with its own copy"):
            self.assertAccepted("import os, subprocess\nclass Holder:\n    def run(self):\n"
                                "        base = os.environ.copy()\n"
                                "        subprocess.run(['x'], env={**base})\n")
        with self.subTest("global declared by another function does not touch the local"):
            self.assertAccepted("import os, subprocess\ndef other():\n    global base\n"
                                "    base = {}\ndef run():\n    base = os.environ.copy()\n"
                                "    subprocess.run(['x'], env={**base})\n")
        with self.subTest("async function"):
            self.assertAccepted("import os, subprocess\nasync def run():\n    base = os.environ.copy()\n"
                                "    subprocess.run(['x'], env={**base})\n")

    def test_detector_refuses_a_local_name_used_in_a_nested_scope(self):
        calls = {
            "list comprehension": "[subprocess.run(['x'], env={**base}) for _ in envs]",
            "generator": "list(subprocess.run(['x'], env={**base}) for _ in envs)",
            "lambda": "(lambda: subprocess.run(['x'], env={**base}))()",
            "comprehension target": "[subprocess.run(['x'], env={**base}) for base in envs]",
            "nested function": "def inner():\n        subprocess.run(['x'], env={**base})\n    inner()",
            "class body": "class Holder:\n        subprocess.run(['x'], env={**base})",
            "default argument of a nested function": (
                "def inner(env=subprocess.run(['x'], env={**base})):\n        pass"),
        }
        for label, call in calls.items():
            with self.subTest(label):
                source = ("import os, subprocess\ndef run():\n    base = os.environ.copy()\n"
                          f"    {call}\n")
                self.assertRefused(source)

    def test_detector_refuses_a_local_name_that_is_aliased_or_emptied(self):
        setups = {
            "clear": "base = os.environ.copy()\n    base.clear()",
            "pop": "base = os.environ.copy()\n    base.pop('PYTHONPATH')",
            "popitem": "base = os.environ.copy()\n    base.popitem()",
            "dunder delitem": "base = os.environ.copy()\n    base.__delitem__('PATH')",
            "del item": "base = os.environ.copy()\n    del base['SystemRoot']",
            "del item among others": "base = os.environ.copy()\n    del other['A'], base['B']",
            "clear after the spread source is built": "base = dict(os.environ)\n    base.clear()",
            "alias then clear the alias": "base = os.environ.copy()\n    alias = base\n    alias.clear()",
            "alias through a tuple": "base = os.environ.copy()\n    alias, n = base, 1\n    alias.clear()",
            "alias through an annotation": "base = os.environ.copy()\n    alias: dict = base\n    alias.clear()",
            "alias through a walrus": "base = os.environ.copy()\n    (alias := base).clear()",
            "passed to a function": "base = os.environ.copy()\n    scrub(base)",
            "passed as a keyword": "base = os.environ.copy()\n    scrub(env=base)",
            "stored on an object": "base = os.environ.copy()\n    holder.env = base",
            "stored in a list": "base = os.environ.copy()\n    holder = [base]",
            "returned": "base = os.environ.copy()\n    return base",
            "clear in a nested function": (
                "base = os.environ.copy()\n    def scrub():\n        base.clear()\n    scrub()"),
            "clear in a comprehension": "base = os.environ.copy()\n    [base.clear() for _ in names]",
            "pop in a branch": "base = os.environ.copy()\n    if flag:\n        base.pop('A')",
            "unknown method": "base = os.environ.copy()\n    base.frobnicate()",
            "double star call": "base = os.environ.copy()\n    scrub(**base)",
            "walrus rebinding in a comprehension": (
                "base = os.environ.copy()\n    [(alias := base) for base in [{}]]"),
            "nonlocal write from a nested class": (
                "base = os.environ.copy()\n    class Holder:\n        nonlocal base\n        base = {}"),
            "nonlocal write from a nested function": (
                "base = os.environ.copy()\n    def swap():\n        nonlocal base\n        base = {}\n    swap()"),
            "class attribute of the same name": (
                "base = os.environ.copy()\n    class Holder:\n        base = {}"),
        }
        for label, setup in setups.items():
            with self.subTest(label):
                self.assertRefused(self.spread_source(setup))
        with self.subTest("spread of the alias is refused too"):
            self.assertRefused(self.spread_source(
                "base = os.environ.copy()\n    alias = base", "{**alias}"))

    def test_detector_refuses_os_environ_that_loses_keys_anywhere_in_the_file(self):
        mutations = {
            "pop": "os.environ.pop('PYTHONPATH')",
            "pop with default": "os.environ.pop('PYTHONPATH', None)",
            "clear": "os.environ.clear()",
            "popitem": "os.environ.popitem()",
            "dunder delitem": "os.environ.__delitem__('PATH')",
            "del item": "del os.environ['PATH']",
            "del among others": "del cache['A'], os.environ['PATH']",
            "unsetenv": "os.unsetenv('PATH')",
            "replaced": "os.environ = {}",
            "passed to a function": "scrub(os.environ)",
            "aliased": "environment = os.environ",
            "aliased in a tuple": "environment, other = os.environ, 1",
            "returned from a function": "def get():\n    return os.environ",
            "unknown method": "os.environ.frobnicate()",
            "patched with clear": "mock.patch.dict(os.environ, {}, clear=True)",
        }
        for label, mutation in mutations.items():
            for where, template in (
                    ("before the call", "import os, subprocess\n{m}\n{call}\n"),
                    ("after the call", "import os, subprocess\n{call}\n{m}\n"),
                    ("in another function", "import os, subprocess\ndef other():\n    {m}\n{call}\n")):
                with self.subTest(f"{label} {where}"):
                    mutation_text = mutation.replace("\n", "\n    ") if "other" in where else mutation
                    source = template.format(
                        m=mutation_text, call="subprocess.run(['x'], env={**os.environ, 'A': '1'})")
                    self.assertRefused(source)
        for label, call in {
                "dict(os.environ)": "subprocess.run(['x'], env={**dict(os.environ)})",
                "os.environ.copy()": "subprocess.run(['x'], env={**os.environ.copy()})"}.items():
            with self.subTest(f"copy forms are refused after a pop: {label}"):
                self.assertRefused(f"import os, subprocess\nos.environ.pop('A')\n{call}\n")
        with self.subTest("a local copy is refused after a pop of os.environ"):
            self.assertRefused(self.spread_source(
                "base = os.environ.copy()\n    os.environ.pop('A')"))

    def test_detector_accepts_os_environ_that_is_only_read_or_extended(self):
        uses = {
            "get": "value = os.environ.get('A')",
            "item read": "value = os.environ['A']",
            "item write": "os.environ['A'] = '1'",
            "setdefault": "os.environ.setdefault('A', '1')",
            "update": "os.environ.update({'A': '1'})",
            "membership": "found = 'A' in os.environ",
            "copy": "snapshot = os.environ.copy()",
            "dict copy": "snapshot = dict(os.environ)",
            "keys": "names = os.environ.keys()",
            "unrelated clear": "other = {}\nother.clear()",
            "unrelated pop": "cache.pop('A', None)",
        }
        for label, use in uses.items():
            with self.subTest(label):
                self.assertAccepted("import os, subprocess\n" + use + "\n"
                                    "subprocess.run(['x'], env={**os.environ, 'A': '1'})\n")

    def test_detector_refuses_a_spread_when_os_is_not_the_imported_module(self):
        direct = "subprocess.run(['x'], env={**os.environ, 'A': '1'})\n"
        cases = {
            "parameter": f"import os, subprocess\ndef run(os):\n    {direct}",
            "keyword only parameter": f"import os, subprocess\ndef run(*, os):\n    {direct}",
            "parameter of an unrelated function": (
                f"import os, subprocess\ndef other(os):\n    return os\ndef run():\n    {direct}"),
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
            "comprehension target elsewhere": (
                f"import os, subprocess\ndef run():\n    [1 for os in fakes]\n    {direct}"),
            "module rebinding after the import": f"import os, subprocess\nos = fake()\n{direct}",
            "module rebinding from a function": (
                "import os, subprocess\ndef swap():\n    global os\n    os = fake()\n"
                f"def run():\n    {direct}"),
            "module level alias only": f"import os as o, subprocess\n{direct}",
            "alias next to the module": f"import os, subprocess\nimport os as o\n{direct}",
            "os.path imported under the name os": f"import os.path as os, subprocess\n{direct}",
            "from import at module level": f"from fake import os\nimport subprocess\n{direct}",
            "star import": f"import os, subprocess\nfrom fake import *\n{direct}",
            "environ imported by name": f"import os, subprocess\nfrom os import environ\n{direct}",
            "conditional rebinding": (
                f"import subprocess\ntry:\n    import os\nexcept ImportError:\n    os = None\n{direct}"),
            "conditional import": f"import subprocess\nif True:\n    import os\n{direct}",
            "never imported": f"import subprocess\n{direct}",
            "import only inside the function": (
                f"import subprocess\ndef run():\n    import os\n    {direct}"),
            "enclosing function parameter": (
                "import os, subprocess\ndef outer(os):\n    def inner():\n"
                f"        {direct}"),
            "match capture": (
                f"import os, subprocess\ndef run():\n    match fake():\n        case os:\n            pass\n"
                f"    {direct}"),
            "deleted": f"import os, subprocess\ndef run():\n    del os\n    {direct}",
            "class level import in a comprehension": (
                "import subprocess\nimport fakeos as os\nclass Holder:\n    import os\n"
                "    [subprocess.run(['x'], env={**os.environ}) for _ in range(1)]\n"),
        }
        for label, source in cases.items():
            with self.subTest(label):
                self.assertRefused(source)
        with self.subTest("shadowed os through a local alias"):
            self.assertRefused("import os, subprocess\ndef run(os):\n    base = os.environ.copy()\n"
                               "    subprocess.run(['x'], env={**base})\n")

    def test_detector_accepts_os_that_resolves_to_the_imported_module(self):
        direct = "subprocess.run(['x'], env={**os.environ, 'A': '1'})\n"
        cases = {
            "module import": f"import os, subprocess\ndef run():\n    {direct}",
            "module import at the call": f"import os, subprocess\n{direct}",
            "import of a submodule": f"import os.path, subprocess\ndef run():\n    {direct}",
            "explicit self alias": f"import os as os, subprocess\ndef run():\n    {direct}",
            "import repeated": f"import os\nimport os\nimport subprocess\ndef run():\n    {direct}",
            "call in a comprehension": (
                f"import os, subprocess\n[subprocess.run(['x'], env={{**os.environ}}) for _ in range(1)]\n"),
            "call in a class body": (
                f"import os, subprocess\nclass Holder:\n    {direct}"),
            "call in a lambda": (
                "import os, subprocess\nrun = lambda: subprocess.run(['x'], env={**os.environ})\n"),
        }
        for label, source in cases.items():
            with self.subTest(label):
                self.assertAccepted(source)

    def test_detector_refuses_dict_that_may_not_be_the_builtin(self):
        spreads = ("env={**dict(os.environ)}", "env={**dict(os.environ), 'A': '1'}")
        setups = {
            "parameter": "def run(dict):\n    {call}",
            "keyword only parameter": "def run(*, dict):\n    {call}",
            "local function": "def run():\n    def dict(value): return {{}}\n    {call}",
            "module function": "def dict(value): return {{}}\n{call}",
            "module assignment": "dict = lambda value: {{}}\n{call}",
            "import": "from fake import dict\n{call}",
            "class": "class dict: pass\n{call}",
            "loop target": "for dict in fakes:\n    {call}",
            "star import": "from fake import *\n{call}",
            "builtins import": "import builtins\n{call}",
            "builtins name": "__builtins__['dict'] = fake\n{call}",
            "used by an unrelated function": (
                "def other(dict):\n    return dict\ndef run():\n    {call}"),
            "local copy": "def run(dict):\n    base = dict(os.environ)\n    {call2}",
        }
        for spread in spreads:
            for label, template in setups.items():
                with self.subTest(f"{label}: {spread}"):
                    call = f"subprocess.run(['x'], {spread})"
                    call2 = "subprocess.run(['x'], env={**base})"
                    source = "import os, subprocess\n" + template.format(call=call, call2=call2)
                    self.assertRefused(source)
        with self.subTest("a local copy built with a shadowed dict"):
            self.assertRefused(
                "import os, subprocess\ndef dict(value):\n    return {}\ndef run():\n"
                "    base = dict(os.environ)\n    subprocess.run(['x'], env={**base})\n")
        with self.subTest("os.environ.copy() does not need the builtin dict"):
            self.assertAccepted(
                "import os, subprocess\ndef dict(value):\n    return {}\n"
                "subprocess.run(['x'], env={**os.environ.copy()})\n")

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
            self.assertIn(expression, (ROOT / relative).read_text(encoding="utf-8"), relative)

    def test_allowlisted_spreads_are_exactly_the_reviewed_ones(self):
        self.assertEqual(
            sorted(ALLOWED_SPREADS),
            [("tools/blender/authoring/extension/broker.py", "os.environ"),
             ("tools/ci/changed_tus.py", "os.environ")])
        self.assertEqual(sorted(ALLOWED), ["tools/ci/self_hosted_admission.py"])

    def test_accepted_spread_shapes_are_exactly_the_documented_ones(self):
        # A review that finds a hole must add a refusal, not an accepted shape. Changing this list
        # needs the module docstring, ACCEPTED_SHAPES and this pin to change together.
        self.assertEqual(
            [name for name, _ in ACCEPTED_SHAPES],
            ["os.environ",
             "dict(os.environ)",
             "os.environ.copy()",
             "function-local name bound once to os.environ.copy()",
             "function-local name bound once to dict(os.environ)"])
        for name, example in ACCEPTED_SHAPES:
            with self.subTest(name):
                if example.startswith("{"):
                    source = f"import os, subprocess\nsubprocess.run(['x'], env={example})\n"
                else:
                    source = self.spread_source(example)
                self.assertAccepted(source)
        docstring = __doc__ or ""
        for needle in ("os.environ", "dict(os.environ)", "os.environ.copy()", "bound exactly once"):
            self.assertIn(needle, docstring)
        # Every accepted example stays accepted only with its guards: spot-check the refusals that
        # each shape's guard exists for.
        guarded = {
            "os.environ": "import os, subprocess\nos.environ.clear()\n"
                          "subprocess.run(['x'], env={**os.environ})\n",
            "dict(os.environ)": "import os, subprocess\ndict = fake\n"
                                "subprocess.run(['x'], env={**dict(os.environ)})\n",
            "os.environ.copy()": "import subprocess\nimport fake as os\n"
                                 "subprocess.run(['x'], env={**os.environ.copy()})\n",
            "function-local name bound once to os.environ.copy()": self.spread_source(
                "base = os.environ.copy()\n    base = os.environ.copy()"),
            "function-local name bound once to dict(os.environ)": self.spread_source(
                "base = dict(os.environ)\n    alias = base"),
        }
        self.assertEqual(sorted(guarded), sorted(name for name, _ in ACCEPTED_SHAPES))
        for name, source in guarded.items():
            with self.subTest(f"guard of {name}"):
                self.assertRefused(source)

    def test_every_review_repro_of_1677_is_refused(self):
        for label, source in ISSUE_1677_REPROS.items():
            with self.subTest(label):
                self.assertRefused(source)


# One case per bullet of #1677, written as the review described it. The mapping of each bullet to
# the fail-closed rule that refuses it is in the pull request description.
ISSUE_1677_REPROS = {
    "bullet 1 (correctness 240): comprehension in a class body, module base is empty": (
        "import os, subprocess\nbase = {}\nclass Holder:\n    base = os.environ.copy()\n"
        "    [subprocess.run(['x'], env={**base}) for _ in range(1)]\n"),
    "bullet 2 (correctness 204): walrus target survives a shadowing comprehension": (
        "import os, subprocess\ndef run():\n    base = os.environ.copy()\n"
        "    [(alias := base) for base in [{}]]\n    subprocess.run(['x'], env={**alias})\n"),
    "bullet 3 (correctness 85): nonlocal write from a nested class": (
        "import os, subprocess\ndef run():\n    base = os.environ.copy()\n    class Holder:\n"
        "        nonlocal base\n        base = {}\n    subprocess.run(['x'], env={**base})\n"),
    "bullet 4 (correctness 174): alias then clear": (
        "import os, subprocess\ndef run():\n    base = os.environ.copy()\n    alias = base\n"
        "    alias.clear()\n    subprocess.run(['x'], env={**base})\n"),
    "bullet 5 (correctness 193): dict parameter": (
        "import os, subprocess\ndef run(dict):\n    subprocess.run(['x'], env={**dict(os.environ)})\n"),
    "bullet 5 (correctness 193): dict local function": (
        "import os, subprocess\ndef run():\n    def dict(value):\n        return {}\n"
        "    subprocess.run(['x'], env={**dict(os.environ)})\n"),
    "bullet 6 (determinism 201): alias then clear before the spread": (
        "import os, subprocess\ndef run():\n    base = os.environ.copy()\n    alias = base\n"
        "    alias.clear()\n    subprocess.run(['x'], env={**base, 'A': '1'})\n"),
    "bullet 7 (determinism 230): class attribute proves a comprehension spread": (
        "import os, subprocess\nbase = {'PATH': '/bin'}\nclass Holder:\n    base = os.environ.copy()\n"
        "    [subprocess.run(['x'], env={**base}) for _ in range(1)]\n"),
    "bullet 8 (portability 240): class-local os import used by a comprehension": (
        "import subprocess\nimport fakeos as os\nclass Holder:\n    import os\n"
        "    [subprocess.run(['x'], env={**os.environ}) for _ in range(1)]\n"),
    "bullet 9 (portability 193): shadowed dict": (
        "import os, subprocess\ndef dict(value):\n    return {}\n"
        "subprocess.run(['x'], env={**dict(os.environ)})\n"),
    "bullet 10 (tests 189): direct os.environ after a pop": (
        "import os, subprocess\nos.environ.pop('PYTHONPATH')\n"
        "subprocess.run(['x'], env={**os.environ})\n"),
}


if __name__ == "__main__":
    sys.exit(unittest.main())
