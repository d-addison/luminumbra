#!/usr/bin/env python3
"""Flag range-for loops that iterate a member of a temporary (dangling in C++20).

    for (const auto& check : Json::parse(report.json).at("checks")) { ... }

Before C++23 only the object a range-for initializer finally binds to
is lifetime-extended. Here that is the reference returned by .at(), not the
Json temporary it was called on. The temporary is destroyed at the end of the
range initializer, so the body reads freed memory. Iterating the temporary
itself (for (v : Json::parse(text))) is safe, and so is naming it first:

    const auto parsed = Json::parse(report.json);
    for (const auto& check : parsed.at("checks")) { ... }

The check is lexical, not a type analysis. A range-for is flagged when its range
expression applies ".", "->" or "[" to the result of a call to a parse-like
function (parse, Parse, parse_x, ParseX; qualified or member calls both count).
Transparent wrappers are move, as_const, forward<...>, ref and cref (unqualified,
std:: or ::std::), plus static_cast<...> and const_cast<...> to reference types
ending in & or &&. Every other enclosing call is assumed owning and stays
unflagged; enclosing lists and subscripts also hide the parse call. This is the
supported detection boundary. A wrapped bare parse result with no member chained
on it, such as std::move(Json::parse(text)), is not flagged. Which chains return a
reference is not inspected: even .get<T>() that copies is flagged. Bind the
temporary to a local, or append the marker named by EXEMPT in a comment on the
for header or the line above it for a deliberate exception.

Comments and string, character and raw-string literals are ignored. Headers that
span several lines and C++20 range-for init-statements are handled.

Exit status: 0 clean, 1 findings, 2 unreadable input.
"""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path
from typing import NamedTuple

ROOT = Path(__file__).resolve().parents[2]
SCAN_ROOTS = ("src", "include", "test", "tools")
SOURCE_SUFFIXES = {".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx", ".inl", ".ipp", ".tpp"}
SKIP_PARTS = {".git", "__pycache__", "build", "third_party", "_deps", "vendor"}
EXEMPT = "range-for-temporary: exempt"

PARSE_CALL = re.compile(r"(?<![\w$])(?:parse|Parse)(?:[_A-Z]\w*)?\s*\(")
FOR_HEADER = re.compile(r"(?<![\w$.>:])for\s*\(")
REFERENCE_WRAPPER = re.compile(
    r"(?<![\w$])(?P<namespace>(?P<global>::\s*)?std\s*::\s*)?"
    r"(?P<name>move|as_const|forward|ref|cref|static_cast|const_cast)\s*$"
)
# Comments and literals are blanked before analysis. Numbers are consumed as a
# unit so a digit separator (1'000) is never read as a character literal.
LEXEMES = re.compile(
    r"(?P<comment>//(?:\\[ \t]*\r?\n|[^\n\\]|\\)*|/\*.*?(?:\*/|\Z))"
    r'|(?P<raw>(?<![\w$])(?:u8|u|U|L)?R"(?P<delim>[^\s()\\"]{0,16})\(.*?\)(?P=delim)")'
    r"|(?P<number>(?<![\w$])\d(?:[\w.]|'(?=\w)|(?<=[eEpP])[+-])*)"
    r'|(?P<string>"(?:\\.|[^"\\\n])*")'
    r"|(?P<char>'(?:\\.|[^'\\\n])*')",
    re.DOTALL,
)
OPENERS = {"(": ")", "[": "]", "{": "}"}
CLOSERS = {")", "]", "}"}


class Finding(NamedTuple):
    line: int
    callee: str


def blank(match: re.Match) -> str:
    text = match[0]
    if match.lastgroup == "number":
        return text
    keep = "" if match.lastgroup == "comment" else '"' if match.lastgroup != "char" else "'"
    body = "".join(c if c == "\n" else " " for c in text)
    if keep and len(text) >= 2:
        return keep + body[1:-1] + keep
    return body


def mask(text: str) -> str:
    """Return text with comments and literal contents replaced by spaces (same offsets)."""
    return LEXEMES.sub(blank, text)


def matching_close(text: str, open_index: int) -> int:
    """Index of the bracket closing text[open_index], or -1 when unbalanced."""
    stack = []
    for index in range(open_index, len(text)):
        char = text[index]
        if char in OPENERS:
            stack.append(OPENERS[char])
        elif char in CLOSERS:
            if not stack or stack.pop() != char:
                return -1
            if not stack:
                return index
    return -1


def range_expression(header: str) -> tuple[int, str] | None:
    """Return (offset, text) of the range expression of a for-header, or None for a classic for."""
    depth = 0
    last_semicolon = -1
    semicolons = 0
    for index, char in enumerate(header):
        if char in OPENERS:
            depth += 1
        elif char in CLOSERS:
            depth -= 1
        elif char == ";" and depth == 0:
            semicolons += 1
            last_semicolon = index
    if semicolons > 1:
        return None
    start = last_semicolon + 1
    depth = 0
    for index in range(start, len(header)):
        char = header[index]
        if char in OPENERS:
            depth += 1
        elif char in CLOSERS:
            depth -= 1
        elif char == ":" and depth == 0:
            if header[index + 1:index + 2] == ":" or header[index - 1:index] == ":":
                continue
            return index + 1, header[index + 1:]
    return None


