#!/usr/bin/env python3
"""Flag nlohmann json values compared with == or != against a std::string_view.

    document->at("schema") == kSchema      // kSchema is a std::string_view

MSVC rejects this under C++20 with error C2666: the json value converts to a
string_view (implicit conversion operator) while the string_view converts to a
json (converting constructor), so basic_json's operator== and the reversed
candidate of std::operator== for basic_string_view are equally good. GCC and
Clang accept the line, so only a Windows build ever found it. Compare a json
value with a string_view through the shared helper instead:

    JsonEquals(document->at("schema"), kSchema)

The helper (Luminumbra::Core::JsonEquals in core/JsonCompare.h) is true only for
a json string with the same text. It never throws, which keeps the old behaviour
for values that are not strings.

The check is lexical, not a type analysis. Names declared as std::string_view
(constants, parameters, locals) are collected per file, and constants spelled
kName are collected across the tree so a header constant used in a .cpp is known.
A name is a json value in a file when it is declared as Json, json,
nlohmann::json or nlohmann::ordered_json, or as auto bound to an .at("key") or
["key"] result. An operand is a json value when its last step is .at("key"),
->at("key") or ["key"], when it is .at(...) of a known json name, or when it is
a known json name. An operand is a string_view when it is a known string_view
name, an element of a std::array or C array of string_view, std::string_view(...) or
std::string_view{...}, or a "text"sv literal. Comments and string and character
literals are ignored. Only ==/!= with a json operand on one side and a
string_view operand on the other is flagged. The Linux compilers accept the
spelling, which is why this scan exists. Append the marker named by EXEMPT in a
comment on the comparison line or the line above it for a deliberate exception.

Exit status: 0 clean, 1 findings, 2 unreadable input.
"""

from __future__ import annotations

import argparse
import bisect
import re
import sys
from pathlib import Path
from typing import NamedTuple

sys.path.insert(0, str(Path(__file__).resolve().parent))
from check_range_for_temporaries import SCAN_ROOTS, SKIP_PARTS, SOURCE_SUFFIXES, mask, matching_close

ROOT = Path(__file__).resolve().parents[2]
EXEMPT = "json-string-view: exempt"
HELPER = "JsonEquals"

# std::string_view kX = ..., constexpr std::string_view kX{...}, parameters and
# locals. A name followed by "(" is a function, not a value.
SV_DECL = re.compile(
    r"(?<![\w$:])(?:::\s*)?(?:std\s*::\s*)?string_view\s+(?:const\s+)?[&*]?\s*(?P<name>[A-Za-z_]\w*)\s*(?=[=;,){\[])")
SV_AUTO = re.compile(
    r"\bauto\s+(?:const\s+)?(?P<name>[A-Za-z_]\w*)\s*=\s*(?:::\s*)?(?:std\s*::\s*)?string_view\s*[({]")
SV_ARRAY = re.compile(
    r"\bstd\s*::\s*array\s*<\s*(?:const\s+)?(?:std\s*::\s*)?string_view\s*,[^;{}]*?>\s*(?:const\s+)?"
    r"(?P<name>[A-Za-z_]\w*)\s*(?=[=;{\[])")
JSON_DECL = re.compile(
    r"(?<![\w$:])(?:(?:::\s*)?nlohmann\s*::\s*)?(?:ordered_)?[Jj]son\s*(?:const\s*)?[&*]*\s*"
    r"(?P<name>[A-Za-z_]\w*)\s*(?=[=;,){\[])")
JSON_AUTO = re.compile(
    r"\bauto\s*(?:const\s*)?[&*]{0,2}\s*(?P<name>[A-Za-z_]\w*)\s*=\s*[^;]*?"
    r"(?:(?:\.|->)\s*at\s*\(\s*\"[^\"]*\"\s*\)|\[\s*\"[^\"]*\"\s*\])\s*;")
# Any declaration "Type name" (also parameters); the nearest earlier declaration of a
# name decides whether that name is a string_view at a later use, so a std::string
# or double of the same name in another function does not count.
ANY_DECL = re.compile(
    r"(?<![\w$.>])(?P<type>(?:[A-Za-z_]\w*\s*::\s*)*[A-Za-z_]\w*(?:\s*<[^;(){}]*?>)?)\s*(?:const\s*)?[&*]*\s*"
    r"(?P<name>[A-Za-z_]\w*)\s*(?=[=;,){:\[])")
BINDING_DECL = re.compile(r"\bauto\s*(?:const\s*)?[&*]{0,2}\s*\[(?P<names>[^\]]*)\]")
NOT_TYPES = {"return", "case", "else", "delete", "new", "throw", "goto", "co_return", "co_yield",
             "typename", "using", "namespace", "class", "struct", "enum", "union", "do", "sizeof",
             "const", "static", "constexpr", "inline", "volatile", "mutable", "operator"}
