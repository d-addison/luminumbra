#!/usr/bin/env python3
"""Run one host and one joiner over GameNetworkingSockets on loopback (#85).

Needs a server built with -DLUMINUMBRA_ENABLE_GNS=ON. This is the only CI run
of the real GNS library: the unit tests of the shared socket code use a fake
SDK. It is one clean connection, not the fault and load matrix of #85.
"""

from __future__ import annotations

import argparse
import pathlib
import subprocess
import sys
import time

LISTENING = "gns-host: listening for client"
MIRRORED = "Real UDP replication confirmed"


class LoopbackError(Exception):
    pass


def read(path: pathlib.Path) -> str:
    return path.read_text(encoding="utf-8", errors="replace") if path.exists() else ""


def run(server: list[str], log_dir: pathlib.Path, port: int, ticks: int,
        listen_timeout: float, run_timeout: float) -> None:
    log_dir.mkdir(parents=True, exist_ok=True)
    host_log, join_log = log_dir / "gns-host.log", log_dir / "gns-join.log"
    common = ["--udp", "--port", str(port), "--ticks", str(ticks)]
    with host_log.open("wb") as host_out, join_log.open("wb") as join_out:
        host = subprocess.Popen([*server, "--net-host", "--avatars", "4", *common],
                                stdout=host_out, stderr=subprocess.STDOUT)
        try:
            # The host boots its world before it listens, so wait for the line.
            deadline = time.monotonic() + listen_timeout
            while LISTENING not in read(host_log):
                if host.poll() is not None:
                    raise LoopbackError(f"host exited {host.returncode} before listening")
                if time.monotonic() > deadline:
                    raise LoopbackError(f"host did not listen within {listen_timeout:g}s")
                time.sleep(0.1)
            try:
                joined = subprocess.run(
                    [*server, "--net-join", "--host", "127.0.0.1", *common],
                    stdout=join_out, stderr=subprocess.STDOUT, timeout=run_timeout, check=False)
                host.wait(timeout=run_timeout)
            except subprocess.TimeoutExpired as error:
                raise LoopbackError(f"did not finish within {run_timeout:g}s") from error
        finally:
            if host.poll() is None:
                host.kill()
                host.wait()
    if joined.returncode or host.returncode:
        raise LoopbackError(f"join exited {joined.returncode}, host exited {host.returncode}")
    if MIRRORED not in read(join_log):
        raise LoopbackError("joiner did not report a mirrored host")
    if f"gns-host: ran {ticks} ticks" not in read(host_log):
        raise LoopbackError(f"host did not report {ticks} ticks")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--server", required=True, help="GNS-enabled luminumbra_server_app")
    parser.add_argument("--log-dir", required=True, type=pathlib.Path)
    parser.add_argument("--port", type=int, default=27062)
    parser.add_argument("--ticks", type=int, default=60)
    parser.add_argument("--listen-timeout", type=float, default=180.0)
    parser.add_argument("--run-timeout", type=float, default=120.0)
    args = parser.parse_args(argv)
    try:
        run([args.server], args.log_dir, args.port, args.ticks,
            args.listen_timeout, args.run_timeout)
    except (LoopbackError, OSError) as error:
        print(f"gns-loopback: FAIL: {error}", file=sys.stderr)
        for name in ("gns-host.log", "gns-join.log"):
            print(f"--- {name}\n{read(args.log_dir / name)}", file=sys.stderr)
        return 1
    print("gns-loopback: host and joiner replicated over GNS UDP")
    return 0


if __name__ == "__main__":
    sys.exit(main())
