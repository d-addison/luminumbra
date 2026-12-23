#!/usr/bin/env python3
"""Ratchet first-party names against the deterministic rules in docs/development/naming.md.

Existing violations live in tools/ci/naming_baseline.json. A finding that is not
in the baseline fails, and so does a baseline entry that no longer matches the
tree: a rename must shrink the baseline in the same change
(``check_naming.py --shrink-only`` rewrites it without ever adding entries).
"""

from __future__ import annotations

import argparse
from collections import Counter
import errno
import io
import json
import os
from pathlib import Path, PurePosixPath
import re
import stat
import subprocess
import sys
import tempfile
import tokenize


ROOT = Path(__file__).resolve().parents[2]
BASELINE = "tools/ci/naming_baseline.json"
MAX_INPUT = 10 * 1024 * 1024
ROOTS = ("src", "include", "test", "tools", "res", "cmake", "scripts", "config", "data", "worlds")
# Third-party code keeps its upstream names: vendored trees, the RmlUi GL3
# backend copied from upstream, and the Steamworks header shims whose file
# names must match the SDK includes they stand in for.
EXCLUDED = ("vendor/", "src/luminumbra_client/ui/gl3/", "test/support/net_sockets/steam/")
EXCLUDED_PARTS = {"third_party", "_deps", "__pycache__"}
# Permanent file-casing exceptions. The public C ABI headers follow C naming
# (snake_case), not the C++ PascalCase rule. Other rules still apply here.
CASING_EXCEPTIONS = {
    "include/luminumbra/abi/luminumbra_abi.h",
    "include/luminumbra/abi/body_feature.h",
}

CPP = {".cpp", ".cc", ".h", ".hpp", ".inl", ".ipp"}
SHADER_STAGES = {".vert", ".frag", ".comp", ".geom", ".tesc", ".tese"}
SHADER = SHADER_STAGES | {".glsl"}
CODE = CPP | SHADER | {".py", ".cmake", ".ps1", ".sh", ".hlsl"}
JSON_ROOTS = ("config/", "data/", "worlds/", "res/")

# Relative or marketing qualifiers say how a thing compares with an older
# version, not what it is. Banned anywhere in a first-party file name.
PATH_QUALIFIERS = {"enhanced", "improved", "better", "modern", "fancy", "ultimate", "super",
                   "proper", "misc", "stuff"}
# Version markers: banned as the first or last word of a source file stem.
EDGE_MARKERS = {"new", "old", "tmp", "temp", "wip", "bak", "backup", "orig"}
TRAILING_MARKERS = {"copy"}
VERSION_SUFFIX = re.compile(r"(?:[_-][vV]?\d+|[a-z][vV]\d+)$")
# Identifier words that are relative qualifiers in every context seen in this
# repository. Words that are also ordinary verbs or domain terms (advanced,
# better, new, old, legacy, final, fixed, custom, copy) stay review-only.
IDENTIFIER_QUALIFIERS = {"enhanced", "improved", "fancy", "ultimate", "modern"}

