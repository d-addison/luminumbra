#!/usr/bin/env python3
"""Ratchet fully initialized std::array declarations with hand-written sizes."""
import argparse
from collections import Counter
import os
from pathlib import Path
import re
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from check_naming import EXCLUDED
from check_range_for_temporaries import SKIP_PARTS, SOURCE_SUFFIXES, mask, matching_close


ROOT = Path(__file__).resolve().parents[2]
BASELINE = "tools/ci/literal_arrays_baseline.txt"
SUFFIXES = SOURCE_SUFFIXES | {".inc", ".ixx", ".mm", ".tcc", ".c++", ".h++"}
SKIP = SKIP_PARTS | {"generated", "cmakefiles", "gen"}
# Short fixed-size values such as colours and offsets keep their meaningful size;
# merge skew hits the longer tables that separate branches each append to.
MIN_ENTRIES = 8
DECLARATOR = r"(?P<name>[a-zA-Z_]\w*)\s*=?\s*\{"
ARRAY = re.compile(
    r"\bstd\s*::\s*array\s*<[^;{}=]*?,\s*"
    r"(?P<size>0[xX][\da-fA-F']+|0[bB][01']+|[0-9][0-9']*)[uUlL]*\s*>\s*"
    r"(?:const\s+)?" + DECLARATOR
)
NEXT_DECLARATOR = re.compile(r"\s*,\s*" + DECLARATOR)
# Ignore commas in template argument lists such as make<Foo, Bar>(...).
TEMPLATE = re.compile(r"\b([a-zA-Z_]\w*)\s*<[^<>;{}]*>(?=\s*(?:[({,>]|::|$))")


def element_count(body: str) -> int:
    """Count top-level elements after masking comments and literal contents."""
    body = body.strip().removesuffix(",").rstrip()
    # std::array also accepts an extra pair of braces around the whole list.
    if body.startswith("{") and matching_close(body, 0) == len(body) - 1:
        body = body[1:-1].strip().removesuffix(",").rstrip()
    if not body:
        return 0
    while TEMPLATE.search(body):
        body = TEMPLATE.sub(r"\1", body)
    depth = 0
    count = 1
    for char in body:
        if char in "({[":
            depth += 1
        elif char in ")}]":
            depth -= 1
        elif char == "," and depth == 0:
            count += 1
    return count


def literal_arrays(source: str):
    if "array" not in source and "\\\n" not in source:
        return
    code = mask(source.replace("\\\n", ""))
    for match in ARRAY.finditer(code):
        literal = match["size"].replace("'", "")
        size = int(literal, 8 if re.fullmatch(r"0\d+", literal) else 0)
        while match and size >= MIN_ENTRIES:
            end = matching_close(code, match.end() - 1)
            if end < 0:
                break
            if element_count(code[match.end():end]) == size:
                yield match["name"]
            match = NEXT_DECLARATOR.match(code, end + 1)


def census(root: Path) -> Counter[str]:
    entries = Counter()
    scanned = 0
    for directory in ("src", "include", "test"):
        for folder, dirs, files in os.walk(root / directory):
            dirs[:] = [name for name in dirs if name.lower() not in SKIP]
            for name in files:
                path = Path(folder) / name
                relative = path.relative_to(root).as_posix()
                if (Path(name.removesuffix(".in")).suffix.lower() not in SUFFIXES
                        or name.endswith(".gen.h") or relative.startswith(EXCLUDED)):
                    continue
                scanned += 1
                source = path.read_text(encoding="utf-8")
                for variable in literal_arrays(source):
                    entries[f"{relative} {variable}"] += 1
    if not scanned:
        raise ValueError("no first-party sources found")
    return entries


def previous_entries(root: Path, base_ref: str | None) -> Counter[str] | None:
    """Compare against the integration base or the last two recorded baselines."""
    def git(*args):
        return subprocess.check_output(["git", *args], cwd=root, encoding="utf-8")

    if base_ref:
        # A base predating the initial reviewed inventory has no ceiling yet.
        if not git("ls-tree", "--name-only", "--end-of-options", base_ref, "--", BASELINE):
            return None
        revisions = [base_ref]
    elif (root / ".git").exists():
        revisions = git("log", "--first-parent", "-2", "--format=%H", "--", BASELINE).splitlines()
    else:
        return None
    previous = None
    for revision in revisions:
        entries = Counter(git("show", "--end-of-options", f"{revision}:{BASELINE}").splitlines())
        previous = entries if previous is None else previous & entries
    return previous


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=ROOT)
    parser.add_argument("--base-ref", help="refuse baseline growth over this integration base")
    parser.add_argument("--report", action="store_true", help="list each path and name, including repeats")
    args = parser.parse_args(argv)
    try:
        actual = census(args.root)
        if args.report:
            for entry in sorted(actual.elements()):
                print(entry)
        baseline = Counter((args.root / BASELINE).read_text(encoding="utf-8").splitlines())
        previous = previous_entries(args.root, args.base_ref)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        print(f"literal array gate could not run: {error}", file=sys.stderr)
        return 2

    failed = False
    if previous is not None:
        for entry in sorted((baseline - previous).elements()):
            print(f"baseline increase refused in {BASELINE}: {entry}", file=sys.stderr)
            failed = True
        baseline &= previous
    for entry in sorted((actual - baseline).elements()):
        print(f"{entry}: use std::to_array to deduce the size", file=sys.stderr)
        failed = True
    for entry in sorted((baseline - actual).elements()):
        print(f"lower {BASELINE} by removing {entry} (check for a size mismatch first)", file=sys.stderr)
        failed = True
    return int(failed)


if __name__ == "__main__":
    sys.exit(main())
