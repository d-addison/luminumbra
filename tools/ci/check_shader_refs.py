#!/usr/bin/env python3
"""Fail when first-party text names a shader file that does not exist under res/shaders/.

A shader rename (issue 1606) leaves comments, test strings, manifests and docs that
still name the old file. A reader who follows such a name finds nothing, and a
"must match X verbatim" contract points at a file that is gone.

What is scanned: every file git lists (tracked or untracked, not ignored) directly
in the repository root or under ROOTS. In C-like source and shader files only
comments and string literals are read, so a struct member that happens to end in
a stage name is not mistaken for a file name.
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
wildcard, ``"names": ["*"]``, is permitted only for
tools/ci/test_check_shader_refs.py, whose subject is shader names themselves.

A listed file that cannot be read or cannot even be stat-ed (permissions on the file or
on a parent directory, a sharing violation, an I/O error) is an error naming the file and
the operating system's reason, not ignored content, and its exemptions are not judged
stale because nothing was compared against them. A file that is truly gone (ENOENT,
ENOTDIR and similar) is still ignored, so its exemptions are stale as before.
"""

from __future__ import annotations

import argparse
from bisect import bisect_right
import errno
import io
import json
import os
from pathlib import Path, PurePosixPath
import posixpath
import re
import stat
import subprocess
import sys
import tokenize


ROOT = Path(__file__).resolve().parents[2]
ALLOWLIST = "tools/ci/shader_reference_allowlist.json"
WILDCARD_FILE = "tools/ci/test_check_shader_refs.py"
SHADER_DIR = "res/shaders/"
MAX_INPUT = 10 * 1024 * 1024
# Root-level files are included too. .github is listed explicitly because
# git ls-files sees it (rg does not by default).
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


class OutsideRepositoryError(ValueError):
    """A listed path resolves outside the checkout; never disclose its target."""


UNVERIFIABLE_MESSAGE = ("cannot verify where an opened file is located on this platform; "
                        "no file was read")


class UnverifiableLocationError(OutsideRepositoryError):
    """The platform cannot name an open handle's location, so containment is unproven."""


def contained_path(root: Path, relative: str) -> Path:
    path = (root / relative).resolve()
    if not path.is_relative_to(root.resolve()):
        raise OutsideRepositoryError(f"{relative}: symlink resolves outside the repository; not read")
    return path


def handle_path(descriptor: int) -> Path | None:
    """Return the real location of an open file from the kernel, or None if unavailable.

    The path comes from the open handle itself, so it names the file that was really
    opened whatever a parent directory pointed at when the path was first checked.
    """
    try:
        if os.name == "nt":
            import ctypes
            import msvcrt
            from ctypes import wintypes
            get_final = ctypes.WinDLL("kernel32", use_last_error=True).GetFinalPathNameByHandleW
            get_final.argtypes = [wintypes.HANDLE, wintypes.LPWSTR, wintypes.DWORD, wintypes.DWORD]
            get_final.restype = wintypes.DWORD
            handle = msvcrt.get_osfhandle(descriptor)
            size = 1024
            while True:
                buffer = ctypes.create_unicode_buffer(size)
                length = get_final(handle, buffer, size, 0)
                if length == 0:
                    return None
                if length < size:
                    break
                size = length + 1
            name = buffer.value
            if name.startswith("\\\\?\\UNC\\"):
                name = "\\\\" + name[8:]
            elif name.startswith("\\\\?\\"):
                name = name[4:]
            return Path(name)
        if sys.platform == "darwin":
            import fcntl
            return Path(os.fsdecode(fcntl.fcntl(descriptor, fcntl.F_GETPATH, b"\0" * 1024)).split("\0", 1)[0])
        return Path(os.readlink(f"/proc/self/fd/{descriptor}"))
    except (OSError, ImportError, AttributeError, ValueError):
        return None


def check_opened_inside(root: Path, relative: str, descriptor: int) -> None:
    """Raise OutsideRepositoryError unless the open handle is a file inside the checkout.

    contained_path() validates one path and os.open() resolves it again, so a parent
    directory swapped for a symlink in between would still be followed (O_NOFOLLOW
    guards only the last component). Judging the handle that was actually opened
    closes that window. Where the platform cannot name a handle's location the file
    is not read: every path-based re-check (resolve, then stat) resolves the path
    again and can be raced the same way, so none of them can vouch for the handle.
    """
    real = handle_path(descriptor)
    if real is None:
        raise UnverifiableLocationError(UNVERIFIABLE_MESSAGE)
    if not real.is_relative_to(root.resolve()):
        raise OutsideRepositoryError(
            f"{relative}: symlink resolves outside the repository; not read")


def listed(root: Path) -> tuple[list[str], list[str], set[str]]:
    """Return (existing in-scope files, errors, unreadable files); errors are sorted.

    A path whose stat fails for a reason other than "no such file" (permissions on the
    file or a parent directory, an I/O error) is not dropped silently: it is reported
    like a read failure and returned in the unreadable set, so its allowlist entries
    are not called stale.
    """
    output = subprocess.check_output(
        ["git", "ls-files", "--cached", "--others", "--exclude-standard", "-z"],
        cwd=root)
    files, errors = [], []
    unreadable: set[str] = set()
    for relative in sorted({os.fsdecode(raw) for raw in output.split(b"\0") if raw}):
        if "/" in relative and relative.split("/", 1)[0] not in ROOTS:
            continue
        path = root / relative
        try:
            path = contained_path(root, relative)
            # Path.is_file() suppresses some stat failures (all on Python 3.14).
            if stat.S_ISREG(path.stat().st_mode):
                files.append(relative)
        except OutsideRepositoryError as error:
            errors.append(str(error))
        except OSError as error:
            # The allowlist itself is read, and any failure reported, by load_allowlist.
            if relative == ALLOWLIST or ignored_path_error(path, error):
                continue
            errors.append(str(ReadFailureError(relative, error)))
            unreadable.add(relative)
        except RuntimeError:
            continue  # Symlink loops cannot supply shaders.
    return files, errors, unreadable


