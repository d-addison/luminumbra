#!/usr/bin/env python3
"""Reject privileged workflow jobs that check out an untrusted ref without a trusted-history guard.

A privileged job runs with runner labels the repository does not control (a self-hosted
runner, or an expression that selects labels) or with a token that can write (any
`write` permission, including `id-token`). Checking out and running a commit chosen by
a dispatch input, a pull request head or a workflow_run payload in such a job hands
that commit's code the runner and the token.

Untrusted ref sources are `inputs.*`, `github.event.inputs.*`,
`github.event.pull_request.*` except the trusted `base.*`, `github.head_ref`,
`github.event.workflow_run.*`, `github.event.merge_group.head_*`, review/comment/issue
payloads and `github.event.client_payload.*`. They are traced transitively through
`needs.<job>.outputs.*`, job outputs, `steps.<id>.outputs.*`, step `env` and `env.*`
into the `ref` and `repository` of every `actions/checkout` step.
On pull_request, pull_request_review, pull_request_review_comment and merge_group, the default
checkout ref and `github.sha`, `github.ref` and `github.ref_name` also carry pull
request code. Reusable workflows are evaluated as pull_request callers.

A privileged job may check out such a ref only when one of these guards holds:

* an earlier step receives the exact checkout expression through `env`, rejects
  anything but a full 40-hex SHA and proves trusted history there (the compare API
  against main/devel, or `git merge-base --is-ancestor` against main/devel). Bash
  guards start with `[[ "$X" =~ ^[0-9a-fA-F]{40}$ ]]`; PowerShell guards start with
  `$ErrorActionPreference = 'Stop'` and a fatal `-cnotmatch` check of that pattern.
  Only a complete, untransformed context reference is credited. Environment
  references require the same workflow/job binding, no step overrides, no nested
  env expressions, and no intervening executable steps (actions/scripts can write
  GITHUB_ENV indirectly). Guards must succeed, without continue-on-error; or
* for pull request head sources only, the job `if:` can pass under `pull_request`
  solely for a same-repository head and an allowlisted trust label (`windows-proof`,
  as used in windows-build.yml). Only the exact immutable
  `github.event.pull_request.head.sha` expression is authorized by labels.

The analysis fails closed. A value counts as trusted only when it is proven:

* Taint tracing is memoized per (job, step, output) and bounded by an explicit work
  budget (`MAX_TAINT_VISITS`); exhausting the budget is itself a finding, never a pass.
* A step output is untrusted (`unresolved ...`) unless a recognized write (`echo`,
  `printf` or a PowerShell string redirect to GITHUB_OUTPUT) establishes its exact value
  from trusted expressions, step `env` or known runner references. Any other script,
  an action step, a reassigned variable or any command beside the modelled writes
  (`set`, `echo`, `printf`, a `git rev-parse HEAD` capture) leaves the output
  unresolved, and that propagates through `needs.<job>.outputs.*`.
* An output computed from the workspace (`git rev-parse HEAD`) carries the refs of the
  checkouts that ran earlier in the producing job; an unprovable checkout, a moved HEAD
  (including a checkout, switch, reset, read-tree or `gh pr checkout` inside the
  producing step itself), an action that may run between the last checkout and the read,
  or a checkout into a sub-path is unresolved. The trust label
  credits a value only when the producer job carries the label condition and the value
  is proven to be exactly the unchanged `github.event.pull_request.head.sha`; taint
  tracing alone is not enough.
* Git checkouts in `run` steps (`git checkout`, `switch`, `reset`, `read-tree`,
  `worktree add`, `gh pr checkout`, and any of them after a `git fetch` of an untrusted
  ref) are held to the same rules as `actions/checkout`. Git global options are parsed
  with shell-aware quoting (value-taking options as `--opt value` and `--opt=value`); an
  invocation that cannot be parsed fails closed. Shell-variable expansion of command
  arguments is memoized and charged to the same work budget.
* An action step between the head checkout and the `git rev-parse HEAD` read invalidates
  the head-SHA identity proof, because it can move HEAD; the allowlist of actions that
  provably cannot is explicit and empty.
* A runner label counts as hosted only when it is a GitHub-hosted image label; unknown
  labels, a missing `runs-on` and non-hosted matrix values are privileged.
* API guards are bound to the trusted repository identity: the compare API path must
  name `${{ github.repository }}`, this repository's literal owner and name, or a
  `GH_REPO` variable bound to one of those. A foreign, unbound or unknown repository is
  not a guard.

The workflow YAML is read by a small standard-library reader, so the checker needs no
installed YAML package. The reader rejects constructs it does not model (anchors,
aliases, tags, extra documents) instead of guessing.

Usage: check_workflow_trusted_checkout.py [--root DIR] [WORKFLOW.yml ...]
"""

from __future__ import annotations

import argparse
import itertools
import re
import sys
from pathlib import Path
from typing import Any, NamedTuple


class YamlError(ValueError):
    """The workflow uses YAML this reader does not model."""


# --------------------------------------------------------------------------------------
# Minimal YAML reader (block mappings and sequences, scalars, single-document flow style)
# --------------------------------------------------------------------------------------

_KEY = re.compile(
    r"""^(?P<key>"(?:[^"\\]|\\.)*"|'(?:[^']|'')*'|[^\s#'"\[\]{},&*!|>%@`\-][^#]*?|-[^\s#][^#]*?)\s*:(?:\s+|$)"""
)
_ESCAPES = {"n": "\n", "t": "\t", "r": "\r", "0": "\0", '"': '"', "\\": "\\", "/": "/", " ": " "}


def _indent(line: str) -> int:
    return len(line) - len(line.lstrip(" "))


def _closing_quote(text: str, quote: str) -> int | None:
    index = 0
    while index < len(text):
        char = text[index]
        if quote == '"' and char == "\\":
            index += 2
            continue
        if char == quote:
            if quote == "'" and text[index + 1 : index + 2] == "'":
                index += 2
                continue
            return index
        index += 1
    return None


def _strip_comment(text: str) -> str:
    """Drop a trailing ` #` comment from a one-line value, honoring a leading quoted scalar."""
    text = text.strip()
    if text[:1] in ("'", '"'):
        end = _closing_quote(text[1:], text[0])
        if end is not None:
            rest = text[end + 2 :]
            hash_at = re.search(r"(?:^|\s)#", rest)
            return (text[: end + 2] + (rest[: hash_at.start()] if hash_at else rest)).strip()
        return text
    if text[:1] in ("[", "{"):
        quote = ""
        for index, char in enumerate(text):
            if quote:
                if char == quote:
                    quote = ""
            elif char in ("'", '"') and (index == 0 or text[index - 1] in " [{,:"):
                quote = char
            elif char == "#" and index > 0 and text[index - 1] in " \t":
                return text[:index].rstrip()
        return text
    return re.split(r"\s+#", text, maxsplit=1)[0].rstrip() if " #" in text or "\t#" in text else text


def _unquote_double(body: str) -> str:
    def replace(match: re.Match[str]) -> str:
        char = match.group(1)
        if char in _ESCAPES:
            return _ESCAPES[char]
        if char in "xuU":
            raise YamlError("numeric escapes in double-quoted scalars are not supported")
        return char

    return re.sub(r"\\(.)", replace, body)


def _resolve_plain(text: str) -> Any:
    if text in ("", "~", "null", "Null", "NULL"):
        return None
    if text in ("true", "True", "TRUE"):
        return True
    if text in ("false", "False", "FALSE"):
        return False
    return text


class _Reader:
    def __init__(self, text: str) -> None:
        self.lines = text.replace("\r\n", "\n").replace("\r", "\n").split("\n")

    # -- helpers ----------------------------------------------------------------------

    def _skip(self, index: int) -> int:
        while index < len(self.lines) and (
            not self.lines[index].strip() or self.lines[index].lstrip().startswith("#")
        ):
            index += 1
        return index

    def _fail(self, index: int, message: str) -> YamlError:
        return YamlError(f"line {index + 1}: {message}")

    # -- entry ------------------------------------------------------------------------

    def document(self) -> Any:
        index = self._skip(0)
        if index < len(self.lines) and self.lines[index].rstrip() == "---":
            index = self._skip(index + 1)
        value, index = self._node(index, 0)
        index = self._skip(index)
        if index < len(self.lines):
            raise self._fail(index, "unexpected content (extra document or bad indentation)")
        return value

    # -- nodes ------------------------------------------------------------------------

    def _node(self, index: int, min_indent: int) -> tuple[Any, int]:
        index = self._skip(index)
        if index >= len(self.lines):
            return None, index
        line = self.lines[index]
        indent = _indent(line)
        if indent < min_indent:
            return None, index
        text = line[indent:]
        if text == "-" or text.startswith("- "):
            return self._sequence(index, indent)
        if _KEY.match(text):
            return self._mapping(index, indent)
        return self._scalar(index, text, min_indent - 1)

    def _sequence(self, index: int, indent: int) -> tuple[list[Any], int]:
        items: list[Any] = []
        while True:
            index = self._skip(index)
            if index >= len(self.lines):
                break
            line = self.lines[index]
            current = _indent(line)
            text = line[current:]
            if current < indent or not (text == "-" or text.startswith("- ")):
                if current > indent:
                    raise self._fail(index, "unexpected indentation inside a sequence")
                break
            if current > indent:
                raise self._fail(index, "unexpected indentation inside a sequence")
            rest = text[1:]
            if not rest.strip() or rest.strip().startswith("#"):
                value, index = self._node(index + 1, indent + 1)
            else:
                # Blank the dash so the item body keeps its column.
                self.lines[index] = " " * (indent + 1) + rest
                value, index = self._node(index, indent + 1)
            items.append(value)
        return items, index

    def _mapping(self, index: int, indent: int) -> tuple[dict[str, Any], int]:
        result: dict[str, Any] = {}
        while True:
            index = self._skip(index)
            if index >= len(self.lines):
                break
            line = self.lines[index]
            current = _indent(line)
            if current < indent:
                break
            if current > indent:
                raise self._fail(index, "unexpected indentation inside a mapping")
            text = line[indent:]
            match = _KEY.match(text)
            if match is None:
                raise self._fail(index, "expected a `key:` entry")
            key = match.group("key")
            if key[:1] == '"':
                key = _unquote_double(key[1:-1])
            elif key[:1] == "'":
                key = key[1:-1].replace("''", "'")
            if key in result:
                raise self._fail(index, f"duplicate key {key!r}")
            rest = text[match.end() :]
            inline = rest.strip()
            if not inline or inline.startswith("#"):
                following = self._skip(index + 1)
                if (
                    following < len(self.lines)
                    and _indent(self.lines[following]) == indent
                    and (self.lines[following][indent:] == "-" or self.lines[following][indent:].startswith("- "))
                ):
                    value, index = self._sequence(following, indent)
                else:
                    value, index = self._node(index + 1, indent + 1)
            else:
                value, index = self._scalar(index, rest, indent)
            result[key] = value
        return result, index

    # -- scalars ----------------------------------------------------------------------

    def _scalar(self, index: int, text: str, parent_indent: int) -> tuple[Any, int]:
        text = text.strip()
        first = text[:1]
        if first in ("|", ">"):
            return self._block_scalar(index, _strip_comment(text), parent_indent)
        if first in ("&", "*", "!") or text.startswith("%") or text.startswith("@") or text.startswith("`"):
            raise self._fail(index, "anchors, aliases and tags are not supported")
        if first in ("'", '"'):
            return self._quoted(index, text)
        if first in ("[", "{"):
            return self._flow(index, text)
        value = _strip_comment(text)
        index += 1
        while index < len(self.lines):
            line = self.lines[index]
            if not line.strip() or line.lstrip().startswith("#") or _indent(line) <= parent_indent:
                break
            if _KEY.match(line.strip()):
                raise self._fail(index, "unexpected `key:` inside a plain scalar (bad indentation)")
            value += " " + _strip_comment(line)
            index += 1
        if text.startswith("---") or text.startswith("..."):
            raise self._fail(index - 1, "document markers are not supported")
        return _resolve_plain(value), index

    def _quoted(self, index: int, text: str) -> tuple[str, int]:
        quote = text[0]
        buffer = text[1:]
        cursor = index
        while True:
            end = _closing_quote(buffer, quote)
            if end is not None:
                break
            cursor += 1
            if cursor >= len(self.lines):
                raise self._fail(index, "unterminated quoted scalar")
            buffer += "\n" + self.lines[cursor].strip()
        trailing = buffer[end + 1 :].strip()
        if trailing and not trailing.startswith("#"):
            raise self._fail(cursor, "unexpected text after a quoted scalar")
        body = re.sub(r"[ \t]*\n[ \t]*", " ", buffer[:end])
        value = body.replace("''", "'") if quote == "'" else _unquote_double(body)
        return value, cursor + 1

    def _block_scalar(self, index: int, header: str, parent_indent: int) -> tuple[str, int]:
        match = re.fullmatch(r"([|>])([+-]?)", header)
        if match is None:
            raise self._fail(index, f"unsupported block scalar header {header!r}")
        style, chomp = match.groups()
        cursor = index + 1
        raw: list[str] = []
        while cursor < len(self.lines):
            line = self.lines[cursor]
            if line.strip() and _indent(line) <= parent_indent:
                break
            raw.append(line)
            cursor += 1
        while raw and not raw[-1].strip():
            raw.pop()
            # Trailing blanks only matter for `keep`, which workflows do not use for analysis.
        indents = [_indent(line) for line in raw if line.strip()]
        base = min(indents) if indents else 0
        body = [line[base:] if line.strip() else "" for line in raw]
        if style == "|":
            text = "\n".join(body)
        else:
            text = ""
            for position, line in enumerate(body):
                if position:
                    previous = body[position - 1]
                    if line == "":
                        text += "\n"
                    elif previous == "":
                        pass
                    elif line.startswith(" ") or previous.startswith(" "):
                        text += "\n"
                    else:
                        text += " "
                text += line
        if body and chomp != "-":
            text += "\n"
        return text, cursor

    def _flow(self, index: int, text: str) -> tuple[Any, int]:
        cursor = index
        buffer = _strip_comment(text)
        while not self._flow_closed(buffer, index):
            cursor += 1
            if cursor >= len(self.lines):
                raise self._fail(index, "unterminated flow collection")
            buffer += " " + _strip_comment(self.lines[cursor])
        value, end = self._flow_value(buffer, 0, index)
        if buffer[end:].strip():
            raise self._fail(index, "unexpected text after a flow collection")
        return value, cursor + 1

    def _flow_closed(self, text: str, line: int) -> bool:
        closing: list[str] = []
        quote = ""
        index = 0
        while index < len(text):
            char = text[index]
            if quote:
                if char == "\\" and quote == '"':
                    index += 1
                elif char == quote:
                    quote = ""
            elif text.startswith("${{", index):
                end = text.find("}}", index)
                if end < 0:
                    return False
                index = end + 1
            elif char in ("'", '"') and (index == 0 or text[index - 1] in " [{,:"):
                quote = char
            elif char in "[{":
                closing.append("]" if char == "[" else "}")
            elif char in "]}":
                if not closing or closing.pop() != char:
                    raise self._fail(line, "mismatched closing delimiter in a flow collection")
            index += 1
        return not closing and not quote

    def _flow_value(self, text: str, position: int, line: int) -> tuple[Any, int]:
        while text[position : position + 1] == " ":
            position += 1
        char = text[position : position + 1]
        if not char:
            raise self._fail(line, "unexpected end of a flow collection")
        if char in ("}", "]", ",", ":"):
            raise self._fail(line, "unexpected delimiter in a flow collection")
        if char == "[":
            items: list[Any] = []
            position += 1
            while True:
                while text[position : position + 1] == " ":
                    position += 1
                if text[position : position + 1] == "]":
                    return items, position + 1
                start = position
                value, position = self._flow_value(text, position, line)
                if position <= start:
                    raise self._fail(line, "flow sequence did not advance")
                items.append(value)
                while text[position : position + 1] == " ":
                    position += 1
                if text[position : position + 1] == ",":
                    position += 1
                elif text[position : position + 1] != "]":
                    raise self._fail(line, "expected a flow sequence separator")
        if char == "{":
            mapping: dict[str, Any] = {}
            position += 1
            while True:
                while text[position : position + 1] == " ":
                    position += 1
                if text[position : position + 1] == "}":
                    return mapping, position + 1
                start = position
                key, position = self._flow_value(text, position, line)
                while text[position : position + 1] == " ":
                    position += 1
                value: Any = None
                if text[position : position + 1] == ":":
                    position += 1
                    while text[position : position + 1] == " ":
                        position += 1
                    if text[position : position + 1] not in (",", "}"):
                        value, position = self._flow_value(text, position, line)
                if position <= start:
                    raise self._fail(line, "flow mapping did not advance")
                if str(key) in mapping:
                    raise self._fail(line, f"duplicate key {key!r} in a flow collection")
                mapping[str(key)] = value
                while text[position : position + 1] == " ":
                    position += 1
                if text[position : position + 1] == ",":
                    position += 1
                elif text[position : position + 1] != "}":
                    raise self._fail(line, "expected a flow mapping separator")
        if char in ("'", '"'):
            end = _closing_quote(text[position + 1 :], char)
            if end is None:
                raise self._fail(line, "unterminated quoted scalar in a flow collection")
            body = text[position + 1 : position + 1 + end]
            value = body.replace("''", "'") if char == "'" else _unquote_double(body)
            return value, position + end + 2
        if char in ("&", "*", "!"):
            raise self._fail(line, "anchors, aliases and tags are not supported")
        start = position
        while position < len(text):
            if text.startswith("${{", position):
                end = text.find("}}", position)
                if end < 0:
                    raise self._fail(line, "unterminated expression in a flow collection")
                position = end + 2
                continue
            here = text[position]
            if here in ",]}" or (here == ":" and text[position + 1 : position + 2] in (" ", "")):
                break
            position += 1
        if position <= start:
            raise self._fail(line, "flow scalar did not advance")
        return _resolve_plain(text[start:position].strip()), position


