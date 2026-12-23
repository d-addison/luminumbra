"""Exercise checkpoint transfer without shared process state or a shared world save."""

from pathlib import Path
import subprocess
import sys
import tempfile


def main():
    command = [
        str(Path(sys.argv[1]).resolve()),
        "--gtest_filter=RuntimeCheckpointTest.PopulatedWetContinuation",
    ]
    with tempfile.TemporaryDirectory() as scratch:
        producer = Path(scratch) / "producer"
        consumer = Path(scratch) / "consumer"
        producer.mkdir()
        consumer.mkdir()
        (producer / "checkpoint.produce").touch()
        subprocess.run(command, cwd=producer, check=True, timeout=80)
        transfer = (producer / "runtime.bin").read_bytes()
        expected = (producer / "uninterrupted.txt").read_bytes().splitlines()
        rows = [line.split() for line in expected]
        if (not transfer or len(rows) != 7 or len(rows[0]) != 1
                or any(len(row) != 2 for row in rows[1:])
                or any(len(value) != 16 for row in rows for value in row)
                or len({row[0] for row in rows}) < 2):
            raise RuntimeError("Incomplete producer evidence")
        (consumer / "checkpoint.consume").touch()
        (consumer / "runtime.bin").write_bytes(transfer)
        subprocess.run(command, cwd=consumer, check=True, timeout=80)
        actual = (consumer / "resumed.txt").read_bytes().splitlines()
        if expected != actual:
            raise RuntimeError(f"Authority mismatch {expected!r} vs {actual!r}")
        print(f"Matched {len(actual)} absolute ticks across processes, {len(transfer)} bytes")


if __name__ == "__main__":
    main()
