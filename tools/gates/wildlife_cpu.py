"""Measure paired fixed-tick overhead with and without wildlife bounds."""
import os
import re
import statistics
import subprocess
import sys


def main(binary):
    result = subprocess.run(
        [binary, "--gtest_filter=GameSessionCreatures.WildlifeWorkIsBoundedByRosterAndPlayers"],
        env={**os.environ, "LUM_WILDLIFE_SAMPLES": "1"},
        stdout=subprocess.PIPE, text=True, check=True,
    )
    pairs = re.findall(r"^wildlife_us (\d+\.\d+) (\d+\.\d+)$", result.stdout, re.M)
    if len(pairs) != 1000:
        raise SystemExit(f"Expected 1000 pairs, got {len(pairs)}")
    samples = [float(after) - float(before) for before, after in pairs]
    p95 = sorted(samples)[949]
    print(f"64 animals, two players, 1000 paired ticks, "
          f"median {statistics.median(samples):.3f} us, p95 {p95:.3f} us")
    return int(p95 > 500)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1]))
