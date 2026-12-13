#!/usr/bin/env python3
"""Refuse Python APIs newer than the supported floor in tools/ and test/ (#1968).

CI runs a newer interpreter than the supported floor in docs/development.md, so
a 3.11+ API used unguarded in a script or test passes CI and breaks on a floor
interpreter. This check parses every tracked .py file under tools/ and test/ with
ast and reports each use of a name in the reviewed table below whose minimum
version is above the floor. It is lexical and needs no third-party packages.

The floor is read from docs/development.md ("Python X.Y or newer"); it is not
repeated here, so raising the floor there retires the table entries it covers.

What is detected (see API, BUILTINS, METHODS and the syntax checks):
  - dotted names, resolved through "import x [as y]" and "from x import y"
    (sys.flags.safe_path, asyncio.TaskGroup, typing.Self, datetime.UTC, ...);
    a from-import is reported at the import, not at later bare-name uses;
  - builtins ExceptionGroup and BaseExceptionGroup (unless the file binds the name);
  - methods that are recognisable without type inference: TestCase.enterContext
    on self/cls, add_note on any receiver, and the 3.12+ Path methods walk and
    is_junction (3.13+: full_match) on a receiver that is visibly a pathlib path
    (a Path(...) call, a "/" join, a name assigned or annotated that way);
  - syntax: except*, "type X = ...", PEP 695 type parameters, and unpacking in
    subscripts or annotations. Syntax cannot be guarded: a floor interpreter
    fails to parse the whole file, so these are always findings.

Accepted guards. A use is quiet when it sits inside any of:
  - "if sys.version_info >= (3, N)" (also "sys.version_info[:2]", "sys.hexversion",
    "and"/"or"/"not" combinations) with N at or above the API's version, in the
    branch that the comparison proves, including the else of a "<" test;
  - an early exit: after "if sys.version_info < (3, N):" (or "if not hasattr(...)")
    whose body ends in raise, return, continue, break, sys.exit() or skipTest(),
    the rest of the same block is guarded;
  - the body of a try whose handler names ImportError, ModuleNotFoundError,
    AttributeError or NameError;
  - "if hasattr(base, 'name')" (also "and", a conditional expression, or the
    skipUnless decorator) for an attribute use whose base text and name match;
  - a def or class decorated with skipUnless(<proving test>) or skipIf(<negated
    test>), unittest or pytest spelling;
  - an "if TYPE_CHECKING:" block: it never runs, so imports there are exempt;
  - an annotation in a file with "from __future__ import annotations": it is
    never evaluated.
Anything else, including hasattr on a differently spelled base, is a finding.
Guards are matched by text, not by data flow; this is the supported boundary.
"""

from __future__ import annotations

import argparse
import ast
from collections.abc import Sequence
import os
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
FLOOR_DOC = "docs/development.md"
SCAN_ROOTS = ("tools", "test")
SKIPPED_DIRS = {"__pycache__", ".git", "node_modules"}