SNAKE = re.compile(r"[a-z0-9]+(?:_[a-z0-9]+)*")
PASCAL = re.compile(r"[A-Z][A-Za-z0-9]*")
PASCAL_TEST = re.compile(r"[A-Z][A-Za-z0-9]*(?:_[a-z0-9]+)*")
WORDS = re.compile(r"[A-Z]+(?=[A-Z][a-z])|[A-Z]?[a-z]+|[A-Z]+|\d+")
# Comments, string/char literals (including raw strings) and identifiers.
C_TOKENS = re.compile(
    r'(?P<comment>//[^\n]*|/\*.*?\*/)'
    r'|(?P<literal>(?:u8|[uUL])?R"(?P<delimiter>[^\s()\\"]{0,16})\(.*?\)(?P=delimiter)"'
    r'|(?:u8|[uUL])?"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\')'
    r'|(?P<name>[A-Za-z_][A-Za-z0-9_]*)',
    re.DOTALL,
)
FLAG = re.compile(r'"(--[a-z0-9][a-z0-9-]*)"')
PY_FLAG = re.compile(r'[rRuU]?(["\'])(--[a-z0-9][a-z0-9-]*)\1')
# A declaration starts at a statement boundary: line start, or right after
# ``;``, ``{`` or ``}`` (so a second declaration on the same line is seen).
# Comments and literals are blanked by strip_c before this runs.
BOUNDARY = re.compile(r"(?:^|(?<=[;{}]))\s*", re.MULTILINE)
# Qualifiers that may stand before or after ``uniform``, in any order: precision,
# memory, and ``layout(...)`` groups (whose extent comes from layout_groups).
QUALIFIER = re.compile(r"\s*(?P<token>(?P<layout>layout\s*\()"
                       r"|(?:highp|mediump|lowp|readonly|writeonly|coherent|volatile|restrict)(?=\s)"
                       r"|(?P<uniform>uniform)(?=\s))")
POST_QUALIFIER = re.compile(r"\s*(?:(?P<layout>layout\s*\()"
                            r"|(?:highp|mediump|lowp|readonly|writeonly|coherent|volatile|restrict)(?=\s))")
TYPED_NAME = re.compile(r"\s*\w+\s+([A-Za-z_]\w*)(?=\s*(?:\[|[=,;]))")
# Parentheses for layout_groups: a layout opener, a bare parenthesis, or a
# statement boundary, which no layout qualifier can span.
GROUP_TOKENS = re.compile(r"(?P<layout>\blayout\s*\()|(?P<open>\()|(?P<close>\))|(?P<stop>[;{}])")
# One token stream for the compute check: a layout opener, a bare parenthesis,
# or a work-group size assignment (``local_size_x = 8``, ``local_size_x_id = 3``).
LAYOUT_TOKENS = re.compile(r"(?P<layout>\blayout\s*\()|(?P<paren>[()])"
                           r"|(?P<size>\blocal_size_[xyz](?:_id)?\s*=)")
CMAKE_TARGET = re.compile(r"\b(?:add_executable|add_library|add_custom_target)\s*\(\s*([A-Za-z0-9_.-]+)"
                          r"|\badd_test\s*\(\s*NAME\s+([A-Za-z0-9_.-]+)", re.IGNORECASE)


class NamingError(ValueError):
    """Unreadable input or an invalid baseline."""


def words(name: str) -> list[str]:
    return [word.lower() for word in WORDS.findall(name)]


def read_text(root: Path, path: str) -> str | None:
    """Read a regular file without following a final symlink; None if deleted."""
    try:
        descriptor = os.open(root / path, os.O_RDONLY | getattr(os, "O_NONBLOCK", 0)
                             | getattr(os, "O_NOFOLLOW", 0))
    except FileNotFoundError:
        return None  # A deleted tracked file retires its findings.
    except OSError as error:
        if error.errno == errno.ELOOP:
            return None  # Links are named, never followed.
        if error.errno == errno.EINVAL:
            # Windows reports a looping final link as EINVAL. Metadata only
            # classifies the failed open; it never authorizes another read.
            try:
                if stat.S_ISLNK(os.lstat(root / path).st_mode):
                    return None
            except OSError:
                pass  # Unknown metadata must preserve the original read failure.
        raise
    with os.fdopen(descriptor, "rb") as stream:
        info = os.fstat(stream.fileno())
        if not stat.S_ISREG(info.st_mode) or info.st_size > MAX_INPUT:
            return None
        return stream.read().decode("utf-8", errors="replace")


def first_party(paths) -> list[str]:
    result = []
    for path in paths:
        parts = PurePosixPath(path).parts
        if (path.startswith(EXCLUDED) or not parts or parts[0] not in ROOTS
                or EXCLUDED_PARTS & set(parts)):
            continue
        result.append(path)
    return sorted(set(result))


