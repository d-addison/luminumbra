#!/usr/bin/env python3
"""Run isolated recovery diagnostics; never reset a host or a shared VM.

All 54 matrix cells are reported, including unselected and unavailable cells.
Only a child created here in its own session can be signaled, on deadline expiry.
"""
from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import json
import math
import os
import re
import shlex
import shutil
import signal
import stat
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from recovery_durability_evidence import CASES, MECHANISMS, LANES
import powerloss_model as model
import recovery_cell_validator as validator

SCHEMA = "luminumbra.recovery_qualification_run.v1"
DEFINITIONS = {
    "matching_restore": {"seed": True, "scenario": "update", "step": "crash-before-restoration-completion", "two_stops": True},
    "absent_create": {"seed": True, "scenario": "absent", "step": "crash-artifact-removed", "two_stops": True},
    "abort_previous_commit": {"seed": True, "scenario": "update", "step": "before-replace"},
    "abort_initial_creation": {"seed": False, "scenario": "create", "step": "before-replace"},
    "cleanup_committed_journal": {"seed": True, "scenario": "update", "step": "commit-point"},
    "cleanup_directory_retirement": {"seed": True, "scenario": "update", "step": "journal-unlinked"},
}
KILL_SIGNAL = getattr(signal, "SIGKILL", 9)
SYSTEM_DIRS = ("/usr", "/bin", "/sbin", "/lib", "/lib64", "/etc")


class CellUnevaluated(Exception):
    """An attempted diagnostic needs an unavailable recovery seam."""


class CellFailure(Exception):
    """An executed cell failed its protocol or checks."""


def write_json(path, data):
    Path(path).write_text(json.dumps(data, sort_keys=True, indent=2) + "\n", encoding="utf-8")


def child(command, *, cwd, env, timeout, output):
    """The only signal target is this invocation's own session leader/group."""
    started = time.monotonic()
    with Path(output).open("wb") as capture:
        process = subprocess.Popen(command, cwd=cwd, env=env, stdout=capture,
                                   stderr=subprocess.STDOUT, start_new_session=True)
        timed_out = False
        try:
            code = process.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            timed_out = True
            # Popen has not reaped the session leader, so its pid cannot be reused.
            try:
                os.killpg(process.pid, KILL_SIGNAL)
            except ProcessLookupError:
                pass  # The same owned child exited between the deadline and signal.
            code = process.wait()
    return {"command": command, "returncode": code, "signal": -code if code < 0 else None,
            "timed_out": timed_out, "duration_seconds": round(time.monotonic() - started, 6)}


def bwrap_command(cell, command, readonly, *, preload=None):
    result = ["bwrap", "--unshare-all", "--die-with-parent", "--new-session"]
    if preload:
        result += ["--setenv", "LD_PRELOAD", preload]
    for directory in SYSTEM_DIRS:
        if Path(directory).exists():
            result += ["--ro-bind", directory, directory]
    for directory in sorted(set(readonly)):
        if not any(Path(directory).is_relative_to(Path(system)) for system in SYSTEM_DIRS):
            result += ["--ro-bind", directory, directory]
    result += ["--proc", "/proc", "--dev", "/dev", "--bind", str(cell), str(cell),
               "--chdir", str(cell), "--"]
    return result + command


def sandbox_probe(out, preference, readonly, timeout, worker):
    if preference == "process":
        return "process", "explicit process sandbox"
    if not shutil.which("bwrap"):
        return (None if preference == "bwrap" else "process"), "bubblewrap unavailable"
    probe = out / "sandbox-probe"
    probe.mkdir()
    save = probe / "save"
    save.mkdir()
    env = {key: value for key, value in os.environ.items()
           if not key.startswith(("LUM_RQ_", "LUM_PL_", "LD_"))}
    env.update(TMPDIR=str(probe), LUM_RQ_DIR=str(save), LUM_RQ_MODE="seed",
               LUM_RQ_SCENARIO="update", LUM_RQ_KILL_STEP="before-replace", LUM_RQ_KILL_NTH="1",
               LUM_RQ_FAULT_STEP="", LUM_RQ_RESULT=str(probe / "result.json"))
    reason = ""
    # The signal probe uses the worker's own step hook, never an external signal.
    for invocation, expected in [([sys.executable, "-I", "-B", "-c", "pass"], 0), (worker, -9)]:
        command = bwrap_command(probe, invocation, readonly)
        result = child(command, cwd=probe, env=env, timeout=timeout, output=probe / "probe.log")
        if result["returncode"] != expected or result["timed_out"]:
            reason = "bubblewrap probe failed or cannot preserve observable SIGKILL status"
            break
    if reason:
        return (None if preference == "bwrap" else "process"), reason
    return "bwrap", "unprivileged isolation and SIGKILL observation probed"


