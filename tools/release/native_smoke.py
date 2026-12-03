#!/usr/bin/env python3
"""Run the build-tree Windows release smoke and retain bounded observations."""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import re
import stat
import subprocess
import sys
import time

sys.path.append(str(Path(__file__).resolve().parent))
import validate_release_gates as gates


ROOT = Path(__file__).resolve().parents[2]


def host_platform() -> dict:
    return {"system": platform.system(), "release": platform.release(), "machine": platform.machine()}


def read_regular(path: Path, limit: int) -> bytes:
    """Open once, refuse special files, and bound artifact reads before parsing."""
    with gates.open_regular_file(path) as (stream, _):
        data = stream.read(limit + 1)
    if len(data) > limit:
        raise ValueError(f"artifact exceeds limit: {path.name}")
    return data


def read_object(path: Path, limit=gates.RECORD_LIMIT):
    try:
        value = gates.parse_json(read_regular(path, limit), limit)
        return value if type(value) is dict else None
    except (OSError, ValueError):
        return None


def empty_evidence(index: int) -> dict:
    evidence = {"shutdown": None, "crash_files": [], "timed_out": False, "internal_error": ""}
    if index == 0:
        evidence.update(menu_captured=False, version_json="")
    elif index == 1:
        evidence["verdict_json"] = ""
    else:
        evidence["phase"] = None
    return evidence


def step_arguments(index: int, directory: Path, session: Path, runtime_root: Path,
                   timeout: float) -> list[str]:
    flags = ["--hidden-window", "--no-audio", "--no-ui", "--hang-watchdog-seconds",
             str(max(1, math.ceil(timeout))), "--crash-dir", str(directory / "crashes"),
             "--runtime-artifact-dir", str(directory / "artifacts"),
             "--runtime-root", str(runtime_root), "--save-root", str(directory / "saves")]
    if index == 0:
        # --no-ui suppresses RmlUi creation, but MenuCaptureContentReady requires
        # a visible main_menu document. Use screenshot mode with UI enabled for
        # this step: ui-main_menu.ppm proves the menu settled before clean quit.
        flags.remove("--no-ui")
        flags += ["--ui-screenshot", "main_menu", "--ui-screenshot-dir", str(directory / "menu")]
    elif index == 1:
        flags += ["--auto-create-world", "--auto-enter-world", "--world-preset", "default",
                  "--readiness-timeout", "120", "--timelapse-frames", "97",
                  "--timelapse-daystep", str(1 / 96), "--timelapse-tod", "0",
                  "--timelapse-ticks", "60", "--timelapse-weather", "clear",
                  "--timelapse-dir", str(directory / "timelapse"),
                  "--verdict-out", str(directory / "verdict.json")]
    else:
        flags += ["--scenario", "persistence_roundtrip_smoke", "--persistence-phase",
                  "save" if index == 2 else "load", "--persistence-session-dir", str(session)]
        if index == 2:
            flags += ["--auto-create-world", "--auto-enter-world"]
    return flags


def invoke(command: list[str], directory: Path, timeout: float, env: dict) -> tuple[int, bool]:
    # Logs go directly to files, never an unbounded PIPE buffer. Popen.kill uses
    # TerminateProcess on Windows; wait reaps the process before artifacts open.
    with (directory / "stdout.log").open("wb") as stdout, (directory / "stderr.log").open("wb") as stderr:
        with subprocess.Popen(command, cwd=ROOT, env=env, stdout=stdout, stderr=stderr) as process:
            try:
                return process.wait(timeout=timeout), False
            except subprocess.TimeoutExpired:
                process.kill()
                return process.wait(), True
            except BaseException:
                process.kill()
                process.wait()
                raise


