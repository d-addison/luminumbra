"""Common evidence checks for multiplayer process runs."""

from __future__ import annotations

import hashlib
import json
from pathlib import Path


def require(condition: bool, reason: str) -> None:
    if not condition:
        raise ValueError(reason)


def read_json(path: Path) -> dict:
    def unique(pairs):
        result = {}
        for key, value in pairs:
            require(key not in result, f"{path}: duplicate field {key}")
            result[key] = value
        return result

    def invalid(value):
        raise ValueError(f"{path}: invalid number {value}")

    data = json.loads(path.read_text(encoding="utf-8"), object_pairs_hook=unique,
                      parse_constant=invalid)
    require(isinstance(data, dict), f"{path}: expected an object")
    return data


def digest(path: Path) -> str:
    result = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            result.update(block)
    return result.hexdigest()


def write_json(path: Path, record: dict) -> None:
    """Publish only a complete record in a fresh location."""
    text = json.dumps(record, allow_nan=False, indent=2, sort_keys=True) + "\n"
    with path.open("x", encoding="utf-8") as output:
        output.write(text)


def trace(rows: list) -> dict[int, int]:
    result = {}
    last = 0
    require(isinstance(rows, list) and bool(rows), "missing world hashes")
    for row in rows:
        require(isinstance(row, list) and len(row) == 2, "expected tick and world hash")
        tick, value = row
        require(type(tick) is int and last < tick < 2**64, "out of order hash tick")
        require(isinstance(value, str) and value.isascii() and value.isdecimal()
                and 0 < int(value) < 2**64 and value == str(int(value)), "invalid world hash")
        result[tick] = int(value)
        last = tick
    return result


def match_worlds(host: dict, guest: dict, minimum: int) -> int:
    expected = trace(host["hashes"])
    actual = trace(guest["hashes"])
    require(len(actual) >= minimum, "too few verified guest ticks")
    for tick, value in actual.items():
        require(expected.get(tick) == value, f"world mismatch at tick {tick}")
    return len(actual)