def load_yaml(text: str) -> Any:
    """Parse the workflow YAML subset; raises YamlError on anything not modelled."""
    try:
        return _Reader(text).document()
    except RecursionError as error:
        raise YamlError("workflow nesting exceeds the reader's recursion depth") from error


# --------------------------------------------------------------------------------------
# Expressions
# --------------------------------------------------------------------------------------

EXPRESSION = re.compile(r"\$\{\{(.*?)\}\}", re.S)
STRING_LITERAL = re.compile(r"'(?:[^']|'')*'")

# Sources that carry a commit or repository the workflow does not control.
SOURCE_PATTERNS = (
    re.compile(r"(?<![\w.])inputs\b(?:\.[\w*-]+)?", re.I),
    re.compile(r"(?<![\w.])github\.event\.inputs\b(?:\.[\w*-]+)?", re.I),
    re.compile(r"(?<![\w.])github\.event\.pull_request\.(?!base\b)[\w*-]+(?:\.[\w*-]+)*", re.I),
    re.compile(r"(?<![\w.])github\.head_ref\b", re.I),
    re.compile(r"(?<![\w.])github\.event\.workflow_run\b(?:\.[\w*-]+)*", re.I),
    re.compile(r"(?<![\w.])github\.event\.merge_group\.head[\w-]*(?:\.[\w*-]+)*", re.I),
    re.compile(r"(?<![\w.])github\.event\.(?:review|comment|issue)\b(?:\.[\w*-]+)*", re.I),
    re.compile(r"(?<![\w.])github\.event\.client_payload\b(?:\.[\w*-]+)*", re.I),
)
PULL_REQUEST_HEAD_SHA = "github.event.pull_request.head.sha"
CONTEXT_REF_SOURCE = re.compile(r"(?<![\w.])github\.(?:sha|ref|ref_name)\b", re.I)
PULL_REQUEST_DEFAULT_EVENTS = ("pull_request", "pull_request_review", "pull_request_review_comment")
UNTRUSTED_DEFAULT_EVENTS = (*PULL_REQUEST_DEFAULT_EVENTS, "merge_group")
NEEDS_REFERENCE = re.compile(r"(?<![\w.])needs\.([\w-]+)\.outputs\.([\w-]+)", re.I)
STEPS_REFERENCE = re.compile(r"(?<![\w.])steps\.([\w-]+)\.outputs\.([\w-]+)", re.I)
ENV_REFERENCE = re.compile(r"(?<![\w.])env\.([\w-]+)", re.I)
MATRIX_REFERENCE = re.compile(r"(?<![\w.])matrix\.([\w-]+)", re.I)


def _normalize(expression: str) -> str:
    """Expression body with string literals blanked and property access dotted."""
    # Normalize quoted property names before blanking string literals, so
    # github['sha'] and github.sha retain the same context reference.
    text = re.sub(r"\[\s*'?\"?([\w*-]+)'?\"?\s*\]", r".\1", expression)
    text = STRING_LITERAL.sub("''", text)
    text = re.sub(r"\s*\.\s*", ".", text)
    return text.strip()


def expressions(text: str) -> list[str]:
    """Normalized bodies of every `${{ ... }}` in a string."""
    return [_normalize(body) for body in EXPRESSION.findall(text)]


def references(text: str) -> list[str]:
    """Context references an expression string depends on: sources, needs, steps, env, matrix."""
    found: list[str] = []
    for body in expressions(text):
        for pattern in SOURCE_PATTERNS:
            found.extend(match.group(0) for match in pattern.finditer(body))
        for pattern in (CONTEXT_REF_SOURCE, NEEDS_REFERENCE, STEPS_REFERENCE, ENV_REFERENCE, MATRIX_REFERENCE):
            found.extend(match.group(0) for match in pattern.finditer(body))
    return list(dict.fromkeys(found))


def _strings(value: Any) -> list[str]:
    if isinstance(value, str):
        return [value]
    if isinstance(value, dict):
        return [text for item in value.values() for text in _strings(item)]
    if isinstance(value, list):
        return [text for item in value for text in _strings(item)]
    if isinstance(value, bool) or value is None:
        return []
    return [str(value)]


class Finding(NamedTuple):
    path: str
    job: str
    step: str
    field: str
    expression: str
    atoms: tuple[str, ...]
    reasons: tuple[str, ...]

    def render(self) -> str:
        if self.field == "run":
            return (
                f"{self.path}: job '{self.job}' step '{self.step}': run command `{self.expression}` selects "
                f"untrusted {', '.join(self.atoms)}; the job is privileged ({'; '.join(self.reasons)}) and "
                "has no trusted-history guard (a successful guard of the exact full-SHA value and main/devel "
                "ancestry, or an immutable head SHA with a same-repository trust-label job condition)"
            )
        return (
            f"{self.path}: job '{self.job}' step '{self.step}': checkout `{self.field}` "
            f"`{self.expression}` derives from untrusted {', '.join(self.atoms)}; the job is "
            f"privileged ({'; '.join(self.reasons)}) and has no trusted-history guard "
            "(a successful guard of the exact full-SHA value and main/devel ancestry, "
            "or an immutable head SHA with a same-repository trust-label job condition)"
        )


# --------------------------------------------------------------------------------------
# Taint tracing
# --------------------------------------------------------------------------------------


def _lookup(mapping: Any, name: str) -> Any:
    """Case-insensitive mapping lookup (context property names are case-insensitive); None when absent."""
    if isinstance(mapping, dict):
        for key, value in mapping.items():
            if str(key).lower() == name.lower():
                return value
    return None


# Upper bound on distinct taint nodes resolved per workflow. Memoization keeps real
# workflows well below it (windows-build.yml needs 2760, in roughly 160 ms);
# exceeding it is reported as a finding, never ignored. The repository test keeps every
# workflow under half of it so growth is caught with a clear message first: 2760 visits
# need at least 5520, and 6000 leaves windows-build.yml about 240 more.
MAX_TAINT_VISITS = 6000
BUDGET_ATOM = "unresolved analysis work budget exceeded"

_OUTPUT_FILE = r'(?:"?\$\{?GITHUB_OUTPUT\}?"?|"?\$env:GITHUB_OUTPUT"?)'
_OUTPUT_NAME = r"[A-Za-z_][\w-]*"
_OUTPUT_WRITERS = (
    # echo "name=value" >> "$GITHUB_OUTPUT"
    re.compile(r"""echo\s+(?P<q>["'])(?P<body>.*)(?P=q)\s*>>\s*""" + _OUTPUT_FILE),
    # printf 'a=1\nb=2\n' >> "$GITHUB_OUTPUT"
    re.compile(r"""printf\s+(?P<q>["'])(?P<body>.*)(?P=q)\s*>>\s*""" + _OUTPUT_FILE),
    # 'name=value' >> $env:GITHUB_OUTPUT
    re.compile(r"""(?P<q>["'])(?P<body>.*)(?P=q)\s*>>\s*""" + _OUTPUT_FILE),
)
_KNOWN_RUNNER_REFERENCES = {
    "GITHUB_SHA": "github.sha",
    "GITHUB_REF": "github.ref",
    "GITHUB_REF_NAME": "github.ref_name",
    "GITHUB_HEAD_REF": "github.head_ref",
}


# Lines of an output-producing script that cannot rewrite the step output file: shell
# options, inert variable assignments (no command substitution but the workspace
# revision), and `echo`/`printf` without a redirect or substitution. Every other command
# (an interpreter, a tool, a function, control flow) inherits the output-file variable
# and may append to it, so it makes every output of the step unprovable.
_ECHO_ARGUMENTS = r"(?:\$\{\w+\}|[^$`\\<>|;&(){}\n]|\$(?![({]))*"
_INERT_LINES = (
    re.compile(r"set\s+[-+]\w+(?:\s+\w+)?"),
    re.compile(r"\$ErrorActionPreference\s*=\s*'Stop'", re.I),
    re.compile(r"(?:true|:)"),
    re.compile(r"(?:echo|printf)(?:\s+" + _ECHO_ARGUMENTS + r")?"),
    # name=literal, name=$OTHER, name=$(git rev-parse HEAD)
    re.compile(r"[A-Za-z_]\w*=(?:\$\(\s*git rev-parse HEAD\s*\)|" + _ECHO_ARGUMENTS + r")"),
    re.compile(r"\$[A-Za-z_]\w*\s*=\s*(?:git rev-parse HEAD|'[^'\n]*')"),
    # PowerShell failure checks: if ($LASTEXITCODE -ne 0 -or $sha -notmatch '...') { throw '...' }
    re.compile(r"if \((?:\$\w+ -\w+ (?:\d+|'[^'\n]*')(?: -(?:or|and) )?)+\) \{"),
    re.compile(r"throw '[^'\n]*'"),
    re.compile(r"\}"),
)


def _inert_line(line: str) -> bool:
    return any(pattern.fullmatch(line) for pattern in _INERT_LINES)


def _output_writes(script: str) -> tuple[dict[str, list[tuple[str, str]]], bool]:
    """Recognized `name=value` writes to the step output file, and whether any other use exists.

    Only whole-line `echo`, `printf` and PowerShell string redirections are modelled. A
    line that mentions the output file in any other way (a tool, a heredoc, a grouped
    command, a redirect split over lines) makes every output of the step unprovable, and
    so does any other command in the script: it inherits the output-file variable and can
    append an input-selected value after a recognized write.
    """
    writes: dict[str, list[tuple[str, str]]] = {}
    opaque = False
    for raw in script.splitlines():
        line = raw.strip()
        if not line:
            continue
        if "GITHUB_OUTPUT" not in line.upper():
            if not _inert_line(line):
                opaque = True
            continue
        recognized = False
        for pattern in _OUTPUT_WRITERS:
            match = pattern.fullmatch(line)
            if match is None:
                continue
            quote, body = match.group("q"), match.group("body")
            if quote in body or "\\" in body.replace("\\n", "") or "`" in body:
                break
            parts = body.split("\\n") if pattern is _OUTPUT_WRITERS[1] else [body]
            if pattern is _OUTPUT_WRITERS[1] and parts and parts[-1] == "":
                parts.pop()
            pairs = [re.fullmatch(r"(" + _OUTPUT_NAME + r")=(.*)", part, re.S) for part in parts]
            if not parts or any(pair is None for pair in pairs):
                break
            for pair in pairs:
                assert pair is not None
                writes.setdefault(pair.group(1).lower(), []).append((quote, pair.group(2)))
            recognized = True
            break
        if not recognized:
            opaque = True
    return writes, opaque


def _reassigned(script: str, name: str) -> bool:
    """True when the script may rebind a variable before the output line reads it."""
    escaped = re.escape(name)
    if re.search(r"(?<![\w$.])(?:export\s+|declare\s+(?:-\w+\s+)?|local\s+|readonly\s+)?" + escaped + r"\s*\+?=", script):
        return True
    if re.search(r"\$env:" + escaped + r"\s*\+?=", script, re.I):
        return True
    return re.search(r"(?<![\w$])(?:eval|unset|read)\b", script) is not None