def build_shim(out, timeout):
    if not sys.platform.startswith("linux"):
        return None, "durability shim requires Linux LD_PRELOAD"
    compiler = shutil.which("cc")
    if not compiler:
        return None, "missing cc compiler for the durability shim"
    directory = out / "shim"
    directory.mkdir()
    library = directory / "powerloss_shim.so"
    command = [compiler, "-shared", "-fPIC", "-O1", str(Path(__file__).with_name("powerloss_shim.c")),
               "-o", str(library), "-ldl"]
    environment = {key: value for key, value in os.environ.items()
                   if not key.startswith(("LUM_RQ_", "LUM_PL_", "LD_"))}
    environment["TMPDIR"] = str(directory)
    result = child(command, cwd=directory, env=environment, timeout=timeout,
                   output=directory / "build.log")
    if result["returncode"] or result["timed_out"]:
        return None, "shim build failed; see shim/build.log"
    return library, ""


def prepare_output(value):
    destination = Path(value).absolute()
    if any(part == ".." for part in destination.parts):
        raise ValueError("--out-dir must not contain parent traversal")
    # Refuse aliasing before any write. Empty directories outside checkouts only.
    for ancestor in (destination, *destination.parents):
        if ancestor.is_symlink():
            raise ValueError("--out-dir must not traverse symlinks")
        marker = ancestor / ".git"
        if marker.is_file() or marker.is_symlink() or (marker / "HEAD").exists():
            raise ValueError("--out-dir lies inside a source checkout")
    destination = destination.resolve()
    if destination.exists() and (not destination.is_dir() or any(destination.iterdir())):
        raise ValueError("--out-dir exists and is non-empty or is not a directory")
    destination.mkdir(parents=True, exist_ok=True)
    return destination


def hash_worker_file(path):
    # Executables may be larger than save members. Stream at most 1 GiB with a
    # 1 MiB buffer, verifying the same opened handle used for hashing.
    descriptor = os.open(path, os.O_RDONLY | getattr(os, "O_NONBLOCK", 0) | getattr(os, "O_NOFOLLOW", 0))
    digest = hashlib.sha256()
    total = 0
    with os.fdopen(descriptor, "rb") as handle:
        info = os.fstat(handle.fileno())
        if not stat.S_ISREG(info.st_mode) or info.st_size > 1024 * 1024 * 1024:
            raise ValueError("worker input is not a bounded regular file")
        for block in iter(lambda: handle.read(1024 * 1024), b""):
            total += len(block)
            if total > 1024 * 1024 * 1024:
                raise ValueError("worker input grew beyond bound")
            digest.update(block)
    return digest.hexdigest()


def worker_command(value):
    command = shlex.split(value)
    if not command:
        return [], "empty worker command", None
    if len(command) > 128 or sum(map(len, command)) > 32768:
        raise ValueError("worker command exceeds 128 arguments or 32768 characters")
    filters = [item for item in command if item.startswith("--gtest_filter=")]
    if filters and filters != ["--gtest_filter=RecoveryQualificationWorker.Run"]:
        raise ValueError("native worker filter must select only RecoveryQualificationWorker.Run")
    executable = shutil.which(command[0])
    if not executable:
        return command, "missing worker binary", None
    command[0] = str(Path(executable).resolve())
    if not any(argument.startswith("--gtest_filter=") for argument in command) and not any(
            argument.endswith(".py") for argument in command):
        command.append("--gtest_filter=RecoveryQualificationWorker.Run")
    # Bind flags and every command file, including a substituted Python script.
    inputs = []
    executable_hash = None
    for index, argument in enumerate(command):
        path = Path(argument)
        if path.is_file():
            command[index] = str(path.resolve())
            file_hash = hash_worker_file(command[index])
            inputs.append({"argument": command[index], "sha256": file_hash})
            if index == 0:
                executable_hash = file_hash
        else:
            inputs.append({"argument": argument})
    command_hash = hashlib.sha256(json.dumps(inputs, sort_keys=True, separators=(",", ":")).encode()).hexdigest()
    return command, "", {"executable_sha256": executable_hash, "command_sha256": command_hash}


