#!/usr/bin/env python3
"""Fail closed unless a staged install prefix holds a runtime root the engine can find.

The release workflow installs the client and server to <prefix>/bin and their resources to
<prefix>/share/luminumbra. The engine finds those resources through the sentinel files
named in src/luminumbra_client/app/RuntimeRoot.h. This check needs no GPU and launches
nothing. It requires that:

* the sentinel list in RuntimeRoot.h, the installed runtime root in FilesystemPath.h and
  the install(DIRECTORY ...) rule in CMakeLists.txt agree, so a sentinel that the install
  rules exclude (the packaged-audio regression) fails before any package is built, and
* every sentinel is a regular file under <prefix>/share/luminumbra in the staged tree.
"""

from __future__ import annotations

import argparse
from fnmatch import fnmatchcase
from pathlib import Path, PurePosixPath
import re
import sys

ROOT = Path(__file__).resolve().parents[2]
RUNTIME_ROOT_HEADER = "src/luminumbra_client/app/RuntimeRoot.h"
FILESYSTEM_HEADER = "src/luminumbra_common/core/FilesystemPath.h"
CMAKE_LISTS = "CMakeLists.txt"
RUNTIME_DESTINATION = "bin"
SENTINEL_LIST = re.compile(r"kRuntimeRootSentinels\b[^=]*=\s*\{(?P<body>[^}]*)\}")
INSTALLED_ROOT = re.compile(r'kInstalledRuntimeRoot\b[^=]*=\s*"(?P<value>[^"]+)"')
STRING = re.compile(r'"([^"\\]*)"')
INSTALL_BLOCK = re.compile(r"install\(\s*(?P<kind>[A-Z]+)(?P<body>[^)]*)\)")


class LayoutError(ValueError):
    pass


def require(condition: bool, message: str) -> None:
    if not condition:
        raise LayoutError(message)


def parse_sentinels(header: str) -> list[str]:
    """Return the runtime-root sentinel paths declared in RuntimeRoot.h."""
    match = SENTINEL_LIST.search(header)
    require(match is not None, "RuntimeRoot.h does not declare kRuntimeRootSentinels")
    sentinels = STRING.findall(match["body"])
    require(bool(sentinels), "kRuntimeRootSentinels is empty")
    require(len(set(sentinels)) == len(sentinels), "kRuntimeRootSentinels repeats a path")
    for sentinel in sentinels:
        path = PurePosixPath(sentinel)
        require(not path.is_absolute() and ".." not in path.parts and sentinel == path.as_posix(),
                f"sentinel is not a normalized relative path: {sentinel}")
    return sentinels


def parse_installed_root(header: str) -> str:
    """Return the install-prefix-relative runtime root declared in FilesystemPath.h."""
    match = INSTALLED_ROOT.search(header)
    require(match is not None, "FilesystemPath.h does not declare kInstalledRuntimeRoot")
    return match["value"]


class InstallRules:
    def __init__(self, directories: list[str], destination: str, excludes: list[str],
                 runtime_destination: str):
        self.directories = directories
        self.destination = destination
        self.excludes = excludes
        self.runtime_destination = runtime_destination


def parse_install_rules(cmake: str, installed_root: str) -> InstallRules:
    """Read the install(DIRECTORY ...) rule that targets the installed runtime root."""
    rules = None
    runtime_destination = None
    for match in INSTALL_BLOCK.finditer(cmake):
        tokens = match["body"].split()
        if match["kind"] == "TARGETS" and "RUNTIME" in tokens:
            index = tokens.index("RUNTIME")
            if tokens[index + 1:index + 2] == ["DESTINATION"] and index + 2 < len(tokens):
                runtime_destination = tokens[index + 2]
        if match["kind"] != "DIRECTORY" or "DESTINATION" not in tokens:
            continue
        split = tokens.index("DESTINATION")
        if tokens[split + 1:split + 2] != [installed_root]:
            continue
        require(rules is None, f"more than one install(DIRECTORY) targets {installed_root}")
        excludes = []
        rest = tokens[split + 2:]
        for index, token in enumerate(rest):
            if token in ("PATTERN", "REGEX") and rest[index + 2:index + 3] == ["EXCLUDE"]:
                require(token == "PATTERN", "the layout check models PATTERN excludes only")
                excludes.append(rest[index + 1].strip('"'))
        rules = InstallRules(tokens[:split], installed_root, excludes, runtime_destination or "")
    require(rules is not None, f"no install(DIRECTORY) targets {installed_root}")
    require(runtime_destination is not None, "no install(TARGETS ... RUNTIME DESTINATION) rule")
    rules.runtime_destination = runtime_destination
    return rules


def excluded(relative: str, patterns: list[str]) -> bool:
    """Model CMake PATTERN ... EXCLUDE: a pattern with a slash matches the path tail,
    otherwise it matches the final name; every component of the path is tested."""
    parts = PurePosixPath(relative).parts
    for end in range(1, len(parts) + 1):
        for pattern in patterns:
            width = pattern.count("/") + 1
            if end >= width and fnmatchcase("/".join(parts[end - width:end]), pattern):
                return True
    return False


def check_rules(sentinels: list[str], installed_root: str, rules: InstallRules) -> None:
    require(rules.runtime_destination == RUNTIME_DESTINATION,
            f"binaries install to {rules.runtime_destination!r}, but discovery expects "
            f"<exe dir>/../{installed_root}")
    for sentinel in sentinels:
        top = PurePosixPath(sentinel).parts[0]
        require(top in rules.directories,
                f"install rules do not copy {top}/, which holds sentinel {sentinel}")
        require(not excluded(sentinel, rules.excludes),
                f"install rules exclude sentinel {sentinel} (excludes: {rules.excludes})")


def check_stage(prefix: Path, sentinels: list[str], installed_root: str) -> None:
    root = prefix / installed_root
    require(root.is_dir(), f"staged runtime root is missing: {installed_root}")
    missing = [sentinel for sentinel in sentinels if not (root / sentinel).is_file()]
    require(not missing, f"staged runtime root {installed_root} lacks: {', '.join(missing)}")


def check(prefix: Path, repo: Path = ROOT) -> list[str]:
    sentinels = parse_sentinels((repo / RUNTIME_ROOT_HEADER).read_text(encoding="utf-8"))
    installed_root = parse_installed_root((repo / FILESYSTEM_HEADER).read_text(encoding="utf-8"))
    rules = parse_install_rules((repo / CMAKE_LISTS).read_text(encoding="utf-8"), installed_root)
    check_rules(sentinels, installed_root, rules)
    check_stage(prefix, sentinels, installed_root)
    return sentinels


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, required=True, help="install prefix holding bin/ and share/")
    parser.add_argument("--repo", type=Path, default=ROOT, help="source checkout (default: this one)")
    args = parser.parse_args(argv)
    try:
        sentinels = check(args.root, args.repo)
    except (LayoutError, OSError, UnicodeDecodeError) as error:
        print(f"package layout check: FAIL: {error}", file=sys.stderr)
        return 1
    print(f"package layout check: PASS {len(sentinels)} sentinels")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
