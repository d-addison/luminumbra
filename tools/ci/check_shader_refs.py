#!/usr/bin/env python3
"""Fail when first-party text names a shader file that does not exist under res/shaders/.

A shader rename (issue 1606) leaves comments, test strings, manifests and docs that
still name the old file. A reader who follows such a name finds nothing, and a
"must match X verbatim" contract points at a file that is gone.

What is scanned: every file git lists (tracked or untracked, not ignored) under
ROOTS. In C-like source and shader files only comments and string literals are
read, so a struct member that happens to end in a stage name is not mistaken for
a file name.
In Python only comments and string tokens are read. Every other text file
(markdown, json, yaml, cmake, shell) is read whole.

What counts as a shader file name: a token ending in .frag, .vert, .comp, .geom
or .glsl, either bare (``skybox.frag``) or path-qualified (``res/shaders/skybox.frag``).
Resolution:
  * a path that contains a ``shaders/`` directory must name an existing file at
    that relative path under res/shaders/;
  * any other token (bare, or under some other directory) must match the file
    name of a shader that exists somewhere under res/shaders/.

Intentional mentions of names that do not exist (the historical rename example in
docs/development/naming.md, fake shader names that tests write into temporary
directories) live in tools/ci/shader_reference_allowlist.json. Each entry names
one file, the exact tokens that file may mention, and the reason. An entry that
no longer matches anything fails too, so the allowlist can only shrink. The one
wildcard, ``"names": ["*"]``, exempts a whole file whose subject is shader names
themselves (this check's own tests); use it for nothing else.
"""

from __future__ import annotations

import argparse
from bisect import bisect_right
import io
import json
import os
from pathlib import Path, PurePosixPath
import posixpath
import re
import subprocess
import sys
import tokenize


ROOT = Path(__file__).resolve().parents[2]
ALLOWLIST = "tools/ci/shader_reference_allowlist.json"
SHADER_DIR = "res/shaders/"
MAX_INPUT = 10 * 1024 * 1024
# .github is listed explicitly because git ls-files sees it (rg does not by default).
# Workflow path filters and gate scripts name shader files, so a rename can strand them.
ROOTS = ("res", "src", "include", "test", "tools", "docs", "data", "config", "cmake",
         "scripts", "worlds", ".github")
SHADER_SUFFIXES = (".frag", ".vert", ".comp", ".geom", ".glsl")
# Shader stages and includes are C-like text: only comments and strings are read.
C_LIKE = {".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx", ".inl", ".ipp",
          ".frag", ".vert", ".comp", ".geom", ".glsl", ".tesc", ".tese", ".hlsl"}

# A shader file name token. The lookbehind keeps the match from starting inside a
# longer name; the lookahead rejects ``x.frag.spv`` and ``x.fragment`` while still
# allowing a sentence-ending dot. ``*.frag`` and a bare ``.frag`` do not match.
NAME = re.compile(
    r"(?<![\w.-])((?:[\w.-]*/)*[\w-]+(?:\.[\w-]+)*?\.(?:frag|vert|comp|geom|glsl))(?![\w-]|\.\w)")
# Comments, raw strings, strings and character literals of C-like languages, in the
# order a scanner meets them (a quote inside a comment must not open a string).
C_SEGMENT = re.compile(
    r'//[^\n]*|/\*.*?\*/|R"([^()\s\\]{0,16})\(.*?\)\1"|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'',
    re.DOTALL)


def listed(root: Path) -> list[str]:
    output = subprocess.check_output(
        ["git", "ls-files", "--cached", "--others", "--exclude-standard", "-z", "--", *ROOTS],
        cwd=root)
    return sorted({os.fsdecode(raw) for raw in output.split(b"\0") if raw})


def read_text(root: Path, relative: str) -> str | None:
    path = root / relative
    try:
        if not path.is_file() or path.stat().st_size > MAX_INPUT:
            return None
        data = path.read_bytes()
    except OSError:
        return None
    if b"\0" in data:
        return None
    try:
        return data.decode("utf-8")
    except UnicodeDecodeError:
        return None


def line_of(starts: list[int], offset: int) -> int:
    return bisect_right(starts, offset)