# Minimum Python version per dotted name, one reviewed table. Keep each entry
# at the release that added it (docs.python.org "Added in version").
API = {
    # 3.11
    "sys.flags.safe_path": (3, 11),
    "sys.exception": (3, 11),
    "tomllib": (3, 11),
    "wsgiref.types": (3, 11),
    "asyncio.TaskGroup": (3, 11),
    "asyncio.timeout": (3, 11),
    "asyncio.timeout_at": (3, 11),
    "asyncio.Runner": (3, 11),
    "asyncio.Barrier": (3, 11),
    "typing.Self": (3, 11),
    "typing.LiteralString": (3, 11),
    "typing.Never": (3, 11),
    "typing.assert_never": (3, 11),
    "typing.assert_type": (3, 11),
    "typing.reveal_type": (3, 11),
    "typing.Required": (3, 11),
    "typing.NotRequired": (3, 11),
    "typing.TypeVarTuple": (3, 11),
    "typing.Unpack": (3, 11),
    "typing.dataclass_transform": (3, 11),
    "typing.get_overloads": (3, 11),
    "typing.clear_overloads": (3, 11),
    "enum.StrEnum": (3, 11),
    "enum.ReprEnum": (3, 11),
    "enum.EnumType": (3, 11),
    "enum.verify": (3, 11),
    "enum.member": (3, 11),
    "enum.nonmember": (3, 11),
    "enum.global_enum": (3, 11),
    "datetime.UTC": (3, 11),
    "contextlib.chdir": (3, 11),
    "hashlib.file_digest": (3, 11),
    "operator.call": (3, 11),
    "math.exp2": (3, 11),
    "math.cbrt": (3, 11),
    "re.NOFLAG": (3, 11),
    "logging.getLevelNamesMapping": (3, 11),
    "inspect.getmembers_static": (3, 11),
    "locale.getencoding": (3, 11),
    "unittest.enterModuleContext": (3, 11),
    # 3.12
    "itertools.batched": (3, 12),
    "typing.override": (3, 12),
    "typing.TypeAliasType": (3, 12),
    "types.get_original_bases": (3, 12),
    "collections.abc.Buffer": (3, 12),
    "math.sumprod": (3, 12),
    "os.path.isjunction": (3, 12),
    "os.path.splitroot": (3, 12),
    "sys.monitoring": (3, 12),
    "sys.last_exc": (3, 12),
    "random.binomialvariate": (3, 12),
    "calendar.Month": (3, 12),
    "calendar.Day": (3, 12),
    "inspect.markcoroutinefunction": (3, 12),
    "logging.getHandlerByName": (3, 12),
    # 3.13
    "os.process_cpu_count": (3, 13),
    "copy.replace": (3, 13),
    "warnings.deprecated": (3, 13),
    "math.fma": (3, 13),
    "os.path.isreserved": (3, 13),
    "pathlib.UnsupportedOperation": (3, 13),
    "queue.ShutDown": (3, 13),
    "asyncio.QueueShutDown": (3, 13),
    "typing.TypeIs": (3, 13),
    "typing.ReadOnly": (3, 13),
    "typing.NoDefault": (3, 13),
    "typing.get_protocol_members": (3, 13),
    "typing.is_protocol": (3, 13),
    "statistics.kde": (3, 13),
}

BUILTINS = {
    "ExceptionGroup": (3, 11),
    "BaseExceptionGroup": (3, 11),
}

# attribute name -> (minimum version, receiver kind). Receiver kinds: "any",
# "self" (a name self or cls) and "path" (a visibly pathlib receiver).
METHODS = {
    "add_note": ((3, 11), "any"),
    "enterContext": ((3, 11), "self"),
    "enterClassContext": ((3, 11), "self"),
    "enterAsyncContext": ((3, 11), "self"),
    "walk": ((3, 12), "path"),
    "is_junction": ((3, 12), "path"),
    "full_match": ((3, 13), "path"),
}

PATH_CLASSES = {"pathlib.Path", "pathlib.PurePath", "pathlib.PurePosixPath",
                "pathlib.PureWindowsPath", "pathlib.PosixPath", "pathlib.WindowsPath"}
PATH_RETURNING = {"resolve", "absolute", "with_name", "with_suffix", "with_stem", "joinpath",
                  "expanduser", "relative_to", "readlink", "cwd", "home"}
CATCHES = {"ImportError", "ModuleNotFoundError", "AttributeError", "NameError"}
TERMINAL_CALLS = {"sys.exit", "exit", "quit", "self.skipTest", "os._exit"}
SKIP_DECORATORS = {"skipUnless": True, "skipIf": False, "skipif": False}

FLOOR_PATTERN = re.compile(r"Python (\d+)\.(\d+) or newer")


def read_floor(root: Path) -> tuple[int, int]:
    text = (root / FLOOR_DOC).read_text(encoding="utf-8")
    match = FLOOR_PATTERN.search(text)
    if match is None:
        raise ValueError(f"cannot read the Python floor from {FLOOR_DOC}")
    return int(match[1]), int(match[2])


