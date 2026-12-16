#!/usr/bin/env python3
"""Fail when two headers define the same qualified type with different bodies.

Two definitions of one class break the one-definition rule even when each header
compiles on its own: the linker keeps one inline member, so an object built from
one definition can be destroyed or copied through the other. This scan finds
`struct`, `class`, `union` and `enum` definitions in headers, names them by their
enclosing namespaces and classes, and reports a name defined in two files whose
whitespace-normalised bodies differ.

Not counted: forward declarations, anything inside an anonymous namespace, inside
a function body or inside a preprocessor conditional (other than the include
guard), so mutually exclusive platform branches never collide.
"""
from __future__ import annotations

import argparse
import re
import sys
from collections import defaultdict
from pathlib import Path

HEADER_SUFFIXES = (".h", ".hpp", ".hh", ".hxx", ".inl", ".h.in")

_TYPE_HEAD = re.compile(
    r"\b(?:struct|class|union|enum(?:\s+class|\s+struct)?)\s+"
    r"(?:\[\[[^\]]*\]\]\s*)*(?:alignas\s*\([^)]*\)\s*)?(?P<name>[A-Za-z_]\w*(?:::\w+)*)"
    r"(?P<rest>[^;{}()]*)$"
)
_NAMESPACE_HEAD = re.compile(r"\bnamespace\b\s*(?P<name>[\w:]*)\s*(?:\[\[[^\]]*\]\])?\s*$")


def strip_comments_and_literals(text: str) -> str:
    """Blank comments, string and character literals; keep newlines and length."""
    out: list[str] = []
    i, n = 0, len(text)
    while i < n:
        two = text[i : i + 2]
        c = text[i]
        if two == "//":
            while i < n and text[i] != "\n":
                out.append(" ")
                i += 1
        elif two == "/*":
            end = text.find("*/", i + 2)
            end = n if end < 0 else end + 2
            out.extend(ch if ch == "\n" else " " for ch in text[i:end])
            i = end
        elif c == "R" and text[i + 1 : i + 2] == '"':
            m = re.compile(r'R"([^()\\ ]{0,16})\(').match(text, i)
            if m:
                close = ")" + m.group(1) + '"'
                end = text.find(close, m.end())
                end = n if end < 0 else end + len(close)
                out.extend(ch if ch == "\n" else " " for ch in text[i:end])
                i = end
            else:
                out.append(c)
                i += 1
        elif c in "\"'":
            if c == "'" and i > 0 and (text[i - 1].isalnum() or text[i - 1] == "_"):
                out.append(" ")  # digit separator such as 1'000
                i += 1
                continue
            j = i + 1
            while j < n and text[j] != c and text[j] != "\n":
                j += 2 if text[j] == "\\" else 1
            j = min(j + 1, n)
            out.extend(ch if ch == "\n" else " " for ch in text[i:j])
            i = j
        else:
            out.append(c)
            i += 1
    return "".join(out)


def mask_preprocessor(text: str) -> tuple[str, list[bool]]:
    """Blank directives; return the text and, per line, whether it is conditional."""
    lines = text.split("\n")
    conditional: list[bool] = []
    stack: list[bool] = []  # True when that #if is a real condition
    first_if_seen = False
    cont = False
    for idx, line in enumerate(lines):
        stripped = line.strip()
        is_directive = cont or stripped.startswith("#")
        if is_directive:
            cont = stripped.endswith("\\")
            m = re.match(r"#\s*(\w+)", stripped)
            word = m.group(1) if m else ""
            if word in ("if", "ifdef", "ifndef"):
                # The first #ifndef/#if !defined of a file is its include guard.
                guard = not first_if_seen and word == "ifndef"
                first_if_seen = True
                stack.append(not guard)
            elif word == "endif" and stack:
                stack.pop()
            lines[idx] = ""
            conditional.append(any(stack))
            continue
        conditional.append(any(stack))
    return "\n".join(lines), conditional


