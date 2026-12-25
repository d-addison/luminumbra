"""Turn demangled symbols into short, stable names, and names into systems."""

from __future__ import annotations

import json
import re
from pathlib import Path
from typing import Any

SYSTEMS_FILE = Path(__file__).resolve().parent.parent / "profile_systems.json"

_OPERATORS = ("operator new[]", "operator delete[]", "operator new", "operator delete", "operator()", "operator<<=", "operator>>=", "operator<=>", "operator<<",
              "operator>>", "operator<=", "operator>=", "operator->*", "operator->",
              "operator<", "operator>")
_LAMBDA = re.compile(r"\{lambda\([^{}]*\)#(\d+)\}")
_CLONE = re.compile(r"\s*\[clone [^\]]*\]")


def short_name(symbol: str, limit: int = 200) -> str:
    """`void ns::Cls<T>::f<U>(int) const [clone .x]` -> `ns::Cls<>::f<>`.

    Template arguments, parameter lists, return types and compiler clone suffixes are removed so
    every instantiation of one function counts as one function.
    """
    text = _CLONE.sub("", symbol).strip()
    if not text or text.startswith("["):
        return text or "[unknown]"
    for _ in range(4):
        replaced = _LAMBDA.sub(lambda match: "{lambda#" + match.group(1) + "}", text)
        if replaced == text:
            break
        text = replaced
    # Also accept an already shortened name, so the function is idempotent.
    text = text.replace("(anonymous namespace)", "{anon}").replace("(anonymous)", "{anon}")
    held = {}
    for index, operator in enumerate(_OPERATORS):
        token = f"\x00{index}\x00"
        if operator in text:
            held[token] = operator
            text = text.replace(operator, token)
    # Collapse template argument lists; their contents may hold parentheses and spaces.
    out = []
    depth = 0
    for char in text:
        if char == "<":
            if depth == 0:
                out.append("<")
            depth += 1
        elif char == ">":
            depth = max(0, depth - 1)
            if depth == 0:
                out.append(">")
        elif depth == 0:
            out.append(char)
    text = "".join(out)
    # Drop every parameter list (balanced parentheses), so a function's lambdas keep their own names.
    kept = []
    depth = 0
    for char in text:
        if char == "(":
            depth += 1
        elif char == ")":
            depth = max(0, depth - 1)
        elif depth == 0:
            kept.append(char)
    text = "".join(kept).rstrip()
    # Trailing qualifiers (`const`, `&`, `noexcept`) belong to the signature, not the name.
    text = re.sub(r"(\s+(const|volatile|noexcept|&&|&))+$", "", text)
    # Drop the return type: it is separated from the name by a space outside brackets.
    space = text.rfind(" ")
    if space >= 0:
        text = text[space + 1:]
    for token, operator in held.items():
        text = text.replace(token, operator)
    text = text.replace("{anon}", "(anonymous)")
    if len(text) > limit:
        text = text[:limit - 1] + "…"
    return text or "[unknown]"


def load_systems(path: Path | None = None) -> dict[str, Any]:
    document = json.loads((path or SYSTEMS_FILE).read_text(encoding="utf-8"))
    rules = []
    for rule in document["rules"]:
        rules.append((rule["system"], re.compile(rule["match"]), rule.get("on", "name")))
    return {"rules": rules}


def system_of(name: str, dso: str, systems: dict[str, Any]) -> str:
    """The system a frame belongs to: the first rule that matches, else a namespace guess."""
    base = dso.rsplit("/", 1)[-1] if dso else ""
    for system, pattern, target in systems["rules"]:
        if pattern.search(base if target == "dso" else name):
            return system
    if name.startswith("Luminumbra::"):
        parts = name.split("::")
        return "::".join(parts[:2]) if len(parts) > 2 else "Luminumbra"
    if "::" in name:
        return name.split("::", 1)[0].lstrip("_") or "other"
    if base.startswith("[") or not base:
        return base or "other"
    return "native:" + base.split(".so", 1)[0]
