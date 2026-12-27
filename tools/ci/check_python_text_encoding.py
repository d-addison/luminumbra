#!/usr/bin/env python3
"""Ratchet implicit Python text encodings under tools/ and test/ per file.

Calls are recognized syntactically, including import aliases. Unknown open modes
are conservatively treated as text; only a literal binary mode is exempt.
Like the include baseline, removals are allowed and tests never regenerate it.
"""

from __future__ import annotations

import argparse
import ast
from collections import Counter
import json
import os
from pathlib import Path, PurePosixPath
import stat
import subprocess
import sys


ROOT = Path(__file__).resolve().parents[2]
BASELINE = "tools/ci/python_text_encoding_baseline.json"
# Bound each source/baseline read, including a file that grows after fstat.
MAX_INPUT = 10 * 1024 * 1024


def argument(call, name, position, default=None):
    for keyword in call.keywords:
        if keyword.arg == name:
            return keyword.value
    return call.args[position] if len(call.args) > position else default


def findings(source, filename="<source>"):
    tree = ast.parse(source, filename=filename)
    builtin_open = {"open"}
    builtin_modules = {"builtins", "io"}
    path_classes = {"Path"}
    pathlib_modules = {"pathlib"}
    os_modules = {"os"}
    binary_modules = {"wave"}
    for node in ast.walk(tree):
        if isinstance(node, ast.ImportFrom):
            for alias in node.names:
                if node.module in {"builtins", "io"} and alias.name == "open":
                    builtin_open.add(alias.asname or alias.name)
                if node.module == "pathlib" and alias.name in {"Path", "PosixPath", "WindowsPath"}:
                    path_classes.add(alias.asname or alias.name)
        elif isinstance(node, ast.Import):
            for alias in node.names:
                if alias.name in {"builtins", "io"}:
                    builtin_modules.add(alias.asname or alias.name)
                if alias.name == "pathlib":
                    pathlib_modules.add(alias.asname or alias.name)
                if alias.name == "os":
                    os_modules.add(alias.asname or alias.name)
                if alias.name == "wave":
                    binary_modules.add(alias.asname or alias.name)

    def path_class(node):
        return ((isinstance(node, ast.Name) and node.id in path_classes)
                or (isinstance(node, ast.Attribute) and isinstance(node.value, ast.Name)
                    and node.value.id in pathlib_modules
                    and node.attr in {"Path", "PosixPath", "WindowsPath"}))

    result = []
    for call in ast.walk(tree):
        if not isinstance(call, ast.Call):
            continue
        function = call.func
        if isinstance(function, ast.Name) and function.id in builtin_open:
            method, offset = "open", 1
        elif isinstance(function, ast.Attribute):
            method = function.attr
            if method not in {"read_text", "write_text", "open"}:
                continue
            owner = function.value
            # os.open and wave.open never take a text encoding.
            if isinstance(owner, ast.Name) and (owner.id in os_modules or owner.id in binary_modules):
                continue
            # self.open()/cls.open() are the class's own helpers (test fixtures
            # define them); adding encoding= there raises TypeError.
            if isinstance(owner, ast.Name) and owner.id in {"self", "cls"}:
                continue
            offset = int(path_class(owner) or (isinstance(owner, ast.Name)
                         and owner.id in builtin_modules and method == "open"))
        else:
            continue
        if method == "open":
            # Only a network open, such as urllib's opener, takes a timeout.
            if any(keyword.arg == "timeout" for keyword in call.keywords):
                continue
            mode = argument(call, "mode", offset, ast.Constant("r"))
            if isinstance(mode, ast.Constant) and isinstance(mode.value, str) and "b" in mode.value:
                continue
            position = offset + 2
        else:
            position = offset + int(method == "write_text")
        encoding = argument(call, "encoding", position)
        if encoding is None or (isinstance(encoding, ast.Constant) and encoding.value is None):
            result.append((call.lineno, method))
    return sorted(result)


def read_source(path):
    descriptor = os.open(path, os.O_RDONLY | getattr(os, "O_NONBLOCK", 0)
                         | getattr(os, "O_NOFOLLOW", 0) | getattr(os, "O_BINARY", 0))
    with os.fdopen(descriptor, "rb") as stream:
        info = os.fstat(stream.fileno())
        if not stat.S_ISREG(info.st_mode) or info.st_size > MAX_INPUT:
            raise ValueError(f"not a bounded regular input: {path}")
        raw = stream.read(MAX_INPUT + 1)
        if len(raw) > MAX_INPUT:
            raise ValueError(f"input grew beyond read bound: {path}")
        return raw.decode("utf-8-sig")


def scan(root):
    paths = subprocess.check_output(
        ["git", "ls-files", "--cached", "--others", "--exclude-standard", "-z", "--", "tools", "test"],
        cwd=root)
    result = Counter()
    for name in sorted({os.fsdecode(raw) for raw in paths.split(b"\0") if raw}):
        if not name.endswith(".py"):
            continue
        try:
            source = read_source(root / name)
        except FileNotFoundError:
            continue  # A deleted tracked source retires its allowance.
        count = len(findings(source, name))
        if count:
            result[name] = count
    return result


def unique_object(pairs):
    result = {}
    for key, value in pairs:
        if key in result:
            raise ValueError(f"duplicate baseline key: {key}")
        result[key] = value
    return result


def parse_baseline(source):
    data = json.loads(source, object_pairs_hook=unique_object)
    if (not isinstance(data, dict) or set(data) != {"schema", "files"}
            or type(data["schema"]) is not int or data["schema"] != 1
            or not isinstance(data["files"], dict)):
        raise ValueError("invalid encoding baseline schema")
    for name, count in data["files"].items():
        path = PurePosixPath(name)
        if (not path.parts or path.as_posix() != name or path.parts[0] not in {"tools", "test"}
                or ".." in path.parts or "\\" in name or path.suffix != ".py"
                or type(count) is not int or count < 0):
            raise ValueError(f"invalid encoding baseline entry: {name}")
    if list(data["files"]) != sorted(data["files"]):
        raise ValueError("encoding baseline files must be sorted")
    return Counter(data["files"])


def committed_baseline(root, target="HEAD"):
    # CI passes the PR base as target: a baseline committed in the PR itself
    # must not be able to raise its own allowances.
    entry = subprocess.check_output(["git", "ls-tree", "-z", target, "--", BASELINE], cwd=root)
    if not entry:
        return None  # First introduction; subsequent changes can only shrink.
    raw = subprocess.check_output(["git", "show", f"{target}:{BASELINE}"], cwd=root)
    return parse_baseline(raw.decode("utf-8"))


def compare(observed, allowed):
    return [f"{name}: implicit text encodings {count} exceed baseline {allowed[name]}"
            for name, count in sorted(observed.items()) if count > allowed[name]]


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=ROOT)
    parser.add_argument("--target", default="HEAD",
                        help="revision whose committed baseline may not grow (default HEAD)")
    args = parser.parse_args(argv)
    if args.target.startswith("-"):
        parser.error("--target must name a revision")
    try:
        allowed = parse_baseline(read_source(args.root / BASELINE))
        committed = committed_baseline(args.root, args.target)
        observed = scan(args.root)
        errors = (["initial baseline exceeds observed counts: " + item for item in compare(allowed, observed)]
                  if committed is None else ["baseline grew: " + item for item in compare(allowed, committed)])
        errors.extend(compare(observed, allowed))
        if errors:
            print("\n".join(errors), file=sys.stderr)
            return 1
        return 0
    except (OSError, ValueError, SyntaxError, subprocess.CalledProcessError) as error:
        print(f"Python text encoding check: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
