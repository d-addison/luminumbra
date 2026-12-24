#!/usr/bin/env python3
"""Refuse a pinned asset pack that is neither recorded as our own work nor owner-approved.

Every entry of "packs" in config/game-asset-packs.json carries a "provenance" record:

  our own work:   {"origin": "own-work", "made_by": "<tool, script or person in this project>"}
  anything else:  {"origin": "third-party", "author": ..., "license": ..., "source": "https://...",
                   "owner_approval": {"approved_by": ..., "date": "YYYY-MM-DD", "record": "https://..."}}

A free licence is not an approval: the owner decides what ships in the game.
"""

from __future__ import annotations

import argparse
import datetime
import json
from pathlib import Path
import sys

DEFAULT = Path(__file__).resolve().parents[2] / "config/game-asset-packs.json"


def text(value) -> bool:
    return isinstance(value, str) and bool(value.strip())


def link(value) -> bool:
    return text(value) and value.startswith("https://")


def day(value) -> bool:
    try:
        return text(value) and datetime.date.fromisoformat(value).isoformat() == value
    except ValueError:
        return False


OWN = {"made_by": text}
THIRD_PARTY = {"author": text, "license": text, "source": link}
APPROVAL = {"approved_by": text, "date": day, "record": link}


def defects(record: dict, fields: dict, label: str) -> list[str]:
    found = [f"{label}{key} is missing or malformed"
             for key, valid in fields.items() if not valid(record.get(key))]
    return found + [f"{label}{key} is not a known field" for key in sorted(set(record) - set(fields))]


def pack_errors(pack: dict) -> list[str]:
    record = pack.get("provenance")
    if not isinstance(record, dict):
        return ["has no provenance record"]
    record = dict(record)
    origin = record.pop("origin", None)
    if origin == "own-work":
        return defects(record, OWN, "provenance.")
    if origin != "third-party":
        return ['provenance.origin must be "own-work" or "third-party"']
    approval = record.pop("owner_approval", None)
    errors = defects(record, THIRD_PARTY, "provenance.")
    if not isinstance(approval, dict):
        return errors + ["is third-party work without the owner's approval"]
    return errors + defects(approval, APPROVAL, "provenance.owner_approval.")


def check(manifest: dict) -> list[str]:
    packs = manifest.get("packs")
    if not isinstance(packs, dict) or not packs:
        return ["the manifest pins no packs"]
    return [f"{name}: {error}" for name, pack in packs.items() for error in pack_errors(pack)]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--manifest", type=Path, default=DEFAULT)
    manifest = parser.parse_args().manifest
    errors = check(json.loads(manifest.read_text(encoding="utf-8")))
    for error in errors:
        print(f"asset provenance: {error}", file=sys.stderr)
    print(f"asset provenance: {'FAIL' if errors else 'PASS'} ({manifest})")
    return bool(errors)


if __name__ == "__main__":
    sys.exit(main())
