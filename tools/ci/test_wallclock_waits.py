"""Python tests under tools/ and test/ must tolerate a busy host.

The floor is ``HANG_GUARD_SECONDS`` for subprocess.run, check_output, check_call,
communicate and wait. The check applies to all wait methods because it does not
infer the receiver's type. Join, acquire and result retain the lower
``MINIMUM_SECONDS`` floor.

The check sees:

* a numeric literal as the ``timeout=`` keyword, or a positional argument on
  wait methods (the second argument of ``acquire``, which takes ``blocking`` first);
* a name bound exactly once in the file, at module level, to a numeric value,
  and arithmetic over such values, so a constant cannot hide a short limit.
  Assignments may be annotated, chained name targets, or flat tuple/list
  unpacking from a tuple/list of equal length without starred elements.

It does not model anything else: a timeout that comes from a parameter, an
attribute or a call is not inspected. Augmented assignments, walrus assignments,
class-level constants (including attribute access) and names bound in function
scope are not resolved; a name bound more than once is never a known constant.
``acquire(False)`` and ``acquire(blocking=False)`` do not wait and are not timeouts.

A short limit is correct only where the interval is the behaviour under test
or paces a polling loop. That line, or any line of the same call, carries
a comment ``# short-wait: <reason>`` naming why the limit is short. The marker is
read from real comments only, never from a string. A bare marker without a reason
does not count.
"""

import ast
import importlib.util
import io
import operator
import re
import sys
import tempfile
import tokenize
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/ci"))
from hang_guard import HANG_GUARD_SECONDS, MINIMUM_SECONDS  # noqa: E402


SUBPROCESS_CALLS = frozenset({"run", "check_output", "check_call"})
WAIT_FLOORS = {
    "communicate": HANG_GUARD_SECONDS,
    "wait": HANG_GUARD_SECONDS,
    "join": MINIMUM_SECONDS,
    "acquire": MINIMUM_SECONDS,
    "result": MINIMUM_SECONDS,
}
MARKER = re.compile(r"#\s*short-wait:\s*(\S.{7,})")
OPERATIONS = {ast.Add: operator.add, ast.Sub: operator.sub, ast.Mult: operator.mul,
              ast.Div: operator.truediv, ast.FloorDiv: operator.floordiv}


def is_number(value):
    return isinstance(value, (int, float)) and not isinstance(value, bool)


def module_constants(tree):
    """Names bound exactly once in the whole file, at module level, to a number."""
    declarations = {node.target for node in ast.walk(tree)
                    if isinstance(node, ast.AnnAssign) and node.value is None
                    and isinstance(node.target, ast.Name)}
    stores = {}
    for node in ast.walk(tree):
        if (isinstance(node, ast.Name) and isinstance(node.ctx, (ast.Store, ast.Del))
                and node not in declarations):
            stores[node.id] = stores.get(node.id, 0) + 1
        elif isinstance(node, ast.arg):
            stores[node.arg] = stores.get(node.arg, 0) + 2
    constants = {}
    for node in tree.body:
        if (isinstance(node, ast.AnnAssign) and node.value is not None
                and isinstance(node.target, ast.Name)):
            bindings = [(node.target, node.value)]
        elif isinstance(node, ast.Assign) and all(isinstance(target, ast.Name)
                                                  for target in node.targets):
            bindings = [(target, node.value) for target in node.targets]
        elif (isinstance(node, ast.Assign) and len(node.targets) == 1
                and isinstance(node.targets[0], (ast.Tuple, ast.List))
                and isinstance(node.value, (ast.Tuple, ast.List))
                and len(node.targets[0].elts) == len(node.value.elts)
                and all(isinstance(target, ast.Name) for target in node.targets[0].elts)
                and not any(isinstance(value, ast.Starred) for value in node.value.elts)):
            bindings = list(zip(node.targets[0].elts, node.value.elts))
        else:
            continue
        # Evaluate every right-hand value before binding any of this assignment's names.
        resolved = [(target.id, evaluate(value, constants)) for target, value in bindings
                    if stores.get(target.id) == 1]
        constants.update((name, value) for name, value in resolved if value is not None)
    return constants


def evaluate(node, constants):
    """The numeric value of a literal, a known constant or arithmetic over them, else None."""
    if isinstance(node, ast.Constant):
        return node.value if is_number(node.value) else None
    if isinstance(node, ast.Name):
        return constants.get(node.id)
    if isinstance(node, ast.UnaryOp) and isinstance(node.op, (ast.USub, ast.UAdd)):
        operand = evaluate(node.operand, constants)
        if operand is None:
            return None
        return -operand if isinstance(node.op, ast.USub) else operand
    if isinstance(node, ast.BinOp) and type(node.op) in OPERATIONS:
        left, right = evaluate(node.left, constants), evaluate(node.right, constants)
        if left is None or right is None:
            return None
        try:
            return OPERATIONS[type(node.op)](left, right)
        except ArithmeticError:
            return None
    return None