class _Taint:
    """Resolves which untrusted sources reach a string, within one workflow.

    Every (job, scope, reference) node is resolved once and counted against a work
    budget. Anything the analysis cannot prove, including a spent budget, is reported
    as an `unresolved` atom, so a hard-to-analyze workflow fails closed.
    """

    def __init__(self, document: dict[str, Any], budget: int | None = None) -> None:
        self.document = document
        self.jobs: dict[str, Any] = document.get("jobs") or {}
        self.default_events = pull_request_default_events(document)
        self.budget = MAX_TAINT_VISITS if budget is None else budget
        self.visits = 0
        self.exceeded = False
        self._memo: dict[tuple[str, int | None, str], frozenset[str]] = {}
        self._exact_memo: dict[tuple[str, int | None, str], bool] = {}
        # Shell-variable expansions of git commands, resolved once per (job, step, name, depth).
        self.shell_memo: dict[tuple[str, int, str, int], tuple[tuple[Any, ...], frozenset[str]]] = {}
        # Parsed commands live only for this workflow and share its work/storage bound.
        self.git_memo: dict[tuple[str, str | None], tuple[tuple[int, str, str, str], ...]] = {}
        self.git_bodies: dict[tuple[str, str | None], str] = {}
        self.git_scan_remaining = 0

    def charge(self, amount: int = 1) -> bool:
        """Spend shared work budget; False once it is exhausted (the workflow then fails closed)."""
        self.visits += amount
        if self.visits > self.budget:
            self.exceeded = True
            return False
        return True

    def _job_steps(self, job_id: str) -> list[dict[str, Any]]:
        job = _lookup(self.jobs, job_id)
        steps = job.get("steps") if isinstance(job, dict) else None
        return [step for step in steps or [] if isinstance(step, dict)]

    def atoms(self, text: str, job_id: str, step: dict[str, Any] | None, seen: frozenset[Any] = frozenset()) -> set[str]:
        found: set[str] = set()
        for reference in references(text):
            found |= self.reference_atoms(reference, job_id, step, seen)
        return found

    def reference_atoms(
        self, reference: str, job_id: str, step: dict[str, Any] | None, seen: frozenset[Any] = frozenset()
    ) -> set[str]:
        if any(pattern.fullmatch(reference) for pattern in SOURCE_PATTERNS):
            return {reference}
        if self.default_events and CONTEXT_REF_SOURCE.fullmatch(reference):
            return {reference}
        # Only `env.*` resolution depends on the asking step.
        scope = id(step) if step is not None and ENV_REFERENCE.fullmatch(reference) else None
        key = (str(job_id).lower(), scope, reference.lower())
        cached = self._memo.get(key)
        if cached is not None:
            return set(cached)
        if key in seen:
            return {f"unresolved {reference}"}
        self.visits += 1
        if self.visits > self.budget:
            self.exceeded = True
            return {BUDGET_ATOM}
        result = self._resolve(reference, job_id, step, seen | {key})
        self._memo[key] = frozenset(result)
        return result

    def _resolve(
        self, reference: str, job_id: str, step: dict[str, Any] | None, seen: frozenset[Any]
    ) -> set[str]:
        needs = NEEDS_REFERENCE.fullmatch(reference)
        if needs:
            source_job, name = needs.groups()
            outputs = _lookup(_lookup(self.jobs, source_job), "outputs")
            declared = _lookup(outputs, name)
            if declared is None:
                return {f"unresolved {reference}"}
            return self.atoms("\n".join(_strings(declared)), source_job, None, seen)
        steps = STEPS_REFERENCE.fullmatch(reference)
        if steps:
            step_id, name = steps.groups()
            source = next((item for item in self._job_steps(job_id) if str(item.get("id")).lower() == step_id.lower()), None)
            if source is None:
                return {f"unresolved {reference}"}
            return self._step_output(reference, job_id, source, name, seen)
        env = ENV_REFERENCE.fullmatch(reference)
        if env:
            name = env.group(1)
            job = _lookup(self.jobs, job_id) or {}
            for scope in (step or {}, job, self.document):
                bindings = scope.get("env", {})
                if not isinstance(bindings, dict):
                    return {f"unresolved {reference}"}
                if any(str(key).lower() == name.lower() for key in bindings):
                    declared = _lookup(bindings, name)
                    text = "\n".join(_strings(declared))
                    atoms = self.atoms(text, job_id, step, seen)
                    # Step env wins over GITHUB_ENV. In inherited scopes,
                    # earlier scripts/actions may have changed the runtime
                    # binding, even when its declaration is a trusted literal.
                    if scope is not step:
                        for earlier in self._job_steps(job_id):
                            if earlier is step:
                                break
                            if "run" in earlier or "uses" in earlier:
                                atoms.add(f"unresolved runtime {reference}")
                                break
                    return atoms if text.strip() else {f"unresolved {reference}"}
            return {f"unresolved {reference}"}
        matrix = MATRIX_REFERENCE.fullmatch(reference)
        if matrix:
            strategy = (_lookup(self.jobs, job_id) or {}).get("strategy")
            return self.atoms("\n".join(_strings(strategy)), job_id, None, seen)
        return set()

    def _step_output(
        self, reference: str, job_id: str, source: dict[str, Any], name: str, seen: frozenset[Any]
    ) -> set[str]:
        """Atoms of one step output; unproven runtime values (scripts, actions, the workspace) stay tainted.

        Only a recognized `name=value` write whose value is literal text, expressions and
        step-environment variables is traced. Reading the event payload, a command
        result such as `git rev-parse HEAD`, a shell variable or any other script
        output is unresolved, so it cannot launder an untrusted ref into a checkout.
        """
        unresolved = {f"unresolved {reference}"}
        script = source.get("run")
        if not isinstance(script, str):
            # An action's outputs are its own business; keep the untrusted inputs visible too.
            inputs = "\n".join(_strings(source.get("env")) + _strings(source.get("with")))
            return unresolved | self.atoms(inputs, job_id, source, seen)
        body = _script_body(script)
        writes, opaque = _output_writes(body)
        values = writes.get(name.lower())
        if opaque or not values:
            return unresolved
        found: set[str] = set()
        for quote, value in values:
            found |= self._written_value(reference, job_id, source, body, quote, value, seen)
        return found

    def _written_value(
        self, reference: str, job_id: str, source: dict[str, Any], script: str, quote: str, value: str,
        seen: frozenset[Any],
    ) -> set[str]:
        found: set[str] = set()
        for match in EXPRESSION.finditer(value):
            found |= self.atoms(match.group(0), job_id, source, seen)
        rest = EXPRESSION.sub("", value)
        # Shell and PowerShell expand variables only inside double quotes; a
        # single-quoted value is literal text.
        if quote != '"':
            return found
        if _WORKSPACE_REVISION_SUBSTITUTION.search(rest):
            found |= self._workspace_atoms(reference, job_id, source)
            rest = _WORKSPACE_REVISION_SUBSTITUTION.sub("", rest)
        for variable in re.finditer(r"\$(?:env:)?(\{[A-Za-z_]\w*\}|[A-Za-z_]\w*)|\$[({\w@*#?!$-]", rest):
            name = variable.group(1)
            if name is None:
                return found | {f"unresolved {reference}"}
            name = name.strip("{}")
            bindings = source.get("env")
            if isinstance(bindings, dict) and any(str(key).lower() == name.lower() for key in bindings):
                if _reassigned(script, name):
                    return found | {f"unresolved {reference}"}
                found |= self.reference_atoms(f"env.{name}", job_id, source, seen)
            elif name in _KNOWN_RUNNER_REFERENCES and not _reassigned(script, name):
                found |= self.reference_atoms(_KNOWN_RUNNER_REFERENCES[name], job_id, source, seen)
            elif not variable.group(0).startswith("$env:") and _workspace_variable(script, name):
                found |= self._workspace_atoms(reference, job_id, source)
            else:
                return found | {f"unresolved {reference}"}
        return found

    def _workspace_atoms(self, reference: str, job_id: str, source: dict[str, Any]) -> set[str]:
        """Taint of `git rev-parse HEAD`: the refs the job checked out before the step ran.

        Without an earlier checkout the workspace is whatever the runner kept, and a step
        that can move HEAD makes the value unprovable. Pull request code in a job that
        no trust label guards could have moved HEAD before it was read, so that job's
        revision is never credited to the label guard of a consumer.
        """
        unresolved = {f"unresolved {reference}"}
        job = _lookup(self.jobs, job_id) or {}
        atoms: set[str] = set()
        checked_out = False
        # The producing step itself can move HEAD before it reads the revision, so it is
        # examined like every earlier step.
        if isinstance(source.get("run"), str) and _moves_head(
                source["run"], self, shell=_effective_shell(source, job, self.document)):
            return unresolved
        for earlier in self._job_steps(job_id):
            if earlier is source:
                break
            if _is_checkout(earlier):
                checked_out = True
                atoms |= self.checkout_atoms(job_id, job, earlier)
            elif isinstance(earlier.get("run"), str) and _moves_head(
                    earlier["run"], self, shell=_effective_shell(earlier, job, self.document)):
                return unresolved
        if not checked_out:
            return unresolved
        before = self._steps_before(job_id, source)
        for event in pull_request_events(self.document):
            if not _may_run_on_event(job.get("if"), event):
                continue
            candidates = [item for item in before if _is_checkout(item) and _may_run_on_event(item.get("if"), event)]
            if candidates and _action_after_checkout(before, candidates[-1], event):
                return unresolved
        if atoms and not label_guard_holds(job.get("if"), pull_request_events(self.document)):
            atoms.add(f"unresolved {reference}")
        return atoms

    # -- exact head SHA ---------------------------------------------------------------

    def exact_head_sha(self, text: str, job_id: str, step: dict[str, Any] | None) -> bool:
        """True only when `text` is provably nothing but the unchanged pull request head SHA.

        Taint says the head SHA reaches a value; identity says the value IS the head SHA.
        `${{ github.event.pull_request.head.sha && 'other' }}` carries the head-SHA atom but
        evaluates to another ref, so only a complete, untransformed context reference counts,
        followed through job outputs, step outputs and environment bindings. Anything else
        (an operator, a function, a script, a moved HEAD) is not identity.
        """
        return self._exact_text(text, job_id, step, frozenset())

    def _exact_text(self, text: str, job_id: str, step: dict[str, Any] | None, seen: frozenset[Any]) -> bool:
        expression = _simple_value(text)
        found = references(text)
        if expression is None or len(found) != 1 or found[0].lower() != expression.lower():
            return False
        return self._exact_reference(found[0], job_id, step, seen)

    def _exact_reference(self, reference: str, job_id: str, step: dict[str, Any] | None, seen: frozenset[Any]) -> bool:
        if reference.lower() == PULL_REQUEST_HEAD_SHA:
            return True
        key = (str(job_id).lower(), id(step) if step is not None else None, reference.lower())
        cached = self._exact_memo.get(key)
        if cached is not None:
            return cached
        if key in seen:
            return False
        # Identity shares the taint work budget, and every node is resolved once: a chain of
        # outputs that each write their predecessor twice must not fan out exponentially.
        # A cycle can never prove identity, so a result computed inside one is still exact.
        self.visits += 1
        if self.visits > self.budget:
            self.exceeded = True
            return False
        result = self._exact_resolve(reference, job_id, step, seen | {key})
        self._exact_memo[key] = result
        return result

    def _exact_resolve(self, reference: str, job_id: str, step: dict[str, Any] | None, seen: frozenset[Any]) -> bool:
        needs = NEEDS_REFERENCE.fullmatch(reference)
        if needs:
            source_job, name = needs.groups()
            declared = _lookup(_lookup(_lookup(self.jobs, source_job), "outputs"), name)
            return isinstance(declared, str) and self._exact_text(declared, source_job, None, seen)
        steps = STEPS_REFERENCE.fullmatch(reference)
        if steps:
            step_id, name = steps.groups()
            source = next((item for item in self._job_steps(job_id) if str(item.get("id")).lower() == step_id.lower()), None)
            return source is not None and self._exact_step_output(job_id, source, name, seen)
        env = ENV_REFERENCE.fullmatch(reference)
        if env:
            name = env.group(1)
            job = _lookup(self.jobs, job_id) or {}
            for scope in (step or {}, job, self.document):
                bindings = scope.get("env", {})
                if not isinstance(bindings, dict):
                    return False
                if any(str(key_).lower() == name.lower() for key_ in bindings):
                    if scope is not step and any("run" in earlier or "uses" in earlier
                                                 for earlier in self._steps_before(job_id, step)):
                        return False
                    declared = _lookup(bindings, name)
                    return isinstance(declared, str) and self._exact_text(declared, job_id, step, seen)
        return False

    def _steps_before(self, job_id: str, step: dict[str, Any] | None) -> list[dict[str, Any]]:
        steps = self._job_steps(job_id)
        for position, item in enumerate(steps):
            if item is step:
                return steps[:position]
        return steps

    def _exact_step_output(self, job_id: str, source: dict[str, Any], name: str, seen: frozenset[Any]) -> bool:
        script = source.get("run")
        if not isinstance(script, str):
            return False
        body = _script_body(script)
        writes, opaque = _output_writes(body)
        values = writes.get(name.lower())
        if opaque or not values:
            return False
        for quote, value in values:
            if EXPRESSION.fullmatch(value):
                if not self._exact_text(value, job_id, source, seen):
                    return False
                continue
            if quote != '"':
                return False
            if _WORKSPACE_REVISION_SUBSTITUTION.fullmatch(value):
                if not self._workspace_is_head_sha(job_id, source, seen):
                    return False
                continue
            variable = re.fullmatch(r"\$(?:env:)?(\{[A-Za-z_]\w*\}|[A-Za-z_]\w*)", value)
            if variable is None:
                return False
            variable_name = variable.group(1).strip("{}")
            bindings = source.get("env")
            if (isinstance(bindings, dict) and any(str(key).lower() == variable_name.lower() for key in bindings)
                    and not _reassigned(body, variable_name)):
                if not self._exact_reference(f"env.{variable_name}", job_id, source, seen):
                    return False
            elif (not value.startswith("$env:") and _workspace_variable(body, variable_name)
                    and self._workspace_is_head_sha(job_id, source, seen)):
                continue
            else:
                return False
        return True

    def _workspace_is_head_sha(self, job_id: str, source: dict[str, Any], seen: frozenset[Any]) -> bool:
        """`git rev-parse HEAD` equals the head SHA on every pull request event.

        On each event the job can run on, the last checkout that may run must be certain to
        run and select exactly the head SHA, and nothing may move HEAD afterwards.
        """
        job = _lookup(self.jobs, job_id) or {}
        if not label_guard_holds(job.get("if"), pull_request_events(self.document)):
            return False
        if _can_ignore_failure(job):
            return False
        if isinstance(source.get("run"), str) and _moves_head(
                source["run"], self, shell=_effective_shell(source, job, self.document)):
            return False
        before = self._steps_before(job_id, source)
        if any(isinstance(item.get("run"), str) and _moves_head(
                item["run"], self, shell=_effective_shell(item, job, self.document)) for item in before):
            return False
        for event in pull_request_events(self.document):
            if not _may_run_on_event(job.get("if"), event):
                continue
            candidates = [item for item in before if _is_checkout(item) and _may_run_on_event(item.get("if"), event)]
            if not candidates:
                return False
            last = candidates[-1]
            if not _must_run_on_event(last.get("if"), event) or _can_ignore_failure(last):
                return False
            if _action_after_checkout(before, last, event):
                return False
            with_block = last.get("with") if isinstance(last.get("with"), dict) else {}
            inputs = {str(key).lower(): item for key, item in with_block.items()}
            ref = inputs.get("ref")
            if str(inputs.get("path", "")).strip() or not isinstance(ref, str) or not self._exact_text(ref, job_id, last, seen):
                return False
        return True

    def checkout_atoms(self, job_id: str, job: dict[str, Any], step: dict[str, Any]) -> set[str]:
        """Untrusted sources that select the commit one checkout step produces."""
        with_block = step.get("with") if isinstance(step.get("with"), dict) else {}
        inputs = {str(name).lower(): value for name, value in with_block.items()}
        if "path" in inputs and str(inputs["path"]).strip():
            return {f"unresolved checkout path of {_step_label(step, 0)}"}
        default_events = tuple(event for event in self.default_events
                               if _may_run_on_event(job.get("if"), event) and _may_run_on_event(step.get("if"), event))
        atoms: set[str] = set()
        for field in ("ref", "repository"):
            text = "\n".join(_strings(inputs.get(field)))
            if field == "ref" and (not text.strip() or re.fullmatch(r"\$\{\{\s*''\s*\}\}", text.strip())) and default_events:
                atoms.add("pull request default ref")
            found = self.atoms(text, job_id, step)
            if not default_events:
                found = {atom for atom in found if not CONTEXT_REF_SOURCE.fullmatch(atom)}
            atoms |= found
        return atoms


_WORKSPACE_REVISION = r"git rev-parse HEAD"
_WORKSPACE_REVISION_SUBSTITUTION = re.compile(r"\$\(\s*" + _WORKSPACE_REVISION + r"\s*\)")
_MOVES_HEAD_COMMANDS = re.compile(
    r"checkout|switch|reset|pull|merge|rebase|cherry-pick|am|commit|update-ref|symbolic-ref|worktree|read-tree|branch|fetch"
)
# `uses` steps that provably cannot move the workspace HEAD. Deliberately empty: an action is
# arbitrary code, so every intervening action invalidates a head-SHA identity proof until it is
# named here with a reason.
_HEAD_PRESERVING_ACTIONS: frozenset[str] = frozenset()


def _moves_head(script: str, taint: _Taint | None = None, *, shell: str | None = None) -> bool:
    """True when a script may move HEAD; an invocation that cannot be parsed counts as moving it."""
    for _, tool, sub, _args in _git_commands(script, taint, shell=shell):
        if sub == UNPARSED_GIT:
            return True
        if tool == "gh" and sub == "pr checkout":
            return True
        if tool == "git" and _MOVES_HEAD_COMMANDS.fullmatch(sub):
            return True
    return False


def _action_name(step: dict[str, Any]) -> str:
    return str(step.get("uses", "")).split("@", 1)[0].strip().lower()


def _action_after_checkout(before: list[dict[str, Any]], last: dict[str, Any], event: str) -> bool:
    """True when an action that may run on `event` sits between checkout `last` and the end of `before`.

    An action can move HEAD like a script can, so it ends any claim about the workspace revision
    unless it is named in _HEAD_PRESERVING_ACTIONS.
    """
    after = before[next(position for position, item in enumerate(before) if item is last) + 1:]
    return any(isinstance(item.get("uses"), str) and _action_name(item) not in _HEAD_PRESERVING_ACTIONS
               and _may_run_on_event(item.get("if"), event) for item in after)


def _workspace_variable(script: str, name: str) -> bool:
    """True when the only assignment of a variable is `git rev-parse HEAD` (bash or PowerShell)."""
    escaped = re.escape(name)
    assignments = re.findall(r"(?<![\w.$])\$?" + escaped + r"\s*\+?=(?![=~])", script, re.I)
    clean = [
        line for line in (raw.strip() for raw in script.splitlines())
        if re.fullmatch(escaped + r'=\$\(\s*' + _WORKSPACE_REVISION + r'\s*\)|\$' + escaped + r"\s*=\s*" + _WORKSPACE_REVISION,
                        line, re.I)
    ]
    return len(assignments) == 1 and len(clean) == 1


# --------------------------------------------------------------------------------------
# Privilege
# --------------------------------------------------------------------------------------


def _matrix_values(job: dict[str, Any], key: str) -> list[str] | None:
    strategy = job.get("strategy")
    matrix = strategy.get("matrix") if isinstance(strategy, dict) else None
    if not isinstance(matrix, dict):
        return None
    values: list[str] = []
    listed = matrix.get(key)
    if isinstance(listed, list):
        values.extend(_strings(listed))
    elif listed is not None:
        return None
    includes = matrix.get("include")
    if isinstance(includes, list):
        for entry in includes:
            if isinstance(entry, dict) and key in entry:
                values.extend(_strings(entry[key]))
    return values or None


# Labels GitHub itself serves with ephemeral runners. Any other label, including a
# custom one such as `lum-windows`, can route to a persistent runner the repository owns,
# so it counts as privileged unless it is proven to be one of these.
_HOSTED_LABEL = re.compile(
    r"(?:ubuntu|windows|macos)-(?:latest|\d{2}(?:\.\d{2})?|\d{4})(?:-arm|-intel)?|ubuntu-slim", re.I
)


def _hosted_label(label: str) -> bool:
    return _HOSTED_LABEL.fullmatch(label.strip()) is not None


def privilege_reasons(job: dict[str, Any], workflow_permissions: Any, permissions_declared: bool) -> list[str]:
    reasons: list[str] = []
    runs_on = job.get("runs-on")
    labels = _strings(runs_on)
    if isinstance(runs_on, dict) and "group" in runs_on:
        reasons.append("runs-on names a runner group")
    if not [label for label in labels if label.strip()]:
        reasons.append("runs-on is missing, so the runner is unknown")
    for label in labels:
        if "${{" in label:
            body = label.strip()
            matrix = re.fullmatch(r"\$\{\{\s*matrix\.([\w-]+)\s*\}\}", body)
            values = _matrix_values(job, matrix.group(1)) if matrix else None
            if values is None or any("${{" in value or not _hosted_label(value) for value in values):
                reasons.append(f"runs-on `{body}` can select runner labels")
        elif "self-hosted" in label.lower():
            reasons.append("runs-on names self-hosted")
        elif label.strip() and not _hosted_label(label) and not any("self-hosted" in item.lower() for item in labels):
            reasons.append(f"runs-on label `{label.strip()}` is not a proven GitHub-hosted runner")
    if "permissions" in job:
        permissions: Any = job["permissions"]
        declared = True
    else:
        permissions = workflow_permissions
        declared = permissions_declared
    if not declared:
        reasons.append("no permissions are declared (default token scope)")
    elif isinstance(permissions, str):
        if permissions.strip() == "write-all":
            reasons.append("permissions: write-all")
    elif isinstance(permissions, dict):
        for scope, level in permissions.items():
            if str(level).strip() == "write":
                reasons.append(f"permissions: {scope}: write")
    return reasons


# --------------------------------------------------------------------------------------
# Guards
# --------------------------------------------------------------------------------------

TRUSTED_REF = r"(?:origin/|refs/heads/|refs/remotes/origin/)?(?:main|devel)"
# The repository whose main/devel history a compare-API guard may consult. A guard that
# compares against any other repository (a fork's main) proves nothing about this one.
TRUSTED_REPOSITORIES = frozenset({"d-addison/luminumbra"})
_TRUSTED_REPOSITORY_EXPRESSION = r"\$\{\{\s*github\.repository\s*\}\}"


