#!/usr/bin/env python3
"""Check tracked tools/tests against the CMake Python floor using a reviewed API table.

This is a syntactic compatibility contract, not general Python type inference.
Imports and import aliases, lexical guards and short-circuit guards are understood.
Source strings are data; generated programs need their own runner contracts.
"""
from __future__ import annotations

import argparse
import ast
from pathlib import Path
import re
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from check_python_text_encoding import read_source

ROOT = Path(__file__).resolve().parents[2]
# Python 3.11 What's New: new modules, builtins and module attributes.
# Explicit entries keep the policy reviewable and independent of the host stdlib.
APIS = dict.fromkeys((
    "sys.flags.safe_path", "tomllib", "ExceptionGroup", "BaseExceptionGroup",
    "typing.Self", "typing.LiteralString", "typing.Never", "typing.assert_never",
    "typing.assert_type", "typing.Required", "typing.NotRequired",
    "datetime.UTC", "hashlib.file_digest", "asyncio.TaskGroup", "asyncio.timeout",
    "asyncio.timeout_at", "enum.StrEnum", "enum.ReprEnum", "contextlib.chdir",
), (3, 11))


def python_floor(root=ROOT):
    # The interpreter requirement used by the native dependency setup is authoritative.
    source = read_source(root / "cmake/jolt_startup.cmake")
    versions = re.findall(r"find_package\(Python3\s+(\d+)\.(\d+)\s+REQUIRED", source)
    if len(versions) != 1:
        raise ValueError("expected one Python floor in cmake/jolt_startup.cmake")
    return tuple(map(int, versions[0]))


