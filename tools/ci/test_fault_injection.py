#!/usr/bin/env python3
"""Keep filesystem fault injection independent of fixture path spelling."""

import ast
import importlib.util
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
from fault_paths import same_path


ROOT = Path(__file__).resolve().parents[2]


def replacements(tree):
    """Find named and inline replacements passed to patch, patch.object and side_effect."""
    definitions = (ast.FunctionDef, ast.AsyncFunctionDef)
    globals_ = {node.name: node for node in tree.body if isinstance(node, definitions)}
    methods = {}
    for cls in tree.body:
        if isinstance(cls, ast.ClassDef):
            members = {node.name: node for node in cls.body if isinstance(node, definitions)}
            methods.update(dict.fromkeys(members.values(), members))
    for owner in ast.walk(tree):
        if not isinstance(owner, (ast.Module, *definitions)):
            continue
        functions = globals_.copy()
        uses = []
        pending = list(owner.body)
        while pending:
            node = pending.pop()
            if isinstance(node, definitions):
                functions[node.name] = node
                continue
            if isinstance(node, ast.ClassDef):
                continue
            if isinstance(node, ast.Call):
                func = node.func
                if (isinstance(func, ast.Name) and func.id == "patch"
                        or isinstance(func, ast.Attribute) and func.attr == "patch"):
                    uses.extend(node.args[1:2])
                elif (isinstance(func, ast.Attribute) and func.attr == "object"
                      and ast.unparse(func).endswith("patch.object")):
                    if len(node.args) > 1 and isinstance(node.args[1], ast.Constant) and node.args[1].value == "request":
                        continue  # HTTP request paths are URL components.
                    uses.extend(node.args[2:3])
                uses.extend(key.value for key in node.keywords if key.arg in ("side_effect", "new"))
            if isinstance(node, ast.Assign) and any(isinstance(t, ast.Attribute) and t.attr == "side_effect"
                                                    for t in node.targets):
                uses.append(node.value)
            pending.extend(ast.iter_child_nodes(node))
        while uses:
            use = uses.pop()
            if isinstance(use, ast.IfExp):
                uses.extend((use.body, use.orelse))
            elif isinstance(use, ast.Name) and use.id in functions:
                yield owner, functions[use.id], use
            elif (isinstance(use, ast.Attribute) and isinstance(use.value, ast.Name)
                  and use.value.id == "self" and use.attr in methods.get(owner, {})):
                yield owner, methods[owner][use.attr], use
            elif isinstance(use, ast.Lambda):
                yield owner, use, use


def positive(value):
    if isinstance(value, ast.IfExp):
        return positive(value.body) and positive(value.orelse)
    return isinstance(value, ast.Constant) and isinstance(value.value, int) and value.value > 0


def checked_hit(owner, replacement, use, comparison):
    """Only accept a counter recorded on the matching branch and asserted after patching."""
    counters = set()
    for block in ast.walk(replacement):
        if not isinstance(block, ast.If) or comparison not in ast.walk(block.test):
            continue
        for statement in block.body:
            if (isinstance(statement, ast.AugAssign) and isinstance(statement.op, ast.Add)
                    and positive(statement.value)):
                counters.add(ast.unparse(statement.target))
            elif isinstance(statement, ast.Expr) and isinstance(statement.value, ast.Call):
                func = statement.value.func
                if isinstance(func, ast.Attribute) and func.attr == "append":
                    counters.add(ast.unparse(func.value))
    if counters:
        for node in ast.walk(owner):
            if isinstance(node, ast.Call) and node.lineno > use.lineno and isinstance(node.func, ast.Attribute):
                check = node.func.attr
                if not node.args or check not in ("assertTrue", "assertGreater", "assertGreaterEqual", "assertEqual"):
                    continue
                if check != "assertTrue":
                    if len(node.args) < 2:
                        continue
                    expected = node.args[1]
                    if not (positive(expected) or (check == "assertGreater" and ast.unparse(expected) == "0")
                            or (check == "assertEqual" and isinstance(expected, ast.List) and expected.elts)):
                        continue
                subject = node.args[0]
                if isinstance(subject, ast.Call) and ast.unparse(subject.func) == "len" and subject.args:
                    subject = subject.args[0]
                if ast.unparse(subject) in counters:
                    return True
    return False