def _repository_pattern(env: Any, style: str) -> str:
    """Regex of the repository spellings a guard may use, bound to the trusted repository.

    Accepted: the literal trusted `owner/repo`, an inline `${{ github.repository }}`, and
    `GH_REPO` (`$env:GH_REPO` in PowerShell, `$GH_REPO` in Bash) only when the guard step's
    own `env` binds it to `${{ github.repository }}` or the trusted literal. Anything else,
    including an unbound or foreign `GH_REPO`, is not a guard.
    """
    options = [re.escape(slug) for slug in sorted(TRUSTED_REPOSITORIES)] + [_TRUSTED_REPOSITORY_EXPRESSION]
    if isinstance(env, dict):
        for key, value in env.items():
            if str(key) != "GH_REPO":
                continue
            bound = _simple_value(value)
            literal = str(value).strip() if isinstance(value, str) else ""
            if (bound is not None and bound.lower() == "github.repository") or literal in TRUSTED_REPOSITORIES:
                options.append(r"\$env:GH_REPO" if style == "pwsh" else r"\$GH_REPO|\$\{GH_REPO\}")
    return "(?:" + "|".join(options) + ")"


def _script_body(script: str) -> str:
    return "\n".join(line for line in script.splitlines() if not line.lstrip().startswith("#"))


def _effective_shell(step: dict[str, Any], job: dict[str, Any], document: dict[str, Any]) -> str | None:
    for owner in (step, job, document):
        settings = owner if owner is step else owner.get("defaults", {})
        if owner is not step:
            settings = settings.get("run", {}) if isinstance(settings, dict) else None
        if not isinstance(settings, dict):
            return None
        if "shell" in settings:
            shell = settings["shell"]
            return shell if shell in ("bash", "pwsh") else None
    labels = [label.lower() for label in _strings(job.get("runs-on"))]
    # An implicit shell is trusted only on a known Linux runner, never an unknown matrix.
    if any("${{" in label or "windows" in label or "macos" in label for label in labels):
        return None
    return "bash" if any(label == "linux" or label.startswith("ubuntu-") for label in labels) else None


def _nonzero_exit(command: str) -> bool:
    match = re.fullmatch(r"exit\s+(-?[0-9]{1,3})", command)
    # Keep exit codes in the portable nonzero range (bash's exit 256 succeeds).
    return match is not None and 0 < abs(int(match.group(1))) < 256


def _bash_prefix(line: str) -> bool:
    # Only simple, inert setup is modelled. Unknown syntax may hide a condition,
    # function, heredoc, early success, reassignment, or a disabled errexit.
    return re.fullmatch(r"git fetch(?: --no-tags)? origin (?:main|devel)|set -e(?:u|uo pipefail)?", line) is not None


def _bash_failure(lines: list[str], index: int) -> bool:
    return (index + 1 < len(lines) and lines[index + 1] == "fi"
            and (lines[index] == "false" or _nonzero_exit(lines[index])))


def _bash_proves(lines: list[str], name: str) -> bool:
    variable = r'\$(?:' + re.escape(name) + r'|\{' + re.escape(name) + r'\})'
    variable = r'(?:' + variable + r'|"' + variable + r'")'
    # The complete command must consist of exactly these two arguments.
    trusted = r"(?:" + TRUSTED_REF + r'|"' + TRUSTED_REF + r'"|\x27' + TRUSTED_REF + r'\x27)'
    proof = r"git merge-base --is-ancestor " + variable + " " + trusted
    for index, line in enumerate(lines):
        if re.fullmatch(proof, line):
            return index + 1 == len(lines)
        match = re.fullmatch(r"if ! " + proof + r"; then(?: (.*); fi)?", line)
        if match:
            command = match.group(1)
            return ((_nonzero_exit(command) or command == "false") and index + 1 == len(lines)) if command else (
                index + 3 == len(lines) and _bash_failure(lines, index + 1))
        if not _bash_prefix(line):
            return False
    return False


def _bash_sha_checked(lines: list[str], name: str) -> list[str]:
    """Strip the mandatory fatal full-SHA check, or return no provable commands."""
    variable = r'"\$(?:' + re.escape(name) + r'|\{' + re.escape(name) + r'\})"'
    validation = r"\[\[ " + variable + r" =~ \^\[0-9a-f(?:A-F)?\]\{40\}\$ \]\]"
    index = 0
    while index < len(lines) and _bash_prefix(lines[index]):
        index += 1
    if index < len(lines) and re.fullmatch(validation, lines[index]):
        return lines[index + 1:]
    return []


def _pwsh_failure(command: str, response: str = "") -> bool:
    if _nonzero_exit(command):
        return True
    if re.fullmatch(r"throw '[^'\n]*'", command):
        return True
    # Permit the repository's diagnostic interpolations, not executable subexpressions.
    message = re.sub(r"\$env:[\w]+", "value", command, flags=re.I)
    if response:
        message = message.replace("$(" + response + ".status)", "status")
    return re.fullmatch(r'throw "[^"$`\n]*"', message) is not None


def _pwsh_proves(lines: list[str], name: str, env: Any = None) -> bool:
    if not lines or lines[0].lower() != "$erroractionpreference = 'stop'":
        return False
    index = 1
    # Mandatory full-SHA validation; a branch name can move after comparison.
    validation = r"if \(\$env:" + re.escape(name) + r" -cnotmatch '\^\[0-9a-f(?:A-F)?\]\{40\}\$'\) \{"
    if index >= len(lines) or not re.fullmatch(validation, lines[index]):
        return False
    if index + 2 >= len(lines) or not _pwsh_failure(lines[index + 1]) or lines[index + 2] != "}":
        return False
    index += 3
    if index < len(lines) and lines[index] == "$headers = @{":
        index += 1
        while index < len(lines) and lines[index] != "}":
            if not re.fullmatch(
                r'''Authorization = "Bearer \$env:\w+"|Accept = 'application/vnd.github\+json'|'X-GitHub-Api-Version' = '[0-9-]+'\s*''',
                lines[index],
            ):
                return False
            index += 1
        if index >= len(lines):
            return False
        index += 1
    variable = r"\$\(\$env:" + re.escape(name) + r"\)"
    # The repository must be the trusted one, literally or through a bound GH_REPO.
    uri = (r'\$uri = "https://api\.github\.com/repos/' + _repository_pattern(env, "pwsh") + r'/compare/'
           + variable + r'\.\.\.(?:main|devel)(?:\?per_page=1)?"')
    # Environment variable names (on Linux) and Git ref names are case-sensitive.
    if index >= len(lines) or not re.fullmatch(uri, lines[index]):
        return False
    index += 1
    if index >= len(lines):
        return False
    request = re.fullmatch(
        r"(\$\w+) = Invoke-RestMethod -Uri \$uri(?: -Headers \$headers)?(?: -Method Get)?(?: -ErrorAction Stop)?",
        lines[index], re.I,
    )
    if request is None:
        return False
    response = request.group(1)
    index += 1
    if index >= len(lines):
        return False
    status = (r"if \(" + re.escape(response) + r"\.status -notin @\('ahead', 'identical'\)"
              + r"(?: -or " + re.escape(response) + r"\.behind_by -ne 0)?\) \{")
    condition = re.fullmatch(status + r"(?: (.*) \})?", lines[index], re.I)
    if condition is None:
        return False
    if condition.group(1) is not None:
        return index + 1 == len(lines) and _pwsh_failure(condition.group(1), response)
    # A later PowerShell trap is active throughout its scope, so reject any
    # unmodelled suffix as well as prefixes that could catch the failure.
    return (index + 3 == len(lines) and _pwsh_failure(lines[index + 1], response)
            and lines[index + 2] == "}")


def _bash_api_proves(lines: list[str], name: str, env: Any = None) -> bool:
    variable = r"\$(?:" + re.escape(name) + r"|\{" + re.escape(name) + r"\})"
    endpoint = _repository_pattern(env, "bash") + r'/compare/' + variable + r'\.\.\.(?:main|devel)(?:\?per_page=1)?'
    index = 0
    while index < len(lines) and _bash_prefix(lines[index]):
        index += 1
    if index >= len(lines):
        return False
    # Deliberately model just two complete request/status idioms. No arbitrary
    # pipelines or jq programs: their success need not mean a response was checked.
    gh = re.fullmatch(r'''status=\$\(gh api "repos/''' + endpoint + r'''" --jq '\.status'\)''', lines[index])
    curl = re.fullmatch(r'''comparison=\$\(curl --fail --silent --show-error "https://api\.github\.com/repos/'''
                        + endpoint + r'''"\)''', lines[index])
    if gh:
        index += 1
    elif curl and index + 1 < len(lines) and lines[index + 1] == '''status=$(jq -er '.status' <<< "$comparison")''':
        index += 2
    else:
        return False
    if index >= len(lines):
        return False
    condition = re.fullmatch(r'''if \[\[ "\$status" != ahead && "\$status" != identical \]\]; then(?: (.*); fi)?''', lines[index])
    if condition is None:
        return False
    if condition.group(1) is not None:
        return index + 1 == len(lines) and _nonzero_exit(condition.group(1))
    return index + 3 == len(lines) and _nonzero_exit(lines[index + 1]) and lines[index + 2] == "fi"


def _simple_value(value: Any) -> str | None:
    """Complete, untransformed expression; retain spelling, normalize whitespace only."""
    if not isinstance(value, str):
        return None
    match = EXPRESSION.fullmatch(value.strip())
    if match is None:
        return None
    body = match.group(1).strip()
    if not re.fullmatch(r"[\w-]+(?:\s*\.\s*[\w-]+)+", body):
        return None
    return re.sub(r"\s+", "", body)


def _can_ignore_failure(owner: dict[str, Any]) -> bool:
    value = owner.get("continue-on-error", False)
    body = EXPRESSION.sub(lambda match: match.group(1), str(value)).strip().lower()
    return value is not False and body != "false"


def _requires_success(owner: dict[str, Any]) -> bool:
    condition = str(owner.get("if", ""))
    # These status functions suppress GitHub's implicit success() dependency.
    if re.search(r"\b(?:always|cancelled|failure)\s*\(", condition, re.I):
        return False
    if re.search(r"\bsuccess\s*\(", condition, re.I):
        body = EXPRESSION.sub(lambda match: match.group(1), condition).strip()
        tree = _split_condition(body)
        if tree is None:
            return False
        atoms = list(dict.fromkeys(_atoms_of(tree)))
        success = {atom: False for atom in atoms if re.fullmatch(r"success\s*\(\s*\)", atom, re.I)}
        free = [atom for atom in atoms if atom not in success]
        if len(free) > 12:
            return False
        # Explicit success() must be required, never negated or bypassable.
        return all(not _evaluate(tree, {**success, **dict(zip(free, values))})
                   for values in itertools.product((False, True), repeat=len(free)))
    return True


def _guard_references(step: dict[str, Any], job: dict[str, Any], document: dict[str, Any]) -> set[str] | None:
    """Complete values used by a proof that must terminate the step on failure.

    This is a small allowlist of line forms, not a shell parser. Unmodelled setup
    or control flow fails closed rather than crediting a proof hidden inside it.
    """
    script = step.get("run")
    if not isinstance(script, str):
        return None
    shell = _effective_shell(step, job, document)
    if shell is None:
        return None
    if _can_ignore_failure(step) or _can_ignore_failure(job):
        return None
    condition = step.get("if")
    if condition is not None:
        stripped = EXPRESSION.sub(lambda match: match.group(1), str(condition)).strip().lower()
        if stripped not in ("success()", "true"):
            return None
    env = step.get("env")
    if not isinstance(env, dict):
        return None
    # Windows aliases differently cased environment names. Ambiguous bindings
    # must not let a proof of one value credit another on either platform.
    names = [str(name).lower() for name in env]
    if len(names) != len(set(names)):
        return None
    lines = [line.strip() for line in _script_body(script).splitlines() if line.strip()]
    received: set[str] = set()
    for name, value in env.items():
        if not re.fullmatch(r"[A-Za-z_][A-Za-z_0-9]*", str(name)):
            continue
        sha_lines = _bash_sha_checked(lines, str(name)) if shell == "bash" else []
        proved = (_pwsh_proves(lines, str(name), env) if shell == "pwsh" else
                  _bash_proves(sha_lines, str(name)) or _bash_api_proves(sha_lines, str(name), env))
        expression = _simple_value(value)
        if proved and expression is not None:
            received.add(expression)
    return received or None


def _same_env_binding(expression: str, guard: dict[str, Any], checkout: dict[str, Any],
                      between: list[dict[str, Any]], job: dict[str, Any], document: dict[str, Any]) -> bool:
    match = ENV_REFERENCE.fullmatch(expression)
    if match is None:
        return True
    name = match.group(1)
    for step in (guard, checkout):
        env = step.get("env", {})
        if not isinstance(env, dict) or any(str(key).lower() == name.lower() for key in env):
            return False
    # A script or action can write GITHUB_ENV through another script/process;
    # a textual search for a variable name cannot establish absence of writes.
    if any("run" in step or "uses" in step for step in between):
        return False
    for scope in (job, document):
        env = scope.get("env", {})
        if not isinstance(env, dict):
            return False
        names = [str(key).lower() for key in env]
        if len(names) != len(set(names)):
            return False
        if name.lower() in names:
            binding = _lookup(env, name)
            bound = _simple_value(binding)
            return bound is not None and not ENV_REFERENCE.fullmatch(bound)
    return False


def _split_condition(text: str) -> Any:
    """Parse a GitHub `if` expression into ('and'|'or'|'not'|'atom', ...) or None when unmodelled."""
    tokens: list[str] = []
    index = 0
    atom_start: int | None = None
    depth = 0
    quote = ""

    def flush(end: int) -> None:
        nonlocal atom_start
        if atom_start is not None:
            atom = text[atom_start:end].strip()
            if atom:
                tokens.append(atom)
            atom_start = None

    while index < len(text):
        char = text[index]
        if quote:
            if char == quote:
                quote = ""
            index += 1
            continue
        if char == "'":
            quote = char
            if atom_start is None:
                atom_start = index
        elif depth == 0 and text.startswith(("&&", "||"), index):
            flush(index)
            tokens.append(text[index : index + 2])
            index += 2
            continue
        elif char == "(" and (atom_start is None or not text[atom_start:index].strip()):
            flush(index)
            tokens.append("(")
        elif char == "(":
            depth += 1
        elif char == ")":
            if depth:
                depth -= 1
            else:
                flush(index)
                tokens.append(")")
        elif char == "!" and text[index + 1 : index + 2] != "=" and (atom_start is None or not text[atom_start:index].strip()):
            flush(index)
            tokens.append("!")
        elif not char.isspace() and atom_start is None:
            atom_start = index
        index += 1
    if quote or depth:
        return None
    flush(len(text))
    position = 0

    def parse_or() -> Any:
        nonlocal position
        node = parse_and()
        while position < len(tokens) and tokens[position] == "||":
            position += 1
            node = ("or", node, parse_and())
        return node

    def parse_and() -> Any:
        nonlocal position
        node = parse_unary()
        while position < len(tokens) and tokens[position] == "&&":
            position += 1
            node = ("and", node, parse_unary())
        return node

    def parse_unary() -> Any:
        nonlocal position
        if position >= len(tokens):
            raise ValueError("incomplete condition")
        token = tokens[position]
        position += 1
        if token == "!":
            return ("not", parse_unary())
        if token == "(":
            node = parse_or()
            if position >= len(tokens) or tokens[position] != ")":
                raise ValueError("unbalanced parentheses")
            position += 1
            return node
        if token in ("&&", "||", ")"):
            raise ValueError("unexpected operator")
        return ("atom", token)

    try:
        tree = parse_or()
    except ValueError:
        return None
    return tree if position == len(tokens) else None


_SAME_REPOSITORY = re.compile(
    r"^(?:github\.event\.pull_request\.head\.repo\.full_name==github\.repository"
    r"|github\.repository==github\.event\.pull_request\.head\.repo\.full_name)$"
)
TRUST_LABELS = frozenset({"windows-proof"})
_LABEL = re.compile(
    r"^contains\s*\(\s*github\s*\.\s*event\s*\.\s*pull_request\s*\.\s*"
    r"labels\s*\.\s*\*\s*\.\s*name\s*,\s*'([^']+)'\s*\)$", re.IGNORECASE
)
_EVENT_NAME = re.compile(r"^github\.event_name(==|!=)'([\w-]+)'$")


def _atoms_of(tree: Any) -> list[str]:
    if tree[0] == "atom":
        return [tree[1]]
    return [atom for child in tree[1:] for atom in _atoms_of(child)]


def _evaluate(tree: Any, values: dict[str, bool]) -> bool:
    kind = tree[0]
    if kind == "atom":
        return values[tree[1]]
    if kind == "not":
        return not _evaluate(tree[1], values)
    if kind == "and":
        return _evaluate(tree[1], values) and _evaluate(tree[2], values)
    return _evaluate(tree[1], values) or _evaluate(tree[2], values)


def label_guard_holds(condition: Any, events: tuple[str, ...] = ("pull_request",)) -> bool:
    """True when the job `if` requires a same-repository head and an allowlisted trust label.

    Atoms other than the same-repository and trust-label checks and the event name are
    unknown and may take any value, so a disjunction with an unrelated clause defeats the guard.
    Only the given pull request events are evaluated.
    """
    if condition is None:
        return False
    body = EXPRESSION.sub(lambda match: match.group(1), str(condition)).strip()
    tree = _split_condition(body)
    if tree is None:
        return False
    kinds: dict[str, str] = {}
    for atom in _atoms_of(tree):
        compact = re.sub(r"\s*\.\s*", ".", re.sub(r"\s+", "", atom)).lower()
        # Match label contents before normalization. Treat names as exact,
        # case-sensitive strings in the label array; never fold or trim them.
        label_match = _LABEL.match(atom)
        if _SAME_REPOSITORY.match(compact):
            kinds[atom] = "repo"
        elif label_match and label_match.group(1) in TRUST_LABELS:
            kinds[atom] = "label"
        elif _EVENT_NAME.match(compact):
            kinds[atom] = "event"
        else:
            kinds[atom] = "free"
    free = [atom for atom, kind in kinds.items() if kind == "free"]
    if len(free) > 12:
        return False
    for event in events:
        for repo, label, *others in itertools.product((False, True), repeat=2 + len(free)):
            values: dict[str, bool] = dict(zip(free, others))
            for atom, kind in kinds.items():
                if kind == "repo":
                    values[atom] = repo
                elif kind == "label":
                    values[atom] = label
                elif kind == "event":
                    match = _EVENT_NAME.match(re.sub(r"\s*\.\s*", ".", re.sub(r"\s+", "", atom)).lower())
                    assert match is not None
                    equal = match.group(2) == event
                    values[atom] = equal if match.group(1) == "==" else not equal
            if _evaluate(tree, values) and not (repo and label):
                return False
    return True