def dotted(node: ast.AST) -> list[str] | None:
    parts = []
    while isinstance(node, ast.Attribute):
        parts.append(node.attr)
        node = node.value
    if isinstance(node, ast.Name):
        parts.append(node.id)
        return parts[::-1]
    return None


def version_text(version: tuple[int, ...]) -> str:
    return ".".join(str(part) for part in version)


def is_version_tuple_node(node: ast.AST) -> bool:
    """sys.version_info or a two-element slice of it."""
    if isinstance(node, ast.Subscript):
        node = node.value
    return dotted(node) == ["sys", "version_info"]


def constant_tuple(node: ast.AST) -> tuple[int, ...] | None:
    if not isinstance(node, ast.Tuple) or not node.elts:
        return None
    values = []
    for element in node.elts:
        if not isinstance(element, ast.Constant) or not isinstance(element.value, int):
            return None
        values.append(element.value)
    return tuple(values)


def compare_guard(node: ast.Compare, positive: bool) -> list[tuple]:
    """Version a comparison proves in the positive (true) or negative (false) branch."""
    if len(node.ops) != 1:
        return []
    op, right = node.ops[0], node.comparators[0]
    left = node.left
    if is_version_tuple_node(left):
        given = constant_tuple(right)
        if given is None or given[0] != 3:
            return []
        # (3,) alone proves nothing; the minor is compared lexicographically.
        if len(given) < 2:
            return []
        if (isinstance(op, ast.GtE) and positive) or (isinstance(op, ast.Lt) and not positive):
            return [("ver", given)]
        return []
    if dotted(left) == ["sys", "hexversion"] and isinstance(right, ast.Constant) \
            and isinstance(right.value, int):
        given = (right.value >> 24, (right.value >> 16) & 0xFF)
        if (isinstance(op, ast.GtE) and positive) or (isinstance(op, ast.Lt) and not positive):
            return [("ver", given)]
    return []


def guards_from_test(node: ast.AST, positive: bool) -> list[tuple]:
    """Guards a condition proves when it evaluates to `positive`."""
    if isinstance(node, ast.Compare):
        return compare_guard(node, positive)
    if isinstance(node, ast.UnaryOp) and isinstance(node.op, ast.Not):
        return guards_from_test(node.operand, not positive)
    if isinstance(node, ast.BoolOp):
        # "a and b" true proves both; "a or b" false disproves both.
        if isinstance(node.op, ast.And) == positive:
            return [g for value in node.values for g in guards_from_test(value, positive)]
        return []
    if (positive and isinstance(node, ast.Call) and isinstance(node.func, ast.Name)
            and node.func.id == "hasattr" and len(node.args) == 2
            and isinstance(node.args[1], ast.Constant) and isinstance(node.args[1].value, str)):
        return [("attr", ast.unparse(node.args[0]), node.args[1].value)]
    return []


def is_type_checking(node: ast.AST) -> bool:
    return dotted(node) in (["TYPE_CHECKING"], ["typing", "TYPE_CHECKING"])


def terminates(body: list[ast.stmt]) -> bool:
    last = body[-1]
    if isinstance(last, (ast.Raise, ast.Return, ast.Continue, ast.Break)):
        return True
    if isinstance(last, ast.Expr) and isinstance(last.value, ast.Call):
        name = dotted(last.value.func)
        return name is not None and ".".join(name) in TERMINAL_CALLS
    return False