def path_comparisons(tree):
    for owner, replacement, use in replacements(tree):
        args = replacement.args
        parameters = {arg.arg for arg in args.args + args.posonlyargs + args.kwonlyargs}
        for node in ast.walk(replacement):
            if not isinstance(node, ast.Compare) or len(node.ops) != 1 or not isinstance(node.ops[0], ast.Eq):
                continue
            operands = (node.left, node.comparators[0])
            if any(isinstance(value, ast.Constant) for value in operands):
                continue
            explicit_path = any(isinstance(value, ast.Call) and ast.unparse(value.func) in ("Path", "pathlib.Path")
                                for value in operands)
            named_path = any(isinstance(value, ast.Name) and value.id in ("path", "file", "candidate", "target")
                             for value in operands)
            if not (explicit_path or (named_path and any(
                    isinstance(item, ast.Name) and item.id in parameters for item in ast.walk(node)))):
                continue
            if not checked_hit(owner, replacement, use, node):
                yield node


class FaultInjectionTests(unittest.TestCase):
    def test_path_checks_in_patched_functions(self):
        faults = []
        for folder in ("test", "tools"):
            for path in sorted((ROOT / folder).rglob("test_*.py")):
                source = path.read_text(encoding="utf-8")
                if "patch" in source or "side_effect" in source:
                    for node in path_comparisons(ast.parse(source, filename=str(path))):
                        faults.append(f"{path.relative_to(ROOT)}:{node.lineno} {ast.unparse(node)}")
        self.assertFalse(faults, "use same_path or assert the fault fired:\n" + "\n".join(faults))

    def test_detects_named_replacements_and_requires_an_asserted_hit(self):
        for patch in ("patch.object(Path, 'open', fault)", "mock.patch('os.open', side_effect=fault)"):
            source = f"""
def test_io(self):
    hits = 0
    def fault(path):
        nonlocal hits
        if Path(path) == self.manifest:
            hits += 1
            raise OSError
    with {patch}:
        run()
"""
            self.assertEqual(len(list(path_comparisons(ast.parse(source)))), 1)
            never_hit = source + "    self.assertEqual(hits, 0)\n"
            self.assertEqual(len(list(path_comparisons(ast.parse(never_hit)))), 1)
            checked = source + "    self.assertGreater(hits, 0)\n"
            self.assertFalse(list(path_comparisons(ast.parse(checked))))
            resolved = source.replace("Path(path) == self.manifest", "same_path(path, self.manifest)")
            self.assertFalse(list(path_comparisons(ast.parse(resolved))))

    def test_detects_inline_and_method_replacements(self):
        source = """
class Example:
    def swap(self, path):
        return path == self.receipt
    def test_read(self):
        patch.object(Path, 'open', new=self.swap)
        mock.side_effect = lambda path: path == self.manifest
"""
        self.assertEqual(len(list(path_comparisons(ast.parse(source)))), 2)


# Replay just the fault cases, including helpers shared by several tests. The
# original suites retain their existing CTest partitions and time budgets.
FAULT_SUITES = (
    "test/viewport/test_client.py",
    "test/viewport/test_shared_file_io.py",
    "tools/blender/authoring/service/tests/test_meshgen_candidate.py",
    "tools/blender/authoring/service/tests/test_service.py",
    "tools/ci/test_changed_tus.py",
    "tools/ci/test_check_acceptance_matrix.py",
    "tools/ci/test_offline_deps.py",
    "tools/perf/test_fixture_hash.py",
    "tools/perf/test_plan_qualification.py",
    "tools/perf/test_render_runner_evidence.py",
    "tools/release/test_sbom.py",
)


