#!/usr/bin/env python3
"""Fail closed unless the staged client and server report the release identity.

The release workflow builds each binary package from the signed tag. This check runs the
installed client and server with --version-json and --version and requires that both
report the tag's version and the tag's commit, so a package built from the wrong
VERSION, a stale build, or a different commit cannot be attached to a release.
"""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import subprocess
import sys
import threading
import time

sys.path.append(str(Path(__file__).resolve().parent))
import validate_release_gates as gates


BINARIES = ("luminumbra_client_app", "luminumbra_server_app")
IDENTITY_KEYS = frozenset({"version", "numeric", "prerelease", "git_sha", "authority_rules_revision"})
OUTPUT_LIMIT = gates.RECORD_LIMIT
READ_CHUNK = 64 * 1024


def run_binary(command: list[str], timeout: float, limit: int | None = None) -> tuple[int, bytes]:
    """Run one bounded invocation; a hang, launch error or oversized output is a failure.

    Stdout is read in a helper thread that stops after limit + 1 bytes, so a binary that
    streams forever is killed and reaped as soon as it passes the cap instead of filling
    runner memory until the timeout. One code path serves POSIX and Windows pipes.
    """
    label = f"{Path(command[0]).name} {command[1]}"
    limit = OUTPUT_LIMIT if limit is None else limit
    try:
        process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                   stderr=subprocess.DEVNULL, bufsize=0)
    except OSError as error:
        raise gates.GateError(f"{Path(command[0]).name} could not start: {error}") from error
    chunks: list[bytes] = []
    finished = threading.Event()

    def read_capped() -> None:
        received = 0
        try:
            while received <= limit:
                chunk = process.stdout.read(min(READ_CHUNK, limit + 1 - received))
                if not chunk:
                    break
                chunks.append(chunk)
                received += len(chunk)
        except (OSError, ValueError):
            pass
        finally:
            finished.set()

    reader = threading.Thread(target=read_capped, daemon=True)
    reader.start()
    deadline = time.monotonic() + timeout
    failure = None
    try:
        if not finished.wait(timeout):
            failure = f"{label} timed out"
        elif sum(map(len, chunks)) > limit:
            failure = f"{label} printed more than {limit} bytes"
        else:
            try:
                process.wait(max(0.0, deadline - time.monotonic()))
            except subprocess.TimeoutExpired:
                failure = f"{label} timed out"
    finally:
        if process.poll() is None:
            process.kill()
        process.wait()
        reader.join(5.0)
        if not reader.is_alive():
            process.stdout.close()
    if failure is not None:
        raise gates.GateError(failure)
    # The Windows C runtime writes text-mode newlines as CRLF.
    return process.returncode, b"".join(chunks).replace(b"\r\n", b"\n")


def binary_path(root: Path, name: str) -> Path:
    suffix = ".exe" if os.name == "nt" else ""
    path = root / "bin" / f"{name}{suffix}"
    gates.require(path.is_file(), f"staged binary is missing: bin/{path.name}")
    return path


def binary_identity(path: Path, version: str, commit: str, run=run_binary, timeout: float = 30.0) -> dict:
    """Return the verified --version-json identity of one staged binary."""
    code, raw = run([str(path), "--version-json"], timeout)
    gates.require(code == 0, f"{path.name} --version-json exited {code}")
    gates.require(len(raw) <= OUTPUT_LIMIT and raw.endswith(b"\n") and raw.count(b"\n") == 1,
                  f"{path.name} --version-json must print one JSON line")
    identity = gates.parse_json(raw, OUTPUT_LIMIT)
    gates.require(type(identity) is dict and set(identity) == IDENTITY_KEYS,
                  f"{path.name} --version-json must contain exactly {sorted(IDENTITY_KEYS)}")
    revision = identity["authority_rules_revision"]
    gates.require(type(revision) is int and revision >= 0, f"{path.name} authority_rules_revision")
    sha = identity["git_sha"]
    core = gates.parse_release_version(version).core
    # A tagged build reports the version exactly. An untagged build of the same commit
    # appends +sha; a -dev build never matches, so it cannot ship as a release.
    gates.require(type(identity["version"]) is str and identity["numeric"] == core
                  and identity["version"] in (version, f"{version}+{sha}"),
                  f"{path.name} reports version {identity['version']!r}, not {version}")
    gates.require(type(sha) is str and gates.VERDICT_SHA.fullmatch(sha) is not None
                  and commit.lower().startswith(sha),
                  f"{path.name} reports git_sha {sha!r}, not a prefix of the release commit")
    code, plain = run([str(path), "--version"], timeout)
    expected = f"{identity['version']} git_sha={sha} authority_rules_revision={revision}\n"
    gates.require(code == 0 and plain == expected.encode("utf-8"),
                  f"{path.name} --version disagrees with --version-json")
    return identity


def check_root(root: Path, version: str, commit: str, run=run_binary, timeout: float = 30.0) -> dict:
    gates.parse_release_version(version)
    gates.require(gates.SHA.fullmatch(commit) is not None, "commit must be full 40-hex")
    identities = {name: binary_identity(binary_path(root, name), version, commit, run, timeout)
                  for name in BINARIES}
    first, second = identities.values()
    gates.require(first == second, "client and server report different identities")
    return first


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, required=True, help="install prefix holding bin/")
    parser.add_argument("--version", required=True, help="release version without the leading v")
    parser.add_argument("--commit", required=True, help="full 40-hex release commit")
    parser.add_argument("--timeout", type=float, default=30.0)
    args = parser.parse_args(argv)
    try:
        identity = check_root(args.root, args.version, args.commit, timeout=args.timeout)
    except gates.GateError as error:
        print(f"binary identity check: FAIL: {error}", file=sys.stderr)
        return 1
    print(f"binary identity check: PASS {identity['version']} {identity['git_sha']}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