class Scanner(ast.NodeVisitor):
    def __init__(self, tree: ast.Module, floor: tuple[int, int]):
        self.floor = floor
        self.findings: list[tuple[int, str]] = []
        self.guards: list[tuple] = []
        self.aliases: dict[str, str] = {}
        self.bound: set[str] = set()
        self.path_names: set[str] = set()
        self.future_annotations = False
        self.syntax_reported = False
        self.collect_module_facts(tree)

    # -- module facts ------------------------------------------------------
    def collect_module_facts(self, tree: ast.Module) -> None:
        bindings: list[ast.AST] = []
        for node in ast.walk(tree):
            if isinstance(node, (ast.Assign, ast.AnnAssign, ast.arg)):
                bindings.append(node)
            if isinstance(node, ast.Import):
                for alias in node.names:
                    if alias.asname:
                        self.aliases[alias.asname] = alias.name
                    else:
                        head = alias.name.split(".")[0]
                        self.aliases[head] = head
            elif isinstance(node, ast.ImportFrom):
                if node.module == "__future__" and any(a.name == "annotations" for a in node.names):
                    self.future_annotations = True
                if node.level == 0 and node.module and node.module != "__future__":
                    for alias in node.names:
                        self.aliases[alias.asname or alias.name] = f"{node.module}.{alias.name}"
                for alias in node.names:
                    self.bound.add(alias.asname or alias.name)
            elif isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef, ast.ClassDef)):
                self.bound.add(node.name)
            elif isinstance(node, ast.Name) and isinstance(node.ctx, ast.Store):
                self.bound.add(node.id)
        # A name is path-like when assigned or annotated that way; repeat so a
        # name built from an earlier path name is found regardless of order.
        for _ in range(4):
            before = len(self.path_names)
            for node in bindings:
                if isinstance(node, ast.Assign) and self.is_pathy(node.value):
                    for target in node.targets:
                        if isinstance(target, ast.Name):
                            self.path_names.add(target.id)
                elif isinstance(node, ast.AnnAssign) and isinstance(node.target, ast.Name) \
                        and (self.annotation_is_path(node.annotation)
                             or (node.value is not None and self.is_pathy(node.value))):
                    self.path_names.add(node.target.id)
                elif isinstance(node, ast.arg) and node.annotation is not None \
                        and self.annotation_is_path(node.annotation):
                    self.path_names.add(node.arg)
            if len(self.path_names) == before:
                break

    def resolve(self, parts: list[str]) -> str:
        head = self.aliases.get(parts[0], parts[0])
        return ".".join([head] + parts[1:])

    def annotation_is_path(self, node: ast.AST) -> bool:
        if isinstance(node, ast.Constant) and isinstance(node.value, str):
            return node.value in ("Path", "pathlib.Path", "PurePath", "pathlib.PurePath")
        parts = dotted(node)
        return parts is not None and self.resolve(parts) in PATH_CLASSES

    def is_pathy(self, node: ast.AST) -> bool:
        if isinstance(node, ast.Name):
            return node.id in self.path_names
        if isinstance(node, ast.Attribute):
            return node.attr == "parent" and self.is_pathy(node.value)
        if isinstance(node, ast.Subscript):
            owner = node.value
            return (isinstance(owner, ast.Attribute) and owner.attr == "parents"
                    and self.is_pathy(owner.value))
        if isinstance(node, ast.BinOp) and isinstance(node.op, ast.Div):
            return self.is_pathy(node.left)
        if isinstance(node, ast.Call):
            parts = dotted(node.func)
            if parts is not None and self.resolve(parts) in PATH_CLASSES:
                return True
            if isinstance(node.func, ast.Attribute):
                if node.func.attr in PATH_RETURNING:
                    owner = dotted(node.func.value)
                    return self.is_pathy(node.func.value) or (
                        owner is not None and self.resolve(owner) in PATH_CLASSES)
        return False

    # -- reporting ---------------------------------------------------------
    def required(self, version: tuple[int, int]) -> bool:
        return version > self.floor

    def guarded(self, version: tuple[int, int], base: str | None, name: str | None,
                is_import: bool = False, is_annotation: bool = False) -> bool:
        for guard in self.guards:
            kind = guard[0]
            if kind == "ver" and guard[1] >= version:
                return True
            if kind == "try" and guard[1] & self.failure_handlers(base, is_import):
                return True
            if kind == "tc" and is_import:
                return True
            if kind == "attr" and base is not None and guard[1] == base and guard[2] == name:
                return True
        return is_annotation and self.future_annotations

    def report(self, node: ast.AST, what: str, version: tuple[int, ...], guard_hint: bool = True) -> None:
        hint = ("guard it with sys.version_info, hasattr, try/except ImportError or skipUnless"
                if guard_hint else "this syntax cannot be guarded; avoid it")
        self.findings.append((getattr(node, "lineno", 0),
                              f"{what} needs Python {version_text(version)}+, above the supported floor "
                              f"{version_text(self.floor)}; {hint}"))

    def check_name(self, node: ast.AST, full: str, base: str | None, name: str | None,
                   is_import: bool = False) -> bool:
        version = API.get(full)
        if version is None or not self.required(version):
            return False
        if not self.guarded(version, base, name, is_import, self.in_annotation > 0):
            self.report(node, f"`{full}`", version)
        return True

    # -- traversal ---------------------------------------------------------
    in_annotation = 0

    def generic_visit(self, node: ast.AST) -> None:
        for _, value in ast.iter_fields(node):
            if isinstance(value, list):
                if value and all(isinstance(item, ast.stmt) for item in value):
                    self.visit_block(value)
                else:
                    for item in value:
                        if isinstance(item, ast.AST):
                            self.visit(item)
            elif isinstance(value, ast.AST):
                self.visit(value)

    def visit_block(self, statements: Sequence[ast.AST]) -> None:
        pushed = 0
        for statement in statements:
            self.visit(statement)
            if isinstance(statement, ast.If) and not statement.orelse and terminates(statement.body):
                extra = guards_from_test(statement.test, False)
                self.guards.extend(extra)
                pushed += len(extra)
        del self.guards[len(self.guards) - pushed:]

    def with_guards(self, guards: list[tuple], nodes: Sequence[ast.AST], block: bool = False) -> None:
        self.guards.extend(guards)
        if block:
            self.visit_block(nodes)
        else:
            for node in nodes:
                self.visit(node)
        if guards:
            del self.guards[len(self.guards) - len(guards):]

    def visit_If(self, node: ast.If) -> None:
        self.visit(node.test)
        positive = guards_from_test(node.test, True)
        if is_type_checking(node.test):
            positive = [("tc",)]
        self.with_guards(positive, node.body, block=True)
        self.with_guards(guards_from_test(node.test, False), node.orelse, block=True)

    def visit_IfExp(self, node: ast.IfExp) -> None:
        self.visit(node.test)
        self.with_guards(guards_from_test(node.test, True), [node.body])
        self.with_guards(guards_from_test(node.test, False), [node.orelse])

    def visit_BoolOp(self, node: ast.BoolOp) -> None:
        is_and = isinstance(node.op, ast.And)
        pushed = []
        for value in node.values:
            self.with_guards(list(pushed), [value])
            pushed.extend(guards_from_test(value, is_and))

    @staticmethod
    def failure_handlers(base: str | None, is_import: bool) -> set[str]:
        """Handlers that catch the error a missing API raises: a missing module raises ModuleNotFoundError,
        a missing name in an existing module ImportError, a missing attribute AttributeError and a missing
        builtin NameError."""
        if is_import:
            return {"ImportError"} if base is not None else {"ImportError", "ModuleNotFoundError"}
        return {"AttributeError"} if base is not None else {"NameError"}

    def handler_names(self, handler: ast.ExceptHandler) -> set[str]:
        if handler.type is None:
            return set()
        nodes = handler.type.elts if isinstance(handler.type, ast.Tuple) else [handler.type]
        return {n.id for n in nodes if isinstance(n, ast.Name)}

    def visit_Try(self, node: ast.Try) -> None:
        catches = frozenset().union(*(self.handler_names(handler) & CATCHES for handler in node.handlers))
        self.with_guards([("try", catches)] if catches else [], node.body, block=True)
        for handler in node.handlers:
            self.visit(handler)
        self.visit_block(node.orelse)
        self.visit_block(node.finalbody)

    def visit_TryStar(self, node: ast.AST) -> None:
        self.syntax_reported = True
        self.report(node, "`except*`", (3, 11), guard_hint=False)
        self.visit_Try(node)  # type: ignore[arg-type]

    def visit_TypeAlias(self, node: ast.AST) -> None:
        self.syntax_reported = True
        self.report(node, "a `type X = ...` statement", (3, 12), guard_hint=False)
        self.generic_visit(node)

    def decorator_guards(self, node: ast.AST) -> list[tuple]:
        guards = []
        for decorator in getattr(node, "decorator_list", []):
            if not isinstance(decorator, ast.Call) or not decorator.args:
                continue
            func = decorator.func
            name = func.attr if isinstance(func, ast.Attribute) else getattr(func, "id", None)
            if name in SKIP_DECORATORS:
                guards.extend(guards_from_test(decorator.args[0], SKIP_DECORATORS[name]))
        return guards

    def visit_function(self, node) -> None:
        if getattr(node, "type_params", None):
            self.syntax_reported = True
            self.report(node, "PEP 695 type parameters", (3, 12), guard_hint=False)
        for decorator in node.decorator_list:
            self.visit(decorator)
        guards = self.decorator_guards(node)
        self.guards.extend(guards)
        self.visit(node.args)
        if node.returns is not None:
            self.in_annotation += 1
            self.visit(node.returns)
            self.in_annotation -= 1
        self.visit_block(node.body)
        if guards:
            del self.guards[len(self.guards) - len(guards):]

    visit_FunctionDef = visit_function
    visit_AsyncFunctionDef = visit_function

    def visit_ClassDef(self, node: ast.ClassDef) -> None:
        if getattr(node, "type_params", None):
            self.syntax_reported = True
            self.report(node, "PEP 695 type parameters", (3, 12), guard_hint=False)
        for decorator in node.decorator_list:
            self.visit(decorator)
        guards = self.decorator_guards(node)
        self.guards.extend(guards)
        for base in node.bases:
            self.visit(base)
        for keyword in node.keywords:
            self.visit(keyword)
        self.visit_block(node.body)
        if guards:
            del self.guards[len(self.guards) - len(guards):]

    def visit_arg(self, node: ast.arg) -> None:
        if node.annotation is not None:
            if isinstance(node.annotation, ast.Starred):
                self.syntax_reported = True
                self.report(node, "unpacking in an annotation (`*args: *Ts`)", (3, 11), guard_hint=False)
            self.in_annotation += 1
            self.visit(node.annotation)
            self.in_annotation -= 1

    def visit_AnnAssign(self, node: ast.AnnAssign) -> None:
        self.visit(node.target)
        self.in_annotation += 1
        self.visit(node.annotation)
        self.in_annotation -= 1
        if node.value is not None:
            self.visit(node.value)

    def visit_Subscript(self, node: ast.Subscript) -> None:
        elements = node.slice.elts if isinstance(node.slice, ast.Tuple) else [node.slice]
        if any(isinstance(element, ast.Starred) for element in elements):
            self.syntax_reported = True
            self.report(node, "unpacking inside a subscript (`tuple[*Ts]`)", (3, 11), guard_hint=False)
        self.generic_visit(node)

    def visit_Import(self, node: ast.Import) -> None:
        for alias in node.names:
            parts = alias.name.split(".")
            for end in range(1, len(parts) + 1):
                full = ".".join(parts[:end])
                if self.check_name(node, full, None, None, is_import=True):
                    break

    def visit_ImportFrom(self, node: ast.ImportFrom) -> None:
        if node.level or not node.module:
            return
        parts = node.module.split(".")
        for end in range(1, len(parts) + 1):
            if self.check_name(node, ".".join(parts[:end]), None, None, is_import=True):
                return
        for alias in node.names:
            self.check_name(node, f"{node.module}.{alias.name}", node.module, alias.name, is_import=True)

    def visit_Name(self, node: ast.Name) -> None:
        version = BUILTINS.get(node.id)
        if (version is not None and isinstance(node.ctx, ast.Load) and node.id not in self.bound
                and self.required(version) and not self.guarded(version, None, None,
                                                                is_annotation=self.in_annotation > 0)):
            self.report(node, f"builtin `{node.id}`", version)

    def visit_Attribute(self, node: ast.Attribute) -> None:
        parts = dotted(node)
        if parts is not None and len(parts) > 1:
            full = self.resolve(parts)
            if full in API:
                self.check_name(node, full, ast.unparse(node.value), node.attr)
        method = METHODS.get(node.attr)
        if method is not None and self.required(method[0]):
            version, receiver = method
            if self.receiver_matches(node.value, receiver) and not self.guarded(
                    version, ast.unparse(node.value), node.attr, is_annotation=self.in_annotation > 0):
                self.report(node, f"`.{node.attr}`", version)
        self.generic_visit(node)

    def receiver_matches(self, receiver: ast.AST, kind: str) -> bool:
        if kind == "any":
            return True
        if kind == "self":
            return isinstance(receiver, ast.Name) and receiver.id in ("self", "cls")
        return self.is_pathy(receiver)


