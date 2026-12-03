#!/usr/bin/env python3
"""Require --hidden-window on every documented graphical-client launch command.

The owner uses the host while captures run, so every recipe, README and script
usage text that launches the graphical client or its QA scenario build must keep its window hidden. This
is a cheap text scan (no build): it joins continuation lines, finds command
lines that launch the client, and requires the flag per launch command.

A command line launches the client when the client binary is at command
position, or when option flags follow the binary name. The binary appearing as
the value of another option (for example a runner's client path option), as a
build target or in prose is not a launch. Append the marker named by EXEMPT to a
line (or the line above it) for a deliberate visible-window recipe.

Commands split only on unquoted, unescaped separators; an unquoted shell comment
ends the command, and the flag must be an argument of the launching command.
Variable assignments and invocations are applied in command order. Python files
are scanned inside their string literals (and in docstring text outside them).
"""

from __future__ import annotations

import argparse
import ast
import os
import re
import sys
from pathlib import Path
from typing import NamedTuple

FLAG = "--hidden-window"
EXEMPT = "hidden-window-lint: exempt"
SCAN_DIRECTORIES = ("docs", "tools")
SCAN_SUFFIXES = {".md", ".txt", ".py", ".ps1", ".sh"}
SKIP_DIRECTORIES = {".git", "__pycache__", "node_modules", "build"}
# These carry command-line fixtures for the scan itself.
SKIP_FILES = {"tools/ci/check_client_hidden_window.py", "tools/ci/test_check_client_hidden_window.py"}
MAX_FILE_BYTES = 4 * 1024 * 1024

BINARY = "luminumbra_client"  # Cheap substring prefilter for the patterns below.
BINARY_PATTERN = re.compile(r"luminumbra_client(?:_qa)?_app(?:\.exe)?(?![\w/\\])")
OPTION_NEXT = re.compile(r"[\"'`]?\s+--[A-Za-z]")
CONTINUATION = re.compile(r"(?:\\|`|\^)\s*$")
FENCE = re.compile(r"^\s*(```|~~~)")
INLINE_CODE = re.compile(r"`([^`\n]+)`")
COMMAND_PREFIX = re.compile(r"^[\s$>&.]*(?:PS[^>]*>)?[\s$>&.]*$")
VARIABLE_ASSIGNMENT = re.compile(r"\$\{?(\w+)\}?\s*=(?!=)|(?:^|[\s;])(?:export\s+)?(\w+)=")
SEPARATORS = ("&&", "||", ";", "|")
PY_STRING = re.compile(r"""(?P<quote>['"])(?P<body>(?:\\.|(?!(?P=quote)).)*)(?P=quote)""")
FLAG_PUNCTUATION = "\"'`,()[]{}@"


class Finding(NamedTuple):
    path: str
    line: int
    text: str


def _joined_lines(lines: list[str]) -> list[tuple[int, str]]:
    """Return (first line number, text) for each logical line."""
    logical: list[tuple[int, str]] = []
    start = 0
    pending: list[str] = []
    for index, line in enumerate(lines):
        if not pending:
            start = index
        if CONTINUATION.search(line):
            pending.append(CONTINUATION.sub("", line).rstrip() + " ")
            continue
        pending.append(line)
        logical.append((start + 1, "".join(pending)))
        pending = []
    if pending:
        logical.append((start + 1, "".join(pending)))
    return logical


def _client_variables(text: str) -> set[str]:
    """Names assigned a graphical client path anywhere in the file."""
    names: set[str] = set()
    for line in text.splitlines():
        if BINARY_PATTERN.search(line) is None:
            continue
        for match in VARIABLE_ASSIGNMENT.finditer(line):
            if BINARY_PATTERN.search(line, match.end()) is not None:
                names.add(match.group(1) or match.group(2))
    return names


def _command_segments(scope: str) -> list[str]:
    """Separate commands in a logical line or inline code span.

    Only unquoted, unescaped ;, &&, || and | separate commands, and an unquoted
    # that starts a word begins a comment ending the scope. A backslash or
    backtick escapes the next character outside single quotes.
    """
    segments: list[str] = []
    current: list[str] = []
    quote = ""
    index = 0
    while index < len(scope):
        char = scope[index]
        if quote:
            if char == "\\" and quote == '"' and index + 1 < len(scope):
                current.append(scope[index:index + 2])
                index += 2
                continue
            if char == quote:
                quote = ""
            current.append(char)
            index += 1
            continue
        if char in "\\`" and index + 1 < len(scope):
            current.append(scope[index:index + 2])
            index += 2
            continue
        if char in "'\"":
            quote = char
        elif char == "#" and (index == 0 or scope[index - 1].isspace()):
            break
        else:
            separator = next((token for token in SEPARATORS if scope.startswith(token, index)), "")
            if separator:
                segments.append("".join(current))
                current = []
                index += len(separator)
                continue
        current.append(char)
        index += 1
    segments.append("".join(current))
    return segments


