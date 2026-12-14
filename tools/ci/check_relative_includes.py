#!/usr/bin/env python3
"""Check that quoted ./ and ../ includes resolve from the including file's directory."""

from __future__ import annotations

import argparse
from collections.abc import Iterator
import os
from pathlib import Path
import re
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from check_naming import EXCLUDED, EXCLUDED_PARTS
from check_range_for_temporaries import SCAN_ROOTS, SOURCE_SUFFIXES, mask
from validate_public_tree import _cpp_spliced_source


ROOT = Path(__file__).resolve().parents[2]
ROOTS = (*SCAN_ROOTS, "tests")
SUFFIXES = SOURCE_SUFFIXES | {".inc", ".tcc", ".c++", ".h++"}
SKIP_PARTS = EXCLUDED_PARTS | {"vendor", "vendored", "third-party", "thirdparty"}
INCLUDE = re.compile(r'^[^\S\n]*#[^\S\n]*include[^\S\n]*"([^"\n]*)"', re.MULTILINE)


def tracked_sources(root: Path) -> Iterator[Path]:
    listing = subprocess.check_output(["git", "ls-files", "-z", "--", *ROOTS], cwd=root)
    for name in sorted({os.fsdecode(raw) for raw in listing.split(b"\0") if raw}):
        path = Path(name)
        if (path.suffix.lower() in SUFFIXES and not name.startswith(EXCLUDED)
                and not SKIP_PARTS.intersection(path.parts)):
            yield path


def scan(root: Path) -> list[str]:
    findings = []
    for relative in tracked_sources(root):
        path = root / relative
        if not path.is_file() or path.is_symlink():
            continue
        source = path.read_text(encoding="utf-8").removeprefix("\ufeff")
        logical, offsets = _cpp_spliced_source(source)
        if '"./' not in logical and '"../' not in logical:
            continue
        # The C++ mask preserves quotes and offsets while hiding directives in
        # comments and raw strings. Read names after splicing, report physical lines.
        for match in INCLUDE.finditer(mask(logical)):
            name = logical[match.start(1):match.end(1)]
            if name.startswith(("./", "../")) and not (path.parent / name).is_file():
                line = source.count("\n", 0, offsets[match.start()]) + 1
                findings.append(f"{relative.as_posix()}:{line}: {name}")
    return findings


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=ROOT)
    args = parser.parse_args(argv)
    try:
        findings = scan(args.root.resolve())
    except (OSError, UnicodeDecodeError, subprocess.CalledProcessError) as error:
        print(f"relative includes: {error}", file=sys.stderr)
        return 2
    if findings:
        print("\n".join(findings), file=sys.stderr)
        return 1
    print("Relative includes OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
