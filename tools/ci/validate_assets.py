#!/usr/bin/env python3
"""Classify every tracked runtime/documentation/test asset and verify its hash inventory."""

from __future__ import annotations

import argparse
from contextlib import contextmanager
import hashlib
import json
import subprocess
import sys
from pathlib import Path


ROOTS = ("data/", "docs/assets/", "test/fixtures/", "test/rendering/shader_scenes/references/", "worlds/")
RULES = (
    ("data/textures/ground/", "MIT", "Luminumbra tools/assets/ground_textures.py"),
    ("data/fonts/Lora/", "OFL-1.1", "Lora"),
    ("data/textures/terrain/soil/", "CC0-1.0", "ambientCG Ground048"),
    ("data/textures/terrain/grass/", "CC0-1.0", "ambientCG Grass003"),
    ("data/textures/terrain/rock/", "CC0-1.0", "ambientCG Rock028"),
    ("data/textures/terrain/sand/", "CC0-1.0", "ambientCG Ground087"),
    ("data/textures/terrain/deepslate/", "CC0-1.0", "ambientCG Gravel040"),
    ("test/fixtures/dem/", "LicenseRef-Public-Domain", "documented DEM fixtures"),
    ("data/", "MIT", "Luminumbra first-party runtime data"),
    ("docs/assets/", "MIT", "Luminumbra documentation assets"),
    ("test/fixtures/", "MIT", "Luminumbra test fixtures"),
    ("test/rendering/shader_scenes/references/", "MIT", "Luminumbra shader scene references"),
    ("worlds/", "MIT", "Luminumbra authored worlds"),
)


def tracked(root: Path) -> list[str]:
    output = subprocess.check_output(["git", "-C", str(root), "ls-files", "-z"])
    return sorted(
        item.decode("utf-8", "surrogateescape")
        for item in output.split(b"\0")
        if item and item.decode("utf-8", "surrogateescape").startswith(ROOTS)
    )


def classify(path: str) -> tuple[str, str] | None:
    for prefix, license_id, source in RULES:
        if path.startswith(prefix):
            return license_id, source
    return None


@contextmanager
def index_reader(root: Path):
    command = ["git", "-C", str(root), "cat-file", "--batch"]
    process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE)
    try:
        yield process
    except BaseException:
        # Do not wait on a child that may be blocked writing an unread payload.
        process.kill()
        raise
    finally:
        try:
            process.stdin.close()
        finally:
            try:
                process.stdout.close()
            finally:
                returncode = process.wait()
    if returncode:
        raise subprocess.CalledProcessError(returncode, command)


def read_index_blob(process, relative: str) -> bytes:
    if "\n" in relative:
        raise ValueError(f"asset path contains a newline: {relative!r}")
    spec = f":{relative}".encode("utf-8", "surrogateescape")
    process.stdin.write(spec + b"\n")
    process.stdin.flush()
    header = process.stdout.readline()
    if header == spec + b" missing\n":
        raise ValueError(f"path '{relative}' does not exist in the index")
    parts = header.rstrip(b"\n").split(b" ")
    if (not header.endswith(b"\n") or len(parts) != 3
            or not parts[0] or any(c not in b"0123456789abcdef" for c in parts[0])
            or parts[1] != b"blob" or not parts[2].isdigit()):
        raise ValueError(f"unreadable asset blob: {relative!r}: invalid git cat-file header {header!r}")
    size = int(parts[2])
    data = process.stdout.read(size)
    if len(data) != size or process.stdout.read(1) != b"\n":
        raise ValueError(f"unreadable asset blob: {relative!r}: truncated or invalid git cat-file payload")
    return data


def build_inventory(root: Path) -> dict:
    files = []
    paths = tracked(root)
    with index_reader(root) as process:
        for relative in paths:
            classification = classify(relative)
            if classification is None:
                raise ValueError(f"unclassified asset: {relative}")
            license_id, source = classification
            # Inventory the bytes Git publishes, not a checkout's transformed
            # working-tree bytes (in particular, Windows CRLF conversions).
            data = read_index_blob(process, relative)
            files.append(
                {
                    "path": relative,
                    "sha256": hashlib.sha256(data).hexdigest(),
                    "bytes": len(data),
                    "license": license_id,
                    "source": source,
                }
            )
    return {"schema": "luminumbra.public_asset_inventory.v1", "files": files}


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parents[2])
    parser.add_argument("--write", type=Path)
    parser.add_argument("--check", type=Path)
    args = parser.parse_args()
    root = args.root.resolve()
    try:
        inventory = build_inventory(root)
    except (OSError, subprocess.SubprocessError, ValueError) as exc:
        print(f"asset inventory: FAIL - {exc}", file=sys.stderr)
        return 1
    rendered = json.dumps(inventory, indent=2, sort_keys=True) + "\n"
    if args.write:
        args.write.parent.mkdir(parents=True, exist_ok=True)
        args.write.write_text(rendered, encoding="utf-8")
    if args.check:
        try:
            expected = args.check.read_text(encoding="utf-8")
        except OSError as exc:
            print(f"asset inventory: FAIL - {exc}", file=sys.stderr)
            return 1
        if expected != rendered:
            print("asset inventory: FAIL - committed inventory is stale", file=sys.stderr)
            return 1
    print(f"asset inventory: PASS - {len(inventory['files'])} classified files")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