def strip_template_prefix(head: str) -> str:
    """Drop leading `template <...>` clauses so their `class T` is not a type head."""
    while True:
        m = re.match(r"\s*template\s*<", head)
        if not m:
            return head
        depth, i = 1, m.end()
        while i < len(head) and depth:
            depth += {"<": 1, ">": -1}.get(head[i], 0)
            i += 1
        head = head[i:]


def type_name(name: str, rest: str) -> str:
    """Skip export macros before the name; keep specialisation arguments after it."""
    while True:
        m = re.match(r"\s+([A-Za-z_]\w*(?:::\w+)*)", rest)
        if not m or m.group(1) == "final":
            break
        name, rest = m.group(1), rest[m.end() :]
    rest = rest.lstrip()
    if rest.startswith("<"):
        depth = 0
        for i, ch in enumerate(rest):
            depth += {"<": 1, ">": -1}.get(ch, 0)
            if depth == 0:
                return name + "".join(rest[: i + 1].split())
    return name


def scan_text(text: str) -> list[tuple[str, str]]:
    """Return (qualified name, normalised body) for each countable definition."""
    text, conditional = mask_preprocessor(strip_comments_and_literals(text))
    line_of = []
    line = 0
    for ch in text:
        line_of.append(line)
        if ch == "\n":
            line += 1
    results: list[tuple[str, str]] = []
    # scope entries: [kind, name, start, countable]
    scopes: list[list] = []
    head_start = 0
    for pos, ch in enumerate(text):
        if ch == ";":
            head_start = pos + 1
        elif ch == "{":
            head = text[head_start:pos]
            tail = strip_template_prefix(head).strip()
            outer_ok = all(s[3] for s in scopes)
            not_cond = not conditional[line_of[pos]]
            ns = _NAMESPACE_HEAD.search(tail)
            ty = None if ns else _TYPE_HEAD.search(tail)
            if ns:
                name = ns.group("name")
                scopes.append(["ns", name, pos, bool(name) and outer_ok and not_cond])
            elif ty and all(s[0] in ("ns", "type") for s in scopes):
                scopes.append(["type", type_name(ty["name"], ty["rest"]), pos, outer_ok and not_cond])
            else:
                scopes.append(["other", "", pos, False])
            head_start = pos + 1
        elif ch == "}":
            if scopes:
                kind, name, start, ok = scopes.pop()
                if kind == "type" and ok:
                    parts = [s[1] for s in scopes if s[0] in ("ns", "type")]
                    qualified = "::".join(p for p in parts + [name] if p)
                    body = " ".join(text[start + 1 : pos].split())
                    results.append((qualified, body))
            head_start = pos + 1
    return results


def iter_headers(root: Path, dirs: list[str]):
    for d in dirs:
        base = root / d
        if not base.is_dir():
            continue
        for path in sorted(base.rglob("*")):
            if path.is_file() and path.name.endswith(HEADER_SUFFIXES):
                yield path


def find_duplicates(root: Path, dirs: list[str]) -> dict[str, list[tuple[str, str]]]:
    seen: dict[str, dict[str, str]] = defaultdict(dict)
    for path in iter_headers(root, dirs):
        try:
            text = path.read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue
        rel = path.relative_to(root).as_posix()
        for qualified, body in scan_text(text):
            seen[qualified].setdefault(rel, body)
    clashes: dict[str, list[tuple[str, str]]] = {}
    for qualified, files in seen.items():
        if len(files) > 1 and len(set(files.values())) > 1:
            clashes[qualified] = sorted(files.items())
    return clashes


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--root", default=".", help="repository root")
    parser.add_argument("--dir", action="append", dest="dirs", help="directory under root (default src)")
    args = parser.parse_args(argv)
    root = Path(args.root).resolve()
    clashes = find_duplicates(root, args.dirs or ["src"])
    for qualified in sorted(clashes):
        print(f"duplicate type with different bodies: {qualified}")
        for rel, _ in clashes[qualified]:
            print(f"  {rel}")
    if clashes:
        print(f"{len(clashes)} duplicate type name(s)")
        return 1
    print("duplicate type check: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
