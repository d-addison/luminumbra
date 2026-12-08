"""Reject executable Python fixtures with interpolated interpreter paths.

MSYS splits a shebang at spaces, including spaces in sys.executable or BASH.
Use a literal /usr/bin/env interpreter name, a fixed POSIX interpreter, or an
explicit interpreter argv. Only an enclosing Windows skip exempts unsafe text;
a platform branch alone does not exempt a fixture.

The AST scan follows local/module string assignments, format/% templates,
concatenation, encoding, and open/with handles into write/write_text/write_bytes.
It also follows calls to local helpers that write a text parameter to a path
parameter, including helpers that normalize newlines and encode the text.
It pairs writes with chmod or process calls using the same path expression.
It never executes the inspected source, including skip conditions.
"""

import ast
from pathlib import Path
import re
import runpy
import string
import tempfile
import textwrap
import unittest
from unittest import mock


ROOT = Path(__file__).resolve().parents[2]
SCOPES = (ast.Module, ast.ClassDef, ast.FunctionDef, ast.AsyncFunctionDef, ast.Lambda)
PROCESS_CALLS = frozenset(("run", "Popen", "call", "check_call", "check_output",
                           "system", "execv", "execve", "spawnv", "spawnve"))


def dotted(node):
    if isinstance(node, ast.Name):
        return node.id
    if isinstance(node, ast.Attribute):
        return dotted(node.value) + "." + node.attr
    return ""


def argument(call, position, name):
    if 0 <= position < len(call.args):
        return call.args[position]
    return next((keyword.value for keyword in call.keywords if keyword.arg == name), None)


def opened_path(node):
    if isinstance(node, ast.Call):
        if dotted(node.func) == "open":
            return argument(node, 0, "file")
        if isinstance(node.func, ast.Attribute) and node.func.attr == "open":
            return node.func.value
    return None


def windows_value(node):
    """Evaluate only platform predicates; unknown conditions stay unknown."""
    if isinstance(node, ast.Constant):
        return node.value
    name = dotted(node)
    if name == "os.name":
        return "nt"
    if name == "sys.platform":
        return "win32"
    if isinstance(node, (ast.Tuple, ast.List, ast.Set)):
        values = [windows_value(item) for item in node.elts]
        return values if all(value is not None for value in values) else None
    if isinstance(node, ast.UnaryOp) and isinstance(node.op, ast.Not):
        value = windows_value(node.operand)
        return None if value is None else not value
    if isinstance(node, ast.BoolOp):
        values = [windows_value(item) for item in node.values]
        if isinstance(node.op, ast.Or):
            return True if any(value is True for value in values) else (
                None if None in values else any(values))
        return False if any(value is False for value in values) else (
            None if None in values else all(values))
    if isinstance(node, ast.Compare) and len(node.ops) == 1:
        left, right = windows_value(node.left), windows_value(node.comparators[0])
        if left is None or right is None:
            return None
        op = node.ops[0]
        if isinstance(op, ast.Eq):
            return left == right
        if isinstance(op, ast.NotEq):
            return left != right
        if isinstance(op, (ast.In, ast.NotIn)) and isinstance(right, (str, list)):
            result = left in right
            return not result if isinstance(op, ast.NotIn) else result
    if isinstance(node, ast.Call) and dotted(node.func) == "sys.platform.startswith" \
            and len(node.args) == 1 and not node.keywords:
        prefix = windows_value(node.args[0])
        if isinstance(prefix, str) or (isinstance(prefix, list) and
                                       all(isinstance(part, str) for part in prefix)):
            return "win32".startswith(tuple(prefix) if isinstance(prefix, list) else prefix)
    return None