def reference_wrapper(before: str) -> bool:
    """Whether the callee before an opening parenthesis preserves a reference."""
    target = None
    if before.endswith(">"):
        depth = 0
        for index in range(len(before) - 1, -1, -1):
            if before[index] == ">":
                depth += 1
            elif before[index] == "<":
                depth -= 1
                if depth == 0:
                    target = before[index + 1:-1].rstrip()
                    before = before[:index].rstrip()
                    break
        else:
            return False
    match = REFERENCE_WRAPPER.search(before)
    if not match:
        return False
    # A member template call may spell x.template forward<T>(...).
    prefix = re.sub(r"\btemplate\s*$", "", before[:match.start()]).rstrip()
    if prefix.endswith((".", "->", "::")):
        return False
    if match["global"] and prefix and (prefix[-1].isalnum() or prefix[-1] in "_$>)]"):
        return False
    if match["name"] in {"static_cast", "const_cast"}:
        return not match["namespace"] and target is not None and target.endswith("&")
    return match["name"] != "forward" or target is not None


def enclosing_brackets(expression: str, position: int) -> list[bool]:
    """For each bracket open at position, whether it groups or transparently wraps."""
    stack = []
    for index in range(position):
        char = expression[index]
        if char in OPENERS:
            before = expression[:index].rstrip()
            is_call = char == "(" and bool(before) and (before[-1].isalnum() or before[-1] in "_>)]")
            stack.append(char == "(" and (not is_call or reference_wrapper(before)))
        elif char in CLOSERS and stack:
            stack.pop()
    return stack


def postfix_follows(expression: str, start: int, groupings: int) -> bool:
    """True when ".", "->" or "[" applies to the value that ends at start."""
    index = start
    while True:
        while index < len(expression) and expression[index].isspace():
            index += 1
        rest = expression[index:index + 2]
        if rest[:1] == "[" or rest == "->" or (rest[:1] == "." and rest != ".."):
            return True
        if rest[:1] == ")" and groupings:
            groupings -= 1
            index += 1
            continue
        return False


def temporaries_in(expression: str) -> list[tuple[int, str]]:
    """Return (offset, callee) for each parse-like temporary the expression chains a member onto."""
    found = []
    for match in PARSE_CALL.finditer(expression):
        stack = enclosing_brackets(expression, match.start())
        if not all(stack):  # An owning call, list or subscript consumes the result.
            continue
        close = matching_close(expression, match.end() - 1)
        if close >= 0 and postfix_follows(expression, close + 1, len(stack)):
            found.append((match.start(), match[0].rstrip("( \t\r\n")))
    return found


def scan_text(text: str) -> list[Finding]:
    """Return findings for one C++ source text, ordered by line."""
    if "arse" not in text:  # Cheap prefilter: every finding needs a parse/Parse call.
        return []
    code = mask(text)
    lines = text.split("\n")
    findings = []
    seen = set()
    for match in FOR_HEADER.finditer(code):
        open_index = match.end() - 1
        close = matching_close(code, open_index)
        if close < 0:
            continue
        header = code[open_index + 1:close]
        parts = range_expression(header)
        if parts is None:
            continue
        offset, expression = parts
        first = code.count("\n", 0, match.start())
        last = code.count("\n", 0, close)
        if any(EXEMPT in line for line in lines[max(first - 1, 0):last + 1]):
            continue
        base = open_index + 1 + offset
        for position, callee in temporaries_in(expression):
            if base + position not in seen:
                seen.add(base + position)
                findings.append(Finding(code.count("\n", 0, base + position) + 1, callee))
    return sorted(findings)


def format_finding(path: str, finding: Finding) -> str:
    return (f"{path}:{finding.line}: range-for applies a member access to the temporary returned by "
            f"{finding.callee}(); under C++20 the temporary dies before the loop body runs. "
            "Bind it to a local first")


def source_files(root: Path, targets: list[str]) -> list[Path]:
    files = []
    for target in targets:
        path = root / target
        if not path.exists():
            raise FileNotFoundError(f"no such file or directory: {target}")
        candidates = [path] if path.is_file() else sorted(path.rglob("*"))
        for candidate in candidates:
            parts = candidate.relative_to(root).parts
            if (candidate.suffix in SOURCE_SUFFIXES and candidate.is_file()
                    and not SKIP_PARTS & set(parts)):
                files.append(candidate)
    return sorted(set(files))


def scan(root: Path, targets: list[str] | None = None) -> tuple[list[str], int]:
    """Return (formatted findings, files scanned) under root."""
    findings = []
    files = source_files(root, list(targets or SCAN_ROOTS))
    for path in files:
        relative = path.relative_to(root).as_posix()
        text = path.read_text(encoding="utf-8", errors="replace")
        findings.extend(format_finding(relative, finding) for finding in scan_text(text))
    return findings, len(files)


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--root", type=Path, default=ROOT)
    parser.add_argument("paths", nargs="*",
                        help="files or directories under --root (default: " + ", ".join(SCAN_ROOTS) + ")")
    args = parser.parse_args(argv)
    root = args.root.resolve()
    try:
        findings, scanned = scan(root, args.paths or [name for name in SCAN_ROOTS if (root / name).exists()])
    except OSError as error:
        print(f"range-for temporaries: {error}", file=sys.stderr)
        return 2
    if findings:
        print("\n".join(findings), file=sys.stderr)
        print(f"range-for temporaries: {len(findings)} finding(s) in {scanned} files", file=sys.stderr)
        return 1
    print(f"range-for temporaries ok: {scanned} files scanned, 0 findings")
    return 0


if __name__ == "__main__":
    sys.exit(main())