CONSTANT_NAME = re.compile(r"k[A-Z]\w*$")

JSON_LAST_STEP = re.compile(
    r"(?:(?:\.|->)\s*at\s*\(\s*\"[^\"]*\"\s*\)|\[\s*\"[^\"]*\"\s*\])\s*$")
JSON_AT_ANY = re.compile(r"(?:\.|->)\s*at\s*\([^()]*\)\s*$")
IDENT = re.compile(r"[A-Za-z_]\w*")
PLAIN_NAME = re.compile(r"(?:(?:[A-Za-z_]\w*)\s*(?:::|\.|->)\s*)*(?P<last>[A-Za-z_]\w*)")
ARRAY_ELEMENT = re.compile(
    r"(?:(?:[A-Za-z_]\w*)\s*(?:::|\.|->)\s*)*(?P<last>[A-Za-z_]\w*)\s*\[[^\]\"]*\]")
SV_CONSTRUCTION = re.compile(r"(?:::\s*)?(?:std\s*::\s*)?string_view\s*[({]")
SV_LITERAL = re.compile(r'"[^"]*"sv')
TEMPLATE_ARGS = re.compile(r"<[\w:\s,*&]*>(?=\s*\()")
OPERATOR = re.compile(r"(?<![=!<>+\-*/%&|^])(==|!=)(?!=)")
SEPARATORS = ("::", "->", ".")


class Finding(NamedTuple):
    line: int
    left: str
    operator: str
    right: str


def skip_space_back(code: str, end: int) -> int:
    while end > 0 and code[end - 1].isspace():
        end -= 1
    return end


def skip_space(code: str, start: int) -> int:
    while start < len(code) and code[start].isspace():
        start += 1
    return start


def match_back(code: str, close_index: int) -> int:
    """Index of the bracket opening code[close_index], or -1 when unbalanced."""
    opener = {")": "(", "]": "[", ">": "<"}
    stack = [opener[code[close_index]]]
    for index in range(close_index - 1, -1, -1):
        char = code[index]
        if char in ")]":
            stack.append(opener[char])
        elif char in "([<":
            if not stack or stack.pop() != char:
                return -1
            if not stack:
                return index
    return -1


def identifier_start(code: str, end: int) -> int:
    """Start of the identifier that ends at code[end], or -1."""
    index = end
    while index > 0 and (code[index - 1].isalnum() or code[index - 1] == "_"):
        index -= 1
    return index if index < end and not code[index].isdigit() else -1


def operand_before(code: str, end: int) -> str:
    """The postfix chain (a.b->c[..](..)) that ends before code[end], or ""."""
    index = skip_space_back(code, end)
    stop = index
    if index >= 3 and code[index - 2:index] == "sv" and code[index - 3] == '"':
        opening = code.rfind('"', 0, index - 3)
        return code[opening:stop] if opening >= 0 else ""
    while True:
        cursor = index
        while cursor > 0 and code[cursor - 1] in ")]":
            opening = match_back(code, cursor - 1)
            if opening < 0:
                return ""
            cursor = skip_space_back(code, opening)
            if cursor > 0 and code[cursor - 1] == ">":
                template = match_back(code, cursor - 1)
                if template < 0:
                    return ""
                cursor = skip_space_back(code, template)
        index = identifier_start(code, cursor)
        if index < 0:
            return ""
        before = skip_space_back(code, index)
        for separator in SEPARATORS:
            if code.endswith(separator, 0, before):
                if separator == "." and before >= 2 and code[before - 2].isdigit():
                    return ""
                index = skip_space_back(code, before - len(separator))
                break
        else:
            return code[index:stop]


def operand_after(code: str, start: int) -> str:
    """The postfix chain that begins at code[start], or ""."""
    index = skip_space(code, start)
    while index < len(code) and code[index] in "!*&-+~":
        index = skip_space(code, index + 1)
    first = index
    if code.startswith('"', index):
        closing = code.find('"', index + 1)
        if closing < 0:
            return ""
        index = closing + 1
        return code[first:index + 2] if code.startswith("sv", index) else code[first:index]
    if code.startswith("::", index):
        index += 2
    while True:
        name = IDENT.match(code, index)
        if not name:
            return ""
        index = name.end()
        template = TEMPLATE_ARGS.match(code, index)
        if template:
            index = template.end()
        while True:
            probe = skip_space(code, index)
            if probe < len(code) and code[probe] in "([{":
                closing = matching_close(code, probe)
                if closing < 0:
                    return ""
                index = closing + 1
            else:
                break
        probe = skip_space(code, index)
        for separator in SEPARATORS:
            if code.startswith(separator, probe):
                index = skip_space(code, probe + len(separator))
                break
        else:
            return code[first:index]


