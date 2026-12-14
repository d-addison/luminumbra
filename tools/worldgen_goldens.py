"""Explicitly refresh the shipping digest fixture from a reviewed terrain_report."""
import argparse
import json
from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[1]


def digests(report):
    names = {path.stem for path in (ROOT / "worlds/atlas/presets").glob("*.json")}
    if set(report) != names:
        raise ValueError("report must contain exactly the shipping catalog")
    result = {}
    for name, rows in report.items():
        if set(rows) != {"424242", "8675309", "1337"}:
            raise ValueError(f"{name} requires all three qualification seeds")
        hashes = {seed: row["digest"] for seed, row in rows.items()}
        if len(set(hashes.values())) != 3 or not all(
                re.fullmatch("[0-9a-f]{16}", value) for value in hashes.values()):
            raise ValueError(f"invalid or repeated digest for {name}")
        result[name] = hashes
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("report", type=Path)
    args = parser.parse_args()
    pins = digests(json.loads(args.report.read_text(encoding="utf-8")))
    output = ROOT / "test/fixtures/worldgen/digests.json"
    output.write_text(json.dumps(pins, sort_keys=True, indent=2) + "\n", encoding="utf-8")