class FixtureScan:
    def __init__(self, source):
        self.tree = ast.parse(source)
        self.parents = {child: parent for parent in ast.walk(self.tree)
                        for child in ast.iter_child_nodes(parent)}
        self.bindings = {}
        self.calls = []
        for node in ast.walk(self.tree):
            if isinstance(node, (ast.Assign, ast.AnnAssign)) and node.value is not None:
                targets = node.targets if isinstance(node, ast.Assign) else [node.target]
                for target in targets:
                    if isinstance(target, ast.Name):
                        self.bindings.setdefault((self.scope(node), target.id), []).append(node.value)
            if isinstance(node, ast.Call):
                self.calls.append(node)

    def scope(self, node):
        node = self.parents.get(node)
        while node is not None and not isinstance(node, SCOPES):
            node = self.parents.get(node)
        return node

    def binding(self, node):
        scope = self.scope(node)
        while scope is not None:
            values = self.bindings.get((scope, node.id))
            if values:
                # Multiple writes are ambiguous; inspect each possible string binding.
                return values
            if isinstance(scope, (ast.FunctionDef, ast.AsyncFunctionDef, ast.Lambda)):
                args = scope.args
                parameters = args.posonlyargs + args.args + args.kwonlyargs
                if node.id in {arg.arg for arg in parameters}:
                    return []
            scope = self.scope(scope)
        return []

    def prefixes(self, node, seen=frozenset()):
        """Yield first lines, using NUL for interpolations and LF for a known end.

        Every descent consumes an AST edge or a binding; seen bounds alias cycles
        by the number of nodes in this file. No fixture payload is evaluated.
        """
        if node in seen:
            return
        seen = seen | {node}
        if isinstance(node, ast.Constant) and isinstance(node.value, (str, bytes)):
            value = node.value.decode("utf-8", errors="replace") \
                if isinstance(node.value, bytes) else node.value
            yield value.split("\n", 1)[0] + ("\n" if "\n" in value else "")
        elif isinstance(node, ast.Name):
            for value in self.binding(node):
                yield from self.prefixes(value, seen)
        elif isinstance(node, ast.JoinedStr):
            prefix = ""
            for part in node.values:
                prefix += part.value if isinstance(part, ast.Constant) else "\0"
                if "\n" in prefix:
                    break
            yield prefix.split("\n", 1)[0] + ("\n" if "\n" in prefix else "")
        elif isinstance(node, ast.BinOp) and isinstance(node.op, ast.Add):
            for left in self.prefixes(node.left, seen):
                if "\n" in left:
                    yield left
                else:
                    for right in self.prefixes(node.right, seen):
                        yield left + right
        elif isinstance(node, ast.BinOp) and isinstance(node.op, ast.Mod):
            for prefix in self.prefixes(node.left, seen):
                yield re.sub(r"%%|%(?:\([^)]+\))?[^%]*?[diouxXeEfFgGcrsa%]",
                             lambda match: "%" if match[0] == "%%" else "\0", prefix)
        elif isinstance(node, ast.Call) and isinstance(node.func, ast.Attribute):
            if node.func.attr == "encode":
                yield from self.prefixes(node.func.value, seen)
            elif node.func.attr == "format":
                for prefix in self.prefixes(node.func.value, seen):
                    try:
                        yield "".join(literal + ("\0" if field is not None else "")
                                      for literal, field, _, _ in string.Formatter().parse(prefix))
                    except ValueError:
                        # A malformed first line is not a quote-safe executable fixture.
                        if prefix.startswith("#!"):
                            yield prefix + "\0"

    def path_key(self, node, seen=frozenset()):
        if node in seen:
            return ast.dump(node)
        seen = seen | {node}
        if isinstance(node, ast.Name):
            parent = self.parents.get(node)
            while parent is not None and not isinstance(parent, SCOPES):
                if isinstance(parent, (ast.With, ast.AsyncWith)):
                    for item in reversed(parent.items):
                        if isinstance(item.optional_vars, ast.Name) and item.optional_vars.id == node.id:
                            path = opened_path(item.context_expr)
                            if path is not None:
                                return self.path_key(path, seen)
                parent = self.parents.get(parent)
            values = self.binding(node)
            if len(values) == 1:
                return self.path_key(values[0], seen)
            return (id(self.scope(node)), node.id)
        path = opened_path(node)
        if path is not None:
            return self.path_key(path, seen)
        if isinstance(node, ast.Call):
            if dotted(node.func) in ("str", "os.fspath") and len(node.args) == 1:
                return self.path_key(node.args[0], seen)
            if isinstance(node.func, ast.Attribute) and node.func.attr == "as_posix" and not node.args:
                return self.path_key(node.func.value, seen)
        return ast.dump(node)

    def skipped(self, node):
        while node is not None:
            for decorator in getattr(node, "decorator_list", ()):
                if isinstance(decorator, ast.Call) and decorator.args:
                    kind = dotted(decorator.func).split(".")[-1]
                    condition = windows_value(decorator.args[0])
                    if (kind == "skipIf" and condition is True) or \
                            (kind == "skipUnless" and condition is False):
                        return True
            node = self.parents.get(node)
        return False

    def text_parameter(self, node, function, seen=frozenset()):
        if node in seen:
            return None
        seen = seen | {node}
        if isinstance(node, ast.Name):
            parameters = function.args.posonlyargs + function.args.args + function.args.kwonlyargs
            if node.id in {param.arg for param in parameters}:
                return node.id
            values = self.binding(node)
            if len(values) == 1:
                return self.text_parameter(values[0], function, seen)
        if isinstance(node, ast.Call) and isinstance(node.func, ast.Attribute):
            if node.func.attr == "encode":
                return self.text_parameter(node.func.value, function, seen)
            if node.func.attr == "replace" and len(node.args) == 2 \
                    and all(isinstance(arg, ast.Constant) for arg in node.args) \
                    and [arg.value for arg in node.args] == ["\r\n", "\n"]:
                return self.text_parameter(node.func.value, function, seen)
        return None

    def helper_writes(self, writes, executable):
        callers = {}
        for call in self.calls:
            callers.setdefault(dotted(call.func), []).append(call)
        for write, path, text in writes:
            function = self.scope(write)
            if not isinstance(function, (ast.FunctionDef, ast.AsyncFunctionDef)) or self.skipped(write):
                continue
            parameters = function.args.posonlyargs + function.args.args + function.args.kwonlyargs
            path_name = next((param.arg for param in parameters
                              if self.path_key(path) == (id(function), param.arg)), None)
            text_name = self.text_parameter(text, function)
            if path_name is None or text_name is None:
                continue
            method = isinstance(self.scope(function), ast.ClassDef)
            name = ("self." if method else "") + function.name
            offset = 1 if method else 0
            indices = {param.arg: index - offset for index, param in enumerate(parameters)}
            for call in callers.get(name, ()):
                target = argument(call, indices[path_name], path_name)
                data = argument(call, indices[text_name], text_name)
                if target is not None and data is not None:
                    if self.path_key(path) in executable:
                        executable.add(self.path_key(target))
                    yield call, target, data

    def findings(self):
        executable = set()
        writes = []
        for call in self.calls:
            name = dotted(call.func).split(".")[-1]
            if isinstance(call.func, ast.Attribute):
                data = argument(call, 0, "data")
                if name in ("write", "write_text", "write_bytes") and data is not None:
                    writes.append((call, call.func.value, data))
                if name == "chmod" and not dotted(call.func).startswith("os."):
                    mode = argument(call, 0, "mode")
                    if not isinstance(mode, ast.Constant) or not isinstance(mode.value, int) \
                            or mode.value & 0o111:
                        executable.add(self.path_key(call.func.value))
            if dotted(call.func) in ("chmod", "os.chmod"):
                path, mode = argument(call, 0, "path"), argument(call, 1, "mode")
                if path is not None and (not isinstance(mode, ast.Constant) or
                                         not isinstance(mode.value, int) or mode.value & 0o111):
                    executable.add(self.path_key(path))
            if name in PROCESS_CALLS:
                for arg in call.args + [keyword.value for keyword in call.keywords
                                        if keyword.arg in ("args", "executable", "path")]:
                    for item in ast.walk(arg):
                        if isinstance(item, (ast.Name, ast.Attribute, ast.Constant)):
                            executable.add(self.path_key(item))
        writes.extend(list(self.helper_writes(writes, executable)))
        return sorted({call.lineno for call, path, text in writes
                       if self.path_key(path) in executable and not self.skipped(call)
                       and any(prefix.startswith("#!") and "\0" in prefix
                               for prefix in self.prefixes(text))})