def tracked(root: Path) -> list[str]:
    output = subprocess.check_output(
        ["git", "ls-files", "--cached", "--others", "--exclude-standard", "-z", "--", *ROOTS], cwd=root)
    return first_party(os.fsdecode(raw) for raw in output.split(b"\0") if raw)


def split_name(path: str) -> tuple[str, str]:
    """Return (stem, extension) where the stem stops at the first dot (x.gen.h -> x)."""
    name = PurePosixPath(path).name
    stem = name.split(".", 1)[0]
    return stem, PurePosixPath(name).suffix.lower()


def path_findings(path: str) -> list[tuple[str, str]]:
    found = []
    stem, suffix = split_name(path)
    filename = PurePosixPath(path).name
    # Only the final extension is exempt; generated and stage components remain
    # valid, but cannot hide a relative qualifier between dots.
    components = filename.split(".")[:-1] if suffix else filename.split(".")
    for part in PurePosixPath(path).parts[:-1] + tuple(components):
        hits = sorted(set(words(part)) & PATH_QUALIFIERS)
        if hits:
            found.append(("path-qualifier", part))
    if suffix in CODE:
        parts = words(stem)
        if parts and (parts[0] in EDGE_MARKERS or parts[-1] in EDGE_MARKERS | TRAILING_MARKERS
                      or VERSION_SUFFIX.search(stem)):
            found.append(("path-version-marker", stem))
    found.extend(casing_findings(path, stem, suffix))
    if path.startswith("res/shaders/"):
        if suffix == ".hlsl":
            stage = PurePosixPath(PurePosixPath(filename).stem).suffix
            if stage not in SHADER_STAGES:
                found.append(("shader-stage-extension", filename))
        elif suffix not in SHADER:
            found.append(("shader-stage-extension", filename))
    return found


def casing_findings(path: str, stem: str, suffix: str) -> list[tuple[str, str]]:
    top = PurePosixPath(path).parts[0]
    if stem == "" or (stem.startswith("__") and stem.endswith("__")) or path in CASING_EXCEPTIONS:
        return []
    if suffix in CPP and top in ("src", "include"):
        if not (PASCAL.fullmatch(stem) or re.fullmatch(r"main(?:_[a-z0-9]+)*", stem)):
            return [("file-casing", stem)]
    elif suffix in CPP and top == "test":
        if stem.startswith("test_") or re.search(r"(?:_?Tests?|_tests)$", stem):
            return [("test-file-suffix", stem)]
        if not (SNAKE.fullmatch(stem) or PASCAL_TEST.fullmatch(stem)):
            return [("file-casing", stem)]
    elif suffix == ".py":
        if stem.endswith("_test"):
            return [("test-file-suffix", stem)]
        if not SNAKE.fullmatch(stem):
            return [("file-casing", stem)]
    elif path.startswith("res/shaders/"):
        if not SNAKE.fullmatch(stem):
            return [("file-casing", stem)]
    return []


def layout_groups(code: str) -> tuple[dict[int, int], bool]:
    """Map each ``layout(`` opener's end to the position of its balanced ``)``.

    One pass with a parenthesis stack. A statement boundary (``;``, ``{``,
    ``}``) abandons every open group, because no layout qualifier spans one:
    those openers are unclosed and get no entry. The flag is True when any
    opener is unclosed.
    """
    closes: dict[int, int] = {}
    stack: list[int | None] = []
    layouts, unclosed = 0, False
    for token in GROUP_TOKENS.finditer(code):
        if token["stop"]:
            unclosed = unclosed or layouts > 0
            stack.clear()
            layouts = 0
        elif token["close"]:
            if stack and (opener := stack.pop()) is not None:
                closes[opener] = token.start()
                layouts -= 1
        else:
            opener = token.end() if token["layout"] else None
            stack.append(opener)
            layouts += opener is not None
    return closes, unclosed or layouts > 0