class ReadFailureError(Exception):
    """A listed file could not be read (permissions, a sharing violation, an I/O error).

    This is not the same as ignored content: a binary, oversized or vanished file says
    nothing about its exemptions, but a file nobody could read says nothing either, so
    the caller must report it and must not judge that file's allowlist entries stale.
    """

    def __init__(self, relative: str, error: OSError):
        # strerror only: str(error) would embed the absolute path of the checkout.
        self.reason = error.strerror or type(error).__name__
        super().__init__(f"{relative}: cannot read file ({self.reason}); not scanned")


# A path that vanished, is not a plain file, or loops is intentionally ignored content.
IGNORED_ERRNOS = {errno.ENOENT, errno.ENOTDIR, errno.EISDIR, errno.ELOOP}


def is_symlink_loop(path: Path) -> bool:
    """Confirm a resolution loop separately from a failed file read on Windows."""
    try:
        path.resolve(strict=True)
    except RuntimeError:
        return True  # Python versions before 3.13 report resolution loops this way.
    except OSError as error:
        # Windows ERROR_CANT_RESOLVE_FILENAME maps to EINVAL, also used for
        # genuine read failures. Only strict resolution can identify that case.
        return error.errno == errno.ELOOP or getattr(error, "winerror", None) == 1921
    return False


def ignored_path_error(path: Path, error: OSError) -> bool:
    """Classify a failed lookup/open without letting a failed probe hide its error."""
    if error.errno in IGNORED_ERRNOS:
        return True
    if error.errno == errno.EINVAL and is_symlink_loop(path):
        return True
    # Windows refuses to open a directory with PermissionError. This metadata
    # probe only classifies the failed operation; it never authorizes a read.
    try:
        return path.is_dir()
    except (OSError, RuntimeError):
        return False


def read_text(root: Path, relative: str) -> str | None:
    """Return the file's text, or None for content that is ignored on purpose.

    Raises ReadFailureError when the file exists but the operating system refused or
    failed the read, and OutsideRepositoryError when the path leaves the checkout.
    """
    path = root / relative
    try:
        path = contained_path(root, relative)
        descriptor = os.open(path, os.O_RDONLY | getattr(os, "O_NONBLOCK", 0)
                             | getattr(os, "O_NOFOLLOW", 0))
        with os.fdopen(descriptor, "rb") as stream:
            info = os.fstat(stream.fileno())
            check_opened_inside(root, relative, stream.fileno())
            if not stat.S_ISREG(info.st_mode) or info.st_size > MAX_INPUT:
                return None
            # Bound the read even if a file grows after fstat.
            data = stream.read(MAX_INPUT + 1)
    except RuntimeError:
        return None  # symlink loops on Python versions that raise instead of resolving
    except OSError as error:
        if ignored_path_error(path, error):
            return None
        raise ReadFailureError(relative, error) from error
    if len(data) > MAX_INPUT or b"\0" in data:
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
    try:
        text = read_text(root, ALLOWLIST)
        if text is None:
            raise ValueError("expected a readable UTF-8 text file within the input limit")
        document = json.loads(text)
    except OutsideRepositoryError:
        raise
    except ReadFailureError as error:
        raise ValueError(f"cannot read {ALLOWLIST}: {error.reason}") from error
    except ValueError as error:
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
        if names == ["*"] and file != WILDCARD_FILE:
            raise ValueError(f"{label} ({file}): wildcard is permitted only for {WILDCARD_FILE}")
        allowed[file] = {name: reason for name in names}
    return allowed


def scan(root: Path) -> tuple[list[str], dict[str, int]]:
    """Return (errors, statistics). Errors are sorted, one per line."""
    files, errors, unreadable = listed(root)
    shaders = Shaders(files)
    try:
        allowed = load_allowlist(root)
    except OutsideRepositoryError as error:
        if str(error) not in errors:
            errors.append(str(error))
        allowed = {}
    used: set[tuple[str, str]] = set()
    checked = count = 0
    aborted = False
    for relative in files:
        if relative == ALLOWLIST:
            continue
        try:
            text = read_text(root, relative)
        except UnverifiableLocationError as error:
            # Every further file would fail the same way; report it once.
            if str(error) not in errors:
                errors.append(str(error))
            aborted = True
            break
        except OutsideRepositoryError as error:
            errors.append(str(error))
            continue
        except ReadFailureError as error:
            errors.append(str(error))
            unreadable.add(relative)
            continue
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
    # An aborted scan never read the remaining files, so an exemption that was not
    # used says nothing about whether it is stale; keep only the refusal error.
    # Likewise a file that could not be read never had its mentions compared, so its
    # exemptions are neither used nor stale; the read error is the only report.
    for file, names in ([] if aborted else sorted(allowed.items())):
        if file in unreadable:
            continue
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