def install_native_image(save, image, durable_ids):
    """Preserve the stopped cell's inodes. Never copy or rebind a journal."""
    live_ids = {}
    live = model.read_tree(save, identities=live_ids)
    # At before-replace, the staged index file may be flushed without its
    # directory entry. Preserve that volatile name outside the replay root.
    extra = sorted(live_ids.keys() - durable_ids.keys())
    if extra:
        name = extra[0]
        if len(extra) != 1 or name not in live or not re.fullmatch(r"snapshot\.json\.tmp\.[0-9]+\.[0-9]+", name):
            raise CellUnevaluated("identity-preserving replay cannot discard unexpected live names")
        del live[name]
        del live_ids[name]
    if live != image or live_ids != durable_ids:
        raise CellUnevaluated("identity-preserving replay requires matching durable bytes and device/inode identities")
    if extra:
        volatile = save.parent / "powerloss" / "volatile"
        volatile.mkdir()
        (save / extra[0]).rename(volatile / extra[0])
        installed = {}
        if model.read_tree(save, identities=installed) != image or installed != durable_ids:
            raise CellFailure("native image changed during installation")
    return extra


def abort_start(events, start, before, scenario):
    # Explicit abort runs in the writer. The destination may become durable
    # before the staging name disappears from the source directory. Require
    # the complete forward fixture, including the original (or absent) index.
    expected = dict(before)
    expected.update({"aether_state.efs": b"aether-new", "world_info.json": b"world-new"})
    if scenario == "absent_abort":
        expected["chunks/region/plant-entities.json"] = b"created-new"
    for sequence, image in model.durable_images(events, start):
        members = {path: data for path, data in image.items() if not path.startswith("journal/")}
        if members == expected:
            return sequence
    raise CellFailure("missing durable forward publication before abort")