def findings(source, filename="<source>", minimum=None):
    minimum = minimum or python_floor()
    try:
        tree = ast.parse(source, filename=filename, feature_version=minimum)
    except SyntaxError as error:
        return [(error.lineno or 1, f"syntax unsupported by Python {'.'.join(map(str, minimum))}: {error.msg}")]

    def import_aliases(scope):
        """Collect imports in one lexical scope; nested imports cannot rebind it."""
        bindings = {}
        pending = list(ast.iter_child_nodes(scope))
        while pending:
            node = pending.pop()
            if isinstance(node, ast.Import):
                for alias in node.names:
                    bindings[alias.asname or alias.name.split('.')[0]] = (
                        alias.name if alias.asname else alias.name.split('.')[0])
            elif isinstance(node, ast.ImportFrom) and node.module and not node.level:
                for alias in node.names:
                    bindings[alias.asname or alias.name] = node.module + "." + alias.name
            elif not isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef, ast.ClassDef, ast.Lambda)):
                pending.extend(ast.iter_child_nodes(node))
        return bindings

    aliases = import_aliases(tree)

    def canonical(api):
        if api.startswith("builtins.") and api[9:] in {"ExceptionGroup", "BaseExceptionGroup"}:
            return api[9:]
        return api

    def name(node):
        if isinstance(node, ast.Name):
            return canonical(aliases.get(node.id, node.id))
        if isinstance(node, ast.Attribute):
            return canonical(name(node.value) + "." + node.attr)
        return ""

    def probe(node):
        if (isinstance(node, ast.Call) and name(node.func) in {"hasattr", "getattr"}
                and len(node.args) >= 2 and isinstance(node.args[1], ast.Constant)
                and isinstance(node.args[1].value, str)):
            return canonical(name(node.args[0]) + "." + node.args[1].value)
        return ""

    unknown = object()

    def value(node, version):
        if name(node) == "sys.version_info":
            return (*version, "final", 0)
        if isinstance(node, ast.Constant):
            return node.value
        if isinstance(node, (ast.Tuple, ast.List)):
            items = [value(item, version) for item in node.elts]
            if any(item is unknown for item in items):
                return unknown
            return tuple(items) if isinstance(node, ast.Tuple) else items
        if isinstance(node, ast.Subscript):
            owner = value(node.value, version)
            if isinstance(node.slice, ast.Slice):
                parts = [value(item, version) if item is not None else None
                         for item in (node.slice.lower, node.slice.upper, node.slice.step)]
                key = slice(*parts) if all(item is None or type(item) is int for item in parts) else unknown
            else:
                key = value(node.slice, version)
            if isinstance(owner, tuple) and (type(key) is int or isinstance(key, slice)):
                try:
                    return owner[key]
                except (IndexError, ValueError):
                    pass
        return unknown

    def truths(node, version, api):
        target = probe(node)
        if target == api:
            if name(node.func) == "hasattr":
                return {False}
            if len(node.args) >= 3:
                default = value(node.args[2], version)
                if default is not unknown:
                    return {bool(default)}
        if isinstance(node, ast.UnaryOp) and isinstance(node.op, ast.Not):
            return {not item for item in truths(node.operand, version, api)}
        if isinstance(node, ast.BoolOp):
            result = {isinstance(node.op, ast.And)}
            for operand in node.values:
                right = truths(operand, version, api)
                result = {(left and item) if isinstance(node.op, ast.And) else (left or item)
                          for left in result for item in right}
            return result
        if isinstance(node, ast.Compare):
            operands = [value(item, version) for item in (node.left, *node.comparators)]
            if all(item is not unknown for item in operands):
                operations = {ast.Lt: lambda a, b: a < b, ast.LtE: lambda a, b: a <= b,
                              ast.Gt: lambda a, b: a > b, ast.GtE: lambda a, b: a >= b,
                              ast.Eq: lambda a, b: a == b, ast.NotEq: lambda a, b: a != b}
                try:
                    return {all(operations[type(op)](a, b)
                                for op, a, b in zip(node.ops, operands, operands[1:]))}
                except (TypeError, KeyError):
                    pass
        literal = value(node, version)
        return {bool(literal)} if literal is not unknown else {False, True}

    result = set()

    def record(node, api, guards, exceptions, imported=False):
        api = canonical(api)
        if api not in APIS or APIS[api] <= minimum:
            return
        # A new module needs an import guard; subsequent uses may use its fallback.
        if api == "tomllib" and not imported:
            return
        exception = ("ImportError" if imported else
                     "NameError" if isinstance(node, ast.Name)
                     and api in {"ExceptionGroup", "BaseExceptionGroup"} else "AttributeError")
        if exception in exceptions:
            return
        # Check every interval/equality boundary mentioned by a guard, rather
        # than assuming that supporting 3.10 means supporting only patch zero.
        # The sample count is bounded by three times the guard's integer literals.
        patches = {0}
        for test, _ in guards:
            for literal in ast.walk(test):
                if isinstance(literal, ast.Constant) and type(literal.value) is int:
                    patches.update(max(0, literal.value + delta) for delta in (-1, 0, 1))
        versions = [(minimum[0], minor, patch)
                    for minor in range(minimum[1], APIS[api][1]) for patch in sorted(patches)]
        if all(any(expected not in truths(test, version, api) for test, expected in guards)
               for version in versions):
            return
        result.add((node.lineno, api))

    def visit(node, guards=(), exceptions=frozenset(), test_guards=()):
        nonlocal aliases
        if isinstance(node, ast.If):
            visit(node.test, guards, exceptions)
            for child in node.body:
                visit(child, (*guards, (node.test, True)), exceptions, test_guards)
            for child in node.orelse:
                visit(child, (*guards, (node.test, False)), exceptions, test_guards)
            return
        if isinstance(node, ast.IfExp):
            visit(node.test, guards, exceptions)
            visit(node.body, (*guards, (node.test, True)), exceptions)
            visit(node.orelse, (*guards, (node.test, False)), exceptions)
            return
        if isinstance(node, ast.BoolOp):
            previous = guards
            for operand in node.values:
                visit(operand, previous, exceptions)
                previous = (*previous, (operand, isinstance(node.op, ast.And)))
            return
        if isinstance(node, ast.Try):
            caught = {name(item) for handler in node.handlers if handler.type is not None
                      for item in (handler.type.elts if isinstance(handler.type, ast.Tuple) else [handler.type])}
            for child in node.body:
                visit(child, guards, exceptions | caught, test_guards)
            for child in (*node.handlers, *node.orelse, *node.finalbody):
                visit(child, guards, exceptions, test_guards)
            return
        if isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef, ast.ClassDef)):
            extra = []
            for decorator in node.decorator_list:
                if isinstance(decorator, ast.Call) and decorator.args:
                    kind = name(decorator.func)
                    if kind in {"unittest.skipIf", "unittest.skipUnless"}:
                        extra.append((decorator.args[0], kind.endswith("skipUnless")))
                visit(decorator, guards, exceptions)
            # Defaults, annotations and class assignments execute before skip is applied.
            body_ids = {id(child) for child in node.body}
            decorator_ids = {id(child) for child in node.decorator_list}
            execution_ids = body_ids | decorator_ids
            for child in ast.iter_child_nodes(node):
                if id(child) not in execution_ids:
                    visit(child, guards, exceptions)
            previous = aliases
            aliases = {**aliases, **import_aliases(node)}
            try:
                if isinstance(node, ast.ClassDef):
                    for child in node.body:
                        visit(child, guards, exceptions, (*test_guards, *extra))
                else:
                    protected = (*guards, *test_guards, *extra) if node.name.startswith("test") else guards
                    for child in node.body:
                        # A surrounding try cannot catch an error in a later call.
                        visit(child, protected, frozenset())
            finally:
                aliases = previous
            return
        if isinstance(node, ast.Lambda):
            visit(node.args, guards, exceptions)
            visit(node.body, guards, frozenset())
            return
        if isinstance(node, ast.GeneratorExp):
            # Only the outermost iterator is evaluated when a generator is created.
            visit(node.generators[0].iter, guards, exceptions)
            visit(node.elt, guards, frozenset())
            for index, generator in enumerate(node.generators):
                visit(generator.target, guards, frozenset())
                if index:
                    visit(generator.iter, guards, frozenset())
                for condition in generator.ifs:
                    visit(condition, guards, frozenset())
            return
        if isinstance(node, ast.Import):
            for alias in node.names:
                record(node, alias.name, guards, exceptions, imported=True)
        elif isinstance(node, ast.ImportFrom) and node.module and not node.level:
            record(node, node.module, guards, exceptions, imported=True)
            for alias in node.names:
                record(node, node.module + "." + alias.name, guards, exceptions, imported=True)
        elif isinstance(node, (ast.Name, ast.Attribute)):
            record(node, name(node), guards, exceptions)
        elif isinstance(node, ast.Call) and name(node.func) == "getattr" and len(node.args) == 2:
            record(node, probe(node), guards, exceptions)
        for child in ast.iter_child_nodes(node):
            visit(child, guards, exceptions, test_guards)

    visit(tree)
    return sorted(result)


def scan(root):
    # Reuse the bounded, nonblocking, same-descriptor source reader from the encoding check.
    paths = subprocess.check_output(
        ["git", "ls-files", "--cached", "--others", "--exclude-standard", "-z", "--", "tools", "test"], cwd=root)
    result = []
    minimum = python_floor(root)
    for path in sorted({item.decode("utf-8") for item in paths.split(b"\0") if item.endswith(b".py")}):
        try:
            source = read_source(root / path)
        except FileNotFoundError:
            continue
        result.extend((path, line, api) for line, api in findings(source, path, minimum))
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("paths", nargs="*", type=Path)
    parser.add_argument("--print-floor", action="store_true")
    args = parser.parse_args()
    try:
        if args.print_floor:
            print(".".join(map(str, python_floor())))
            return 0
        if args.paths:
            found = [(str(path), line, api) for path in args.paths
                     for line, api in findings(read_source(path), str(path))]
        else:
            found = scan(ROOT)
        for path, line, api in found:
            print(f"{path}:{line}: Python floor violation: {api}")
        return int(bool(found))
    except (OSError, UnicodeError, ValueError, subprocess.CalledProcessError) as error:
        print(f"Python floor check failed: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