def scan_source(source: str, floor: tuple[int, int], name: str = "<source>") -> list[str]:
    """Findings for one module's text, as 'name:line: message' strings."""
    try:
        tree = ast.parse(source, filename=name)
    except SyntaxError as error:
        return [f"{name}:{error.lineno or 0}: does not parse on the interpreter running this "
                f"check: {error.msg}"]
    scanner = Scanner(tree, floor)
    scanner.visit(tree)
    findings = list(scanner.findings)
    if not scanner.syntax_reported:
        # Catch syntax the explicit checks above do not name (the parser knows more).
        try:
            ast.parse(source, filename=name, feature_version=floor)
        except SyntaxError as error:
            findings.append((error.lineno or 0, f"syntax newer than the supported floor "
                                                f"{version_text(floor)}: {error.msg}"))
    return [f"{name}:{line}: {message}" for line, message in sorted(findings)]


def tracked_python(root: Path, roots=SCAN_ROOTS) -> list[Path]:
    try:
        listing = subprocess.run(["git", "ls-files", "-z", "--", *roots], cwd=root,
                                 stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, check=True).stdout
        files = [root / os.fsdecode(item) for item in listing.split(b"\0") if item]
        files = [path for path in files if path.suffix == ".py" and path.is_file()]
        if files:
            return sorted(files)
    except (OSError, subprocess.CalledProcessError):
        pass
    return walk_python([root / name for name in roots])


