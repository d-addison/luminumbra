"""Run the server app as one host and two joining processes, and compare their worlds.

Also runs the lockstep mode with a link that is lost twice.
"""

import json
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import tempfile

SOURCE = Path(__file__).resolve().parents[2]
DROPS = 2
# The memory checker makes the server several times slower, so that build passes a longer limit.
LIMIT = int(sys.argv[2]) if len(sys.argv) > 2 else 450


def make_root(directory):
    root = Path(directory)
    root.mkdir()
    shutil.copytree(SOURCE / "data/common", root / "data/common")
    shutil.copytree(SOURCE / "worlds/atlas/presets", root / "worlds/atlas/presets")
    return root


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def sessions(server, scratch):
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        port = str(probe.getsockname()[1])
    running = []

    def start(name, *arguments):
        root = make_root(Path(scratch) / name)
        artifact = root / "trace.json"
        command = [server, "--root", str(root), "--no-audio", "--seed", "1337", "--session",
                   "--port", port, "--artifact", str(artifact), *arguments]
        running.append(subprocess.Popen(command, cwd=root))
        return artifact

    try:
        traces = [start("host", "--net-host", "--avatars", "1", "--clients", "2",
                        "--session-until-empty", "--ticks", "12000")]
        for name in ("first", "second"):
            traces.append(start(name, "--net-join", "--host", "127.0.0.1", "--ticks", "450",
                                "--session-drops", str(DROPS)))
        for process in reversed(running):
            code = process.wait(timeout=LIMIT)
            require(code == 0, f"A server process failed with {code}")
    finally:
        for process in running:
            if process.poll() is None:
                process.kill()
                process.wait()
    return [json.loads(path.read_text(encoding="utf-8")) for path in traces]


def check_sessions(host, *guests):
    require(host["most_avatars"] == 3, f"Avatars at most: {host['most_avatars']}, not 3")
    require(host["avatars"] == 1, f"{host['avatars']} avatars are left, not 1")
    checkpoints = host["checkpoints"]
    require(checkpoints, "The host reported no checkpoint")
    for checkpoint in checkpoints:
        require(not checkpoint["error"], checkpoint["error"])
        require(0 < checkpoint["captured_bytes"] <= 128 << 20, "Checkpoint out of bounds")
        print("checkpoint", json.dumps(checkpoint))
    print("slowest host tick ms", host["slowest_tick_ms"])
    expected = dict(host["hashes"])
    require(len({guest["player"] for guest in guests}) == len(guests), "Players share an identity")
    for guest in guests:
        epochs = guest["epochs"]
        require(guest["finished"], "A guest did not finish")
        require(len(epochs) == DROPS + 1 and epochs == sorted(set(epochs)), f"Epochs {epochs}")
        hashes = guest["hashes"]
        require(len(hashes) >= 10, "Too few hashed ticks")
        for tick, value in hashes:
            require(expected.get(tick) == value, f"The worlds differ at tick {tick}")
        print(f"player {guest['player']}: matched {len(hashes)} hashed ticks, epochs {epochs}")


def lockstep(server, scratch):
    root = make_root(Path(scratch) / "lockstep")
    artifact = root / "lockstep.json"
    subprocess.run([server, "--root", str(root), "--no-audio", "--seed", "1337",
                    "--lockstep-loopback", "--lockstep-drops", str(DROPS), "--ticks", "120",
                    "--artifact", str(artifact)], cwd=root, check=True, timeout=LIMIT)
    result = json.loads(artifact.read_text(encoding="utf-8"))
    require(result["reconnects"] == DROPS and result["end_hashes_equal"], f"Lockstep: {result}")


def main():
    server = str(Path(sys.argv[1]).resolve())
    with tempfile.TemporaryDirectory() as scratch:
        check_sessions(*sessions(server, scratch))
        lockstep(server, scratch)


if __name__ == "__main__":
    main()