def declared_names(code: str) -> tuple[set[str], set[str], set[str]]:
    """(string_view names, std::array<string_view> names, json names) declared in code."""
    views = {match["name"] for pattern in (SV_DECL, SV_AUTO) for match in pattern.finditer(code)}
    arrays = {match["name"] for match in SV_ARRAY.finditer(code)}
    values = {match["name"] for pattern in (JSON_DECL, JSON_AUTO) for match in pattern.finditer(code)}
    return views, arrays, values


def declaration_index(code: str) -> dict[str, tuple[list[int], list[bool]]]:
    """name -> (positions, is-string_view flags) of every declaration, in source order."""
    found: dict[str, list[tuple[int, bool]]] = {}
    for match in ANY_DECL.finditer(code):
        kind = " ".join(match["type"].split())
        if kind in NOT_TYPES:
            continue
        found.setdefault(match["name"], []).append((match.start("name"), kind.endswith("string_view")))
    for match in SV_AUTO.finditer(code):
        found.setdefault(match["name"], []).append((match.start("name"), True))
    for match in BINDING_DECL.finditer(code):
        for name in re.findall(r"[A-Za-z_]\w*", match["names"]):
            found.setdefault(name, []).append((match.start(), False))
    return {name: ([p for p, _ in sorted(rows)], [f for _, f in sorted(rows)])
            for name, rows in found.items()}


def declared_as_view(index: dict[str, tuple[list[int], list[bool]]], name: str, position: int) -> bool:
    rows = index.get(name)
    if not rows:
        return False
    at = bisect.bisect_right(rows[0], position) - 1
    return at >= 0 and rows[1][at]


def constants(code: str) -> set[str]:
    """kName constants declared as std::string_view (header constants cross files)."""
    views, _, _ = declared_names(code)
    return {name for name in views if CONSTANT_NAME.match(name)}


def is_json(chain: str, values: set[str]) -> bool:
    chain = chain.strip()
    if JSON_LAST_STEP.search(chain):
        return True
    if re.fullmatch(r"[A-Za-z_]\w*", chain):
        return chain in values
    base = re.match(r"[A-Za-z_]\w*", chain)
    return bool(base and base[0] in values and JSON_AT_ANY.search(chain))


def is_string_view(chain: str, views: set[str], arrays: set[str], index, position: int) -> bool:
    chain = chain.strip()
    if SV_LITERAL.fullmatch(chain) or SV_CONSTRUCTION.match(chain):
        return True
    name = PLAIN_NAME.fullmatch(chain)
    if name:
        last = name["last"]
        if CONSTANT_NAME.match(last):
            return last in views
        return declared_as_view(index, last, position)
    element = ARRAY_ELEMENT.fullmatch(chain)
    if not element:
        return False
    last = element["last"]
    return last in arrays or (last in views and CONSTANT_NAME.match(last) is not None) \
        or declared_as_view(index, last, position)


def scan_text(text: str, known_constants: set[str] | frozenset[str] = frozenset()) -> list[Finding]:
    """Return findings for one C++ source text, ordered by line."""
    if "==" not in text and "!=" not in text:
        return []
    code = mask(text)
    views, arrays, values = declared_names(code)
    views |= set(known_constants)
    index = declaration_index(code)
    lines = text.split("\n")
    findings = []
    for match in OPERATOR.finditer(code):
        left = operand_before(code, match.start())
        right = operand_after(code, match.end())
        if not left or not right:
            continue
        if not ((is_json(left, values) and is_string_view(right, views, arrays, index, match.start()))
                or (is_string_view(left, views, arrays, index, match.start()) and is_json(right, values))):
            continue
        line = code.count("\n", 0, match.start()) + 1
        if any(EXEMPT in lines[number] for number in (line - 2, line - 1) if 0 <= number < len(lines)):
            continue
        findings.append(Finding(line, " ".join(left.split()), match[1], " ".join(right.split())))
    return findings


def format_finding(path: str, finding: Finding) -> str:
    return (f"{path}:{finding.line}: json compared with a std::string_view "
            f"({finding.left} {finding.operator} {finding.right}); MSVC rejects this under C++20 "
            f"with error C2666. Use {HELPER}(json, view)")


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
    files = source_files(root, list(targets or SCAN_ROOTS))
    texts = {path: path.read_text(encoding="utf-8", errors="replace") for path in files}
    known: set[str] = set()
    for text in texts.values():
        if "string_view" in text:
            known |= constants(mask(text))
    findings = []
    for path, text in texts.items():
        relative = path.relative_to(root).as_posix()
        findings.extend(format_finding(relative, finding) for finding in scan_text(text, known))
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
        print(f"json string_view compare: {error}", file=sys.stderr)
        return 2
    if findings:
        print("\n".join(findings), file=sys.stderr)
        print(f"json string_view compare: {len(findings)} finding(s) in {scanned} files", file=sys.stderr)
        return 1
    print(f"json string_view compare ok: {scanned} files scanned, 0 findings")
    return 0


if __name__ == "__main__":
    sys.exit(main())
