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

The flag must be a whole argument. A command is tokenized into complete
arguments before the comparison, so text inside a quoted argument (for example
'out --hidden-window capture.json') is never a flag. A command whose quotes do
not balance cannot be tokenized and counts as lacking the flag.

PowerShell versus POSIX syntax decides how arguments are formed. A .ps1 file,
a markdown fence tagged powershell/pwsh/ps1, or a command written with the &
call operator, Start-Process, -ArgumentList, an @( ) array or a PS prompt is
PowerShell; a .sh file or a fence tagged sh/bash/shell/zsh is POSIX; anything
else is PowerShell only when the command shows one of those markers. In
PowerShell an unquoted comma separates array elements, so
@('--no-audio','--hidden-window') passes the flag, and a single quote inside
single quotes is doubled while a double-quoted string escapes with a backtick.
In POSIX an unquoted comma is part of one argument, so 'out.json','--hidden-window'
is the single argument out.json,--hidden-window and does not pass the flag.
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
FENCE = re.compile(r"^\s*(```|~~~)\s*([\w+-]*)")
FENCE_LINE = re.compile(r"^\s*(?:```|~~~)[\w+-]*\s*$")
INLINE_CODE = re.compile(r"`([^`\n]+)`")
COMMAND_PREFIX = re.compile(r"^[\s$>&.]*(?:PS[^>]*>)?[\s$>&.]*$")
VARIABLE_ASSIGNMENT = re.compile(r"\$\{?(\w+)\}?\s*=(?!=)|(?:^|[\s;])(?:export\s+)?(\w+)=")
SEPARATORS = ("&&", "||", ";", "|")
PY_STRING = re.compile(r"""(?P<quote>['"])(?P<body>(?:\\.|(?!(?P=quote)).)*)(?P=quote)""")
POWERSHELL_MARKERS = re.compile(
    r"^\s*(?:PS[^>]*>\s*)?&(?=[\s'\"$.])|\bStart-Process\b|-ArgumentList\b|(?<![\w$])@\(|^\s*PS[^>]*>",
    re.IGNORECASE)
POWERSHELL_FENCES = {"powershell", "pwsh", "ps1", "ps", "psh"}
POSIX_FENCES = {"sh", "bash", "shell", "zsh"}
# Unquoted characters that end an argument without being part of it.
POSIX_DELIMITERS = "()&<>"
POWERSHELL_DELIMITERS = ",(){}[]@&"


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
        if CONTINUATION.search(line) and not FENCE_LINE.match(line):  # A bare ``` fence is not a backtick continuation.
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


def _is_powershell(command: str, syntax: str | None) -> bool:
    """Whether the command is written in PowerShell (the file or fence decides, else its markers)."""
    if syntax is not None:
        return syntax == "powershell"
    return POWERSHELL_MARKERS.search(command) is not None


def _fence_syntax(language: str) -> str | None:
    """The syntax a markdown fence's language tag names, if it names one."""
    language = language.lower()
    if language in POWERSHELL_FENCES:
        return "powershell"
    return "posix" if language in POSIX_FENCES else None


def _tokenize(text: str, powershell: bool) -> list[str] | None:
    """Split text into complete shell arguments, or None if its quotes do not balance.

    POSIX: single quotes are literal, double quotes honour a backslash before
    a quote, backslash, $, backtick or newline, and a backslash outside quotes
    escapes the next character. PowerShell: a doubled single quote inside single
    quotes is one quote, a doubled double quote or a backtick escapes inside double
    quotes, a backtick escapes outside quotes, and an unquoted comma separates
    array elements.
    """
    delimiters = POWERSHELL_DELIMITERS if powershell else POSIX_DELIMITERS
    escape = "`" if powershell else "\\"
    tokens: list[str] = []
    current: list[str] = []
    started = False
    index = 0
    length = len(text)
    while index < length:
        char = text[index]
        if char.isspace() or char in delimiters:
            if started:
                tokens.append("".join(current))
                current, started = [], False
            index += 1
        elif char == "'":
            started = True
            index += 1
            while True:
                if index >= length:
                    return None
                if text[index] == "'":
                    if powershell and text.startswith("'", index + 1):
                        current.append("'")
                        index += 2
                        continue
                    index += 1
                    break
                current.append(text[index])
                index += 1
        elif char == '"':
            started = True
            index += 1
            while True:
                if index >= length:
                    return None
                inner = text[index]
                if inner == '"':
                    if powershell and text.startswith('"', index + 1):
                        current.append('"')
                        index += 2
                        continue
                    index += 1
                    break
                if inner == escape and index + 1 < length and (powershell or text[index + 1] in '"\\$`\n'):
                    current.append(text[index + 1])
                    index += 2
                    continue
                current.append(inner)
                index += 1
        elif char == escape:
            started = True
            if index + 1 < length:
                current.append(text[index + 1])
            index += 2
        else:
            started = True
            current.append(char)
            index += 1
    if started:
        tokens.append("".join(current))
    return tokens


def _has_flag(command: str, powershell: bool) -> bool:
    """Whether a complete argument of the command is the flag.

    A command that does not name the client binary as an argument of its own
    (an echo string or a nested `bash -c` script holds it inside one quoted
    argument) is searched inside that quoted text, tokenized the same way.
    """
    tokens = _tokenize(command, powershell)
    if tokens is None:
        return False
    if FLAG in tokens:
        return True
    embedded = [token for token in tokens if BINARY_PATTERN.search(token) is not None]
    if any(not any(char.isspace() for char in token) for token in embedded):
        return False
    return any(_has_flag(token, powershell) for token in embedded)


def _passes_flag(command: str, syntax: str | None = None) -> bool:
    """Whether --hidden-window is a whole argument of the command, not text inside one."""
    return _has_flag(command, _is_powershell(command, syntax))


def _apply_assignments(command: str, variables: set[str]) -> None:
    """Track or forget the variables this command assigns."""
    for match in VARIABLE_ASSIGNMENT.finditer(command):
        name = match.group(1) or match.group(2)
        if BINARY_PATTERN.search(command, match.end()) is not None:
            variables.add(name)
        else:
            variables.discard(name)


def _launches(scope: str, variables: set[str], *, inline: bool = False, syntax: str | None = None) -> bool:
    """Whether the text scope launches the client without --hidden-window.

    Assignments update variables in command order, after the launch check of
    the command that contains them, including in exempt scopes.
    """
    exempt = EXEMPT in scope
    found = False
    for command in _command_segments(scope):
        if not exempt and not found and not _passes_flag(command, syntax):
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
    fence_syntaxes: dict[int, str | None] = {}
    fence_language = ""
    for number, line in enumerate(lines, 1):
        opening = FENCE.match(line) if markdown else None
        if opening:
            fenced = not fenced
            fence_language = opening.group(2) if fenced else ""
        fence_open[number] = fenced
        fence_syntaxes[number] = _fence_syntax(fence_language)
    file_syntax = {".ps1": "powershell", ".sh": "posix"}.get(suffix)
    for number, logical in _joined_lines(lines):
        syntax = fence_syntaxes[number] if markdown else file_syntax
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
        if _launches(logical, variables, syntax=syntax):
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