def segments(relative: str, text: str) -> list[tuple[int, str]]:
    """Return (first line, text) pieces that may name a file."""
    suffix = PurePosixPath(relative).suffix.lower()
    if suffix in C_LIKE:
        starts = [0] + [match.end() for match in re.finditer(r"\n", text)]
        return [(line_of(starts, match.start()), match.group(0)) for match in C_SEGMENT.finditer(text)]
    if suffix == ".py":
        pieces = []
        wanted = {tokenize.STRING, tokenize.COMMENT, getattr(tokenize, "FSTRING_MIDDLE", -1)}
        try:
            for token in tokenize.generate_tokens(io.StringIO(text).readline):
                if token.type in wanted:
                    pieces.append((token.start[0], token.string))
            return pieces
        except (tokenize.TokenError, IndentationError, SyntaxError):
            pass  # not valid Python: fall back to reading the whole file
    return [(1, text)]


def references(relative: str, text: str) -> list[tuple[int, str]]:
    found = []
    for first_line, piece in segments(relative, text):
        for match in NAME.finditer(piece):
            found.append((first_line + piece.count("\n", 0, match.start()), match.group(1)))
    return found


class Shaders:
    def __init__(self, files: list[str]):
        self.paths = {name[len(SHADER_DIR):] for name in files if name.startswith(SHADER_DIR)}
        self.names = {PurePosixPath(path).name for path in self.paths}

    def exists(self, token: str) -> bool:
        parts = token.split("/")
        if "shaders" in parts[:-1]:
            relative = "/".join(parts[parts.index("shaders") + 1:])
            return posixpath.normpath(relative) in self.paths
        return parts[-1] in self.names


def load_allowlist(root: Path) -> dict[str, dict[str, str]]:
    """Return file -> {token: reason}. Raises ValueError for a malformed list."""
    path = root / ALLOWLIST
    try:
        document = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as error:
        raise ValueError(f"cannot read {ALLOWLIST}: {error}") from error
    entries = document.get("entries") if isinstance(document, dict) else None
    if not isinstance(entries, list):
        raise ValueError(f"{ALLOWLIST}: expected an object with an 'entries' list")
    allowed: dict[str, dict[str, str]] = {}
    for index, entry in enumerate(entries):
        label = f"{ALLOWLIST}: entry {index}"
        if not isinstance(entry, dict) or set(entry) != {"file", "names", "reason"}:
            raise ValueError(f"{label}: expected exactly file, names and reason")
        file, names, reason = entry["file"], entry["names"], entry["reason"]
        if not isinstance(file, str) or not file or file in allowed:
            raise ValueError(f"{label}: file must be a unique non-empty string")
        if (not isinstance(names, list) or not names
                or not all(isinstance(name, str) and name for name in names)
                or names != sorted(set(names)) or ("*" in names and len(names) > 1)):
            raise ValueError(f"{label} ({file}): names must be a sorted list of unique strings, "
                             "or exactly [\"*\"]")
        if not isinstance(reason, str) or not reason.strip():
            raise ValueError(f"{label} ({file}): a reason is required")
        allowed[file] = {name: reason for name in names}
    return allowed


def scan(root: Path) -> tuple[list[str], dict[str, int]]:
    """Return (errors, statistics). Errors are sorted, one per line."""
    files = listed(root)
    shaders = Shaders(files)
    allowed = load_allowlist(root)
    used: set[tuple[str, str]] = set()
    errors = []
    checked = count = 0
    for relative in files:
        if relative == ALLOWLIST:
            continue
        text = read_text(root, relative)
        if text is None:
            continue
        checked += 1
        for line, token in references(relative, text):
            count += 1
            if shaders.exists(token):
                continue
            listed_names = allowed.get(relative, {})
            if token in listed_names or "*" in listed_names:
                used.add((relative, token if token in listed_names else "*"))
                continue
            errors.append(f"{relative}:{line}: names shader '{token}', which does not exist under "
                          f"{SHADER_DIR} (fix the name, or list it in {ALLOWLIST} with a reason)")
    present = set(files)
    for file, names in sorted(allowed.items()):
        for name in names:
            if (file, name) in used:
                continue
            why = "file is gone" if file not in present else "no longer a missing-shader mention"
            errors.append(f"{ALLOWLIST}: stale entry '{name}' for {file} ({why}); remove it")
    return sorted(errors), {"files": checked, "references": count, "shaders": len(shaders.paths),
                            "allowed": sum(len(names) for names in allowed.values())}


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--root", type=Path, default=ROOT)
    args = parser.parse_args(argv)
    try:
        errors, stats = scan(args.root.resolve())
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        print(f"shader references: {error}", file=sys.stderr)
        return 1
    if errors:
        print("\n".join(errors), file=sys.stderr)
        print(f"shader references: {len(errors)} problem(s)", file=sys.stderr)
        return 1
    print(f"shader references ok: {stats['references']} mentions in {stats['files']} files resolve "
          f"to {stats['shaders']} shaders ({stats['allowed']} allowlisted)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