def _may_run_on_event(condition: Any, event: str) -> bool:
    """Prove event exclusion only; all other atoms may be either truth value."""
    body = EXPRESSION.sub(lambda match: match.group(1), str(condition)).strip()
    tree = _split_condition(body)
    if tree is None:
        return True
    fixed: dict[str, bool] = {}
    free: list[str] = []
    for atom in dict.fromkeys(_atoms_of(tree)):
        match = _EVENT_NAME.fullmatch(re.sub(r"\s+", "", atom).lower())
        if match:
            fixed[atom] = (event == match.group(2)) == (match.group(1) == "==")
        else:
            free.append(atom)
    # Same finite truth-table bound as the label guard, fail closed above it.
    if len(free) > 12:
        return True
    return any(_evaluate(tree, {**fixed, **dict(zip(free, values))})
               for values in itertools.product((False, True), repeat=len(free)))


def _must_run_on_event(condition: Any, event: str) -> bool:
    """Prove that a condition is true on an event whatever its other atoms evaluate to."""
    if condition is None:
        return True
    body = EXPRESSION.sub(lambda match: match.group(1), str(condition)).strip()
    tree = _split_condition(body)
    if tree is None:
        return False
    fixed: dict[str, bool] = {}
    free: list[str] = []
    for atom in dict.fromkeys(_atoms_of(tree)):
        match = _EVENT_NAME.fullmatch(re.sub(r"\s+", "", atom).lower())
        if match:
            fixed[atom] = (event == match.group(2)) == (match.group(1) == "==")
        else:
            free.append(atom)
    if len(free) > 12:
        return False
    return all(_evaluate(tree, {**fixed, **dict(zip(free, values))})
               for values in itertools.product((False, True), repeat=len(free)))


# --------------------------------------------------------------------------------------
# Workflow analysis
# --------------------------------------------------------------------------------------


def _is_checkout(step: dict[str, Any]) -> bool:
    uses = step.get("uses")
    return isinstance(uses, str) and re.match(r"^actions/checkout(?:@|$)", uses.strip(), re.I) is not None


def _step_label(step: dict[str, Any], index: int) -> str:
    return str(step.get("name") or step.get("id") or f"#{index + 1}")


class Analysis(NamedTuple):
    findings: list[Finding]
    privileged_checkouts: int


def _event_names(document: dict[str, Any]) -> set[str]:
    triggers = document.get("on")
    return set(_strings(list(triggers) if isinstance(triggers, (dict, list)) else triggers))


def pull_request_default_events(document: dict[str, Any]) -> tuple[str, ...]:
    """Events on which an omitted checkout ref selects pull request or merge-group code."""
    names = _event_names(document)
    if "workflow_call" in names:
        return ("pull_request",)
    return tuple(event for event in UNTRUSTED_DEFAULT_EVENTS if event in names)


def pull_request_events(document: dict[str, Any]) -> tuple[str, ...]:
    """Events a guard of an explicit pull request head source must constrain.

    A reusable workflow cannot see its caller's events, so it is held to pull_request.
    Explicit head sources remain untrusted even when the default ref is the base.
    """
    names = _event_names(document)
    if "workflow_call" in names:
        return ("pull_request",)
    return ("pull_request",) + tuple(
        event for event in (*PULL_REQUEST_DEFAULT_EVENTS[1:], "pull_request_target", "merge_group") if event in names
    )


# --------------------------------------------------------------------------------------
# Git commands in run steps
# --------------------------------------------------------------------------------------

# Commands that put a chosen commit into the working tree or HEAD. `git fetch` alone does not, but
# a fetched untrusted ref is remembered so a later `git checkout FETCH_HEAD` is caught.
_GIT_WORKTREE_COMMANDS = (
    "checkout|switch|reset|merge|pull|rebase|cherry-pick|clone|worktree|am|read-tree|restore"
)
_GIT_REF_COMMANDS = frozenset({
    "fetch", "branch", "tag", "update-ref", "symbolic-ref", "remote", "notes", "reflog", "config",
})
# Shell prefixes leave the following word in command position.
_COMMAND_PREFIX = re.compile(
    r"(?:if|elif|then|else|do|while|until|!|\.|command|exec|sudo|env|call|time|builtin|function|export)[ \t]+"
)
_COMMAND_ASSIGNMENT = re.compile(r"(?:\$env:|\$)?[A-Za-z_]\w*[ \t]*=(?!=)")
_SHELL_DESCRIPTOR = re.compile(r"[0-9]+(?=[<>])")
_SHELL_REDIRECT = re.compile(r"(?:[<>]&|>>?|<)")
_GIT_EXECUTABLE = re.compile(r"(?:.*[/\\])?(git|gh)(?:\.exe)?", re.I)
_GIT_LITERAL = re.compile(r"(?<![\w-])(?:git|gh)(?:\.exe)?(?=[\"']?[ \t])", re.I)
_VARIABLE_EXPRESSION = re.compile(
    r"[ \t]*(?:[<>=]|-(?:eq|ne|lt|le|gt|ge|and|or|not|[ci]?(?:notmatch|match|notin|in|contains|notcontains))\b)", re.I
)
_FOREACH_BINDING = re.compile(r"foreach[ \t]*\([ \t]*\$\w+[ \t]+in[ \t]+", re.I)
_SHELL_VARIABLE = re.compile(
    r"\$env:(?P<ps>\w+)|\$\{(?P<brace>\w+)[^}]*\}|\$(?P<plain>\w+|[@*#?!$-])|%(?P<cmd>\w+)%", re.I
)
_MAX_SHELL_DEPTH = 4


class _RefItem(NamedTuple):
    """One value reaching a Git command: the complete expression a guard may prove, its taint, its identity check."""

    expression: str | None
    atoms: frozenset[str]
    head_sha_text: str | None


# Subcommand reported for a `git` invocation whose global options cannot be parsed; callers must
# treat it as a command that moves HEAD and selects an unproven commit.
UNPARSED_GIT = "(unparsable)"
# Global options that take a value, as `--opt value` or `--opt=value` (`-C` and `-c` only as `-C value`).
_GIT_VALUE_OPTIONS = frozenset({"-C", "-c", "--git-dir", "--work-tree", "--namespace", "--super-prefix",
                                "--config-env", "--attr-source"})
_GIT_OPTIONAL_VALUE_OPTIONS = frozenset({"--exec-path", "--list-cmds"})
_GIT_FLAG_OPTIONS = frozenset({
    "-p", "-P", "--paginate", "--no-pager", "--no-replace-objects", "--bare", "--literal-pathspecs",
    "--glob-pathspecs", "--noglob-pathspecs", "--icase-pathspecs", "--no-optional-locks", "--no-advice",
    "--no-lazy-fetch", "--html-path", "--man-path", "--info-path", "-v", "--version", "-h", "--help",
})
# Only reviewed built-ins may bypass the unknown-subcommand refusal. In particular,
# user aliases and git-<name> executables are never assumed to preserve HEAD.
_GIT_READ_ONLY_COMMANDS = frozenset("""
    annotate archive blame cat-file check-attr check-ignore check-mailmap check-ref-format
    column count-objects describe diff diff-files diff-index diff-tree for-each-ref
    get-tar-commit-id grep help log ls-files ls-remote ls-tree merge-base merge-tree
    name-rev patch-id range-diff rev-list rev-parse shortlog show show-branch show-index
    show-ref status verify-commit verify-pack verify-tag version whatchanged
""".split())
_GIT_KNOWN_COMMANDS = (_GIT_READ_ONLY_COMMANDS | frozenset(_GIT_WORKTREE_COMMANDS.split("|"))
                       | frozenset(_MOVES_HEAD_COMMANDS.pattern.split("|"))
                       | {"fetch", "config", "checkout-index", "add", "rm", "mv", "clean", "gc",
                          "hash-object", "init", "branch", "tag", "remote", "push", "reflog",
                          "fsck", "notes", "pack-refs", "repack", "prune", "maintenance"})
_SHELL_WORD_END = " \t\n;&|<>()"


class _Unparsable(ValueError):
    """A shell word the git option parser cannot delimit."""


def _backtick_end(text: str, pos: int, taint: _Taint | None = None) -> int:
    """End of one opaque backtick substitution; escaped delimiters remain inside."""
    cursor = pos + 1
    while cursor < len(text):
        if taint is not None:
            if taint.git_scan_remaining == 0:
                if not taint.charge():
                    raise _Unparsable
                taint.git_scan_remaining = 256
            taint.git_scan_remaining -= 1
        if text[cursor] == "`":
            return cursor + 1
        cursor += 2 if text[cursor] == "\\" else 1
    raise _Unparsable


def _shell_word(text: str, pos: int, *, taint: _Taint | None = None,
                powershell: bool = False) -> tuple[str, int] | None:
    """The shell word at or after `pos` as (unquoted text, end), or None at the end of a command."""
    size = len(text)
    while pos < size:
        if text[pos] in " \t":
            pos += 1
        elif text[pos:pos + 2] in ("\\\n", "`\n"):
            pos += 2
        else:
            break
    if pos >= size or text[pos] in "\n;&|<>()":
        return None
    out: list[str] = []
    charged_until = pos

    def charge(end: int) -> None:
        nonlocal charged_until
        if taint is not None and end > charged_until:
            needed = end - charged_until
            if needed > taint.git_scan_remaining:
                units = (needed - taint.git_scan_remaining + 255) // 256
                if not taint.charge(min(units, max(1, taint.budget + 1 - taint.visits))):
                    raise _Unparsable
                taint.git_scan_remaining += units * 256
            taint.git_scan_remaining -= needed
            charged_until = end

    while pos < size and text[pos] not in _SHELL_WORD_END:
        charge(pos + 1)
        char = text[pos]
        if char in "\\`" and text[pos + 1:pos + 2] == "\n":
            pos += 2
        elif char == "'":
            close = text.find("'", pos + 1)
            if close < 0:
                raise _Unparsable
            charge(close + 1)
            out.append(text[pos + 1:close])
            pos = close + 1
        elif char == '"':
            cursor = pos + 1
            while cursor < size and text[cursor] != '"':
                charge(cursor + 1)
                if text.startswith("${{", cursor):
                    close = text.find("}}", cursor)
                    if close < 0:
                        raise _Unparsable
                    charge(close + 2)
                    cursor = close + 2
                elif text[cursor] == "`" and not powershell:
                    cursor = _backtick_end(text, cursor, taint)
                    charge(cursor)
                else:
                    cursor += 2 if text[cursor] == "\\" or (text[cursor] == "`" and powershell) else 1
            if cursor >= size:
                raise _Unparsable
            out.append(text[pos + 1:cursor])
            pos = cursor + 1
        elif text.startswith("${{", pos):
            close = text.find("}}", pos)
            if close < 0:
                raise _Unparsable
            charge(close + 2)
            out.append(text[pos:close + 2])
            pos = close + 2
        elif char == "`" and not powershell:
            end = _backtick_end(text, pos, taint)
            charge(end)
            out.append(text[pos:end])
            pos = end
        elif text.startswith("$(", pos) or (char in "@+!?*" and text[pos + 1:pos + 2] == "("):
            depth, cursor = 0, pos + 1
            while cursor < size:
                charge(cursor + 1)
                depth += (text[cursor] == "(") - (text[cursor] == ")")
                cursor += 1
                if depth == 0:
                    break
            if depth != 0:
                raise _Unparsable
            out.append(text[pos:cursor])
            pos = cursor
        elif char == "\\" and pos + 1 < size and text[pos + 1] in " \t":
            out.append(text[pos + 1])
            pos += 2
        else:
            out.append(char)
            pos += 1
    return "".join(out), pos


def _git_invocation(text: str, pos: int, *, powershell: bool = False) -> tuple[str | None, int]:
    """Parse the global options after `git` at `pos`: (subcommand, end of the subcommand word).

    The subcommand is None when this is not a command (no word follows) and UNPARSED_GIT when an
    option, an option value or the subcommand cannot be understood. Parsing fails closed.
    """
    try:
        while True:
            word = _shell_word(text, pos, powershell=powershell)
            if word is None:
                return None, pos
            token, end = word
            if token.startswith("-") and len(token) > 1:
                name, equals, attached = token.partition("=")
                if token in _GIT_VALUE_OPTIONS:
                    value = _shell_word(text, end, powershell=powershell)
                    if value is None:
                        return UNPARSED_GIT, end
                    attached, end = value
                elif token in _GIT_FLAG_OPTIONS or token in _GIT_OPTIONAL_VALUE_OPTIONS:
                    pos = end
                    continue
                elif not (equals and name in (_GIT_VALUE_OPTIONS - {"-C", "-c"}) | _GIT_OPTIONAL_VALUE_OPTIONS):
                    return UNPARSED_GIT, end
                # `git -c alias.x=checkout x REF` hides the subcommand behind a user alias.
                if name in ("-c", "--config-env") and re.match(r"\s*(?:alias\.|remote\..*\.fetch\s*=)", attached, re.I):
                    return UNPARSED_GIT, end
                pos = end
                continue
            if re.fullmatch(r"[a-z][\w-]*", token):
                return (token if token in _GIT_KNOWN_COMMANDS else UNPARSED_GIT), end
            return UNPARSED_GIT, end
    except _Unparsable:
        return UNPARSED_GIT, len(text)


def _simple_command_end(text: str, pos: int, taint: _Taint) -> int | None:
    """End of one simple command; quoted/escaped operators and expressions are arguments."""
    quote = ""
    expression = False
    while pos < len(text):
        # Nested candidates may revisit text: at most 256 constant-time scan
        # iterations per charged unit, shared across all workflow boundary scans.
        if taint.git_scan_remaining == 0:
            if not taint.charge():
                return None
            taint.git_scan_remaining = 256
        taint.git_scan_remaining -= 1
        char = text[pos]
        if expression:
            if text.startswith("}}", pos):
                expression = False
                pos += 2
            else:
                pos += 1
            continue
        if text.startswith("${{", pos):
            expression = True
            pos += 3
            continue
        if char in "\\`" and quote != "'":
            pos += 2
            continue
        if quote:
            if char == quote:
                quote = ""
        elif char in "'\"":
            quote = char
        elif char in ";&|\n)":
            return pos
        elif char == "}" and (pos == 0 or text[pos - 1].isspace()):
            return pos
        elif char == "#" and (pos == 0 or text[pos - 1].isspace()):
            return pos
        pos += 1
    return len(text)


def _dynamic_executable(word: str, *, powershell: bool, unquoted_only: bool = False) -> bool:
    """Shell expansion syntax in a raw command word, preserving literal quotes."""
    quote = ""
    pos = 0
    last_bracket = word.rfind("]")
    braces = {match.start() for match in re.finditer(r"\{[^{}]*\}", word)
              if "," in match.group(0) or ".." in match.group(0)}
    while pos < len(word):
        char = word[pos]
        if word.startswith("${{", pos):
            return True
        if (char == "\\" or (char == "`" and powershell)) and quote != "'":
            pos += 2
            continue
        if quote:
            if char == quote:
                quote = ""
            elif quote == '"' and char in "$`" and not unquoted_only:
                return True
        elif char in "'\"":
            quote = char
        elif char in "$`*?~" or (char == "%" and re.match(r"%\w+%", word[pos:])):
            return True
        elif char in "@+!" and word[pos + 1:pos + 2] == "(":
            return True
        elif char == "[" and pos < last_bracket:
            return True
        elif pos in braces:
            return True
        pos += 1
    return False


def _literal_executable(word: str, *, powershell: bool) -> str:
    """Remove shell quoting and literal escapes from a non-expanding command word."""
    quote = ""
    out: list[str] = []
    pos = 0
    while pos < len(word):
        char = word[pos]
        if char == quote:
            if powershell and quote == "'" and word[pos + 1:pos + 2] == "'":
                out.append("'")
                pos += 2
                continue
            quote = ""
        elif not quote and char in "'\"":
            quote = char
        elif (char == ("`" if powershell else "\\") and quote != "'" and pos + 1 < len(word)
              and (powershell or not quote or word[pos + 1] in '\\$`"\n')):
            pos += 1
            if word[pos] != "\n":
                out.append(word[pos])
        else:
            out.append(char)
        pos += 1
    return "".join(out)


