#!/usr/bin/env python3
"""Turn one --body-views capture run into the views of a Body A evidence index.

    body_views.py ARTIFACT_DIR --commit SHA --producer NAME > views.json

Writes a PNG beside each captured PPM. The review of every view stays empty:
only a person who did not produce the captures may fill it in, and
tools/ci/check_body_a_evidence.py refuses the index until that is done.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import sys
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[2]
sys.path[:0] = [str(ROOT / "tools" / "ci"), str(ROOT / "tools" / "qualify")]

import check_body_a_evidence as evidence  # noqa: E402
import native_images  # noqa: E402

SCHEMA = "luminumbra.body_view_captures.v1"


def convert(base: Path, commit: str, producer: str) -> dict[str, Any]:
    captures = json.loads((base / "body-views" / "captures.json").read_text(encoding="utf-8"))
    if captures.get("schema") != SCHEMA:
        raise ValueError(f"unknown capture schema {captures.get('schema')!r}")
    wanted = [f"view/{name}" for name in evidence.VIEWS]
    found = [view["id"] for view in captures["views"]]
    if found != wanted:
        raise ValueError(f"expected views {wanted}, found {found}")
    views = []
    for view in captures["views"]:
        result = {"id": view["id"], "tick": view["tick"], "contacts": view["contacts"]}
        for side in ("eye", "observer"):
            source = Path(view[side]["path"])
            if source.is_absolute() or ".." in source.parts:
                raise ValueError(f"{view['id']}: {source} is outside the capture")
            width, height, pixels = native_images.read_p6(base / source)
            if [width, height] != captures["resolution"]:
                raise ValueError(f"{view['id']}: {source} is not at the captured resolution")
            data = native_images.png_bytes(width, height, pixels)
            target = source.with_suffix(".png")
            (base / target).write_bytes(data)
            result[side] = {
                "path": target.as_posix(),
                "commit": commit,
                "sha256": hashlib.sha256(data).hexdigest(),
            }
        result["review"] = {
            "reviewer": "",
            "verdict": "pending",
            "native": False,
            "sha256": [result["eye"]["sha256"], result["observer"]["sha256"]],
        }
        views.append(result)
    return {"commit": commit, "producer": producer, "views": views}


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("artifact_dir", type=Path)
    parser.add_argument("--commit", required=True)
    parser.add_argument("--producer", required=True)
    args = parser.parse_args(argv)
    try:
        index = convert(args.artifact_dir, args.commit, args.producer)
    except (OSError, ValueError, KeyError) as error:
        print(f"body_views: {error}", file=sys.stderr)
        return 1
    print(json.dumps(index, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