def declaration_after_uniform(code: str, cursor: int, closes: dict[int, int]):
    """Skip qualifiers after ``uniform``; match ``type name`` and return the match or None."""
    while token := POST_QUALIFIER.match(code, cursor):
        if token["layout"]:
            close = closes.get(token.end())
            if close is None:
                return None
            cursor = close + 1
        else:
            cursor = token.end()
    return TYPED_NAME.match(code, cursor)


def declaration_at(code: str, start: int, closes: dict[int, int], memo: dict):
    """Match ``qualifiers uniform qualifiers type name`` at a statement start.

    ``memo`` maps each qualifier token's start to the result of the chain from
    that token, so a run of qualifiers is walked once however many candidate
    starts fall inside it.
    """
    path, cursor, declaration = [], start, None
    while token := QUALIFIER.match(code, cursor):
        key = token.start("token")
        if key in memo:
            declaration = memo[key]
            break
        path.append(key)
        if token["uniform"]:
            declaration = declaration_after_uniform(code, token.end(), closes)
            break
        if token["layout"]:
            close = closes.get(token.end())
            if close is None:
                break
            cursor = close + 1
        else:
            cursor = token.end()
    for key in path:
        memo[key] = declaration
    return declaration


def uniform_names(code: str):
    """Split declarations at commas outside array suffixes and initializers.

    A layout qualifier ends at its balanced ``)`` (see layout_groups) and an
    unclosed one fails only its own candidate, so later declarations are still
    scanned. Memory and precision qualifiers may stand on either side of
    ``uniform``. Each qualifier chain is walked once and a failed candidate
    resumes after the whitespace it consumed, so neither many unclosed
    ``layout(`` openers, long qualifier runs nor long blank runs rescan the
    same text.
    """
    closes, _ = layout_groups(code)
    memo: dict[int, object] = {}
    position = 0
    while position <= len(code) and (boundary := BOUNDARY.search(code, position)):
        start = boundary.end()
        position = start + 1
        declaration = declaration_at(code, start, closes, memo)
        if not declaration:
            continue
        end = code.find(";", declaration.end())
        if end == -1:
            return  # Incomplete shader syntax is owned by the shader compiler.
        declarators = code[declaration.start(1):end]
        position = end + 1
        depth, first = 0, 0
        # Each declaration is bounded by the source file's MAX_INPUT limit.
        for index, char in enumerate(declarators + ","):
            if char in "([{":
                depth += 1
            elif char in ")]}":
                depth = max(0, depth - 1)
            elif char == "," and depth == 0:
                name = re.match(r"\s*([A-Za-z_]\w*)", declarators[first:index])
                if name:
                    yield name[1]
                first = index + 1


def declares_local_size(code: str) -> bool:
    """True when a layout(...) qualifier assigns local_size_x, _y or _z.

    One pass over the parentheses: a work-group size counts when at least one
    enclosing parenthesis group was opened by ``layout(``. Unclosed qualifiers
    stay open to the end of the text, as before.
    """
    groups: list[bool] = []
    layouts = 0
    for token in LAYOUT_TOKENS.finditer(code):
        if token["size"]:
            if layouts:
                return True
        elif token["paren"] == ")":
            if groups:
                layouts -= groups.pop()
        else:
            groups.append(bool(token["layout"]))
            layouts += bool(token["layout"])
    return False


def shader_findings(path: str, text: str) -> list[tuple[str, str]]:
    name = PurePosixPath(path).name
    _, suffix = split_name(path)
    found = []
    code = strip_c(text)
    if suffix in SHADER and declares_local_size(code) != (suffix == ".comp"):
        found.append(("shader-stage-extension", name))
    if suffix in SHADER:
        if layout_groups(code)[1]:
            found.append(("shader-layout-unclosed", name))
        found.extend(("uniform-prefix", uniform) for uniform in uniform_names(code)
                     if not uniform.startswith("u_"))
    return found


