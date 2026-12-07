"""Reject Git arguments that Windows Git rewrites or refuses.

The MSYS2 runtime behind the UCRT64 Git brace-expands a native parent's argv
before Git parses it, so "HEAD^{tree}" arrives as "HEAD^tree" and Git exits
128 with no useful message. This failure appears on Windows only; Linux CI
passes. The empty-path root-tree form "HEAD:" is no substitute: hosted
Git 2.56.1 for Windows refused it ("path '' does not exist in 'HEAD'") where
Git 2.49 accepted it. For a tree use `show --no-patch --format=%T <rev>` (or
read the "tree" line of `cat-file commit <rev>`); for a commit use "<rev>^0"
or `rev-parse --verify <rev>` after a peel.

The scan reads every tracked Python file. A Git argument here is a string in a
list or tuple literal whose first element is "git", or a positional string
argument to a callable whose name contains "git" (git, run_git, self.git, ...).
"""

import ast
from pathlib import Path
import re
import subprocess
import unittest


ROOT = Path(__file__).resolve().parents[2]

# (path, enclosing function): fixtures that pass a braced argument on purpose
# to prove the brace-free fallback.
ALLOWED = frozenset({
    ("tools/ci/test_rmlui_source.py", "test_root_tree_verification_survives_singleton_brace_expansion"),
})


def _names_git(func):
    name = func.id if isinstance(func, ast.Name) else func.attr if isinstance(func, ast.Attribute) else ""
    return "git" in name.lower()


def _is_git_argv(node):
    if not isinstance(node, (ast.List, ast.Tuple)) or not node.elts:
        return False
    first = node.elts[0]
    return isinstance(first, ast.Constant) and isinstance(first.value, str) \
        and Path(first.value).name.lower() in ("git", "git.exe")


def _braced(node):
    """Return the text of a string argument that contains a brace, else None."""
    if isinstance(node, ast.Constant) and isinstance(node.value, str):
        parts = [node.value]
    elif isinstance(node, ast.JoinedStr):
        parts = [value.value for value in node.values
                 if isinstance(value, ast.Constant) and isinstance(value.value, str)]
    else:
        return None
    return next((part for part in parts if "{" in part or "}" in part), None)


def _empty_path_revision(node):
    """Return a "<rev>:" argument (a revision with an empty path), else None."""
    if isinstance(node, ast.Constant) and isinstance(node.value, str) \
            and re.fullmatch(r"[^-:=\s{}][^:=\s]*:", node.value):
        return node.value
    return None


def braced_git_arguments(source, filename="<source>"):
    """Return (line, enclosing function, argument) for each rejected Git argument."""
    tree = ast.parse(source, filename)
    found = []

    def visit(node, function):
        if isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef)):
            function = node.name
        candidates = []
        if _is_git_argv(node):
            candidates = node.elts[1:]
        elif isinstance(node, ast.Call) and _names_git(node.func):
            candidates = node.args
        for argument in candidates:
            text = _braced(argument)
            if text is None:
                text = _empty_path_revision(argument)
            if text is not None:
                found.append((argument.lineno, function, text))
        for child in ast.iter_child_nodes(node):
            visit(child, function)

    visit(tree, None)
    return found


def tracked_python_files():
    listed = subprocess.run(["git", "-c", "core.quotepath=off", "ls-files", "-z", "--", "*.py"], cwd=ROOT,
                            check=True, capture_output=True, timeout=60).stdout
    return sorted(name.decode("utf-8") for name in listed.split(b"\0") if name)


class GitArgvBraces(unittest.TestCase):
    def test_scanner_reports_braced_git_arguments(self):
        sample = (
            'def tree(work):\n'
            '    return git("rev-parse", "HEAD^{tree}", cwd=work)\n'
            'def peel(tag):\n'
            '    subprocess.run(["git", "rev-parse", f"{tag}^{{commit}}"])\n'
            'def reflog(self):\n'
            '    self.run_git("rev-parse", "HEAD@{1}")\n'
            'def root(work):\n'
            '    return git("rev-parse", "HEAD", "HEAD:", cwd=work)\n'
            'def fixture(rev):\n'
            '    subprocess.run(["git", "ls-tree", "origin/devel:"])\n'
        )
        self.assertEqual(braced_git_arguments(sample), [
            (2, "tree", "HEAD^{tree}"), (4, "peel", "^{commit}"), (6, "reflog", "HEAD@{1}"),
            (8, "root", "HEAD:"), (10, "fixture", "origin/devel:")])

    def test_scanner_ignores_brace_free_and_non_git_strings(self):
        sample = (
            'def ok(work, tag):\n'
            '    git("show", "--no-patch", "--format=%H%n%T", "HEAD", cwd=work)\n'
            '    git("show", "-s", "--format=%T", "HEAD")\n'
            '    git("show", "HEAD:tools/ci/a.py")\n'
            '    git("-c", "core.hooksPath=:", "status")\n'
            '    subprocess.run(["git", "rev-parse", f"{tag}^0"])\n'
            '    subprocess.run(["bash", "-c", "git rev-parse \\"$TAG^{commit}\\""])\n'
            '    arg.replace("^{commit}", "^commit")\n'
            '    "{}".format(tag)\n'
        )
        self.assertEqual(braced_git_arguments(sample), [])

    def test_tracked_python_passes_no_braced_git_arguments(self):
        offenders = []
        files = tracked_python_files()
        self.assertGreater(len(files), 100)
        for name in files:
            source = (ROOT / name).read_text(encoding="utf-8")
            for line, function, text in braced_git_arguments(source, name):
                if (name, function) not in ALLOWED:
                    offenders.append(f"{name}:{line} in {function}: {text!r}")
        self.assertEqual(offenders, [], "Windows Git rewrites (braces) or refuses (empty path) these "
                                        "arguments; use a form from this module's docstring")

    def test_allowed_fixtures_still_exist(self):
        # A stale allowance would silently widen the exemption to a renamed function.
        for name, function in ALLOWED:
            source = (ROOT / name).read_text(encoding="utf-8")
            self.assertIn(function, {line_function for _, line_function, _ in braced_git_arguments(source, name)})


if __name__ == "__main__":
    unittest.main()
