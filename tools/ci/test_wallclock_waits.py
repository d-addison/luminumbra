"""Test files in tools/ci must not wait on a short literal wall-clock limit.

A ``communicate``, ``wait``, ``join``, ``acquire`` or ``result`` call with a
timeout of a few seconds passes on an idle host and fails on a loaded one, although
the code under test is correct (#1721: two rmlui source tests failed at load
average 50 on branches that changed no Python). A limit that only guards against a
hang must be generous; ordering must come from a readiness signal (event, pipe or
marker file), not from a short limit.

The check refuses a literal timeout below ``FLOOR_SECONDS``. It sees:

* a numeric literal, as the ``timeout=`` keyword or as a positional argument
  (the second positional argument of ``acquire``, which takes ``blocking`` first);
* a name bound exactly once in the file, at module level, to a numeric literal,
  and arithmetic over such values, so a constant cannot hide a short limit.

It does not model anything else: a timeout that comes from a parameter, an
attribute or a call is not inspected. ``acquire(False)`` and ``acquire(blocking=False)``
do not wait and are not timeouts.

A short limit is correct only where the test asserts that something must NOT
finish (or paces a polling loop). That line, or any line of the same call, carries
a comment ``# short-wait: <reason>`` naming why the limit is short. The marker is
read from real comments only, never from a string. A bare marker without a reason
does not count.
"""

import ast
import importlib.util
import io
import operator
import re
import tokenize
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCANNED = "tools/ci/test_*.py"
FLOOR_SECONDS = 10
WAIT_CALLS = frozenset({"communicate", "wait", "join", "acquire", "result"})
MARKER = re.compile(r"#\s*short-wait:\s*(\S.{7,})")
OPERATIONS = {ast.Add: operator.add, ast.Sub: operator.sub, ast.Mult: operator.mul,
              ast.Div: operator.truediv, ast.FloorDiv: operator.floordiv}


def is_number(value):
    return isinstance(value, (int, float)) and not isinstance(value, bool)


def module_constants(tree):
    """Names bound exactly once in the whole file, at module level, to a number."""
    stores = {}
    for node in ast.walk(tree):
        if isinstance(node, ast.Name) and isinstance(node.ctx, (ast.Store, ast.Del)):
            stores[node.id] = stores.get(node.id, 0) + 1
        elif isinstance(node, ast.arg):
            stores[node.arg] = stores.get(node.arg, 0) + 2
    constants = {}
    for node in tree.body:
        if (isinstance(node, ast.Assign) and len(node.targets) == 1
                and isinstance(node.targets[0], ast.Name) and stores.get(node.targets[0].id) == 1):
            value = evaluate(node.value, constants)
            if value is not None:
                constants[node.targets[0].id] = value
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


def call_name(call):
    if isinstance(call.func, ast.Attribute):
        return call.func.attr
    return call.func.id if isinstance(call.func, ast.Name) else None


def timeout_arguments(call, name):
    arguments = [keyword.value for keyword in call.keywords if keyword.arg == "timeout"]
    positional = call.args[1:2] if name == "acquire" else call.args
    return arguments + list(positional)


def violations(source):
    """(line, call name, seconds) for each unmarked timeout below the floor."""
    tree = ast.parse(source)
    constants = module_constants(tree)
    comments = comments_by_line(source)
    found = []
    for node in ast.walk(tree):
        if not isinstance(node, ast.Call) or call_name(node) not in WAIT_CALLS:
            continue
        name = call_name(node)
        seconds = [value for value in (evaluate(argument, constants)
                                       for argument in timeout_arguments(node, name))
                   if value is not None]
        short = [value for value in seconds if value < FLOOR_SECONDS]
        if not short:
            continue
        lines = range(node.lineno, (node.end_lineno or node.lineno) + 1)
        if any(MARKER.search(comments.get(line, "")) for line in lines):
            continue
        found.append((node.lineno, name, min(short)))
    return sorted(found)


def scan(root):
    report = []
    for path in sorted(root.glob(SCANNED)):
        for line, name, seconds in violations(path.read_text(encoding="utf-8")):
            report.append(f"{path.relative_to(root).as_posix()}:{line}: {name}() waits {seconds:g} s, "
                          f"below the {FLOOR_SECONDS} s floor")
    return report


class WallClockWaitTests(unittest.TestCase):
    def test_tools_ci_tests_have_no_short_unmarked_waits(self):
        self.assertGreater(len(list(ROOT.glob(SCANNED))), 20)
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

    def test_limits_at_or_above_the_floor_are_accepted(self):
        source = ("process.communicate(timeout=%d)\nworker.join(%d)\nlock.acquire(timeout=60)\n"
                  % (FLOOR_SECONDS, FLOOR_SECONDS + 1))
        self.assertEqual(violations(source), [])

    def test_a_named_constant_cannot_hide_a_short_limit(self):
        source = "GUARD = 2\nprocess.wait(timeout=GUARD)\nprocess.wait(timeout=GUARD * 3)\n"
        self.assertEqual([(line, seconds) for line, _, seconds in violations(source)], [(2, 2), (3, 6)])
        self.assertEqual(violations("GUARD = 60\nprocess.wait(timeout=GUARD)\n"), [])
        # A name bound twice, or a parameter, is not a known constant.
        self.assertEqual(violations("GUARD = 2\nGUARD = 60\nprocess.wait(timeout=GUARD)\n"), [])
        self.assertEqual(violations("GUARD = 2\ndef f(GUARD):\n    process.wait(timeout=GUARD)\n"), [])

    def test_only_waits_on_a_literal_timeout_are_in_scope(self):
        source = ("time.sleep(2)\n"
                  "subprocess.run(argv, timeout=2)\n"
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
