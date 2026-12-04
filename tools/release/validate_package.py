#!/usr/bin/env python3
"""Reject audio, local state, and restricted paths in release archives."""

from __future__ import annotations

import argparse
import re
import tarfile
import zipfile
from pathlib import Path


FORBIDDEN = re.compile(
    r"(?:^|/)(?:\.banso|assets/audio|res/audio|vendor/steamworks)(?:/|$)|"
    r"\.(?:aac|flac|m4a|mp3|ogg|opus|wav|wma)$",
    re.IGNORECASE,
)
REFERENCES_SEGMENT = re.compile(r"(?:^|/)references(?:/|$)", re.IGNORECASE)
# The only tree allowed to contain a `references` segment: the shader scene
# fixtures, directly under the archive root or under one leading package
# directory (the `git archive --prefix` layout of source archives).
SHADER_FIXTURE_REFERENCES = re.compile(
    r"^(?:(?!references/)[^/]+/)?test/rendering/shader_scenes/references(?=/|$)",
    re.IGNORECASE,
)


def is_forbidden(name: str) -> bool:
    name = name.replace("\\", "/")
    if FORBIDDEN.search(name) is not None:
        return True
    fixture = SHADER_FIXTURE_REFERENCES.match(name)
    # Inside the allowed fixture tree, a further `references` segment is still banned.
    scanned = name[fixture.end():] if fixture else name
    return REFERENCES_SEGMENT.search(scanned) is not None


def names(path: Path) -> list[str]:
    if zipfile.is_zipfile(path):
        with zipfile.ZipFile(path) as archive:
            return archive.namelist()
    if tarfile.is_tarfile(path):
        with tarfile.open(path) as archive:
            return archive.getnames()
    raise ValueError(f"unsupported archive: {path}")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("archives", type=Path, nargs="+")
    args = parser.parse_args()
    failed = False
    for archive in args.archives:
        offenders = [name for name in names(archive) if is_forbidden(name)]
        if offenders:
            failed = True
            for name in offenders:
                print(f"{archive}: forbidden package entry: {name}")
    if not failed:
        print("release package validation: PASS")
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
