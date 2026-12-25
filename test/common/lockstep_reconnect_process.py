"""Run the two ends of a lockstep session, whose link breaks, in separate processes."""

from pathlib import Path
import subprocess
import sys
import tempfile
import time


def main():
    command = [
        str(Path(sys.argv[1]).resolve()),
        "--gtest_filter=LockstepReconnectTcp.FiveLostLinksOverTcp",
    ]
    running = []

    def start(scratch, name, role):
        directory = Path(scratch) / name
        directory.mkdir()
        (directory / "reconnect.role").write_text(role, encoding="utf-8")
        process = subprocess.Popen(command, cwd=directory)
        running.append(process)
        return directory, process

    with tempfile.TemporaryDirectory() as scratch:
        try:
            home, host = start(scratch, "host", "host")
            deadline = time.monotonic() + 30
            while not (home / "port.txt").exists():
                if host.poll() is not None or time.monotonic() > deadline:
                    raise RuntimeError("The host did not start")
                time.sleep(0.05)
            port = (home / "port.txt").read_text(encoding="utf-8")
            guest_home, guest = start(scratch, "guest", f"guest {port}")
            for process in (guest, host):
                if process.wait(timeout=90) != 0:
                    raise RuntimeError(f"A process failed with {process.returncode}")
        finally:
            for process in running:
                if process.poll() is None:
                    process.kill()
                    process.wait()
        trace = (home / "trace.txt").read_text(encoding="utf-8")
        if trace != (guest_home / "trace.txt").read_text(encoding="utf-8"):
            raise RuntimeError("The two processes disagree")
        lines = trace.splitlines()
        # One hash of the start and one every 30 ticks up to tick 600.
        ticks = [line.split()[0] for line in lines[:-1]]
        if ticks != [str(tick) for tick in range(0, 601, 30)] or lines[-1] != "links 6":
            raise RuntimeError(f"Unexpected trace: {lines[-1:]}, {len(lines)} lines")
        print(f"matched {len(lines) - 1} checkpoints over 6 links")


if __name__ == "__main__":
    main()