def _unquoted_commas(word: str) -> list[str]:
    """Split a word on commas outside quotes (PowerShell array elements)."""
    parts: list[str] = []
    current: list[str] = []
    quote = ""
    for char in word:
        if quote:
            if char == quote:
                quote = ""
        elif char in "'\"":
            quote = char
        elif char == ",":
            parts.append("".join(current))
            current = []
            continue
        current.append(char)
    parts.append("".join(current))
    return parts


def _passes_flag(command: str) -> bool:
    """Whether --hidden-window is an argument of the command, not a substring of one.

    A quoted, comma-separated PowerShell array such as @('--no-audio','--hidden-window')
    is one whitespace word with several elements; an unquoted comma is part of one
    shell argument.
    """
    for word in command.split():
        if word.strip(FLAG_PUNCTUATION) == FLAG:
            return True
        if "'" in word or '"' in word:
            if any(part.strip(FLAG_PUNCTUATION) == FLAG for part in _unquoted_commas(word)):
                return True
    return False


def _apply_assignments(command: str, variables: set[str]) -> None:
    """Track or forget the variables this command assigns."""
    for match in VARIABLE_ASSIGNMENT.finditer(command):
        name = match.group(1) or match.group(2)
        if BINARY_PATTERN.search(command, match.end()) is not None:
            variables.add(name)
        else:
            variables.discard(name)


def _launches(scope: str, variables: set[str], *, inline: bool = False) -> bool:
    """Whether the text scope launches the client without --hidden-window.

    Assignments update variables in command order, after the launch check of
    the command that contains them, including in exempt scopes.
    """
    exempt = EXEMPT in scope
    found = False
    for command in _command_segments(scope):
        if not exempt and not found and not _passes_flag(command):
            found = _command_launches(command, variables, inline=inline)
        _apply_assignments(command, variables)
    return found


def _command_launches(command: str, variables: set[str], *, inline: bool) -> bool:
    """Whether one command launches the client (the caller checked the flag)."""
    for match in BINARY_PATTERN.finditer(command):
        word_start = max(command.rfind(" ", 0, match.start()), command.rfind("\t", 0, match.start())) + 1
        word_prefix = command[word_start:match.start()].lstrip("\"'`")
        word_prefix = re.sub(r"^[A-Za-z]:[\\/]", "", word_prefix)
        before = command[:word_start]
        if re.search(r"[=:]", word_prefix):
            continue  # Assignment value, option=value or URL.
        words = before.split()
        if words and words[-1].startswith("-"):
            continue  # Value of another option.
        at_command = COMMAND_PREFIX.fullmatch(before.strip("\"'`") + " ") is not None
        if word_prefix and not word_prefix.endswith(("/", "\\")):
            continue  # Part of a longer identifier or path component.
        rest = command[match.end():].lstrip("\"'`").strip()
        bare_launch = at_command and not inline and (not rest or rest[0] in "|>&;*@$<")
        if bare_launch or OPTION_NEXT.match(command, match.end()) is not None:
            return True
    for name in variables:
        invoke = re.search(r"(?:^|[\s;&(])[\"']?\$\{?" + re.escape(name) + r"\}?[\"']?(?=\s|$)(?!\s*[=+.\[])", command)
        if invoke is not None and COMMAND_PREFIX.fullmatch(command[:invoke.start()].strip() + " "):
            return True
    return False


def _python_string_texts(text: str) -> list[tuple[int, str]] | None:
    """(first line, decoded text) of every string literal, or None if text is not valid Python.

    The decoded text keeps the shell quotes and arguments inside the string. An
    f-string is one text with {} where an expression is substituted, so its
    literal pieces stay one command.
    """
    try:
        tree = ast.parse(text)
    except (SyntaxError, ValueError):
        return None
    texts: list[tuple[int, str]] = []

    def visit(node: ast.AST) -> None:
        if isinstance(node, ast.Constant) and isinstance(node.value, str):
            texts.append((node.lineno, node.value))
        elif isinstance(node, ast.JoinedStr):
            texts.append((node.lineno, "".join(
                part.value if isinstance(part, ast.Constant) and isinstance(part.value, str) else "{}"
                for part in node.values)))
        else:
            for child in ast.iter_child_nodes(node):
                visit(child)

    visit(tree)
    return texts