def comments_by_line(source):
    comments = {}
    for token in tokenize.generate_tokens(io.StringIO(source).readline):
        if token.type == tokenize.COMMENT:
            comments[token.start[0]] = token.string
    return comments


def subprocess_imports(tree):
    modules = {"subprocess"}
    functions = {}
    for node in ast.walk(tree):
        if isinstance(node, ast.Import):
            modules.update(alias.asname or alias.name for alias in node.names
                           if alias.name == "subprocess")
        elif isinstance(node, ast.ImportFrom) and node.module == "subprocess":
            functions.update((alias.asname or alias.name, alias.name) for alias in node.names
                             if alias.name in SUBPROCESS_CALLS)
    return modules, functions


def call_name(call, modules, functions):
    function = call.func
    if isinstance(function, ast.Attribute):
        if (function.attr in SUBPROCESS_CALLS and isinstance(function.value, ast.Name)
                and function.value.id in modules):
            return function.attr
        return function.attr if function.attr in WAIT_FLOORS else None
    if isinstance(function, ast.Name):
        if function.id in functions:
            return functions[function.id]
        return function.id if function.id in WAIT_FLOORS else None
    return None


def timeout_floor(name):
    return HANG_GUARD_SECONDS if name in SUBPROCESS_CALLS else WAIT_FLOORS[name]


def timeout_arguments(call, name):
    arguments = [keyword.value for keyword in call.keywords if keyword.arg == "timeout"]
    if name in SUBPROCESS_CALLS:
        return arguments
    positional = call.args[1:2] if name == "acquire" else call.args
    return arguments + list(positional)


def violations(source):
    """(line, call name, seconds) for each unmarked timeout below the floor."""
    tree = ast.parse(source)
    constants = module_constants(tree)
    modules, functions = subprocess_imports(tree)
    comments = None
    found = []
    for node in ast.walk(tree):
        if not isinstance(node, ast.Call):
            continue
        name = call_name(node, modules, functions)
        if name is None:
            continue
        seconds = [value for value in (evaluate(argument, constants)
                                       for argument in timeout_arguments(node, name))
                   if value is not None]
        short = [value for value in seconds if value < timeout_floor(name)]
        if not short:
            continue
        if comments is None:
            comments = comments_by_line(source)
        lines = range(node.lineno, (node.end_lineno or node.lineno) + 1)
        if any(MARKER.search(comments.get(line, "")) for line in lines):
            continue
        found.append((node.lineno, name, min(short)))
    return sorted(found)


def scanned_paths(root):
    yield from sorted((root / "tools").rglob("test_*.py"))
    # Standalone integration tests under test/ also run as scripts without a test_ prefix.
    yield from sorted((root / "test").rglob("*.py"))


def scan(root):
    report = []
    for path in scanned_paths(root):
        for line, name, seconds in violations(path.read_text(encoding="utf-8")):
            report.append(f"{path.relative_to(root).as_posix()}:{line}: {name}() waits "
                          f"{seconds:g} s, below the {timeout_floor(name)} s floor")
    return report