def fixture_shebangs(source):
    return FixtureScan(source).findings()


def scan_tree(root):
    for directory in ("test", "tools"):
        for path in sorted((root / directory).rglob("test_*.py")):
            for line in fixture_shebangs(path.read_text(encoding="utf-8")):
                yield f"{path.relative_to(root).as_posix()}:{line}: interpolated fixture shebang"


class FixtureShebangTests(unittest.TestCase):
    def fixture(self, expression, *, template="", action="path.chmod(0o755)"):
        return (template + "\ndef test_fixture():\n    path = Path('child')\n"
                f"    path.write_text({expression})\n    {action}\n")

    def test_interpolated_interpreters_are_rejected(self):
        for expression, template in (
                ('f"#!{BASH}\\necho ok\\n"', ""),  # issue #2071 pre-fix form
                ('f"#!{sys.executable}\\nprint(1)\\n"', ""),
                ('"#!{}\\n".format(sys.executable)', ""),
                ('POSIX_LAUNCHER.format(python=sys.executable)', 'POSIX_LAUNCHER = "#!{python}\\n"'),
                ('"#!%s\\n" % sys.executable', ""),
                ('"#!%(python)s\\n" % values', ""),
                ('f"#!/usr/bin/env {interpreter}\\n"', ""),
                ('f"#!{BASH}\\n".encode()', ""),
                ('"#!" + f"{BASH}\\n"', ""),
                ('script', 'script = f"#!{BASH}\\n"')):
            with self.subTest(expression=expression):
                self.assertEqual(len(fixture_shebangs(self.fixture(expression, template=template))), 1)

    def test_quote_safe_or_non_executable_samples_are_quiet(self):
        for expression in ('"#!/usr/bin/env python3\\n"', '"#!/bin/sh\\n"',
                           'f"#!/usr/bin/env python3\\nprint({value!r})\\n"',
                           '"#!/bin/sh\\necho {}\\n".format(value)',
                           '"#!/bin/sh\\necho %s\\n" % value',
                           '"text {python}".format(python=sys.executable)'):
            with self.subTest(expression=expression):
                self.assertEqual(fixture_shebangs(self.fixture(expression)), [])
        self.assertEqual(fixture_shebangs(self.fixture('f"#!{BASH}\\n"', action="pass")), [])
        self.assertEqual(fixture_shebangs(self.fixture(
            'f"#!{BASH}\\n"', action="other.chmod(0o755)")), [])
        for action in ("path.chmod(0o644)", "os.chmod(path, 0o644)"):
            self.assertEqual(fixture_shebangs(self.fixture('f"#!{BASH}\\n"', action=action)), [])
        self.assertEqual(fixture_shebangs('sample = \'f"#!{BASH}\\\\n"\'\n'), [])

    def test_windows_skip_forms_and_non_skips(self):
        source = self.fixture('f"#!{sys.executable}\\n"')
        for decorator in ('skipIf(os.name == "nt", "POSIX")',
                          'skipIf("nt" == os.name, "POSIX")',
                          'skipIf(sys.platform == "win32", "POSIX")',
                          'skipIf(sys.platform.startswith("win"), "POSIX")',
                          'skipIf(sys.platform.startswith(("win", "cygwin")), "POSIX")',
                          'skipUnless(os.name != "nt", "POSIX")',
                          'skipUnless(sys.platform not in ("win32",), "POSIX")',
                          'skipIf(os.name == "nt" or unavailable, "POSIX")'):
            with self.subTest(decorator=decorator):
                self.assertEqual(fixture_shebangs("@unittest." + decorator + source), [])
                self.assertEqual(fixture_shebangs("@unittest." + decorator + "\nclass Tests:\n" +
                                                 textwrap.indent(source, "    ")), [])
        for condition in ('os.name == "posix"', 'sys.platform == "linux"', 'unknown()',
                          'os.name == "nt" and unknown()', 'sys.platform != "win32"'):
            with self.subTest(condition=condition):
                self.assertEqual(len(fixture_shebangs(
                    f'@unittest.skipIf({condition}, "reason")' + source)), 1)

    def test_handles_aliases_bytes_and_process_sinks(self):
        for writer in ('path.write_bytes(script.encode())',
                       'path.write_text(data=script)',
                       'with path.open("w") as handle:\n    handle.write(script)',
                       'with open(path, "w") as handle:\n    handle.write(script)',
                       'with open(file=path, mode="w") as handle:\n    handle.write(script)',
                       'with open(str(path), "w") as handle:\n    handle.write(script)',
                       'open(path, "w").write(script)'):
            for action in ('alias.chmod(0o755)', 'os.chmod(alias, 0o755)',
                           'alias.chmod(mode=0o755)', 'os.chmod(path=alias, mode=0o755)',
                           'chmod(alias, 0o755)',
                           'os.chmod(str(alias), 0o755)', 'os.chmod(os.fspath(alias), 0o755)',
                           'os.chmod(alias.as_posix(), 0o755)',
                           'subprocess.run([alias, "arg"])', 'subprocess.run(args=[alias])'):
                source = ('def test_fixture():\n    path = Path("child")\n    alias = path\n'
                          '    script = f"#!{BASH}\\n"\n' + textwrap.indent(writer, "    ") +
                          '\n    ' + action + '\n')
                with self.subTest(writer=writer, action=action):
                    self.assertEqual(len(fixture_shebangs(source)), 1)

    def test_alias_cycles_and_parameter_shadowing_are_quiet(self):
        self.assertEqual(fixture_shebangs(self.fixture('a', template='a = b\nb = a')), [])
        source = ('script = f"#!{BASH}\\n"\ndef test_fixture(script):\n'
                  '    path.write_text(script)\n    path.chmod(0o755)\n')
        self.assertEqual(fixture_shebangs(source), [])

    def test_reused_handle_names_keep_their_own_paths(self):
        source = ('def test_fixture():\n'
                  '    with executable.open("w") as handle:\n'
                  '        handle.write(f"#!{BASH}\\n")\n'
                  '    with data_file.open("w") as handle:\n'
                  '        handle.write(f"#!{sys.executable}\\n")\n'
                  '    executable.chmod(0o755)\n')
        self.assertEqual(fixture_shebangs(source), [3])

    def test_platform_branch_alone_is_not_a_skip(self):
        source = 'if os.name != "nt":\n' + textwrap.indent(
            self.fixture('f"#!{sys.executable}\\n"'), "    ")
        self.assertEqual(len(fixture_shebangs(source)), 1)

    def test_local_writer_helpers_preserve_call_site_skip_and_path(self):
        helper = ('def write_bash_script(path, script):\n'
                  '    path.write_bytes(script.replace("\\r\\n", "\\n").encode("utf-8"))\n')
        source = ('\ndef test_fixture():\n'
                  '    write_bash_script(path, f"#!{BASH}\\n")\n'
                  '    path.chmod(0o755)\n')
        self.assertEqual(fixture_shebangs(helper + source), [5])
        self.assertEqual(fixture_shebangs(helper + '@unittest.skipIf(os.name == "nt", "POSIX")' + source), [])
        self.assertEqual(fixture_shebangs(helper + source.replace('path.chmod', 'other.chmod')), [])
        self.assertEqual(len(fixture_shebangs(helper.replace(
            '    path.write_bytes', '    path.chmod(0o755)\n    path.write_bytes') +
            source.replace('    path.chmod(0o755)\n', ''))), 1)
        self.assertEqual(len(fixture_shebangs(helper + source.replace(
            'write_bash_script(path, f', 'write_bash_script(path=path, script=f'))), 1)
        self.assertEqual(fixture_shebangs(helper + source.replace(
            'write_bash_script(path, f"#!{BASH}\\n")', 'write_bash_script(path)')), [])

    def test_method_writer_helpers_use_explicit_path_and_text_arguments(self):
        source = ('class Tests:\n'
                  '    def write_script(self, path, text):\n'
                  '        path.write_text(text)\n'
                  '        path.chmod(0o755)\n'
                  '    def test_fixture(self):\n'
                  '        self.write_script(path, f"#!{sys.executable}\\n")\n')
        self.assertEqual(fixture_shebangs(source), [6])
        self.assertEqual(fixture_shebangs(source.replace(
            'self.write_script(path, f"#!{sys.executable}\\n")', 'self.write_script(path)')), [])

    def test_multiple_bindings_and_malformed_templates_are_not_exempt(self):
        source = self.fixture('script', template='script = "#!/bin/sh\\n"\n'
                              'script = f"#!{BASH}\\n"')
        self.assertEqual(len(fixture_shebangs(source)), 1)
        self.assertEqual(len(fixture_shebangs(self.fixture('"#!{python\\n".format()'))), 1)

    def test_sibling_skips_do_not_exempt_unguarded_writes(self):
        source = ('class Tests:\n    @unittest.skipIf(os.name == "nt", "POSIX")\n'
                  '    def test_posix(self):\n        pass\n' +
                  textwrap.indent(self.fixture('f"#!{BASH}\\n"'), "    "))
        self.assertEqual(len(fixture_shebangs(source)), 1)

    def test_source_errors_fail_closed(self):
        with self.assertRaises(SyntaxError):
            fixture_shebangs("def incomplete(")
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            self.assertEqual(list(scan_tree(root)), [])
            (root / "test").mkdir()
            (root / "test/test_bad.py").write_bytes(b"\xff")
            with self.assertRaises(UnicodeError):
                list(scan_tree(root))
            with mock.patch.object(Path, "read_text", side_effect=PermissionError("unreadable")):
                with self.assertRaises(PermissionError):
                    list(scan_tree(root))

    def test_registration_and_ci_routing(self):
        gate = runpy.run_path(str(ROOT / "tools/ci/ci_paths.py"))
        suite = "test/tools/test_fixture_shebangs.py"
        self.assertEqual(gate["PYTHON_TESTS"].count(suite), 1)
        self.assertEqual(gate["python_test_commands"](ROOT).count((suite,)), 1)
        self.assertTrue(gate["needs_python"](suite))
        self.assertTrue(gate["needs_cpp"](suite))
        cmake = (ROOT / "test/CMakeLists.txt").read_text(encoding="utf-8")
        self.assertIn('add_test(NAME FixtureShebangContract COMMAND "${Python3_EXECUTABLE}" -I -B\n'
                      '    ${CMAKE_SOURCE_DIR}/' + suite + ')', cmake)
        workflow = (ROOT / ".github/workflows/ci.yml").read_text(encoding="utf-8")
        self.assertIn("python3 -B tools/ci/ci_paths.py python-tests", workflow)

    def test_tree_scan_is_recursive_sorted_and_scans_only_test_files(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            for name in ("test/nested/test_b.py", "test/test_a.py", "tools/test_c.py",
                         "tools/ordinary.py"):
                path = root / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(self.fixture('f"#!{BASH}\\n"'), encoding="utf-8")
            self.assertEqual([entry.split(":")[0] for entry in scan_tree(root)],
                             ["test/nested/test_b.py", "test/test_a.py", "tools/test_c.py"])

    def test_repository_fixtures(self):
        self.assertEqual(list(scan_tree(ROOT)), [])


if __name__ == "__main__":
    unittest.main()
