"""Reject a bare "bash" or "sh" as the program a Python subprocess call starts.

On Windows a bare "bash" resolves to the System32 WSL launcher before Git Bash on
PATH. Under the self-hosted runner's service account there is no WSL distribution,
so the launcher exits 1 with empty stderr and the script never runs: every test
that drives a workflow step that way fails on Windows only. Use
ci_shell.bash_executable() (tools/ci/ci_shell.py), which picks Git Bash there.

The scan reads every tracked Python file. A subprocess call here is a call to
run, Popen, call, check_call or check_output (as a subprocess attribute or a bare
name) whose argv, positional or args=, is a list or tuple literal.
"""

import ast
from pathlib import Path, PureWindowsPath
import subprocess
import unittest


ROOT = Path(__file__).resolve().parents[2]

LAUNCHERS = frozenset({"run", "Popen", "call", "check_call", "check_output"})
BARE_SHELLS = frozenset({"bash", "bash.exe", "sh", "sh.exe"})

# (path, enclosing function): calls that start a bare shell on purpose. Keep it empty
# unless the call can never run on Windows, and say why next to the entry.
ALLOWED = frozenset()


def _launcher(func):
    if isinstance(func, ast.Attribute):
        return func.attr in LAUNCHERS and isinstance(func.value, ast.Name) and func.value.id == "subprocess"
    return isinstance(func, ast.Name) and func.id in LAUNCHERS


def _argv(call):
    if call.args:
        return call.args[0]
    return next((keyword.value for keyword in call.keywords if keyword.arg == "args"), None)


def bare_shell_calls(source, filename="<source>"):
    """Yield (line, enclosing function, program) for each subprocess call that starts a bare shell."""
    tree = ast.parse(source, filename)
    found = []

    def visit(node, function):
        if isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef)):
            function = node.name
        if isinstance(node, ast.Call) and _launcher(node.func):
            argv = _argv(node)
            if isinstance(argv, (ast.List, ast.Tuple)) and argv.elts:
                first = argv.elts[0]
                # A bare name has no directory part; an absolute or relative path is explicit.
                if isinstance(first, ast.Constant) and isinstance(first.value, str) \
                        and first.value.lower() in BARE_SHELLS \
                        and PureWindowsPath(first.value).name == first.value:
                    found.append((node.lineno, function, first.value))
        for child in ast.iter_child_nodes(node):
            visit(child, function)

    visit(tree, None)
    return found


def tracked_python_files():
    listed = subprocess.run(["git", "-c", "core.quotepath=off", "ls-files", "-z", "--", "*.py"], cwd=ROOT,
                            check=True, capture_output=True, timeout=60).stdout
    return sorted(name.decode("utf-8") for name in listed.split(b"\0") if name)


class BareBashArgv(unittest.TestCase):
    def test_scanner_reports_bare_shell_programs(self):
        sample = (
            'def step(script, env):\n'
            '    subprocess.run(["bash", "--noprofile", "--norc", script], env=env)\n'
            'def publish(script):\n'
            '    return subprocess.run(["bash", "-c", script], capture_output=True)\n'
            'def other(script):\n'
            '    subprocess.check_output(args=("sh", script))\n'
            '    Popen(["bash.exe", script])\n'
        )
        self.assertEqual(bare_shell_calls(sample), [
            (2, "step", "bash"), (4, "publish", "bash"), (6, "other", "sh"), (7, "other", "bash.exe")])

    def test_scanner_ignores_resolved_shells_and_non_launch_lists(self):
        sample = (
            'BASH = ci_shell.bash_executable()\n'
            'def ok(script):\n'
            '    subprocess.run([BASH, "--noprofile", "--norc", script])\n'
            '    subprocess.run(["/usr/bin/bash", "-c", "true"])\n'
            '    subprocess.run([r"C:\\\\Program Files\\\\Git\\\\bin\\\\bash.exe", "-c", "true"])\n'
            '    commands = [["bash", "tidy.sh"]]\n'
            '    shells = ("bash", "pwsh")\n'
            '    subprocess.run(["git", "bash"])\n'
            '    runner.run(["bash", "-c", "true"])\n'
        )
        self.assertEqual(bare_shell_calls(sample), [])

    def test_tracked_python_starts_no_bare_shell(self):
        offenders = []
        files = tracked_python_files()
        self.assertGreater(len(files), 100)
        for name in files:
            source = (ROOT / name).read_text(encoding="utf-8")
            for line, function, program in bare_shell_calls(source, name):
                if (name, function) not in ALLOWED:
                    offenders.append(f"{name}:{line} in {function}: {program!r}")
        self.assertEqual(offenders, [], "a bare shell resolves to the WSL launcher on Windows; "
                                        "use ci_shell.bash_executable() (see this module's docstring)")

    def test_allowed_calls_still_exist(self):
        # A stale allowance would silently widen the exemption to a renamed function.
        for name, function in ALLOWED:
            source = (ROOT / name).read_text(encoding="utf-8")
            self.assertIn(function, {line_function for _, line_function, _ in bare_shell_calls(source, name)})


if __name__ == "__main__":
    unittest.main()