class WallClockWaitTests(unittest.TestCase):
    def test_scan_reports_short_child_waits_in_both_trees(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for name in ("tools/nested/test_cli.py", "test/nested/probe.py"):
                path = root / name
                path.parent.mkdir(parents=True)
                path.write_text("subprocess.run(argv, timeout=10)\n", encoding="utf-8")
            self.assertCountEqual(scan(root), [
                "tools/nested/test_cli.py:1: run() waits 10 s, below the 60 s floor",
                "test/nested/probe.py:1: run() waits 10 s, below the 60 s floor",
            ])

    def test_repository_has_no_short_unmarked_waits(self):
        paths = set(scanned_paths(ROOT))
        self.assertGreater(len(paths), 20)
        self.assertIn(ROOT / "tools/ci/test_asan_shards.py", paths)
        self.assertIn(ROOT / "tools/release/test_release_cut.py", paths)
        self.assertIn(ROOT / "test/persistence/region_recording_overwrite.py", paths)
        report = scan(ROOT)
        self.assertEqual(report, [], "short wall-clock waits make tests depend on host load; use a "
                                     "readiness signal or a generous hang guard, or mark the line "
                                     "'# short-wait: <reason>' where the limit is the assertion:\n"
                         + "\n".join(report))

    def test_the_failing_shapes_from_the_incident_are_flagged(self):
        source = ("process.communicate(timeout=2)\n"
                  "process.wait(timeout=2)\n"
                  "lock.acquire(timeout=2)\n"
                  "worker.join(2)\n"
                  "threading.Thread.join(writer, timeout=2)\n"
                  "future.result(timeout=2)\n"
                  "event.wait(0.001)\n")
        self.assertEqual([(line, name) for line, name, _ in violations(source)],
                         [(1, "communicate"), (2, "wait"), (3, "acquire"), (4, "join"),
                          (5, "join"), (6, "result"), (7, "wait")])

    def test_short_subprocess_timeout_requires_a_reason(self):
        call = "subprocess.run(argv, timeout=10)"
        self.assertEqual(violations(call), [(1, "run", 10)])
        self.assertEqual(violations(call + "  # short-wait: testing timeout handling"), [])

    def test_child_waits_reject_constants_below_the_hang_guard(self):
        source = ("LIMIT = 60 - 1\n"
                  "subprocess.run(argv, timeout=LIMIT)\n"
                  "subprocess.check_output(argv, timeout=LIMIT)\n"
                  "subprocess.check_call(argv, timeout=LIMIT)\n"
                  "process.communicate(timeout=LIMIT)\n"
                  "process.wait(timeout=LIMIT)\n")
        self.assertEqual(violations(source), [
            (2, "run", 59), (3, "check_output", 59), (4, "check_call", 59),
            (5, "communicate", 59), (6, "wait", 59),
        ])

    def test_subprocess_aliases_only_check_timeout_keywords(self):
        source = ("import subprocess as sp\n"
                  "from subprocess import check_output as capture, check_call\n"
                  "sp.run(argv, timeout=10)\n"
                  "capture(argv, timeout=10)\n"
                  "check_call(argv, timeout=10)\n"
                  "subprocess.run(argv, 0)\n"
                  "other.run(argv, timeout=10)\n")
        self.assertEqual(violations(source), [
            (3, "run", 10), (4, "check_output", 10), (5, "check_call", 10),
        ])

    def test_limits_at_or_above_the_floor_are_accepted(self):
        source = ("subprocess.run(argv, timeout=HANG_GUARD_SECONDS)\n"
                  "subprocess.run(argv, timeout=60)\n"
                  "process.communicate(timeout=60)\nprocess.wait(60)\n"
                  "worker.join(10)\nlock.acquire(timeout=10)\nfuture.result(10)\n")
        self.assertEqual(violations(source), [])

    def test_a_named_constant_cannot_hide_a_short_limit(self):
        source = "GUARD = 2\nprocess.wait(timeout=GUARD)\nprocess.wait(timeout=GUARD * 3)\n"
        self.assertEqual([(line, seconds) for line, _, seconds in violations(source)], [(2, 2), (3, 6)])
        self.assertEqual(violations("GUARD = 60\nprocess.wait(timeout=GUARD)\n"), [])
        # A name bound twice, or a parameter, is not a known constant.
        self.assertEqual(violations("GUARD = 2\nGUARD = 60\nprocess.wait(timeout=GUARD)\n"), [])
        self.assertEqual(violations("GUARD = 2\ndef f(GUARD):\n    process.wait(timeout=GUARD)\n"), [])

    def test_an_annotated_constant_cannot_hide_a_short_limit(self):
        source = "GUARD: int = 2\nprocess.wait(timeout=GUARD)\nprocess.wait(timeout=GUARD * 3)\n"
        self.assertEqual([(line, seconds) for line, _, seconds in violations(source)], [(2, 2), (3, 6)])
        self.assertEqual(violations("GUARD: int = 60\nprocess.wait(timeout=GUARD)\n"), [])
        self.assertEqual(violations("GUARD: int = 2\nGUARD = 60\nprocess.wait(timeout=GUARD)\n"), [])
        self.assertEqual(violations("GUARD: int = unknown\nprocess.wait(timeout=GUARD)\n"), [])

    def test_a_value_less_annotation_does_not_bind_a_name(self):
        for assignment in ("GUARD = 2", "GUARD: int = 2"):
            with self.subTest(assignment=assignment):
                source = "GUARD: int\n" + assignment + "\nprocess.wait(timeout=GUARD)\n"
                self.assertEqual(violations(source), [(3, "wait", 2)])
        self.assertEqual(violations("GUARD: int\nprocess.wait(timeout=GUARD)\n"), [])

    def test_chained_constants_cannot_hide_a_short_limit(self):
        source = "A = B = 2\nprocess.wait(timeout=A)\nprocess.wait(timeout=B * 3)\n"
        self.assertEqual(violations(source), [(2, "wait", 2), (3, "wait", 6)])
        self.assertEqual(violations("A = B = 60\nprocess.wait(timeout=B)\n"), [])
        self.assertEqual(violations("A = B = unknown\nprocess.wait(timeout=A)\n"), [])
        self.assertEqual(violations("A = B = 2\nA = B = 60\nprocess.wait(timeout=A)\n"), [])
        self.assertEqual(violations("A = B = 2\nA = 60\nprocess.wait(timeout=B)\n"), [(3, "wait", 2)])
        self.assertEqual(violations("A = obj.guard = 2\nprocess.wait(timeout=A)\n"), [])

    def test_unpacked_constants_cannot_hide_a_short_limit(self):
        for target in ("A, B", "[A, B]"):
            for value in ("2, 60", "[2, 60]"):
                with self.subTest(target=target, value=value):
                    source = (target + " = " + value + "\nprocess.wait(timeout=A)\n"
                              "process.wait(timeout=B)\nprocess.wait(timeout=A * 3)\n")
                    self.assertEqual(violations(source), [(2, "wait", 2), (4, "wait", 6)])
        self.assertEqual(violations("A, B = 60, 2\nA = 90\nprocess.wait(timeout=B)\n"), [(3, "wait", 2)])

    def test_unsupported_unpacking_is_not_resolved(self):
        assignments = ("A, *B = 2, 60", "A, B = 2, 60, 90", "A, B = [2]",
                       "A, B = values", "A, B = 2, *values", "A, obj.guard = 2, 60",
                       "A, (B, C) = 2, (60, 90)", "A, B = C, D = 2, 60")
        for assignment in assignments:
            with self.subTest(assignment=assignment):
                self.assertEqual(violations(assignment + "\nprocess.wait(timeout=A)\n"), [])
        self.assertEqual(violations("A, B = unknown, 60\nprocess.wait(timeout=A)\n"), [])
        self.assertEqual(violations("A, B = 2, A\nprocess.wait(timeout=B)\n"), [])
        self.assertEqual(violations("A, B = 2, 60\nA = 60\nprocess.wait(timeout=A)\n"), [])
        self.assertEqual(violations("A, A = 2, 2\nprocess.wait(timeout=A)\n"), [])

    def test_documented_constant_resolution_limits_are_not_flagged(self):
        sources = ("GUARD = 2\nGUARD += 1\nprocess.wait(timeout=GUARD)\n",
                   "(GUARD := 2)\nprocess.wait(timeout=GUARD)\n",
                   "process.wait(timeout=(GUARD := 2))\n",
                   "GUARD = 60\n(GUARD := 2)\nprocess.wait(timeout=GUARD)\n",
                   "class Cls:\n    GUARD = 2\nprocess.wait(timeout=Cls.GUARD)\n",
                   "class Cls:\n    GUARD: int = 2\nprocess.wait(timeout=GUARD)\n",
                   "class Cls:\n    GUARD: int = 2\n    def f(self):\n"
                   "        process.wait(timeout=self.GUARD)\n",
                   "def f():\n    GUARD = 2\n    process.wait(timeout=GUARD)\n",
                   "def f():\n    GUARD: int = 2\n    process.wait(timeout=GUARD)\n",
                   "obj.GUARD: int = 2\nprocess.wait(timeout=obj.GUARD)\n")
        for source in sources:
            with self.subTest(source=source):
                self.assertEqual(violations(source), [])

    def test_only_waits_on_a_literal_timeout_are_in_scope(self):
        source = ("time.sleep(2)\n"
                  "process.wait(timeout)\n"
                  "process.wait(timeout=self.limit)\n"
                  "process.wait()\n"
                  "', '.join(['a', 'b'])\n"
                  "lock.acquire(False)\n"
                  "lock.acquire(blocking=False)\n"
                  "process.wait(timeout=None)\n")
        self.assertEqual(violations(source), [])
        self.assertEqual([name for _, name, _ in violations("lock.acquire(True, 2)\n")], ["acquire"])

    def test_a_marker_with_a_reason_accepts_a_short_limit(self):
        source = ("process.wait(timeout=0)  # short-wait: must still be running, polled without waiting\n"
                  "worker.join(\n"
                  "    0.01)  # short-wait: pacing interval of a polling loop, not a limit\n")
        self.assertEqual(violations(source), [])

    def test_a_bare_or_misplaced_marker_does_not_count(self):
        source = ("process.wait(timeout=0)  # short-wait:\n"
                  "process.wait(timeout=0)  # short-wait: x\n"
                  "process.wait(timeout=0)  # short wait: must still be running\n"
                  "text = '# short-wait: must still be running'; process.wait(timeout=0)\n"
                  "# short-wait: must still be running\n"
                  "process.wait(timeout=0)\n")
        self.assertEqual([line for line, _, _ in violations(source)], [1, 2, 3, 4, 6])

    def test_check_is_registered_with_the_python_test_runner(self):
        spec = importlib.util.spec_from_file_location("ci_paths_for_wallclock", ROOT / "tools/ci/ci_paths.py")
        paths = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(paths)
        name = "tools/ci/test_wallclock_waits.py"
        self.assertEqual(paths.PYTHON_TESTS.count(name), 1)
        self.assertIn((name,), paths.python_test_commands(ROOT))


if __name__ == "__main__":
    unittest.main()