def run_cell(cell, definition, mechanism, command, library, sandbox, readonly, timeout):
    cell_started = time.monotonic()
    cell.mkdir(parents=True)
    save = cell / "save"
    save.mkdir()
    (cell / "blobs").mkdir()
    (cell / "images").mkdir()
    (cell / "temp").mkdir()
    phases, logs, order_phases = [], [], []
    report = {"definition": definition, "sandbox": sandbox, "phases": phases,
              "step_path_filter": "before-replace selects snapshot.json only"}
    interrupted = None
    expected = None

    def events():
        return model.load_events(logs, cell / "blobs")

    def tree(name, image=None):
        image = model.read_tree(save) if image is None else image
        write_json(cell / "images" / f"{name}.tree.json", validator.receipt(image))
        return image

    def phase(name, mode, *, kill="", fault="", scenario=None, raw=None):
        number = len(phases)
        base = f"phase-{number}-{name}"
        log = cell / f"{base}.fsync.jsonl"
        result_path = cell / f"{base}.result.json"
        # Do not inherit injection, preload or loader options from the caller.
        env = {key: value for key, value in os.environ.items()
               if not key.startswith(("LUM_RQ_", "LUM_PL_", "LD_"))}
        env.update(LUM_RQ_DIR=str(save), LUM_RQ_MODE=mode,
                   LUM_RQ_SCENARIO=scenario or definition["scenario"],
                   LUM_RQ_KILL_STEP=kill, LUM_RQ_KILL_NTH="1", LUM_RQ_FAULT_STEP=fault,
                   LUM_RQ_RESULT=str(result_path), LUM_PL_LOG=str(log),
                   LUM_PL_BLOBS=str(cell / "blobs"), LD_PRELOAD=str(library), TMPDIR=str(cell / "temp"))
        invocation = raw if raw is not None else command
        launch_env = env
        if sandbox == "bwrap":
            # Only the worker should initialize the observer's event sequence.
            launch_env = env.copy()
            invocation = bwrap_command(cell, invocation, readonly, preload=launch_env.pop("LD_PRELOAD"))
        start_count = len(events()) if logs else 0
        live_paths = set(model.read_tree(save)) if mode == "recover" else set()
        result = child(invocation, cwd=cell, env=launch_env, timeout=timeout, output=cell / f"{base}.output.log")
        result.update(name=name, mode=mode, kill_step=kill, fault_step=fault,
                      environment={key: value for key, value in env.items()
                                   if key.startswith(("LUM_RQ_", "LUM_PL_")) or key in ("LD_PRELOAD", "TMPDIR")})
        phases.append(result)
        if log.exists():
            logs.append(log)
        if result["timed_out"]:
            raise CellFailure(f"{name}: own child exceeded phase deadline")
        observed = events()
        if mode in ("mutate", "recover", "seed"):
            kind = "restore" if mode == "recover" else "commit"
            if (scenario or "").endswith("_abort"):
                kind = "abort"
                start_count = abort_start(observed, start_count, before, scenario)
            order_phases.append({"kind": kind, "start": start_count, "end": len(observed),
                                 "live_paths": live_paths})
        if kill:
            if not log.exists():
                raise CellFailure(f"{name}: missing durability log at cut")
            if result["returncode"] != -KILL_SIGNAL:
                raise CellFailure(f"{name}: unreached injection point {kill}; expected SIGKILL (-9), got {result['returncode']}")
            return None
        if raw is not None:
            if not log.exists():
                raise CellFailure(f"{name}: missing image installation durability log")
            if result["returncode"]:
                raise CellFailure(f"{name}: image installation failed")
            return None
        if not result_path.exists():
            raise CellFailure(f"{name}: missing worker result after exit {result['returncode']}")
        if not log.exists():
            raise CellFailure(f"{name}: missing durability log")
        document = validator.worker_result(model.read_regular(result_path))
        result["worker_result"] = document
        if document["mode"] != mode:
            raise CellFailure(f"{name}: wrong worker result mode")
        if "recovery_identity" in report and document["recovery_identity"] != report["recovery_identity"]:
            raise CellFailure(f"{name}: worker changed recovery identity")
        if fault:
            if (not document["fault_armed"] or fault not in document["steps"] or document["success"]
                    or not document["errors"] or result["returncode"] <= 0):
                raise CellFailure(f"{name}: fault seam {fault} did not fail and retain recovery")
            if not document["journal_present"]:
                raise CellFailure(f"{name}: failed fault operation lost its recovery evidence")
        elif result["returncode"] != 0 or not document["success"] or document["fault_armed"] or document["errors"]:
            raise CellFailure(f"{name}: worker failed: {document['errors']}")
        return document

    try:
        protocol = phase("protocol", "inspect")
        report["recovery_identity"] = protocol["recovery_identity"]
        if definition["seed"]:
            phase("seed", "seed")
        before = tree("before")
        cleanup = definition["step"] in ("commit-point", "journal-unlinked")
        if mechanism == "injected_fault":
            fault = definition["step"]
            if definition["scenario"] in ("update", "create") and not cleanup and not definition.get("two_stops"):
                fault = "before-rollback"
            scenario = definition["scenario"] if cleanup else definition["scenario"] + "_abort"
            phase("fault", "mutate", fault=fault, scenario=scenario)
        else:
            initial_step = "before-replace" if definition.get("two_stops") else definition["step"]
            phase("mutate-stop", "mutate", kill=initial_step)
            if definition.get("two_stops"):
                phase("recovery-stop", "recover", kill=definition["step"])
        interrupted = tree("interrupted")
        if definition.get("two_stops") and mechanism != "injected_fault":
            if definition["scenario"] == "update" and interrupted.get(validator.INDEX) != before.get(validator.INDEX):
                raise CellFailure("matching restoration stop did not retain matching seeded index bytes")
            if definition["scenario"] == "absent" and "chunks/region/plant-entities.json" in interrupted:
                raise CellFailure("absent-create stop did not leave the created member absent")
        if cleanup:
            # The index's transaction id is generated by the engine. Retain its
            # exact committed bytes, and independently check known member bytes.
            expected_image = {path: interrupted[path] for path in (validator.INDEX, "aether_state.efs", "world_info.json")}
            if expected_image["aether_state.efs"] != b"aether-new" or expected_image["world_info.json"] != b"world-new":
                raise CellFailure("committed payload differs from scenario's independent expected bytes")
            validator.index_check(expected_image)
        else:
            expected_image = before
        expected = validator.receipt(expected_image)
        write_json(cell / "images" / "expected.tree.json", expected)
        if mechanism == "abrupt_vm_reset":
            durable_ids = {}
            image = model.durable_image(events(), identities=durable_ids)
            tree("powerloss", image)
            copy = cell / "powerloss" / "save"
            model.materialize(image, copy)
            validator.ledger_check(image)
            if report["recovery_identity"] == "native-device-inode":
                report["volatile_names"] = install_native_image(save, image, durable_ids)
            else:
                save = copy
            # Record real installation fsyncs separately from recovery.
            install = ("import os; from pathlib import Path; p=Path(os.environ['LUM_RQ_DIR']); "
                       "files=sorted(p.rglob('*')); "
                       "[os.close(fd) for f in files if f.is_file() for fd in [os.open(f,os.O_RDONLY)] if os.fsync(fd) is None]; "
                       "[os.close(fd) for d in sorted([p]+[f for f in files if f.is_dir()],key=lambda x:len(x.parts),reverse=True) "
                       "for fd in [os.open(d,os.O_RDONLY|os.O_DIRECTORY)] if os.fsync(fd) is None]")
            phase("image-install", "inspect", raw=[sys.executable, "-I", "-B", "-c", install])
        recovery = phase("recover", "recover")
        expected_outcome = "DiscardedStale" if cleanup else "RolledBack"
        allowed_outcomes = {expected_outcome}
        if definition["step"] == "journal-unlinked":
            allowed_outcomes.add("NothingToDo")
        if recovery.get("RecoveryOutcome") not in allowed_outcomes:
            raise CellFailure(f"recovery outcome {recovery.get('RecoveryOutcome')}, expected {expected_outcome}")
        retried = phase("recover-again", "recover")
        if retried.get("RecoveryOutcome") != "NothingToDo":
            raise CellFailure("second recovery was not idempotent NothingToDo")
        inspected = phase("inspect", "inspect")
        if inspected.get("journal_present") is not False:
            raise CellFailure("read-only final inspection still reports pending recovery")
        tree("after")
        checks = validator.validate(save, expected, events(), order_phases,
                                    interrupted=interrupted,
                                    require_retained=bool(definition.get("two_stops")))
    except CellUnevaluated as error:
        checks = {"passed": False, "unevaluated_reason": str(error),
                  "checks": [{"name": "powerloss_recovery", "status": "not_applicable", "reason": str(error)}]}
    except (CellFailure, OSError, ValueError, KeyError, TypeError, OverflowError, RecursionError) as error:
        try:
            observed = events() if logs else None
        except (OSError, ValueError, KeyError, TypeError, OverflowError, RecursionError):
            observed = None
        checks = validator.validate(save, expected, observed, order_phases, completed=False,
                                    interrupted=interrupted,
                                    require_retained=bool(definition.get("two_stops")))
        checks["passed"] = False
        checks["checks"].append({"name": "execution", "status": "failed", "reason": str(error)})
        if save.is_dir():
            try:
                tree("after")
            except (OSError, ValueError):
                pass
    write_json(cell / "validator.json", checks)
    report["worker_seconds"] = round(sum(item["duration_seconds"] for item in phases), 6)
    report["duration_seconds"] = round(time.monotonic() - cell_started, 6)
    write_json(cell / "cell.json", report)
    return checks, report["duration_seconds"]


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--worker", required=True)
    parser.add_argument("--out-dir", required=True)
    parser.add_argument("--candidate")
    parser.add_argument("--lanes", nargs="+", choices=LANES, default=list(LANES))
    parser.add_argument("--cells", nargs="+")
    parser.add_argument("--sandbox", choices=("auto", "bwrap", "process"), default="auto")
    parser.add_argument("--timeout-seconds", type=float, default=120)
    parser.add_argument("--jobs", type=int, default=1, help="cells to run at the same time")
    parser.add_argument("--require-complete", action="store_true")
    parser.add_argument("--require-linux-model", action="store_true",
                        help="require all 18 Linux cells including the six simulated resets")
    args = parser.parse_args(argv)
    allowed = {f"{case}.{mechanism}" for case in CASES for mechanism in MECHANISMS}
    if not math.isfinite(args.timeout_seconds) or args.timeout_seconds <= 0 or args.jobs < 1 or (args.cells and not set(args.cells) <= allowed):
        parser.error("invalid timeout, job count or cell selection")
    try:
        out = prepare_output(args.out_dir)
        command, unavailable, worker_identity = worker_command(args.worker)
        readonly = [str(Path(__file__).resolve().parent), str(Path(sys.executable).resolve().parent)]
        readonly += [str(Path(item).parent) for item in command if Path(item).is_absolute() and Path(item).is_file()]
        library = None
        sandbox = "unavailable"
        sandbox_reason = "sandbox not probed because worker or lane is unavailable"
        linux = sys.platform.startswith("linux")
        if linux and not unavailable and "posix" in args.lanes:
            library, unavailable = build_shim(out, args.timeout_seconds)
            if library:
                readonly.append(str(library.parent))
                sandbox, sandbox_reason = sandbox_probe(out, args.sandbox, readonly, args.timeout_seconds, command)
                if sandbox is None:
                    unavailable = sandbox_reason
        candidate = args.candidate
        if candidate is None:
            candidate = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=Path(__file__).resolve().parent,
                                                text=True).strip()
        cells = []
        selected = []
        for lane in LANES:
            for case in CASES:
                for mechanism in MECHANISMS:
                    item = {"lane": lane, "case": case, "mechanism": mechanism,
                            "status": "unevaluated", "reason": "", "checks": [], "sandbox": sandbox}
                    if lane != "posix":
                        item["reason"] = "needs the Windows lane; recipe in docs/recovery-durability-qualification.md"
                    elif not linux:
                        item["reason"] = "posix diagnostic lane requires Linux LD_PRELOAD and POSIX process isolation"
                    elif lane not in args.lanes or (args.cells and f"{case}.{mechanism}" not in args.cells):
                        item["reason"] = "not selected"
                    elif unavailable:
                        item["reason"] = unavailable
                    else:
                        cell_dir = out / "cells" / lane / f"{case}.{mechanism}"
                        selected.append((item, (cell_dir, DEFINITIONS[case], mechanism, command,
                                                library, sandbox, readonly, args.timeout_seconds)))
                    if mechanism == "abrupt_vm_reset" and lane == "posix":
                        item["fidelity"] = "user-mode-power-loss-simulation"
                    cells.append(item)
        # A cell owns its directory and processes, so cells may overlap. Verdicts keep their order.
        with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
            results = list(pool.map(lambda entry: run_cell(*entry[1]), selected))
        # Durations live in cell.json; stable verdicts exclude wall time.
        for (item, _), (result, _) in zip(selected, results):
            item["checks"] = result["checks"]
            if "unevaluated_reason" in result:
                item["reason"] = result["unevaluated_reason"]
                continue
            passed = "simulated_passed" if item["mechanism"] == "abrupt_vm_reset" else "passed"
            item["status"] = passed if result["passed"] else "failed"
            item["reason"] = "quiet" if result["passed"] else "; ".join(
                check["reason"] for check in result["checks"] if check["status"] == "failed")
        counts = {status: sum(cell["status"] == status for cell in cells)
                  for status in ("passed", "simulated_passed", "failed", "unevaluated")}
        tooling_hashes = {}
        for name in ("recovery_qualification_runner.py", "powerloss_shim.c", "powerloss_model.py",
                     "recovery_cell_validator.py", "save_receipt.py", "recovery_durability_evidence.py"):
            try:
                tooling_hashes[name] = hash_worker_file(Path(__file__).with_name(name))
            except (OSError, ValueError):
                tooling_hashes[name] = None
        verdict = {"schema": SCHEMA, "tooling_sha256": tooling_hashes, "candidate": candidate, "worker_sha256": worker_identity["executable_sha256"] if worker_identity else None,
                   "worker_command_sha256": worker_identity["command_sha256"] if worker_identity else None,
                   "sandbox": sandbox, "sandbox_reason": sandbox_reason, "counts": counts,
                   "native_qualified": False, "vm_reset_qualified": False,
                   "physical_power_loss_qualified": False, "cells": cells}
        write_json(out / "verdict.json", verdict)
        print(json.dumps(verdict, sort_keys=True, indent=2))
        linux_incomplete = any(cell["lane"] == "posix" and cell["status"] == "unevaluated"
                               for cell in cells)
        return int(bool(counts["failed"] or (args.require_complete and counts["unevaluated"])
                        or (args.require_linux_model and linux_incomplete)))
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        print(f"setup error: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