def _xargs_opaque(text: str, pos: int, taint: _Taint, *, powershell: bool) -> bool:
    """Resolve xargs' command operand; stdin can supply arbitrary Git arguments."""
    while True:
        word = _shell_word(text, pos, taint=taint, powershell=powershell)
        if word is None:
            return False  # The default command is echo.
        name, end = word
        if _dynamic_executable(text[pos:end], powershell=powershell):
            return True
        if name in {"-0", "-r", "-t", "-p", "-x", "--null", "--no-run-if-empty", "--"}:
            pos = end
            continue
        if name in {"-n", "-P", "-L", "-s", "-a", "--max-args", "--max-procs", "--arg-file"}:
            value = _shell_word(text, end, taint=taint, powershell=powershell)
            if value is None:
                return True
            pos = value[1]
            continue
        if name.startswith("-"):
            return True
        literal = _literal_executable(text[pos:end].strip(), powershell=powershell)
        if re.match(r"[A-Za-z]:[/\\]|\\\\", name):
            literal = name
        base = literal.lower().replace("\\", "/").rsplit("/", 1)[-1].removesuffix(".exe")
        return base in {"git", "gh", "env", "sudo", "command", "exec", "xargs", "eval",
                        "bash", "sh", "zsh", "ksh", "pwsh", "powershell", "cmd"}


def _heredoc_end(text: str, pos: int, heredocs: list[tuple[str, bool, bool]]) -> int | None:
    """Skip data already charged as input; copied lines never overlap or exceed that bound."""
    for delimiter, strip_tabs, literal in heredocs:
        pos += 1
        while pos < len(text):
            end = text.find("\n", pos)
            end = len(text) if end < 0 else end
            line = text[pos:end]
            if (line.lstrip("\t") if strip_tabs else line) == delimiter:
                pos = end
                break
            if not literal and re.search(r"[$`]", line):
                return None
            pos = end + 1
        else:
            return None
    return pos + 1


def _command_positions(text: str, taint: _Taint, *, powershell: bool = False):
    """Candidate executable words, skipping literal strings but entering substitutions.

    This is one linear pass over the already charged input, including non-git commands.
    Substitution nesting is bounded by the shell expansion depth. Word parsing
    revisits at most that many enclosing words and shares the workflow budget.
    """
    pos = 0
    quote = ""
    outer_quotes: list[tuple[str, bool, int, str, bool, list[bool], int]] = []
    command_start = True
    wrapped = ""
    wrapper_value = False
    resume_at = -1
    in_test = False
    heredocs: list[tuple[str, bool, bool]] = []
    case_patterns: list[bool] = []
    executable_end = -1
    while pos < len(text):
        if pos == resume_at:
            command_start = True
            resume_at = -1
        char = text[pos]
        if char == "`" and quote != "'" and not powershell:
            if pos < executable_end:
                try:
                    pos = _backtick_end(text, pos, taint)
                except _Unparsable:
                    yield -1
                    return
                continue
            if command_start:
                try:
                    word = _shell_word(text, pos, taint=taint, powershell=powershell)
                except _Unparsable:
                    word = None
                if word is not None:
                    yield pos
                    pos = word[1]
                    command_start = False
                    continue
            # Backticks outside the executable still refuse the script: their
            # nested escape rules cannot establish Git arguments or output writes.
            yield -1
            return
        if quote:
            if (char == "\\" or (char == "`" and powershell)) and quote != "'":
                pos += 2
                continue
            if text.startswith("${{", pos):
                close = text.find("}}", pos + 3)
                pos = len(text) if close < 0 else close + 2
                continue
            if quote == '"' and text.startswith("$(", pos):
                if len(outer_quotes) >= _MAX_SHELL_DEPTH:
                    taint.charge(max(1, taint.budget + 1 - taint.visits))
                    yield -1
                    return
                outer_quotes.append((quote, in_test, resume_at, wrapped, wrapper_value, case_patterns, executable_end))
                quote = ""
                command_start = True
                in_test = False
                resume_at, wrapped, wrapper_value = -1, "", False
                case_patterns = []
                executable_end = -1
                pos += 2
                continue
            if char == quote:
                quote = ""
            pos += 1
            continue
        if char in " \t":
            pos += 1
            continue
        if text[pos:pos + 2] == ("`\n" if powershell else "\\\n"):
            pos += 2
            continue
        if char == "#" and (pos == 0 or text[pos - 1].isspace() or text[pos - 1] in ";&|("):
            end = text.find("\n", pos)
            pos = len(text) if end < 0 else end
            continue
        if char.isdigit() and (command_start or (pos > 0 and text[pos - 1].isspace())):
            descriptor = _SHELL_DESCRIPTOR.match(text, pos)
            if descriptor:
                pos = descriptor.end()
                continue
        if not powershell and text.startswith("<<<", pos):
            pos += 3
            continue
        if not powershell and text.startswith("<<", pos) and not text.startswith("<<<", pos):
            start = pos + 2
            strip_tabs = text.startswith("-", start)
            start += strip_tabs
            try:
                word = _shell_word(text, start, taint=taint, powershell=powershell)
            except _Unparsable:
                yield -1
                return
            if word is None or not re.fullmatch(r"[\w-]+", word[0]):
                yield -1
                return
            delimiter, end = word
            heredocs.append((delimiter, strip_tabs, any(char in text[start:end] for char in "'\"\\")))
            pos = end
            continue
        if char in "<>":
            redirect = _SHELL_REDIRECT.match(text, pos)
            assert redirect is not None
            try:
                word = _shell_word(text, redirect.end(), taint=taint, powershell=powershell)
            except _Unparsable:
                yield -1
                return
            if word is None:
                yield -1
                return
            if command_start:
                resume_at = word[1]
                command_start = False
            pos = redirect.end()
            continue
        if char == "\n" and heredocs:
            end = _heredoc_end(text, pos, heredocs)
            if end is None:
                yield -1
                return
            heredocs.clear()
            command_start = True
            pos = end
            continue
        if command_start:
            keyword = re.match(r"(?:case|esac)(?=[ \t\n;]|$)", text[pos:pos + 5])
            if keyword:
                if keyword.group(0) == "case":
                    case_patterns.append(True)
                elif case_patterns:
                    case_patterns.pop()
                pos += keyword.end()
                command_start = False
                continue
            if case_patterns and case_patterns[-1]:
                command_start = False
        if command_start:
            word = None
            binding = _FOREACH_BINDING.match(text, pos)
            if binding:
                pos = binding.end()
                command_start = False
                continue
            if text.startswith("[[", pos):
                in_test = True
                command_start = False
                pos += 2
                continue
            prefix = _COMMAND_PREFIX.match(text, pos)
            if prefix and not wrapper_value:
                name = prefix.group(0).split()[0]
                if name in ("sudo", "env", "command", "exec", "call", "time"):
                    wrapped = name
                pos = prefix.end()
                continue
            wrapper_option = False
            env_assignment = False
            if not wrapper_value and char not in ";&|\n(){}":
                try:
                    word = _shell_word(text, pos, taint=taint, powershell=powershell)
                except _Unparsable:
                    yield -1
                    return
                if word is not None:
                    token, end = word
                    literal = _literal_executable(text[pos:end], powershell=powershell)
                    if re.match(r"[A-Za-z]:[/\\]|\\\\", token):
                        literal = token
                    base = literal.lower().replace("\\", "/").rsplit("/", 1)[-1].removesuffix(".exe")
                    if base in {"sudo", "env", "command", "exec", "time", "call", "builtin"} and not _dynamic_executable(
                            text[pos:end], powershell=powershell):
                        wrapped = base
                        pos = end
                        continue
                    wrapper_option = bool(wrapped and literal.startswith("-"))
                    env_assignment = wrapped in {"env", "sudo"} and re.match(r"[A-Za-z_]\w*=", literal) is not None
            assignment = _COMMAND_ASSIGNMENT.match(text, pos)
            if assignment or env_assignment or wrapper_value or wrapper_option:
                try:
                    word = _shell_word(text, pos, taint=taint, powershell=powershell)
                except _Unparsable:
                    yield -1
                    return
                if word is None:
                    yield -1
                    return
                _, resume_at = word
                token = _literal_executable(text[pos:resume_at], powershell=powershell)
                if (wrapped in {"env", "sudo"} and (assignment or env_assignment)
                        and _dynamic_executable(text[pos:resume_at], powershell=powershell, unquoted_only=True)):
                    # These are ordinary argv words to env/sudo: unlike a shell
                    # assignment prefix, an unquoted value can split out a command.
                    yield pos
                if wrapper_value:
                    wrapper_value = False
                    if _dynamic_executable(text[pos:resume_at], powershell=powershell):
                        yield pos
                elif not assignment and not env_assignment:
                    value_options = {
                        "sudo": {"-u", "-g", "-h", "-p", "-C", "-T", "-R", "-D", "--user", "--group"},
                        "env": {"-u", "-C", "--unset", "--chdir"},
                        "exec": {"-a"},
                    }
                    flag_options = {
                        "sudo": {"--", "-E", "-H", "-n", "-k", "-S", "--preserve-env"},
                        "env": {"--", "-i", "-0", "--ignore-environment", "--null"},
                        "command": {"--", "-p", "-v", "-V"},
                        "exec": {"--", "-c", "-l"},
                        "time": {"--", "-p"},
                    }
                    if token in value_options.get(wrapped, set()):
                        wrapper_value = True
                    elif wrapped == "command" and token in {"-v", "-V"}:
                        resume_at, wrapped = -1, ""
                    elif token not in flag_options.get(wrapped, set()):
                        # In particular env -S/--split-string reinterprets its
                        # operand as a command string, not as an ordinary argument.
                        yield -1
                        return
                command_start = False
            elif (not case_patterns or not case_patterns[-1]) and char not in ";&|\n()}" and not (
                    char == "{" and text[pos + 1:pos + 2].isspace()):
                # Every command word is a candidate, including concatenated
                # quotes, escapes, and expansion output used as the executable.
                if word is None:
                    try:
                        word = _shell_word(text, pos, taint=taint, powershell=powershell)
                    except _Unparsable:
                        yield -1
                        return
                yield pos
                executable_end = word[1] if word is not None else -1
                command_start = False
                wrapped = ""
        if (char == "\\" or (char == "`" and powershell)) and quote != "'":
            pos += 2
            continue
        if text.startswith("${{", pos):
            close = text.find("}}", pos + 3)
            pos = len(text) if close < 0 else close + 2
            continue
        if text.startswith("$(", pos):
            if len(outer_quotes) >= _MAX_SHELL_DEPTH:
                taint.charge(max(1, taint.budget + 1 - taint.visits))
                yield -1
                return
            outer_quotes.append(("", in_test, resume_at, wrapped, wrapper_value, case_patterns, executable_end))
            command_start = True
            in_test = False
            resume_at, wrapped, wrapper_value = -1, "", False
            case_patterns = []
            executable_end = -1
            pos += 2
            continue
        if char in "'\"":
            quote = char
        elif in_test and text.startswith("]]", pos):
            in_test = False
            pos += 2
            continue
        elif char in ";&|\n" and not in_test:
            if wrapped or wrapper_value:
                yield -1
                return
            if case_patterns and (text.startswith(";;", pos) or text.startswith(";&", pos)):
                case_patterns[-1] = True
            command_start = True
            wrapped = ""
        elif char == "(" and not in_test and not (case_patterns and case_patterns[-1]):
            before = pos - 1
            while before >= 0 and text[before] in " \t":
                before -= 1
            if powershell and before >= 0 and text[before] == "&":
                yield -1
                return
            outer_quotes.append(("", in_test, resume_at, wrapped, wrapper_value, case_patterns, executable_end))
            command_start = True
            resume_at, wrapped, wrapper_value = -1, "", False
            case_patterns = []
            executable_end = -1
        elif char == "{" and not in_test and text[pos + 1:pos + 2].isspace():
            command_start = True
        elif char == ")" and case_patterns and case_patterns[-1]:
            case_patterns[-1] = False
            command_start = True
        elif char == ")" and outer_quotes:
            quote, in_test, resume_at, wrapped, wrapper_value, case_patterns, executable_end = outer_quotes.pop()
            command_start = False
        elif char == ")" and not in_test:
            # A case pattern ends here; the following word is its command.
            command_start = True
            wrapped = ""
        pos += 1
    if wrapped or wrapper_value or heredocs:
        yield -1