def observe(record: dict, index: int, directory: Path) -> None:
    step = record["steps"][index]
    evidence = step["evidence"]
    # A fresh output directory prevents stale crash, phase, verdict or menu proof.
    with os.scandir(directory / "crashes") as entries:
        for entry in entries:
            if len(evidence["crash_files"]) == 64:
                break
            evidence["crash_files"].append(entry.name)
    evidence["crash_files"].sort()
    shutdown = read_object(directory / "artifacts" / "shutdown.json")
    if (shutdown is not None and type(shutdown.get("schema")) is str
            and type(shutdown.get("complete")) is bool and type(shutdown.get("jobs_drained")) is bool):
        evidence["shutdown"] = {key: shutdown[key] for key in ("schema", "complete", "jobs_drained")}
    step["clean_quit"] = step["exit_code"] == 0 and evidence["shutdown"] == {
        "schema": "luminumbra.shutdown.v1", "complete": True, "jobs_drained": True}
    if index == 0:
        try:
            evidence["menu_captured"] = read_regular(directory / "menu" / "ui-main_menu.ppm", 64 * 1024 * 1024).startswith(b"P6")
        except (OSError, ValueError):
            pass
    elif index == 1:
        try:
            raw = read_regular(directory / "verdict.json", gates.VERDICT_LIMIT)
            evidence["verdict_json"] = raw.decode("utf-8")
        except (OSError, ValueError, UnicodeError):
            raw = b""
        records = gates.smoke_frame_records(raw)
        record["frames"] = gates.smoke_frames(records, hashlib.sha256(raw).hexdigest() if raw else "")
    else:
        phase = "save" if index == 2 else "load"
        artifact = read_object(directory / "artifacts" / f"persistence-runtime-roundtrip-phase-{phase}.json")
        keys = ["schema", "phase", "world_hash"] + (["edited_chunk_ids"] if index == 2 else [])
        if (artifact is not None and all(type(artifact.get(key)) is str for key in keys[:3])
                and (index != 2 or (type(artifact.get("edited_chunk_ids")) is list
                     and len(artifact["edited_chunk_ids"]) <= 65536
                     and all(type(item) is str and re.fullmatch(r"[0-9]{1,20}", item)
                             for item in artifact["edited_chunk_ids"])))):
            evidence["phase"] = {key: artifact[key] for key in keys}


def copy_runtime_file(source: Path, destination: Path, started: float, budget: float) -> tuple[str, int]:
    """Hash the bytes written to an exclusively created private copy, in 1 MiB blocks."""
    with gates.open_regular_file(source) as (stream, info):
        gates.require(info.st_size > 0, "runtime file must be a nonempty regular file")
        digest = hashlib.sha256()
        remaining = info.st_size
        with destination.open("xb") as target:
            while remaining:
                if time.monotonic() - started >= budget:
                    raise TimeoutError("client copying exceeded time budget")
                block = stream.read(min(1024 * 1024, remaining))
                gates.require(bool(block), "runtime file changed during copy")
                gates.require(target.write(block) == len(block), "partial runtime copy")
                digest.update(block)
                remaining -= len(block)
            gates.require(not stream.read(1), "runtime file grew during copy")
        os.chmod(destination, stat.S_IMODE(info.st_mode))
        return digest.hexdigest(), info.st_size


def snapshot_client(client: Path, directory: Path, started: float, budget: float) -> tuple[Path, str, int]:
    # mkdir is exclusive; never adopt an existing directory or link. Only this
    # run writes these files. No handles remain open when Windows launches them.
    directory.mkdir(mode=0o700)
    executable = directory / client.name
    digest, size = copy_runtime_file(client, executable, started, budget)
    # CMake stages app-local Windows dependencies beside the executable. Resource
    # trees still use --runtime-root and cwd=ROOT. Scan at most 4096 sibling entries
    # (including non-DLLs); copy sequentially under the run's existing deadline.
    libraries = []
    with os.scandir(client.parent) as entries:
        for count, entry in enumerate(entries, 1):
            gates.require(count <= 4096, "runtime directory has too many entries")
            if time.monotonic() - started >= budget:
                raise TimeoutError("runtime directory scan exceeded time budget")
            if entry.name.lower().endswith(".dll") and entry.name != client.name:
                libraries.append(entry.name)
    for name in sorted(libraries):
        copy_runtime_file(client.parent / name, directory / name, started, budget)
    return executable, digest, size