def strip_c(text: str) -> str:
    def blank(match):
        if match["name"]:
            return match[0]
        return re.sub(r"[^\n]", " ", match[0])
    return C_TOKENS.sub(blank, text)


def identifiers(path: str, text: str) -> list[str]:
    _, suffix = split_name(path)
    name = PurePosixPath(path).name
    if suffix in CPP or suffix in SHADER:
        result = [match["name"] for match in C_TOKENS.finditer(text) if match["name"]]
        result += [flag for match in C_TOKENS.finditer(text) if match["literal"]
                   for flag in FLAG.findall(match[0])]
        return result
    if suffix == ".py":
        result = []
        try:
            for token in tokenize.generate_tokens(io.StringIO(text).readline):
                if token.type == tokenize.NAME:
                    result.append(token.string)
                elif token.type == tokenize.STRING:
                    flag = PY_FLAG.fullmatch(token.string)
                    if flag:
                        result.append(flag[2])
        except (tokenize.TokenError, IndentationError, SyntaxError) as error:
            raise NamingError(f"cannot tokenize {path}: {error}") from error
        return result
    if suffix == ".cmake" or name == "CMakeLists.txt":
        return [a or b for a, b in CMAKE_TARGET.findall(re.sub(r"#[^\n]*", "", text))]
    if suffix == ".json" and path.startswith(JSON_ROOTS):
        keys = []
        try:
            def collect(pairs):
                keys.extend(key for key, _ in pairs)
                return dict(pairs)
            json.loads(text, object_pairs_hook=collect)
        except ValueError:
            return []  # Content validity is owned by each format's validator.
        return keys
    return []


def scan(root: Path, paths=None) -> Counter:
    findings = Counter()
    for path in tracked(root) if paths is None else first_party(paths):
        if not os.path.lexists(root / path):
            continue  # Deleted tracked paths retire names too; dangling links keep theirs.
        for rule, name in path_findings(path):
            findings[(rule, path, name)] += 1
        _, suffix = split_name(path)
        if suffix not in CODE | {".json"} and PurePosixPath(path).name != "CMakeLists.txt":
            continue
        text = read_text(root, path)
        if text is None:
            continue
        if path.startswith("res/shaders/"):
            for rule, name in shader_findings(path, text):
                findings[(rule, path, name)] += 1
        for name in identifiers(path, text):
            if set(words(name)) & IDENTIFIER_QUALIFIERS:
                findings[("identifier-qualifier", path, name)] += 1
    return findings


def to_entries(findings: Counter) -> list[dict]:
    return [{"rule": rule, "path": path, "name": name, "count": count}
            for (rule, path, name), count in sorted(findings.items())]


def load_baseline(root: Path) -> Counter:
    text = read_text(root, BASELINE)
    if text is None:
        raise NamingError(f"missing baseline {BASELINE}")
    return parse_baseline(text)


def parse_baseline(text: str) -> Counter:
    data = json.loads(text)
    if (not isinstance(data, dict) or set(data) != {"schema", "entries"}
            or type(data["schema"]) is not int or data["schema"] != 1
            or not isinstance(data["entries"], list)):
        raise NamingError("invalid baseline schema")
    result = Counter()
    for item in data["entries"]:
        if (not isinstance(item, dict) or set(item) != {"rule", "path", "name", "count"}
                or not all(isinstance(item[key], str) and item[key] for key in ("rule", "path", "name"))
                or type(item["count"]) is not int or item["count"] <= 0):
            raise NamingError(f"invalid baseline entry: {item!r}")
        key = (item["rule"], item["path"], item["name"])
        if key in result:
            raise NamingError(f"duplicate baseline entry: {item!r}")
        result[key] = item["count"]
    if to_entries(result) != data["entries"]:
        raise NamingError("baseline entries must be sorted by rule, path and name")
    return result


