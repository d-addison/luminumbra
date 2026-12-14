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
std:: or ::std::), plus static_cast<...>, const_cast<...> and reinterpret_cast<...>
to reference types ending in & or &&. Every other enclosing call is assumed owning
and stays unflagged; enclosing lists and subscripts also hide the parse call. This
is the supported detection boundary. Which chains return a reference is not
inspected: even .get<T>() that copies is flagged.

A bare parse result that a reference-returning wrapper alone forms the range
expression of is flagged too, such as std::move(Json::parse(text)): the wrapper's
reference is what the loop binds, so the parse temporary is not lifetime-extended.
The wrappers are move, as_const and forward<...>. static_cast and const_cast preserve
lifetime extension of the bare temporary; reinterpret_cast does not. ref and cref return
a reference_wrapper value and a cast to a non-reference type returns a prvalue, so
those stay quiet, as does iterating the bare result directly or inside grouping
parentheses only.

Bind the temporary to a local, or append the marker named by EXEMPT in a comment
on the for header or the line above it for a deliberate exception.

Comments and string, character and raw-string literals are ignored. A line comment
continues across a backslash immediately followed by a newline (CRLF included).
Intervening whitespace is not a portable splice: MSVC compiles the following line.
Headers that span several lines and C++20 range-for init-statements are handled.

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
    r"(?P<name>move|as_const|forward|ref|cref|static_cast|const_cast|reinterpret_cast)\s*$"
)
# Wrappers that return a reference the range-for would bind in place of the
# parse temporary. ref and cref return a reference_wrapper value instead, which
# is not a reference to the temporary, so a bare parse result inside them stays quiet.
# reinterpret_cast is transparent to references but does not extend lifetimes.
BARE_RESULT_WRAPPERS = {"move", "as_const", "forward", "reinterpret_cast"}
# Comments and literals are blanked before analysis. Numbers are consumed as a
# unit so a digit separator (1'000) is never read as a character literal.
# Only mask splices shared by all supported compilers, including MSVC.
LEXEMES = re.compile(
    r"(?P<comment>//(?:\\\r?\n|[^\n\\]|\\)*|/\*.*?(?:\*/|\Z))"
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


class EnclosingBracket(NamedTuple):
    wrapper: str | None
    open_index: int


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


def reference_wrapper(before: str, *, whole_expression: bool = False) -> str | None:
    """Name of the reference-preserving wrapper the callee before an opening parenthesis spells, or None."""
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
            return None
    match = REFERENCE_WRAPPER.search(before)
    if not match:
        return None
    # A member template call may spell x.template forward<T>(...).
    prefix = re.sub(r"\btemplate\s*$", "", before[:match.start()]).rstrip()
    if whole_expression and prefix:
        return None
    if prefix.endswith((".", "->", "::")):
        return None
    if match["global"] and prefix and (prefix[-1].isalnum() or prefix[-1] in "_$>)]"):
        return None
    name = match["name"]
    if name in {"static_cast", "const_cast", "reinterpret_cast"}:
        return name if not match["namespace"] and target is not None and target.endswith("&") else None
    return name if name != "forward" or target is not None else None


def enclosing_brackets(expression: str, position: int) -> list[EnclosingBracket]:
    """For each bracket open at position: "" when it only groups, the wrapper name when it
    transparently wraps a reference, or None when it consumes the value (call, list, subscript),
    together with the opening bracket's offset."""
    stack: list[EnclosingBracket] = []
    for index in range(position):
        char = expression[index]
        if char in OPENERS:
            before = expression[:index].rstrip()
            is_call = char == "(" and bool(before) and (before[-1].isalnum() or before[-1] in "_>)]")
            if char != "(":
                wrapper = None
            elif not is_call:
                wrapper = ""
            else:
                wrapper = reference_wrapper(before)
            stack.append(EnclosingBracket(wrapper, index))
        elif char in CLOSERS and stack:
            stack.pop()
    return stack


def opens_the_expression(expression: str, stack: list[EnclosingBracket]) -> bool:
    """True when the outer wrapper is preceded only by grouping parentheses and blanks."""
    start = 0
    for bracket in stack:
        before = expression[start:bracket.open_index].strip()
        if bracket.wrapper:
            return reference_wrapper(before, whole_expression=True) is not None
        if before:
            return False
        start = bracket.open_index + 1
    return False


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


def closes_the_expression(expression: str, start: int, groupings: int) -> bool:
    """True when only the groupings closing parentheses and blanks follow start."""
    rest = expression[start:]
    for _ in range(groupings):
        rest = rest.lstrip()
        if not rest.startswith(")"):
            return False
        rest = rest[1:]
    return not rest.strip()


def value_parts(expression: str) -> list[tuple[int, str]]:
    """Value operands of grouping, comma and conditional expressions, with offsets.

    Calls, lists, subscripts and template arguments are opaque here. An empty
    list denotes a leaf, including partial syntax that this lexical scan cannot split.
    """
    start = len(expression) - len(expression.lstrip())
    end = len(expression.rstrip())
    while start < end and expression[start] == "(" and matching_close(expression, start) == end - 1:
        start += 1
        end -= 1
        while start < end and expression[start].isspace():
            start += 1
        while end > start and expression[end - 1].isspace():
            end -= 1
    question = -1
    colon = -1
    nesting = 0
    comma = -1
    index = start
    while index < end:
        char = expression[index]
        if char in OPENERS:
            close = matching_close(expression, index)
            if close < 0:
                return []
            index = close + 1
            continue
        if char == "<" and re.search(r"\b(?:forward|static_cast|const_cast|reinterpret_cast)\s*$",
                                      expression[start:index]):
            depth = 1
            index += 1
            while index < end and depth:
                depth += (expression[index] == "<") - (expression[index] == ">")
                index += 1
            if depth:
                return []
            continue
        if char == "?":
            if question < 0:
                question = index
            nesting += 1
        elif char == ":" and expression[index - 1:index] != ":" and expression[index + 1:index + 2] != ":":
            nesting -= 1
            if nesting == 0 and colon < 0:
                colon = index
        elif char == "," and nesting == 0:
            comma = index
        index += 1
    if comma >= 0:
        return [(comma + 1, expression[comma + 1:end])]
    if question >= 0 and colon > question:
        return [(question + 1, expression[question + 1:colon]), (colon + 1, expression[colon + 1:end])]
    if start or end < len(expression):
        return [(start, expression[start:end])] if start < end else []
    return []


def reference_kind(expression: str) -> str | None:
    """Known value category of reference wrappers/casts; unknown operands may copy."""
    pending = [expression]
    kinds = set()
    while pending:
        operand = pending.pop()
        parts = value_parts(operand)
        if parts:
            pending.extend(part for _, part in parts)
            continue
        # Parentheses inside a template argument (decltype, for example) are
        # not the wrapper's argument list.
        opening = next((match.start() for match in re.finditer(r"\(", operand)
                        if reference_wrapper(operand[:match.start()].rstrip(), whole_expression=True)), -1)
        if opening < 0 or matching_close(operand, opening) != len(operand) - 1:
            return None
        before = operand[:opening].rstrip()
        wrapper = reference_wrapper(before, whole_expression=True)
        if wrapper in {None, "ref", "cref"}:
            return None
        if wrapper == "move":
            kinds.add("xvalue")
        elif wrapper == "as_const":
            kinds.add("lvalue")
        else:
            target = before[before.find("<") + 1:before.rfind(">")].rstrip()
            kinds.add("xvalue" if target.endswith("&&") or not target.endswith("&") else "lvalue")
    return next(iter(kinds)) if len(kinds) == 1 else None


def temporaries_in(expression: str) -> list[tuple[int, str]]:
    """Scan value operands, preserving reference-valued conditionals and comma RHSs."""
    pending = [(0, expression)]
    found = []
    while pending:
        offset, operand = pending.pop()
        parts = value_parts(operand)
        left_kind = reference_kind(parts[0][1]) if len(parts) == 2 else None
        if parts and (len(parts) == 1 or (left_kind is not None and left_kind == reference_kind(parts[1][1]))):
            pending.extend((offset + start, part) for start, part in parts)
        else:
            found.extend((offset + start, callee) for start, callee in simple_temporaries_in(operand))
    return sorted(found)


def simple_temporaries_in(expression: str) -> list[tuple[int, str]]:
    """Return (offset, callee) for each parse-like temporary that dies before the loop body.

    That is a parse call the expression chains a member onto, or one that a
    reference-preserving wrapper (std::move and so on) alone forms the range expression of.
    Iterating the bare result, or its grouping parentheses, stays lifetime-extended.
    """
    found = []
    for match in PARSE_CALL.finditer(expression):
        stack = enclosing_brackets(expression, match.start())
        if any(entry.wrapper is None for entry in stack):  # An owning call, list or subscript consumes it.
            continue
        close = matching_close(expression, match.end() - 1)
        if close < 0:
            continue
        wrapped_bare = (any(entry.wrapper in BARE_RESULT_WRAPPERS for entry in stack)
                        and opens_the_expression(expression, stack)
                        and closes_the_expression(expression, close + 1, len(stack)))
        if wrapped_bare or postfix_follows(expression, close + 1, len(stack)):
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
    return (f"{path}:{finding.line}: range-for binds a reference into the temporary returned by "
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