def _scan_python(path: str, text: str, lines: list[str]) -> list[Finding]:
    """Client launches inside Python string literals and docstrings."""
    def exempt(number: int) -> bool:
        return (1 <= number <= len(lines) and EXEMPT in lines[number - 1]) or (
            2 <= number <= len(lines) + 1 and EXEMPT in lines[number - 2])

    texts = _python_string_texts(text)
    findings: list[Finding] = []
    if texts is None:
        # Not parseable: fall back to the quoted literals of each line.
        for number, line in enumerate(lines, 1):
            if BINARY_PATTERN.search(line) is None or exempt(number):
                continue
            literals = [match.group("body") for match in PY_STRING.finditer(line)
                        if BINARY_PATTERN.search(match.group("body")) is not None]
            if any(_launches(scope, set(), inline=True) for scope in literals or [line]):
                findings.append(Finding(path, number, line.strip()))
        return findings
    reported: set[int] = set()
    for start, body in texts:
        if BINARY_PATTERN.search(body) is None:
            continue
        for offset, logical in _joined_lines(body.splitlines()):
            number = start + offset - 1
            if number in reported or BINARY_PATTERN.search(logical) is None or exempt(number):
                continue
            if _launches(logical, set(), inline=True):
                reported.add(number)
                shown = lines[number - 1].strip() if number <= len(lines) else logical.strip()
                findings.append(Finding(path, number, shown))
    return sorted(findings, key=lambda finding: finding.line)


def scan_text(path: str, text: str) -> list[Finding]:
    """Return the client command lines in text that lack --hidden-window."""
    if BINARY not in text and not _client_variables(text):
        return []
    suffix = Path(path).suffix.lower()
    variables: set[str] = set()
    lines = text.splitlines()
    findings: list[Finding] = []

    def exempt(number: int) -> bool:
        return number >= 2 and EXEMPT in lines[number - 2]

    if suffix == ".py":
        return _scan_python(path, text, lines)

    fenced = False
    markdown = suffix == ".md"
    fence_open: dict[int, bool] = {}
    for number, line in enumerate(lines, 1):
        if markdown and FENCE.match(line):
            fenced = not fenced
        fence_open[number] = fenced
    for number, logical in _joined_lines(lines):
        if markdown and not fence_open[number]:
            # Prose: spans are fragments, so the line's assignments apply first.
            variables.difference_update(match.group(1) or match.group(2)
                                        for match in VARIABLE_ASSIGNMENT.finditer(logical))
            variables.update(_client_variables(logical))
            if exempt(number):
                continue
            for span in INLINE_CODE.finditer(logical):
                if _launches(span.group(1), set(variables), inline=True):
                    findings.append(Finding(path, number, span.group(1).strip()))
            continue
        if markdown and FENCE.match(logical):
            continue
        if exempt(number):
            for command in _command_segments(logical):
                _apply_assignments(command, variables)
            continue
        if _launches(logical, variables):
            findings.append(Finding(path, number, logical.strip()))
    return findings


def scan_tree(root: Path) -> list[Finding]:
    """Scan the documentation and tool recipes under root."""
    root = Path(root)
    candidates: list[Path] = [path for path in sorted(root.glob("*.md")) if path.is_file()]
    for directory in SCAN_DIRECTORIES:
        for current, names, files in os.walk(root / directory):
            names[:] = sorted(name for name in names if name not in SKIP_DIRECTORIES)
            candidates.extend(Path(current) / name for name in sorted(files))
    findings: list[Finding] = []
    for path in candidates:
        relative = path.relative_to(root).as_posix()
        if (path.suffix.lower() not in SCAN_SUFFIXES or relative in SKIP_FILES
                or path.is_symlink() or not path.is_file() or path.stat().st_size > MAX_FILE_BYTES):
            continue
        findings.extend(scan_text(relative, path.read_text(encoding="utf-8", errors="replace")))
    return findings


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parents[2])
    args = parser.parse_args(argv)
    findings = scan_tree(args.root)
    for finding in findings:
        print(f"{finding.path}:{finding.line}: client command lacks {FLAG}: {finding.text[:160]}")
    if findings:
        print(f"{len(findings)} client command line(s) lack {FLAG}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