def run_smoke(client: Path, version: str, commit: str, out: Path, time_budget_seconds=1500,
              step_timeout_seconds=360, *, client_launcher=(), dry_print=False,
              platform_probe=host_platform) -> dict:
    """Accept an argv prefix and a platform metadata callable for offline fixtures."""
    out = out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    client = client.resolve()
    gates.parse_release_version(version)
    gates.require(gates.SHA.fullmatch(commit) is not None, "commit must be full 40-hex")
    for value in (time_budget_seconds, step_timeout_seconds):
        gates.require(type(value) in (int, float) and math.isfinite(value) and value >= 0.001,
                      "timeouts must be finite positive seconds")
    command = [*map(str, client_launcher), str(client)]
    session = out / "persistence-session"
    if dry_print:
        for index, name in enumerate(gates.SMOKE_STEP_IDS):
            print(json.dumps(command + step_arguments(index, out / name, session, ROOT, step_timeout_seconds)))
        return {}
    started = time.monotonic()
    report = {"schema": gates.SMOKE_SCHEMA, "gate": gates.GATE_IDS[-1], "version": version,
              "commit": commit.lower(), "result": "internal-error", "failure": "",
              "platform": dict.fromkeys(gates.SMOKE_PLATFORM_KEYS, ""),
              "time_budget_seconds": time_budget_seconds, "elapsed_ms": 0,
              "client": {"name": client.name, "sha256": "", "size": 0,
                         "version": "", "numeric": "", "git_sha": ""},
              "frames": gates.smoke_frames([]), "steps": [
                  {"id": name, "status": "skipped", "failure": "", "exit_code": None,
                   "duration_ms": None, "timeout_seconds": step_timeout_seconds,
                   "clean_quit": False, "evidence": empty_evidence(index)}
                  for index, name in enumerate(gates.SMOKE_STEP_IDS)]}
    index = 0
    step_started = started
    env = os.environ.copy()
    env.pop("LUMIN_CAPTURE_DIAGNOSTICS", None)
    env.pop("LUMINUMBRA_VISUAL_SWEEP", None)
    env["LUMIN_MOON"] = "1"
    try:
        host = platform_probe()
        gates.require(type(host) is dict and set(host) == set(gates.SMOKE_PLATFORM_KEYS)
                      and all(type(value) is str for value in host.values()), "smoke platform metadata")
        report["platform"] = dict(host)
        gates.validate_smoke_platform(host)
        # Reusing an output tree would admit stale session markers. Refuse it.
        gates.require(not os.path.lexists(session) and not any(os.path.lexists(out / name) for name in gates.SMOKE_STEP_IDS),
                      "output must be fresh")
        executable, digest, size = snapshot_client(client, out / "client", started, time_budget_seconds)
        report["client"].update(sha256=digest, size=size)
        command = [*map(str, client_launcher), str(executable)]
        for index, step in enumerate(report["steps"]):
            step_started = time.monotonic()
            step["status"] = "fail"
            directory = out / step["id"]
            directory.mkdir()
            for child in ("artifacts", "crashes", "saves"):
                (directory / child).mkdir()
            if index == 3:
                # The load scenario reads the save-phase chunk restriction from
                # its own artifact directory, independently of the session files.
                phase_name = "persistence-runtime-roundtrip-phase-save.json"
                saved = read_regular(out / "save" / "artifacts" / phase_name, gates.RECORD_LIMIT)
                (directory / "artifacts" / phase_name).write_bytes(saved)
            # Unlink even in fresh directories: shutdown proof belongs to this launch.
            (directory / "artifacts" / "shutdown.json").unlink(missing_ok=True)
            remaining = time_budget_seconds - (time.monotonic() - started)
            if remaining <= 0:
                step["evidence"]["timed_out"] = True
            else:
                if index == 0:
                    code, timed_out = invoke(command + ["--version-json"], directory,
                                             min(step_timeout_seconds, remaining), env)
                    if timed_out or code != 0:
                        step["evidence"]["timed_out"] = timed_out
                        step["exit_code"] = code
                    else:
                        raw = read_regular(directory / "stdout.log", gates.RECORD_LIMIT).decode("utf-8")
                        step["evidence"]["version_json"] = raw
                        identity = gates.parse_json(raw.encode(), gates.RECORD_LIMIT)
                        report["client"].update(version=gates.smoke_client_version(identity, version),
                                                 numeric=identity["numeric"], git_sha=identity["git_sha"])
                        gates.require(type(identity["git_sha"]) is str
                                      and gates.VERDICT_SHA.fullmatch(identity["git_sha"]) is not None
                                      and commit.lower().startswith(identity["git_sha"]), "client.git_sha mismatch")
                        (directory / "version.json").write_text(raw, encoding="utf-8")
                remaining = min(step_timeout_seconds - (time.monotonic() - step_started),
                                time_budget_seconds - (time.monotonic() - started))
                if remaining <= 0:
                    step["evidence"]["timed_out"] = True
                if not step["evidence"]["timed_out"] and step["exit_code"] is None:
                    step["exit_code"], step["evidence"]["timed_out"] = invoke(
                        command + step_arguments(index, directory, session, ROOT, remaining), directory, remaining, env)
                    observe(report, index, directory)
            finished = time.monotonic()
            step["duration_ms"] = int((finished - step_started) * 1000)
            if finished - started >= time_budget_seconds or finished - step_started >= step_timeout_seconds:
                step["evidence"]["timed_out"] = True
            result = gates.smoke_step_result(report, index)
            step["status"] = "pass" if result == "pass" else "fail"
            step["failure"] = "" if result == "pass" else result
            if result != "pass":
                break
    except TimeoutError:
        step = report["steps"][index]
        step.update(status="fail", failure="hang", duration_ms=int((time.monotonic() - step_started) * 1000))
        step["evidence"]["timed_out"] = True
    except Exception as error:
        step = report["steps"][index]
        step.update(status="fail", failure="internal-error",
                    duration_ms=int((time.monotonic() - step_started) * 1000))
        step["evidence"]["internal_error"] = f"{type(error).__name__}: {error}"[:400]
    finally:
        report["elapsed_ms"] = int((time.monotonic() - started) * 1000)
        report["result"] = gates.derive_smoke_result(report)
        report["failure"] = next((f"{step['id']}: {step['failure']}" for step in report["steps"]
                                  if step["status"] == "fail"), "")
        if report["result"] == "internal-error":
            report["failure"] += ": " + report["steps"][index]["evidence"]["internal_error"]
        payload = json.dumps(report, indent=2, sort_keys=True, allow_nan=False) + "\n"
        (out / "smoke.json").write_text(payload, encoding="utf-8")
    return report


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    run = commands.add_parser("run")
    run.add_argument("--client", type=Path, required=True)
    run.add_argument("--version", required=True)
    run.add_argument("--commit", required=True)
    run.add_argument("--out", type=Path, required=True)
    run.add_argument("--time-budget-seconds", type=float, default=1500)
    run.add_argument("--step-timeout-seconds", type=float, default=360)
    run.add_argument("--dry-print", action="store_true")
    validate = commands.add_parser("validate")
    validate.add_argument("record", type=Path)
    validate.add_argument("--version")
    validate.add_argument("--commit")
    args = parser.parse_args()
    try:
        if args.command == "run":
            report = run_smoke(args.client, args.version, args.commit, args.out,
                               args.time_budget_seconds, args.step_timeout_seconds, dry_print=args.dry_print)
            return 0 if args.dry_print or report["result"] == "pass" else 1
        data = read_regular(args.record, gates.SMOKE_LIMIT)
        report = gates.parse_json(data, gates.SMOKE_LIMIT)
        gates.validate_smoke_record(data, args.record.name, args.version or report["version"],
                                    (args.commit or report["commit"],))
        gates.require(report["result"] == "pass", f"smoke result: {report['result']}")
        print("native smoke: PASS")
        return 0
    except (OSError, ValueError, KeyError, TypeError) as error:
        print(f"native smoke: FAIL: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