def _git_commands(script: str, taint: _Taint | None = None, *,
                  shell: str | None = None) -> tuple[tuple[int, str, str, str], ...]:
    """(position, tool, subcommand, arguments), in order; opaque calls retain their executable too."""
    if taint is None:
        taint = _Taint({})
    refused = ((0, "git", UNPARSED_GIT, ""),)
    if taint.exceeded:
        return refused
    if len(script) > 256 * taint.budget:
        taint.charge(taint.budget + 1)
        return refused
    powershell = shell == "pwsh"
    key = (script, shell)
    cached = taint.git_memo.get(key)
    if cached is not None:
        return cached
    # At most 256 input characters per budget unit, and one unit per candidate command.
    # Charge BEFORE normalization, slicing or allocating results. Overlapping nested
    # command scans and executable words also spend this budget, and substitution
    # depth is bounded. Memo storage is bounded by the charged input and scans.
    if not taint.charge(max(1, (len(script) + 255) // 256)):
        return refused
    joined = script.replace("\r\n", "\n")
    # Calls to a shell alias/function are opaque too. The input cap bounds this
    # single scan and the set; every invocation still spends the shared budget.
    opaque_names: set[str] = set()
    for match in re.finditer(
        r"(?m)^[ \t]*(?:alias[ \t]+([A-Za-z_]\w*)=|(?:function[ \t]+)?([A-Za-z_]\w*)[ \t]*\(\)[ \t]*\{"
            r"|function[ \t]+([A-Za-z_]\w*)[ \t]*\{)", joined):
        if not taint.charge():
            return refused
        opaque_names.add(next(value for value in match.groups() if value))
    found: list[tuple[int, str, str, str]] = []
    for start in _command_positions(joined, taint, powershell=powershell):
        if start < 0:
            found.append((0, "git", UNPARSED_GIT, ""))
            break
        try:
            word = _shell_word(joined, start, taint=taint, powershell=powershell)
        except _Unparsable:
            if not taint.exceeded:
                taint.charge()
            found.append((start, "git", UNPARSED_GIT, ""))
            break
        if word is None:
            continue
        name, end = word
        before = start - 1
        while before >= 0 and joined[before] in " \t":
            before -= 1
        ps_call = before >= 0 and joined[before] in "&."
        literal = _literal_executable(joined[start:end], powershell=powershell)
        executable = _GIT_EXECUTABLE.fullmatch(literal)
        if executable is None and re.match(r"[A-Za-z]:[/\\]|\\\\", name):
            # Preserve the cross-shell recognition of literal Windows paths.
            executable = _GIT_EXECUTABLE.fullmatch(name)
        dynamic = (_dynamic_executable(joined[start:end], powershell=powershell)
                   or (not powershell and name[-1:] in {"@", "+", "!"} and joined[end:end + 1] == "("))
        if dynamic:
            executable = None
        inline_shell = False
        explicit_inline = False
        if executable is None and not dynamic:
            # Inline evaluation and command strings are opaque. External helpers
            # remain outside this check unless their arguments contain git text.
            try:
                base = literal.lower().replace("\\", "/").rsplit("/", 1)[-1].removesuffix(".exe")
                if base not in opaque_names and base not in {
                        "eval", "bash", "sh", "zsh", "ksh", "pwsh", "powershell", "cmd", "xargs", "alias"}:
                    continue
                if base == "xargs" and not _xargs_opaque(joined, end, taint, powershell=powershell):
                    continue
                option = _shell_word(joined, end, taint=taint, powershell=powershell)
                explicit_inline = base in opaque_names or base in {"eval", "xargs", "alias"}
                if option is not None and option[0].startswith(("-", "/") if base == "cmd" else ("-",)):
                    explicit_inline = True
                    if option[0].lower() in {"-c", "-command", "-encodedcommand", "/c", "/k"} and _shell_word(
                            joined, option[1], taint=taint, powershell=powershell) is None:
                        raise _Unparsable
            except _Unparsable:
                if not taint.exceeded:
                    taint.charge()
                found.append((start, "git", UNPARSED_GIT, ""))
                break
            dynamic = True
            inline_shell = True
        # PowerShell comparisons and redirects contain values, not executable names.
        ps_value = powershell or (shell is None and (name.startswith("$env:") or re.match(r"\$\w+\.", name)))
        if powershell and not ps_call and ((name.startswith("$") and joined[end:end + 1] == "(")
                                          or (name.startswith("[") and "]::" in name)):
            continue
        if executable is None and (not dynamic or (ps_value and not ps_call and _VARIABLE_EXPRESSION.match(joined, end))):
            continue
        command_end = _simple_command_end(joined, end, taint)
        if command_end is None:
            found.append((start, "git", UNPARSED_GIT, ""))
            break
        if inline_shell and not explicit_inline and _GIT_LITERAL.search(joined, end, command_end) is None:
            continue
        if executable is None and not joined[end:command_end].strip() and not ps_call and (
                powershell or name.startswith("$env:")):
            continue
        if not taint.charge():
            found.append((start, "git", UNPARSED_GIT, ""))
            break
        command = joined[start:command_end]
        offset = end - start
        tool = executable.group(1).lower() if executable is not None else "dynamic"
        if tool == "git":
            sub, offset = _git_invocation(command, offset, powershell=powershell)
        elif tool == "gh":
            gh = re.match(r"[ \t]+(pr[ \t]+checkout|repo[ \t]+clone)(?![\w-])", command[offset:])
            sub = re.sub(r"[ \t]+", " ", gh.group(1)) if gh else None
            offset += gh.end() if gh else 0
        else:
            sub = UNPARSED_GIT
        if sub is not None:
            args = command if tool == "dynamic" else command[offset:]
            if tool != "dynamic":
                args = args.replace("`\n" if powershell else "\\\n", "")
            if "$(" in args and tool != "dynamic":
                sub = UNPARSED_GIT
            found.append((start, tool, sub, args))
    result = tuple(found)
    taint.git_memo[key] = result
    taint.git_bodies[key] = _script_body(joined).strip().removesuffix("\nexit $LASTEXITCODE")
    return result


def _shell_assignments(script: str, name: str) -> list[str] | None:
    """Right-hand sides assigned to a shell variable, or None when it may be bound another way."""
    body = _script_body(script)
    escaped = re.escape(name)
    if re.search(r"(?<![\w$])(?:read|eval|unset|declare|typeset|local|for|mapfile|readarray)\b[^\n]*?(?<![\w$])\$?" + escaped + r"\b", body, re.I):
        return None
    values = re.findall(r"(?m)^[ \t]*(?:export[ \t]+|readonly[ \t]+)?" + escaped + r"[ \t]*\+?=[ \t]*(.*)$", body)
    values += re.findall(r"(?mi)^[ \t]*\$" + escaped + r"[ \t]*\+?=[ \t]*(.*)$", body)
    return values or None


def _shell_variable_items(taint: _Taint, name: str, script: str, job_id: str, step: dict[str, Any],
                          depth: int) -> tuple[tuple[_RefItem, ...], frozenset[str]]:
    """Items and unprovable atoms of one shell variable, resolved once per (step, name, depth).

    Every expansion is charged to the taint work budget and equal items are merged, so a chain of
    repeated assignments cannot fan out; a spent budget is an unprovable atom, not a silent stop.
    """
    key = (str(job_id).lower(), id(step), name, depth)
    cached = taint.shell_memo.get(key)
    if cached is not None:
        return cached
    # Each uncached binding search scans this script, including missing bindings.
    # Charge before searching so opaque executable words cannot hide that work.
    units = 1 + (len(script) + 255) // 256
    if not taint.charge(min(units, max(1, taint.budget + 1 - taint.visits))):
        return (), frozenset({BUDGET_ATOM})
    items: dict[_RefItem, None] = {}
    hard: set[str] = set()
    simple = re.fullmatch(r"[A-Za-z_]\w*", name) is not None
    if depth >= _MAX_SHELL_DEPTH:
        taint.charge(max(1, taint.budget + 1 - taint.visits))
        hard.add(BUDGET_ATOM)
    assigned = _shell_assignments(script, name) if simple and depth < _MAX_SHELL_DEPTH else None
    if not assigned:
        hard.add(f"unresolved shell variable {name}")
    elif not taint.charge(1 + len(assigned)):
        hard.add(BUDGET_ATOM)
    else:
        for value in assigned:
            nested, nested_hard = _argument_items(taint, value, script, job_id, step, depth + 1)
            items.update(dict.fromkeys(nested))
            hard |= nested_hard
            if taint.exceeded:
                hard.add(BUDGET_ATOM)
                break
    result = (tuple(items), frozenset(hard))
    taint.shell_memo[key] = result
    return result


def _argument_items(taint: _Taint, text: str, script: str, job_id: str, step: dict[str, Any],
                    depth: int = 0) -> tuple[list[_RefItem], set[str]]:
    """Values flowing into a command's arguments, and atoms that no guard can ever credit."""
    items: dict[_RefItem, None] = {}
    hard: set[str] = set()
    for match in EXPRESSION.finditer(text):
        items[_RefItem(_simple_value(match.group(0)), frozenset(taint.atoms(match.group(0), job_id, step)),
                       match.group(0))] = None
    rest = EXPRESSION.sub("", text)
    if "$(" in rest or "`" in rest:
        hard.add("unresolved command substitution in a git command")
    step_env = step.get("env") if isinstance(step.get("env"), dict) else {}
    # Percent pairs are literal refs in known Bash/PowerShell scripts. Unknown
    # shells stay conservative; explicit inline cmd text is opaque. Scan once.
    percent_literals = ("%" in rest
                        and _effective_shell(step, _lookup(taint.jobs, job_id) or {}, taint.document) in ("bash", "pwsh")
                        and re.search(r"\bcmd(?:\.exe)?[ \t]+/[ck]\b", text, re.I) is None)
    for variable in _SHELL_VARIABLE.finditer(rest):
        if taint.exceeded:
            hard.add(BUDGET_ATOM)
            break
        if variable.group("cmd") and percent_literals:
            continue
        name = variable.group("ps") or variable.group("brace") or variable.group("plain") or variable.group("cmd")
        upper = name.upper()
        if upper in _KNOWN_RUNNER_REFERENCES:
            items[_RefItem(None, frozenset(taint.reference_atoms(_KNOWN_RUNNER_REFERENCES[upper], job_id, step)),
                           None)] = None
            continue
        bound = any(str(key).lower() == name.lower()
                    for scope in (step_env, (_lookup(taint.jobs, job_id) or {}).get("env"), taint.document.get("env"))
                    if isinstance(scope, dict) for key in scope)
        if bound:
            expression = _simple_value(_lookup(step_env, name)) if isinstance(_lookup(step_env, name), str) else None
            items[_RefItem(expression, frozenset(taint.reference_atoms(f"env.{name}", job_id, step)),
                           "${{ env." + name + " }}")] = None
            continue
        if upper.startswith(("GITHUB_", "RUNNER_")):
            continue
        if variable.group("ps") or variable.group("cmd"):
            hard.add(f"unresolved environment variable {name}")
            continue
        nested, nested_hard = _shell_variable_items(taint, name, script, job_id, step, depth)
        items.update(dict.fromkeys(nested))
        hard |= nested_hard
    return list(items), hard


def _dynamic_source_atoms(atoms: set[str] | frozenset[str]) -> set[str]:
    """Opacity alone is not taint for a dynamic call; budget refusal still fails closed."""
    return {atom for atom in atoms if atom == BUDGET_ATOM or CONTEXT_REF_SOURCE.fullmatch(atom)
            or any(pattern.fullmatch(atom) for pattern in SOURCE_PATTERNS)}


def _setup_python_command(command: str, body: str, step: dict[str, Any],
                          steps: list[dict[str, Any]], index: int, taint: _Taint) -> bool:
    """Prove a single invocation uses setup-python's executable, without shell rebinding.

    This exemption is deliberately limited to one command with a direct expression or
    a step-local environment binding; scripts containing other commands remain unparsed.
    """
    if body not in (command.strip(), "& " + command.strip()):
        return False
    try:
        word = _shell_word(command, 0)
    except _Unparsable:
        return False
    if word is None:
        return False
    name, _ = word
    variable = _SHELL_VARIABLE.fullmatch(name)
    if variable:
        name = variable.group("ps") or variable.group("brace") or variable.group("plain") or variable.group("cmd")
        env = step.get("env")
        if not isinstance(env, dict):
            return False
        if not taint.charge(len(env)):
            return False
        bindings = [value for key, value in env.items() if str(key).lower() == name.lower()]
        if len(bindings) != 1:
            return False
        name = bindings[0]
    expression = _simple_value(name) if isinstance(name, str) else None
    source = re.fullmatch(r"steps\.([\w-]+)\.outputs\.python-path", expression or "", re.I)
    if source is None:
        return False
    if not taint.charge(index):
        return False
    producers = [item for item in itertools.islice(steps, index)
                 if str(item.get("id", "")).lower() == source.group(1).lower()]
    return len(producers) == 1 and _action_name(producers[0]) == "actions/setup-python"


def _ref_name(value: str) -> str:
    """Canonical spelling for Git's short and fully qualified ref arguments."""
    value = re.split(r"[~^:@{]", value.lstrip("+"), maxsplit=1)[0]
    for prefix in ("refs/heads/", "refs/tags/", "refs/remotes/", "remotes/"):
        if value.startswith(prefix):
            return value[len(prefix):]
    return value


def _ref_words(text: str, taint: _Taint, *, partial: bool = False,
               powershell: bool = False) -> list[str] | None:
    """Bounded words; partial scans retain known words around opaque shell syntax."""
    if not taint.charge(1 + (len(text) + 255) // 256):
        return None
    words: list[str] = []
    pos = 0
    try:
        while pos < len(text):
            word = _shell_word(text, pos, powershell=powershell)
            if word is None:
                if partial:
                    pos += 1
                    continue
                return words if not text[pos:].strip() else None
            value, pos = word
            if not taint.charge():
                return None
            words.append(value)
    except _Unparsable:
        return words if partial else None
    return words


class _LocalRefs:
    """Job-local, monotone ref provenance, bounded by the shared workflow budget.

    Conditional commands can leave old refs in place, so overwrites never clear
    taint. Dependencies also preserve symbolic refs when their target moves later.
    """

    def __init__(self, taint: _Taint) -> None:
        self.taint = taint
        self.atoms: dict[str, set[str]] = {}
        self.sources: dict[str, set[str]] = {}
        self.prefixes: dict[str, set[str]] = {}
        self.unknown: set[str] = set()

    def remember(self, destination: str, sources: list[str], atoms: set[str]) -> None:
        if not self.taint.charge(1 + len(sources) + len(atoms)):
            self.unknown.add(BUDGET_ATOM)
            return
        if not destination or re.search(r"[$%`*]", destination):
            self.unknown |= atoms or {"unresolved local ref destination"}
            return
        name = _ref_name(destination)
        self.atoms.setdefault(name, set()).update(atoms)
        self.sources.setdefault(name, set()).update(_ref_name(value) for value in sources if _ref_name(value) != name)

    def resolve(self, value: str) -> set[str]:
        if not self.taint.charge(len(self.unknown)):
            return {BUDGET_ATOM}
        result = set(self.unknown)
        pending = [_ref_name(value)]
        seen: set[str] = set()
        while pending:
            name = pending.pop()
            if name in seen:
                continue
            if not self.taint.charge(1 + len(name) + len(self.atoms.get(name, set()))):
                return result | {BUDGET_ATOM}
            seen.add(name)
            result |= self.atoms.get(name, set())
            for prefix, atoms in self.prefixes.items():
                if not self.taint.charge(max(1, (min(len(name), len(prefix)) + 255) // 256)):
                    return result | {BUDGET_ATOM}
                if name.startswith(prefix):
                    if not self.taint.charge(len(atoms)):
                        return result | {BUDGET_ATOM}
                    result |= atoms
            dependencies = self.sources.get(name, set())
            if not self.taint.charge(len(dependencies)):
                return result | {BUDGET_ATOM}
            pending.extend(sorted(dependencies - seen))
        return result

    def opaque_atoms(self) -> set[str]:
        """An inline shell can consume any of the refs whose spelling it hides."""
        result: set[str] = set()
        for atoms in itertools.chain((self.unknown,), self.atoms.values(), self.prefixes.values()):
            if not self.taint.charge(1 + len(atoms)):
                return {BUDGET_ATOM}
            result |= atoms
        return result

    def dynamic_atoms(self, text: str, script: str, job: dict[str, Any], step: dict[str, Any],
                      document: dict[str, Any], depth: int = 0) -> set[str]:
        """Only refs named by the call taint it, including aliases and inline shell strings.

        Each word/expansion spends the shared budget; inline strings use the same
        four-level bound as shell expansion. Unresolved words alone are not taint.
        """
        result: set[str] = set()
        words = _ref_words(text, self.taint, partial=True,
                           powershell=_effective_shell(step, job, document) == "pwsh")
        if words is None:
            return {BUDGET_ATOM} if self.taint.exceeded else result
        if _effective_shell(step, job, document) != "pwsh":
            cursor = 0
            while cursor < len(text):
                start = text.find("`", cursor)
                if start < 0:
                    break
                try:
                    cursor = _backtick_end(text, start, self.taint)
                except _Unparsable:
                    return result | ({BUDGET_ATOM} if self.taint.exceeded else set())
                if depth >= _MAX_SHELL_DEPTH:
                    self.taint.charge(max(1, self.taint.budget + 1 - self.taint.visits))
                    return result | {BUDGET_ATOM}
                result |= self.dynamic_atoms(text[start + 1:cursor - 1], script, job, step, document, depth + 1)
                if self.taint.exceeded:
                    return result | {BUDGET_ATOM}
        for word in words:
            expanded = self.expand(word, script, job, step, document)
            for value in expanded or [word]:
                result |= _dynamic_source_atoms(self.resolve(value))
                nested = value
                if value.startswith("$(") and value.endswith(")"):
                    nested = value[2:-1]
                elif value.startswith("`") and value.endswith("`"):
                    nested = value[1:-1]
                if nested != text and any(char.isspace() for char in nested):
                    if depth >= _MAX_SHELL_DEPTH:
                        self.taint.charge(max(1, self.taint.budget + 1 - self.taint.visits))
                        return result | {BUDGET_ATOM}
                    result |= self.dynamic_atoms(nested, script, job, step, document, depth + 1)
                if self.taint.exceeded:
                    return result | {BUDGET_ATOM}
        return result

    def expand(self, text: str, script: str, job: dict[str, Any], step: dict[str, Any],
               document: dict[str, Any], depth: int = 0,
               memo: dict[tuple[str, int], list[str] | None] | None = None) -> list[str] | None:
        """Resolve literal shell/env aliases too: a literal remote ref still has provenance."""
        if memo is None:
            memo = {}
        key = (text, depth)
        if key in memo:
            return memo[key]
        if depth > _MAX_SHELL_DEPTH:
            self.taint.charge(max(1, self.taint.budget + 1 - self.taint.visits))
            return None
        words = _ref_words(text, self.taint, powershell=_effective_shell(step, job, document) == "pwsh")
        if words is None:
            return None
        values: list[str] = []
        for word in words:
            if not self.taint.charge():
                return None
            literal = re.fullmatch(r"\$\{\{\s*'((?:[^']|'')*)'\s*\}\}", word)
            if literal:
                values.append(literal.group(1).replace("''", "'"))
                continue
            expression = _simple_value(word)
            if expression and expression.lower().startswith("env."):
                word = "$" + expression[4:]
            if "\\" in word:
                # Escaped spellings and Windows paths are not provable ref names.
                return None
            percent_literals = _effective_shell(step, job, document) in {"bash", "pwsh"}
            matches = [match for match in _SHELL_VARIABLE.finditer(word)
                       if not (match.group("cmd") and percent_literals)
                       and not (match.group("plain") or match.group("brace") or match.group("ps") or "").upper().startswith(("GITHUB_", "RUNNER_"))]
            variable = matches[0] if len(matches) == 1 and matches[0].span() == (0, len(word)) else None
            if variable is None and matches:
                # Interpolation can construct a tainted literal ref from clean
                # fragments. Bound every expanded byte before concatenating it.
                expanded_words = [word]
                for match in reversed(matches):
                    replacements = self.expand(match.group(0), script, job, step, document, depth + 1, memo)
                    if replacements is None or replacements == [match.group(0)]:
                        return None
                    combined: list[str] = []
                    for current in expanded_words:
                        for replacement in replacements:
                            size = len(current) - len(match.group(0)) + len(replacement)
                            if not self.taint.charge(1 + (size + 255) // 256):
                                return None
                            combined.append(current[:match.start()] + replacement + current[match.end():])
                    expanded_words = list(dict.fromkeys(combined))
                values.extend(expanded_words)
                continue
            if variable:
                name = variable.group("ps") or variable.group("brace") or variable.group("plain") or variable.group("cmd")
                if variable.group("brace") and word != "${" + name + "}":
                    return None
                bindings = None
                for owner in (step, job, document):
                    env = owner.get("env")
                    if isinstance(env, dict):
                        if not self.taint.charge(len(env)):
                            return None
                        if any(str(key).lower() == name.lower() for key in env):
                            value = _lookup(env, name)
                            if not isinstance(value, str):
                                return None
                            bindings = [value]
                            break
                if bindings is None:
                    if not self.taint.charge(max(1, (len(script) + 255) // 256)):
                        return None
                    bindings = _shell_assignments(script, name)
                if bindings:
                    unique_bindings = tuple(dict.fromkeys(bindings))
                    if len(unique_bindings) != 1:
                        return None
                    for binding in unique_bindings:
                        expanded = self.expand(binding, script, job, step, document, depth + 1, memo)
                        if expanded is None or len(expanded) != 1:
                            return None
                        if not self.taint.charge(len(expanded)):
                            return None
                        values.extend(expanded)
                    continue
                return None
            values.append(word)
        memo[key] = values
        return values

    def fetch(self, words: list[str], atoms: set[str]) -> None:
        """An implicit fetch can populate any branch in a remote's configured refspec."""
        positional: list[str] = []
        skip = False
        for word in words:
            if skip:
                skip = False
            elif word in {"--depth", "--deepen", "--shallow-since", "--shallow-exclude", "--filter",
                          "--upload-pack", "--server-option", "--negotiation-tip", "--refmap", "-j", "--jobs"}:
                skip = True
            elif not word.startswith("-"):
                positional.append(word)
        if skip or not positional or any(word in {"--all", "--multiple", "--tags", "-t"} for word in words) or any(
                word.startswith("--refmap") for word in words):
            self.unknown |= atoms | {"unresolved implicit git fetch"}
            return
        remote, *refspecs = positional
        if not refspecs and not re.fullmatch(r"[\w.-]+", remote):
            self.unknown |= atoms | {"unresolved git fetch remote"}
            return
        if not refspecs:
            fetched = atoms | {f"unresolved fetched refs from {remote}"}
            if not self.taint.charge(1 + len(fetched)):
                self.unknown.add(BUDGET_ATOM)
                return
            self.prefixes.setdefault(_ref_name(remote) + "/", set()).update(fetched)
            self.remember("FETCH_HEAD", [], fetched)
        for spec in refspecs:
            if not self.taint.charge(1 + len(atoms)):
                return
            source, separator, destination = spec.lstrip("+").partition(":")
            trusted = re.fullmatch(r"(?:refs/heads/)?(?:main|devel)|[0-9a-fA-F]{40}", source)
            selected = set(atoms)
            if not trusted and not selected:
                selected.add(f"unresolved fetched ref {source}")
            self.remember("FETCH_HEAD", [], selected)
            target = destination if separator else remote + "/" + source.removeprefix("refs/heads/")
            if "*" in target:
                if not self.taint.charge(1 + len(selected)):
                    self.unknown.add(BUDGET_ATOM)
                    return
                self.prefixes.setdefault(_ref_name(target).split("*", 1)[0], set()).update(selected)
            else:
                self.remember(target, [], selected)

    def write(self, sub: str, words: list[str], atoms: set[str]) -> None:
        """Record all modeled ref writers; unknown writing modes invalidate local refs."""
        if not self.taint.charge(1 + len(words) + len(atoms)):
            self.unknown.add(BUDGET_ATOM)
            return
        if sub in {"fetch", "pull"}:
            self.fetch(words, atoms)
            return
        if sub == "clone":
            # Clone populates an entire new ref namespace. Unless its selected
            # revision is protected or immutable, no subsequent ref is proven.
            selected = ""
            selection = ""
            skip = False
            opaque = False
            operands = 0
            for index, word in enumerate(words):
                if skip:
                    skip = False
                    continue
                if word == "--":
                    break
                if word in {"-b", "--branch", "--revision"}:
                    selection = "revision" if word == "--revision" else "branch"
                    selected = words[index + 1] if index + 1 < len(words) else ""
                    skip = True
                elif word.startswith(("--branch=", "--revision=")):
                    selection = "revision" if word.startswith("--revision=") else "branch"
                    selected = word.partition("=")[2]
                elif word.startswith("-b") and len(word) > 2:
                    selection = "branch"
                    selected = word[2:]
                elif word in {"--template", "--reference", "--reference-if-able", "--upload-pack", "-u",
                              "--depth", "--shallow-since", "--shallow-exclude", "--filter", "-j", "--jobs",
                              "--separate-git-dir", "--bundle-uri"}:
                    skip = True
                elif word.startswith("-") and word not in {
                        "-q", "--quiet", "-v", "--verbose", "-n", "--no-checkout", "--bare", "--mirror",
                        "-l", "--local", "-s", "--shared", "--no-hardlinks", "--single-branch", "--no-tags",
                        "--recurse-submodules", "--shallow-submodules", "--remote-submodules", "--sparse",
                        "--dissociate", "--also-filter-submodules"}:
                    opaque = True
                elif not word.startswith("-"):
                    operands += 1
            protected = selection == "branch" and selected in {"main", "devel"}
            immutable = selection == "revision" and re.fullmatch(r"[0-9a-fA-F]{40}", selected)
            if opaque or skip or not operands or not (protected or immutable):
                self.unknown |= atoms or {"unresolved git clone revision"}
            self.prefixes.setdefault("origin/", set()).add("unresolved cloned remote refs")
            return
        if sub == "config":
            if any(re.match(r"remote\..*\.fetch(?:=|$)", word, re.I) for word in words):
                self.unknown |= atoms | {"unresolved git fetch configuration"}
            return
        remote_words = [word for word in words if word not in {"-v", "--verbose"}]
        if ((sub == "remote" and (not remote_words or remote_words[0] in {"show", "get-url"}))
                or (sub == "notes" and (not words or words[0] in {"list", "show"}))):
            return
        if sub in {"remote", "notes", "reflog"} or "--stdin" in words:
            self.unknown |= atoms | {"unresolved git ref mutation"}
            return
        positional: list[str] = []
        destination = ""
        skip = False
        creates = False
        read_only = False
        for index, word in enumerate(words):
            if skip:
                skip = False
                continue
            if sub in {"checkout", "switch", "worktree"} and word in {
                    "-b", "-B", "-c", "-C", "--create", "--force-create", "--orphan"}:
                creates = True
                destination = words[index + 1] if index + 1 < len(words) else ""
                skip = True
            elif sub in {"checkout", "switch", "worktree"} and re.match(r"^-[bBcC].+", word):
                creates = True
                destination = word[2:]
            elif sub in {"checkout", "switch", "worktree"} and word.startswith(("--create=", "--force-create=", "--orphan=")):
                creates = True
                destination = word.partition("=")[2]
            elif word in {"-m", "--message", "-F", "--file", "-u", "--local-user", "--reason", "--trailer"} and sub != "branch":
                skip = True
            elif sub in {"branch", "tag"} and word in {
                    "--list", "--show-current", "--contains", "--no-contains", "--merged", "--no-merged",
                    "--points-at", "--edit-description", "-d", "-D", "--delete", "--verify"}:
                read_only = True
            elif not word.startswith("-"):
                positional.append(word)
        if read_only:
            return
        if sub in {"checkout", "switch", "worktree"}:
            if not creates:
                if sub == "worktree" and len(positional) >= 2 and positional[0] == "add" and "--detach" not in words:
                    self.remember(positional[1].replace("\\", "/").rstrip("/").rsplit("/", 1)[-1],
                                  positional[2:] or ["HEAD"], atoms)
                return
            sources = positional[2:] if sub == "worktree" else positional
        elif sub == "branch" and any(word in {"-m", "-M", "-c", "-C", "--move", "--copy"} for word in words):
            destination = positional[-1] if positional else ""
            sources = positional[:-1]
        else:
            if not positional and not words:
                return
            destination = positional[0] if positional else ""
            sources = positional[1:]
        self.remember(destination, sources or ["HEAD"], atoms)


def _git_run_findings(path: str, job_id: str, job: dict[str, Any], step: dict[str, Any], index: int,
                      steps: list[dict[str, Any]], reasons: list[str], taint: _Taint,
                      guards: list[tuple[int, set[str]]], label_ok: bool, document: dict[str, Any],
                      fetched: set[str], local_refs: _LocalRefs) -> list[Finding]:
    """Findings for a privileged run step that checks out an untrusted ref with Git commands."""
    script = step.get("run")
    if not isinstance(script, str):
        return []
    default_events = tuple(event for event in taint.default_events
                           if _may_run_on_event(job.get("if"), event) and _may_run_on_event(step.get("if"), event))
    results: list[Finding] = []
    shell = _effective_shell(step, job, document)
    for _, tool, sub, args in _git_commands(script, taint, shell=shell):
        if tool == "dynamic" and _setup_python_command(
                args, taint.git_bodies[(script, shell)], step, steps, index, taint):
            continue
        unparsed = sub == UNPARSED_GIT
        moves = unparsed or (re.fullmatch(_GIT_WORKTREE_COMMANDS, sub) if tool == "git" else True)
        writes_ref = tool == "git" and sub in _GIT_REF_COMMANDS
        if tool == "git" and sub == "config" and re.search(r"remote\.[^\s]+\.fetch\b", args, re.I) is None:
            continue
        if tool == "git" and not writes_ref and not moves:
            continue
        argument_text = args
        items, hard = _argument_items(taint, argument_text, script, job_id, step)
        if tool == "dynamic":
            # Include the executable itself. Unknown values and substitutions
            # still invalidate HEAD proofs, but only source taint makes a finding.
            items = [_RefItem(item.expression, frozenset(_dynamic_source_atoms(item.atoms)), item.head_sha_text)
                     for item in items]
            hard = _dynamic_source_atoms(hard)
        atoms: set[str] = set(hard)
        if tool == "dynamic":
            atoms |= local_refs.dynamic_atoms(argument_text, script, job, step, document)
        if unparsed and (tool != "dynamic" or atoms or any(item.atoms for item in items)):
            atoms.add("unparsable git command")
        if taint.exceeded:
            atoms.add(BUDGET_ATOM)
        proven: set[str] = {"github.sha", "github.event.pull_request.base.sha"}
        for item in items:
            found = set(item.atoms)
            if not default_events:
                found = {atom for atom in found if not CONTEXT_REF_SOURCE.fullmatch(atom)}
            if not found:
                continue
            if item.expression is not None and _guarded_expression(item.expression, step, index, steps, guards, job, document):
                proven.add(item.expression.lower())
                continue
            if (label_ok and item.head_sha_text is not None and all(atom.lower() == PULL_REQUEST_HEAD_SHA for atom in found)
                    and taint.exact_head_sha(item.head_sha_text, job_id, step)):
                if item.expression is not None:
                    proven.add(item.expression.lower())
                continue
            atoms |= found
        words: list[str] | None = []
        if tool == "git" and not unparsed:
            words = local_refs.expand(argument_text, script, job, step, document)
            if words is None:
                atoms.add(BUDGET_ATOM if taint.exceeded else "unresolved local ref arguments")
                moves = True
            else:
                for word in words:
                    atoms |= local_refs.resolve(word)
                    if EXPRESSION.search(word) and (_simple_value(word) or "").lower() not in proven:
                        atoms |= local_refs.opaque_atoms()
                    if re.search(r"\$(?:env:)?(?:\{GITHUB_(?:REF|REF_NAME)\}|GITHUB_(?:REF|REF_NAME)\b)", word):
                        atoms |= local_refs.opaque_atoms()
        command = f"{tool} {sub}{args if tool != 'dynamic' else ' ' + args}".strip()
        if tool == "git" and (writes_ref or sub in {"checkout", "switch", "worktree", "pull", "clone"}):
            if words is None:
                if taint.charge(len(atoms)):
                    local_refs.unknown |= atoms
                else:
                    local_refs.unknown.add(BUDGET_ATOM)
            else:
                local_refs.write(sub, words, atoms)
            if sub == "pull":
                atoms |= local_refs.resolve("FETCH_HEAD")
            elif sub == "clone":
                atoms |= local_refs.unknown
        if tool == "git" and moves and sub not in {"worktree", UNPARSED_GIT}:
            local_refs.remember("HEAD", words or [], atoms)
        if taint.exceeded:
            results.append(Finding(path, str(job_id), _step_label(step, index), "run", command,
                                   tuple(sorted(atoms | {BUDGET_ATOM})), tuple(reasons)))
            break
        if sub == "fetch" and tool == "git":
            fetched |= atoms
            continue
        if writes_ref and not moves:
            continue
        if tool != "dynamic":
            atoms |= fetched
        if atoms:
            results.append(Finding(path, str(job_id), _step_label(step, index), "run", command,
                                   tuple(sorted(atoms)), tuple(reasons)))
        if taint.exceeded:
            break
    return results


def _guarded_expression(expression: str, step: dict[str, Any], index: int, steps: list[dict[str, Any]],
                        guards: list[tuple[int, set[str]]], job: dict[str, Any], document: dict[str, Any]) -> bool:
    """True when a successful guard proved this exact complete value before `step` uses it."""
    if not _requires_success(step):
        return False
    if any(expression in received and _same_env_binding(
            expression, steps[position], step, steps[position + 1:index], job, document)
           for position, received in guards):
        return True
    # Across jobs, only workflow-global references have identical
    # scope. No symbol/atom overlap or output-alias equivalence.
    if expression.startswith(("inputs.", "github.event.")) or expression in {
            "github.head_ref", "github.sha", "github.ref", "github.ref_name"}:
        needs = job.get("needs")
        dependencies = needs if isinstance(needs, list) else [needs]
        if _requires_success(job):
            for dependency in dependencies:
                producer = _lookup(document["jobs"], str(dependency))
                if not isinstance(producer, dict):
                    continue
                for earlier in producer.get("steps") or []:
                    if isinstance(earlier, dict) and expression in (_guard_references(earlier, producer, document) or set()):
                        return True
    return False


def analyze(path: str, document: Any) -> Analysis:
    findings: list[Finding] = []
    examined = 0
    if not isinstance(document, dict) or not isinstance(document.get("jobs"), dict):
        return Analysis(findings, examined)
    taint = _Taint(document)
    events = pull_request_events(document)
    permissions_declared = "permissions" in document
    workflow_permissions = document.get("permissions")
    for job_id, job in document["jobs"].items():
        if not isinstance(job, dict) or not isinstance(job.get("steps"), list):
            continue
        reasons = privilege_reasons(job, workflow_permissions, permissions_declared)
        if not reasons:
            continue
        steps = [step if isinstance(step, dict) else {} for step in job["steps"]]
        label_ok = label_guard_holds(job.get("if"), events)
        fetched: set[str] = set()
        local_refs = _LocalRefs(taint)
        for index, step in enumerate(steps):
            if isinstance(step.get("run"), str):
                guards = [(position, received) for position, earlier in enumerate(steps[:index])
                          if (received := _guard_references(earlier, job, document))]
                findings.extend(_git_run_findings(path, str(job_id), job, step, index, steps, reasons, taint,
                                                  guards, label_ok, document, fetched, local_refs))
            if not _is_checkout(step):
                continue
            examined += 1
            with_block = step.get("with") if isinstance(step.get("with"), dict) else {}
            inputs: dict[str, Any] = {}
            ambiguous: set[str] = set()
            for name, value in with_block.items():
                name = str(name).lower()
                if name in inputs:
                    ambiguous.add(name)
                inputs[name] = value
            if ambiguous:
                findings.append(
                    Finding(path, str(job_id), _step_label(step, index), "with", ", ".join(sorted(ambiguous)),
                            ("ambiguous case-insensitive input names",), tuple(reasons))
                )
                continue
            guards = [(position, received) for position, earlier in enumerate(steps[:index])
                      if (received := _guard_references(earlier, job, document))]
            default_events = tuple(event for event in taint.default_events
                                   if _may_run_on_event(job.get("if"), event)
                                   and _may_run_on_event(step.get("if"), event))
            for field in ("ref", "repository"):
                value = inputs.get(field)
                text = "\n".join(_strings(value))
                # An omitted/empty ref never establishes the exact guarded SHA.
                empty_ref = not text.strip() or re.fullmatch(r"\$\{\{\s*''\s*\}\}", text.strip()) is not None
                if field == "ref" and empty_ref and default_events:
                    findings.append(
                        Finding(path, str(job_id), _step_label(step, index), field, "(default ref)",
                                ("pull request default ref",), tuple(reasons))
                    )
                unguarded: set[str] = set()
                expression = _simple_value(text)
                step_ok = expression is not None and _guarded_expression(expression, step, index, steps, guards, job, document)
                for reference in references(text):
                    atoms = taint.reference_atoms(reference, job_id, step)
                    if not default_events:
                        atoms = {atom for atom in atoms if not CONTEXT_REF_SOURCE.fullmatch(atom)}
                    if not atoms:
                        continue
                    # The label guard covers the immutable head SHA, named directly or reached
                    # through outputs that provably carry nothing else (never an unresolved value).
                    label_value_ok = (field == "ref" and expression is not None and label_ok
                                      and all(atom.lower() == PULL_REQUEST_HEAD_SHA for atom in atoms)
                                      and taint.exact_head_sha(text, job_id, step))
                    if step_ok or label_value_ok:
                        continue
                    unguarded.update(atoms)
                if unguarded:
                    findings.append(
                        Finding(path, str(job_id), _step_label(step, index), field, text.strip(),
                                tuple(sorted(unguarded)), tuple(reasons))
                    )
    if taint.exceeded:
        findings.append(
            Finding(path, "(workflow)", "(taint analysis)", "ref", "(analysis work budget)",
                    (BUDGET_ATOM,), ("the workflow exceeds the taint analysis work budget of "
                                     f"{taint.budget} steps, so it cannot be proven safe",))
        )
    return Analysis(findings, examined)


def check_text(text: str, path: str = "workflow.yml") -> Analysis:
    return analyze(path, load_yaml(text))


def workflow_files(root: Path) -> list[Path]:
    directory = root / ".github" / "workflows"
    return sorted(list(directory.glob("*.yml")) + list(directory.glob("*.yaml")))


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parents[2])
    parser.add_argument("workflows", nargs="*", type=Path, help="workflow files (default: .github/workflows/*.yml)")
    arguments = parser.parse_args(argv)
    root: Path = arguments.root
    files = [path if path.is_absolute() else Path.cwd() / path for path in arguments.workflows] or workflow_files(root)
    if not files:
        print("check_workflow_trusted_checkout: no workflow files found", file=sys.stderr)
        return 2
    findings: list[Finding] = []
    examined = 0
    for path in files:
        try:
            display = path.relative_to(root).as_posix()
        except ValueError:
            display = path.as_posix()
        try:
            result = check_text(path.read_text(encoding="utf-8"), display)
        except (OSError, UnicodeDecodeError, YamlError) as error:
            print(f"check_workflow_trusted_checkout: {display}: {error}", file=sys.stderr)
            return 2
        findings.extend(result.findings)
        examined += result.privileged_checkouts
    for finding in findings:
        print(finding.render())
    if findings:
        print(
            f"check_workflow_trusted_checkout: {len(findings)} unguarded privileged checkout(s)",
            file=sys.stderr,
        )
        return 1
    print(
        f"check_workflow_trusted_checkout: OK ({len(files)} workflows, "
        f"{examined} privileged checkout steps examined)"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
