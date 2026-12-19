#!/usr/bin/env python3
"""Refuse first-party C++ identifiers that <windows.h> rewrites through A/W macros.

<windows.h> defines function-like names such as LoadLibrary as macros that
expand to LoadLibraryA or LoadLibraryW. A first-party member or free function
with one of those names compiles fine on Linux, but on Windows every
translation unit that sees <windows.h> before the declaration silently renames
the call, and the link fails with an unresolved LoadLibraryA. Win32 calls in
this tree spell the explicit A/W form, so a bare macro name in code (outside
comments and string literals) followed by "(" is always a mistake. A name not
followed by "(" (the FILE_DISPOSITION_INFO field DeleteFile, say) is not
expanded by a function-like macro and is allowed.
"""

import argparse
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[2]
SCAN_DIRS = ("include", "src", "test", "tools", "scripts")
SUFFIXES = {".h", ".hh", ".hpp", ".hxx", ".inl", ".c", ".cc", ".cpp", ".cxx"}
SKIP_PARTS = {"vendor", "third_party", "external", "build", ".git"}

# Function-like <windows.h> names that resolve to an A or W variant.
MACRO_NAMES = frozenset("""
AddFontResource AppendMenu CallWindowProc ChangeDisplaySettings CharLower
CharNext CharPrev CharUpper CopyFile CreateDC CreateDialog CreateDirectory
CreateEvent CreateFile CreateFileMapping CreateFont CreateMutex CreateProcess
CreateSemaphore CreateService CreateWindow CreateWindowEx DefWindowProc
DeleteFile DialogBox DispatchMessage DrawText EnumFontFamilies
ExpandEnvironmentStrings FindFirstFile FindNextFile FindResource FindWindow
FormatMessage GetClassName GetCommandLine GetComputerName GetCurrentDirectory
GetEnvironmentVariable GetFileAttributes GetFullPathName GetLongPathName
GetMessage GetModuleFileName GetModuleHandle GetObject GetOpenFileName
GetProfileString GetSaveFileName GetShortPathName GetTempFileName GetTempPath
GetTextMetrics GetUserName GetVersionEx GetWindowLong GetWindowText
InsertMenu IsDialogMessage LoadAccelerators LoadBitmap LoadCursor LoadIcon
LoadImage LoadLibrary LoadLibraryEx LoadMenu LoadString MessageBox ModifyMenu
MoveFile MoveFileEx OpenEvent OpenMutex OpenSemaphore OutputDebugString
PeekMessage PlaySound PostMessage RegCreateKeyEx RegOpenKeyEx RegQueryValueEx
RegSetValueEx RegisterClass RegisterClassEx RegisterWindowMessage
RemoveDirectory ReportEvent SearchPath SendMessage SetCurrentDirectory
SetEnvironmentVariable SetFileAttributes SetWindowLong SetWindowText
ShellExecute StartService TextOut UpdateResource
""".split())

CALL = re.compile(r"\b([A-Za-z_][A-Za-z0-9_]*)\s*\(")
ANY_NAME = re.compile(r"\b(?:" + "|".join(sorted(MACRO_NAMES)) + r")\s*\(")
UNDEF = re.compile(r"^\s*#\s*undef\b")


def code_only(text):
    """Blank comments and string/char literals, keeping line structure."""
    out = []
    i, n = 0, len(text)
    while i < n:
        c = text[i]
        two = text[i:i + 2]
        if two == "//":
            j = text.find("\n", i)
            j = n if j < 0 else j
            out.append(" " * (j - i))
            i = j
        elif two == "/*":
            j = text.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append(re.sub(r"[^\n]", " ", text[i:j]))
            i = j
        elif c == "R" and text[i + 1:i + 2] == '"':
            m = re.match(r'R"([^(\s]{0,16})\(', text[i:])
            if not m:
                out.append(c)
                i += 1
                continue
            end = ")" + m.group(1) + '"'
            j = text.find(end, i + m.end())
            j = n if j < 0 else j + len(end)
            out.append(re.sub(r"[^\n]", " ", text[i:j]))
            i = j
        elif c in "\"'":
            if c == "'" and i > 0 and text[i - 1].isalnum():
                out.append(c)  # digit separator such as 1'000
                i += 1
                continue
            j = i + 1
            while j < n and text[j] != c and text[j] != "\n":
                j += 2 if text[j] == "\\" else 1
            j = min(j + 1, n)
            out.append(re.sub(r"[^\n]", " ", text[i:j]))
            i = j
        else:
            out.append(c)
            i += 1
    return "".join(out)


def findings_for_text(text):
    if not ANY_NAME.search(text):
        return []
    code = code_only(text)
    lines = code.splitlines()
    found = []
    for match in CALL.finditer(code):
        name = match.group(1)
        if name not in MACRO_NAMES:
            continue
        number = code.count("\n", 0, match.start(1)) + 1
        if UNDEF.match(lines[number - 1]):
            continue
        found.append((number, name))
    return found


def candidate_files(root):
    for top in SCAN_DIRS:
        base = root / top
        if not base.is_dir():
            continue
        for path in sorted(base.rglob("*")):
            if path.suffix in SUFFIXES and path.is_file() and not SKIP_PARTS.intersection(path.relative_to(root).parts):
                yield path


def scan(root, paths=None):
    files = [Path(p) if Path(p).is_absolute() else root / p for p in paths] if paths else candidate_files(root)
    problems = []
    for path in files:
        try:
            text = path.read_text(encoding="utf-8", errors="replace")
        except OSError as error:
            problems.append(f"{path}: unreadable: {error}")
            continue
        for number, name in findings_for_text(text):
            rel = path.relative_to(root) if path.is_relative_to(root) else path
            problems.append(
                f"{rel.as_posix()}:{number}: '{name}' is a <windows.h> A/W macro; "
                f"rename the first-party identifier, or call {name}W/{name}A explicitly")
    return problems


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--root", type=Path, default=ROOT)
    parser.add_argument("paths", nargs="*")
    args = parser.parse_args(argv)
    problems = scan(args.root.resolve(), args.paths)
    for problem in problems:
        print(problem, file=sys.stderr)
    if problems:
        print(f"win32-macro-names: {len(problems)} finding(s)", file=sys.stderr)
        return 1
    print("win32-macro-names: OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