def fault_cases(tree):
    for cls in tree.body:
        if not isinstance(cls, ast.ClassDef):
            continue
        methods = [node for node in cls.body if isinstance(node, ast.FunctionDef)]
        injected = {method.name for method in methods if any(
            isinstance(node, ast.Name) and node.id == "same_path" for node in ast.walk(method))}
        for method in methods:
            if method.name.startswith("test_") and (method.name in injected or any(
                    isinstance(node, ast.Attribute) and node.attr in injected for node in ast.walk(method))):
                yield f"{cls.name}.{method.name}"


def alias_root(parent):
    real = parent / "real"
    real.mkdir()
    alias = parent / "alias"
    try:
        alias.symlink_to(real, target_is_directory=True)
    except OSError:
        if os.name != "nt":
            raise
        import _winapi
        _winapi.CreateJunction(str(real), str(alias))
    return real, alias


class AliasedFaultTests(unittest.TestCase):
    def test_a_passing_case_with_a_missed_fault_is_rejected(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp).resolve()
            real, alias = alias_root(root)
            self.assertTrue(same_path(real / "pending", alias / "pending"))
            fixture = root / "test_missed.py"
            fixture.write_text("""
import unittest
from fault_paths import same_path

class Example(unittest.TestCase):
    def test_missing(self):
        if same_path("other", "manifest"):
            raise OSError
""", encoding="utf-8")
            with self.assertRaisesRegex(AssertionError, "fault seam never matched"):
                self.replay(fixture, real, alias)

    def test_faults_under_aliased_temp(self):
        with tempfile.TemporaryDirectory() as temp:
            real, alias = alias_root(Path(temp).resolve())
            self.assertNotEqual(str(alias), str(alias.resolve()))
            for name in FAULT_SUITES:
                with self.subTest(suite=name):
                    self.replay(ROOT / name, real, alias)

    def replay(self, path, real, alias):
        cases = list(fault_cases(ast.parse(path.read_text(encoding="utf-8"))))
        self.assertTrue(cases, f"no fault tests found in {path.name}")
        hits = 0
        missed = []

        def match(actual, expected, **kwargs):
            nonlocal hits
            # Some products reject symlinks, so their fixtures must resolve
            # TEMP before use. Keep the alias on the test's side even then.
            if (isinstance(actual, (str, os.PathLike)) and Path(actual).is_relative_to(alias)
                    and Path(expected).is_relative_to(alias)):
                expected = real / Path(expected).relative_to(alias)
            elif Path(expected).is_relative_to(real):
                expected = alias / Path(expected).relative_to(real)
            matched = same_path(actual, expected, **kwargs)
            if matched:
                hits += 1
            return matched

        class Result(unittest.TestResult):
            def startTest(self, test):
                nonlocal hits
                hits = 0
                super().startTest(test)

            def addSuccess(self, test):
                if not hits:
                    missed.append(test.id())
                super().addSuccess(test)

        spec = importlib.util.spec_from_file_location(path.stem, path)
        module = importlib.util.module_from_spec(spec)
        search = [str(path.parent), str(path.parent.parent), *sys.path]
        with mock.patch.object(sys, "path", search), mock.patch.dict(sys.modules, {spec.name: module}), \
                mock.patch.object(tempfile, "tempdir", str(alias)):
            spec.loader.exec_module(module)
            suite = unittest.defaultTestLoader.loadTestsFromNames(cases, module)
            with mock.patch.object(module, "same_path", match):
                result = suite.run(Result())
        self.assertTrue(result.wasSuccessful(), "\n".join(trace for _, trace in result.errors + result.failures))
        self.assertEqual(missed, [], "fault seam never matched a path")


if __name__ == "__main__":
    unittest.main()