def target_baseline(root: Path, ref: str, explicit: bool) -> Counter | None:
    """Return the baseline committed at ref, or None when ref predates the baseline."""
    # ^0 peels to a commit without braces that MSYS2 can expand in argv.
    resolved = subprocess.run(["git", "rev-parse", "--verify", "--quiet", ref + "^0"],
                              cwd=root, capture_output=True, text=True, check=False)
    if resolved.returncode != 0:
        if explicit:
            raise NamingError(f"unknown target revision: {ref}")
        return None  # An unborn HEAD has no committed allowance yet.
    commit = resolved.stdout.strip()
    entry = subprocess.run(["git", "ls-tree", "-z", commit, "--", BASELINE],
                           cwd=root, capture_output=True, check=False)
    if entry.returncode != 0:
        raise NamingError(f"cannot locate target baseline {ref}:{BASELINE}")
    if not entry.stdout:
        return None  # Seeding: the target has no baseline.
    shown = subprocess.run(["git", "show", f"{commit}:{BASELINE}"],
                           cwd=root, capture_output=True, check=False)
    if shown.returncode != 0:
        raise NamingError(f"cannot read target baseline {ref}:{BASELINE}")
    try:
        return parse_baseline(shown.stdout.decode("utf-8"))
    except ValueError as error:
        raise NamingError(f"invalid target baseline {ref}:{BASELINE}: {error}") from error


def growth(allowed: Counter, target: Counter | None) -> list[str]:
    if target is None:
        return []
    return [f"baseline grew {rule}: {path}: {name} (+{count}); fix the name instead"
            for (rule, path, name), count in sorted((allowed - target).items())]


def serialize(findings: Counter) -> str:
    return json.dumps({"schema": 1, "entries": to_entries(findings)}, indent=2) + "\n"


def compare(observed: Counter, allowed: Counter) -> list[str]:
    errors = []
    for (rule, path, name), count in sorted((observed - allowed).items()):
        errors.append(f"new {rule}: {path}: {name} (x{count}); see docs/development/naming.md")
    for (rule, path, name), count in sorted((allowed - observed).items()):
        # Transition: CI runs the base revision's checker, which does not know a
        # new exception yet, so the entry stays until this checker is the base.
        if rule == "file-casing" and path in CASING_EXCEPTIONS:
            continue
        errors.append(f"stale baseline {rule}: {path}: {name} (x{count}); run "
                      "tools/ci/check_naming.py --shrink-only")
    return errors


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--root", type=Path, default=ROOT)
    parser.add_argument("--target", help="revision whose committed baseline may not grow (default HEAD)")
    parser.add_argument("--shrink-only", action="store_true",
                        help="drop baseline entries the tree no longer contains; never adds entries")
    args = parser.parse_args(argv)
    root = args.root.resolve()
    try:
        observed, allowed = scan(root), load_baseline(root)
        grown = growth(allowed, target_baseline(root, args.target or "HEAD", args.target is not None))
        if grown:
            print("\n".join(grown), file=sys.stderr)
            return 1
        if args.shrink_only:
            shrunk = observed & allowed
            new = observed - allowed
            with tempfile.NamedTemporaryFile("w", encoding="utf-8", newline="\n", delete=False,
                                             dir=root / PurePosixPath(BASELINE).parent) as stream:
                stream.write(serialize(shrunk))
            os.replace(stream.name, root / BASELINE)
            print(f"naming baseline: {sum(allowed.values())} -> {sum(shrunk.values())} findings")
            if new:
                print("\n".join(compare(new, Counter())), file=sys.stderr)
                return 1
            return 0
        errors = compare(observed, allowed)
        if errors:
            print("\n".join(errors), file=sys.stderr)
            return 1
        rules = Counter()
        for (rule, _, _), count in observed.items():
            rules[rule] += count
        print(f"naming ok: {sum(observed.values())} baselined findings "
              + ", ".join(f"{rule}={count}" for rule, count in sorted(rules.items())))
        return 0
    except (OSError, NamingError, ValueError, subprocess.CalledProcessError) as error:
        print(f"naming check: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