def walk_python(paths: list[Path]) -> list[Path]:
    files = []
    for path in paths:
        if path.is_file():
            files.append(path)
            continue
        for directory, names, filenames in os.walk(path):
            names[:] = sorted(n for n in names if n not in SKIPPED_DIRS)
            files.extend(Path(directory) / f for f in sorted(filenames) if f.endswith(".py"))
    return sorted(files)


def scan(root: Path, paths: list[str] | None = None,
         floor: tuple[int, int] | None = None) -> tuple[list[str], int]:
    floor = floor or read_floor(root)
    files = walk_python([root / p for p in paths]) if paths else tracked_python(root)
    findings = []
    for path in files:
        try:
            source = path.read_text(encoding="utf-8")
        except (OSError, UnicodeDecodeError) as error:
            findings.append(f"{path}: cannot read: {error}")
            continue
        rel = path.relative_to(root).as_posix() if path.is_relative_to(root) else str(path)
        findings.extend(scan_source(source, floor, rel))
    return findings, len(files)


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--root", type=Path, default=ROOT)
    parser.add_argument("paths", nargs="*",
                        help="files or directories under --root (default: tracked .py under "
                             + ", ".join(SCAN_ROOTS) + ")")
    args = parser.parse_args(argv)
    root = args.root.resolve()
    try:
        floor = read_floor(root)
        findings, scanned = scan(root, args.paths, floor)
    except (OSError, ValueError) as error:
        print(f"python floor: {error}", file=sys.stderr)
        return 2
    if findings:
        print("\n".join(findings), file=sys.stderr)
        print(f"python floor: {len(findings)} finding(s) in {scanned} files "
              f"(floor {version_text(floor)})", file=sys.stderr)
        return 1
    print(f"python floor ok: {scanned} files scanned against {version_text(floor)}, 0 findings")
    return 0


if __name__ == "__main__":
    sys.exit(main())
