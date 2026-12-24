"""Join one running host from other processes over TCP and compare their world hashes."""

from pathlib import Path
import subprocess
import sys
import tempfile
import time


def main():
    command = [
        str(Path(sys.argv[1]).resolve()),
        "--gtest_filter=SessionJoinWorldTest.JoinsOverTcp",
    ]
    running = []

    def start(scratch, name, role):
        directory = Path(scratch) / name
        directory.mkdir()
        (directory / "join.role").write_text(role, encoding="utf-8")
        process = subprocess.Popen(command, cwd=directory)
        running.append(process)
        return directory, process

    def finish(process):
        if process.wait(timeout=110) != 0:
            raise RuntimeError(f"A process failed with {process.returncode}")

    def trace(path):
        return dict(line.split() for line in path.read_text(encoding="utf-8").splitlines())

    with tempfile.TemporaryDirectory() as scratch:
        try:
            home, host = start(scratch, "host", "host")
            deadline = time.monotonic() + 60
            while not (home / "port.txt").exists():
                if host.poll() is not None or time.monotonic() > deadline:
                    raise RuntimeError("The host did not start")
                time.sleep(0.05)
            port = (home / "port.txt").read_text(encoding="utf-8")
            # This one dies in the middle of its join. The host must keep no trace of it.
            finish(start(scratch, "abort", f"abort {port}")[1])
            joined = [start(scratch, name, f"join {port}") for name in ("first", "second")]
            for _, process in joined:
                finish(process)
            if host.poll() is not None:
                raise RuntimeError("The host stopped early")
            (home / "finish").touch()
            finish(host)
        finally:
            for process in running:
                if process.poll() is None:
                    process.kill()
                    process.wait()
        if (home / "activations.txt").read_text(encoding="utf-8") != "2":
            raise RuntimeError("Expected exactly two activations")
        expected = trace(home / "host.txt")
        for directory, _ in joined:
            actual = trace(directory / "joined.txt")
            if len(actual) < 10 or any(expected.get(tick) != value for tick, value in actual.items()):
                raise RuntimeError(f"Authority mismatch in {directory.name}")
            print(f"{directory.name}: matched {len(actual)} hashed ticks")


if __name__ == "__main__":
    main()
