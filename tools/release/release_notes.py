#!/usr/bin/env python3
"""Refuse unusable GitHub release bodies before creating a release."""

import argparse
from pathlib import Path
import sys


BODY_LIMIT = 125000


def validate_body(data: bytes) -> str:
    """Count Unicode characters, preserving the exact UTF-8 body and newlines."""
    body = data.decode("utf-8")
    if not body.strip():
        raise ValueError("release notes must not be empty")
    if len(body) > BODY_LIMIT:
        raise ValueError(f"release notes body has {len(body)} characters; maximum is {BODY_LIMIT}; "
                         "shorten the notes before creating the release")
    return body


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("notes", type=Path)
    args = parser.parse_args(argv)
    try:
        validate_body(args.notes.read_bytes())
    except (OSError, ValueError) as error:
        print(f"release notes: FAIL: {args.notes}: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
