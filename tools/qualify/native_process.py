#!/usr/bin/env python3
"""Seal jobs and isolate native processes for the native evidence batch.

Frozen runner interface shared by every adapter:

* `check_client_argv(argv, role, ...)`: the hidden, audio-free client argv contract.
* `claim(root, plan, job, shard)`: exclusive, journalled start of one attempt.
* `run_job(plan, job, root, shard, bindings, executor=None, ...)`: claim, check,
  run once and seal. Never retries.
* `seal(job_dir, record)`: atomic, one-time publication of `receipt.json`.
* `run_lane(plan, lane, shard, root, bindings, executor=None)`: queue loop.
* `FileLock`, `gpu_lock`, `dump_lock`: one GPU lock and a separate dump lock.

Producers with their own execution and receipt code plug in through the
`Executor` protocol: a callable taking an `ExecRequest` and returning an
`ExecResult`. The default `SubprocessExecutor` runs one argv array without a shell
and keeps bounded logs. Nothing here edits a producer receipt.
"""

from __future__ import annotations

import os
import re
import shutil
import signal
import stat
import subprocess
import sys
import threading
import time
import uuid
from contextlib import contextmanager
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Callable, Iterator, Mapping, Sequence

_HERE = str(Path(__file__).resolve().parent)
if _HERE not in sys.path:
    sys.path.insert(0, _HERE)
import native_plan as plan_module  # noqa: E402
from native_plan import (  # noqa: E402
    INPROC_HANDLERS, Job, NativeBatchError, Plan, PlanError, atomic_write_bytes, canonical_bytes,
    file_sha256, job_directory_name, loads_strict)

BATCH_SCHEMA = "luminumbra.native_batch_root.v1"
START_SCHEMA = "luminumbra.native_job_start.v1"
RECEIPT_SCHEMA = "luminumbra.native_job_receipt.v1"
BINDINGS_SCHEMA = "luminumbra.native_bindings.v1"
MAX_LOG_BYTES = 16 * 1024 * 1024
LOCK_POLL_SECONDS = 0.25
GPU_ROLES = ("client", "client_qa", "guest")
RECEIPT_STATUSES = ("completed", "failed", "timeout", "blocked", "interrupted", "exception")

CLIENT_EXECUTABLES = {"client": "luminumbra_client_app", "client_qa": "luminumbra_client_qa_app"}
# Scenarios only the QA client accepts; the shipping client exits 6 on any scenario.
QA_SCENARIOS = ("farlod_horizon_smoke", "storm_reload_smoke")
CLIENT_BARE_FLAGS = frozenset((
    "--hidden-window", "--no-audio", "--auto-create-world", "--auto-enter-world",
    "--no-menu-backdrop", "--no-ui", "--allow-software-renderer", "--no-terrain-culling"))
CLIENT_FORBIDDEN = {
    "--window-mode": "window-mode-override",
    "--enable-audio": "audio-enabled",
    "--help": "help-probe",
    "-h": "help-probe",
    "--version": "help-probe",
}
_PLACEHOLDER = re.compile(r"\{([a-z][a-z0-9_]*)\}")


class ArgvError(NativeBatchError):
    """The client argv violates the process contract."""


class ClaimError(NativeBatchError):
    """The attempt was already claimed or the batch root is not ours."""


class DriftError(NativeBatchError):
    """An executable or configuration changed against its pin."""


class LockBusy(NativeBatchError):
    """A lock could not be taken within its guard."""


class NestedDumpCollector(NativeBatchError):
    """A second competing dump collector was requested inside one."""


# --------------------------------------------------------------------------
# Client argv contract
# --------------------------------------------------------------------------

def _basename(text: str) -> str:
    return re.split(r"[\\/]", text)[-1]


def check_client_argv(argv: Sequence[str], role: str = "client", *,
                      bare_flags: Sequence[str] = (),
                      scenarios: Sequence[str] = QA_SCENARIOS) -> dict[str, Any]:
    """Validate one client argv array. Returns the parsed options on success.

    Exactly one `--hidden-window` and exactly one `--no-audio` are required.
    `--window-mode` (it takes precedence), `--enable-audio`, help probes, a
    repeated option, a missing or empty value, a stray positional, and a scenario
    on the shipping client are refused. Raises `ArgvError` with a reason code.
    Call it at plan time, immediately before launch and on receipt replay.
    """
    if isinstance(argv, (str, bytes)) or not isinstance(argv, (list, tuple)):
        raise ArgvError("argv-not-an-array", "shell strings are never accepted")
    if not argv or not all(isinstance(item, str) and item and "\x00" not in item for item in argv):
        raise ArgvError("argv-malformed")
    if role not in CLIENT_EXECUTABLES:
        raise ArgvError("not-a-client-role", role)
    executable = argv[0]
    if not executable.startswith("{"):
        name = re.sub(r"(?i)\.exe$", "", _basename(executable))
        if name != CLIENT_EXECUTABLES[role]:
            raise ArgvError("wrong-client-binary", f"{role} expects {CLIENT_EXECUTABLES[role]}")
    bare = CLIENT_BARE_FLAGS | frozenset(bare_flags)
    options: dict[str, str | None] = {}
    tokens = list(argv[1:])
    index = 0
    while index < len(tokens):
        token = tokens[index]
        index += 1
        if token in CLIENT_FORBIDDEN:
            raise ArgvError(CLIENT_FORBIDDEN[token], token)
        if not token.startswith("--"):
            raise ArgvError("stray-positional", token)
        name, equals, inline = token.partition("=")
        if name in CLIENT_FORBIDDEN:
            raise ArgvError(CLIENT_FORBIDDEN[name], name)
        if name in options:
            raise ArgvError("duplicate-option", name)
        if name in bare:
            if equals:
                raise ArgvError("malformed-flag-value", token)
            options[name] = None
            continue
        if equals:
            if not inline:
                raise ArgvError("empty-option-value", name)
            options[name] = inline
            continue
        if index >= len(tokens) or tokens[index].startswith("--"):
            raise ArgvError("missing-option-value", name)
        options[name] = tokens[index]
        index += 1
    for required in ("--hidden-window", "--no-audio"):
        if required not in options:
            raise ArgvError("missing-" + required.lstrip("-"), required)
    scenario = options.get("--scenario")
    if scenario is not None:
        if role == "client":
            raise ArgvError("scenario-on-shipping-client", scenario)
        if scenario not in scenarios:
            raise ArgvError("unplanned-scenario", scenario)
    elif role == "client_qa":
        raise ArgvError("qa-client-without-scenario")
    return options


def replay_receipt(receipt: Mapping[str, Any]) -> None:
    """Re-check every recorded client command of a sealed receipt."""
    role = receipt.get("binary_role")
    if role not in CLIENT_EXECUTABLES:
        return
    for command in receipt.get("commands", []):
        check_client_argv(command["argv"], role)


# --------------------------------------------------------------------------
# Locks
# --------------------------------------------------------------------------

class FileLock:
    """Exclusive OS file lock, released when the handle closes even after a crash."""

    def __init__(self, path: Path | str) -> None:
        self.path = Path(path)
        self._handle: Any = None

    def acquire(self, wait_seconds: float) -> None:
        self.path.parent.mkdir(parents=True, exist_ok=True)
        handle = open(self.path, "a+b")
        deadline = time.monotonic() + wait_seconds
        while True:
            try:
                self._lock(handle)
                self._handle = handle
                return
            except OSError:
                if time.monotonic() >= deadline:
                    handle.close()
                    raise LockBusy("lock-busy", self.path.name) from None
                time.sleep(LOCK_POLL_SECONDS)

    @staticmethod
    def _lock(handle: Any) -> None:
        if os.name == "nt":
            import msvcrt
            handle.seek(0)
            msvcrt.locking(handle.fileno(), msvcrt.LK_NBLCK, 1)
        else:
            import fcntl
            fcntl.flock(handle.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)

    def release(self) -> None:
        handle, self._handle = self._handle, None
        if handle is None:
            return
        try:
            if os.name == "nt":
                import msvcrt
                handle.seek(0)
                msvcrt.locking(handle.fileno(), msvcrt.LK_UNLCK, 1)
            else:
                import fcntl
                fcntl.flock(handle.fileno(), fcntl.LOCK_UN)
        finally:
            handle.close()


_DUMP_STATE = threading.local()


@contextmanager
def gpu_lock(path: Path | str, wait_seconds: float) -> Iterator[None]:
    """One GL process at a time per physical host."""
    lock = FileLock(path)
    lock.acquire(wait_seconds)
    try:
        yield
    finally:
        lock.release()


@contextmanager
def dump_lock(path: Path | str, wait_seconds: float) -> Iterator[None]:
    """Serialize dump collection for one dump directory, separate from the GPU lock.

    A second competing collector inside this block (same thread) is refused: the
    producer that collects dumps must be the only one.
    """
    if getattr(_DUMP_STATE, "active", False):
        raise NestedDumpCollector("nested-dump-collector")
    lock = FileLock(path)
    lock.acquire(wait_seconds)
    _DUMP_STATE.active = True
    try:
        yield
    finally:
        _DUMP_STATE.active = False
        lock.release()


# --------------------------------------------------------------------------
# Bindings
# --------------------------------------------------------------------------

class Bindings:
    """Private host mapping: executables per lane/role, files per logical name, locks."""

    def __init__(self, document: Mapping[str, Any]) -> None:
        plan_module.expect_mapping(document, "bindings",
                                   ("schema", "executables", "files", "locks", "directories",
                                    "environment", "lock_wait_seconds"), ("schema",))
        if document["schema"] != BINDINGS_SCHEMA:
            raise PlanError("wrong-bindings-schema")
        self.executables: dict[str, str] = dict(document.get("executables", {}))
        self.files: dict[str, str] = dict(document.get("files", {}))
        self.locks: dict[str, str] = dict(document.get("locks", {}))
        self.directories: dict[str, str] = dict(document.get("directories", {}))
        self.environment: dict[str, str] = dict(document.get("environment", {}))
        self.lock_wait_seconds: float = float(document.get("lock_wait_seconds", 600))

    @classmethod
    def load(cls, path: Path | str) -> "Bindings":
        return cls(loads_strict(Path(path).read_bytes()))

    def executable(self, lane: str, role: str) -> str:
        try:
            return self.executables[f"{lane}/{role}"]
        except KeyError:
            raise PlanError("unbound-executable", f"{lane}/{role}") from None

    def resolve(self, logical: str) -> Path:
        plan_module.logical_path(logical)
        try:
            return Path(self.files[logical])
        except KeyError:
            raise PlanError("unbound-file", logical) from None


# --------------------------------------------------------------------------
# Execution
# --------------------------------------------------------------------------

@dataclass(frozen=True)
class ExecRequest:
    argv: tuple[str, ...]
    cwd: str
    environment: Mapping[str, str]
    timeout_seconds: int
    job_dir: Path
    stdout_path: Path
    stderr_path: Path
    role: str
    inproc: Callable[..., Any] | None = None


@dataclass(frozen=True)
class ExecResult:
    exit_code: int | None
    signal: int | None = None
    timed_out: bool = False
    stdout_truncated: bool = False
    stderr_truncated: bool = False


Executor = Callable[[ExecRequest], ExecResult]


def _pump(stream: Any, path: Path, limit: int, flag: list) -> None:
    written = 0
    with open(path, "wb") as sink:
        while True:
            block = stream.read(65536)
            if not block:
                return
            room = limit - written
            if room > 0:
                sink.write(block[:room])
                written += min(room, len(block))
            if len(block) > room:
                flag[0] = True


def _kill_tree(process: subprocess.Popen) -> None:
    if os.name == "nt":
        process.kill()
        return
    try:
        os.killpg(process.pid, signal.SIGKILL)
    except (ProcessLookupError, PermissionError):
        process.kill()


class SubprocessExecutor:
    """Run one argv array with no shell, in its own process group, with bounded logs."""

    drain_seconds = 30

    def __call__(self, request: ExecRequest) -> ExecResult:
        kwargs: dict[str, Any] = {}
        if os.name == "nt":
            kwargs["creationflags"] = getattr(subprocess, "CREATE_NEW_PROCESS_GROUP", 0)
        else:
            kwargs["start_new_session"] = True
        process = subprocess.Popen(list(request.argv), cwd=request.cwd, env=dict(request.environment),
                                   stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                   stderr=subprocess.PIPE, shell=False, **kwargs)
        flags = [[False], [False]]
        threads = [threading.Thread(target=_pump, args=(process.stdout, request.stdout_path,
                                                        MAX_LOG_BYTES, flags[0]), daemon=True),
                   threading.Thread(target=_pump, args=(process.stderr, request.stderr_path,
                                                        MAX_LOG_BYTES, flags[1]), daemon=True)]
        for thread in threads:
            thread.start()
        timed_out = False
        try:
            process.wait(timeout=request.timeout_seconds)
        except subprocess.TimeoutExpired:
            timed_out = True
            _kill_tree(process)
            process.wait()
        for thread in threads:
            thread.join(self.drain_seconds)
        for stream in (process.stdout, process.stderr):
            try:
                stream.close()
            except OSError:
                pass
        code = process.returncode
        signal_number = -code if os.name != "nt" and code is not None and code < 0 else None
        return ExecResult(exit_code=code, signal=signal_number, timed_out=timed_out,
                          stdout_truncated=flags[0][0], stderr_truncated=flags[1][0])


# --------------------------------------------------------------------------
# Batch root, claim and seal
# --------------------------------------------------------------------------

def job_dir(root: Path | str, job_id: str) -> Path:
    return Path(root) / "lanes" / plan_module.lane_of(job_id) / "jobs" / job_directory_name(job_id)


def open_batch(root: Path | str, plan: Plan) -> dict:
    """Create the batch root once, or verify an existing one belongs to this plan."""
    base = Path(root)
    base.mkdir(parents=True, exist_ok=True)
    marker = base / "batch.json"
    record = {"candidate": plan.candidate, "plan_sha256": plan.digest, "schema": BATCH_SCHEMA}
    try:
        record["batch"] = uuid.uuid4().hex
        atomic_write_bytes(marker, canonical_bytes(record), exclusive=True)
        return record
    except FileExistsError:
        existing = loads_strict(marker.read_bytes())
        if existing.get("schema") != BATCH_SCHEMA or existing.get("plan_sha256") != plan.digest:
            raise ClaimError("batch-root-belongs-to-another-plan") from None
        return existing


def _lane_quarantine(root: Path, lane: str) -> Path:
    return root / "lanes" / lane / "QUARANTINE.json"


def quarantine(root: Path | str, lane: str, reason: str) -> None:
    path = _lane_quarantine(Path(root), lane)
    path.parent.mkdir(parents=True, exist_ok=True)
    try:
        atomic_write_bytes(path, canonical_bytes({"lane": lane, "reason": reason}), exclusive=True)
    except FileExistsError:
        pass


def is_quarantined(root: Path | str, lane: str) -> bool:
    return _lane_quarantine(Path(root), lane).exists()


def attempt_state(root: Path | str, job_id: str) -> str:
    """`unstarted`, `started` (interrupted if nobody is running it) or `sealed`."""
    directory = job_dir(root, job_id)
    if (directory / "receipt.json").exists():
        return "sealed"
    return "started" if directory.exists() else "unstarted"


def claim(root: Path | str, plan: Plan, job: Job, shard: str) -> Path:
    """Exclusively start the only attempt of a job and journal it before any spawn."""
    directory = job_dir(root, job.id)
    directory.parent.mkdir(parents=True, exist_ok=True)
    try:
        os.mkdir(directory)
    except FileExistsError:
        raise ClaimError("already-claimed", job.id) from None
    start = {"attempt": 1, "job": job.id, "plan_sha256": plan.digest, "schema": START_SCHEMA,
             "shard": shard}
    atomic_write_bytes(directory / "start.json", canonical_bytes(start), exclusive=True)
    return directory


def _artifact(directory: Path, role: str, relative: str) -> dict | None:
    plan_module.logical_path(relative)
    path = directory / relative
    try:
        status = os.lstat(path)
    except FileNotFoundError:
        return None
    if not stat.S_ISREG(status.st_mode):
        raise PlanError("artifact-not-a-regular-file", relative)
    if directory.resolve() not in path.resolve().parents:
        raise PlanError("artifact-escapes-job-directory", relative)
    return {"length": status.st_size, "path": relative, "role": role, "sha256": file_sha256(path)}


def seal(directory: Path | str, record: Mapping[str, Any]) -> dict:
    """Publish `receipt.json` atomically and exactly once, then make it read-only."""
    base = Path(directory)
    receipt = dict(record)
    if receipt.get("schema") != RECEIPT_SCHEMA or receipt.get("status") not in RECEIPT_STATUSES:
        raise PlanError("malformed-receipt")
    try:
        atomic_write_bytes(base / "receipt.json", canonical_bytes(receipt), exclusive=True)
    except FileExistsError:
        raise ClaimError("already-sealed", base.name) from None
    try:
        os.chmod(base / "receipt.json", 0o444)
    except OSError:
        pass
    return receipt


def expand_text(text: str, values: Mapping[str, str]) -> str:
    """Substitute `{name}` placeholders; an unknown name is refused."""
    def replace(match: re.Match) -> str:
        name = match.group(1)
        if name not in values:
            raise PlanError("unknown-placeholder", name)
        return values[name]
    return _PLACEHOLDER.sub(replace, text)


def expand_argv(job: Job, values: Mapping[str, str],
                argv: Sequence[str] | None = None) -> list[str]:
    """Substitute `{name}` placeholders in the planned argv template (or one step's)."""
    return [expand_text(token, values) for token in (job.argv if argv is None else argv)]


def _receipt(plan: Plan, batch: Mapping[str, Any], job: Job, shard: str, **fields: Any) -> dict:
    base = {
        "artifacts": [], "batch": batch["batch"], "binary_role": job.role, "binary_sha256": None,
        "class": "dry" if plan.mode == "dry" else job.kind, "commands": [],
        "exit_code": None, "issues": sorted(job.issues), "job": job.id, "lane": job.lane,
        "plan_sha256": plan.digest, "reason": "", "sampling_seed": job.sampling_seed,
        "schema": RECEIPT_SCHEMA, "seed": job.seed, "seed_note": job.seed_note, "shard": shard,
        "signal": None, "attempt": 1, "timed_out": False, "validator": None,
    }
    base.update(fields)
    return base


def _hash_all(paths: Mapping[str, Path]) -> dict[str, str]:
    return {name: file_sha256(path) for name, path in sorted(paths.items())}


def _blocked(plan: Plan, batch: Mapping[str, Any], job: Job, shard: str, directory: Path,
             reason: str, **fields: Any) -> dict:
    return seal(directory, _receipt(plan, batch, job, shard, status="blocked", reason=reason, **fields))


def run_job(plan: Plan, job: Job, root: Path | str, shard: str, bindings: Bindings,
            executor: Executor | None = None, *, dependency_states: Mapping[str, str] | None = None,
            ) -> dict:
    """Claim, check, run once and seal one job. Returns the sealed receipt.

    Nothing is retried and no attempt is replaced. A refused argv, a pinned
    executable or configuration that changed, a stale output, a failed
    dependency or a quarantined lane seal the job as `blocked` without spawning.
    Raises `ClaimError` on a second claim, before anything else happens.
    """
    root = Path(root)
    batch = open_batch(root, plan)
    directory = claim(root, plan, job, shard)
    try:
        return _run_claimed(plan, job, root, shard, bindings, executor, directory, batch,
                            dependency_states or {})
    except ClaimError:
        raise
    except BaseException as error:  # seal even on exception, then re-raise interrupts
        if (directory / "receipt.json").exists():
            raise
        seal(directory, _receipt(plan, batch, job, shard, status="exception",
                                 reason=f"{type(error).__name__}"))
        if isinstance(error, (KeyboardInterrupt, SystemExit)):
            raise
        return loads_strict((directory / "receipt.json").read_bytes())


def _run_claimed(plan, job, root, shard, bindings, executor, directory, batch, dependency_states):
    if plan.mode == "dry" and job.role != "inproc":
        return _blocked(plan, batch, job, shard, directory, "dry-plan-cannot-execute")
    if job.blocked_reason:
        return _blocked(plan, batch, job, shard, directory, job.blocked_reason)
    if is_quarantined(root, job.lane):
        return _blocked(plan, batch, job, shard, directory, "lane-quarantined")
    for dependency in job.depends:
        if dependency_states.get(dependency) != "completed":
            return _blocked(plan, batch, job, shard, directory, f"dependency-not-completed:{dependency}")
    if job.role == "inproc":
        return _run_inproc(plan, job, shard, bindings, directory, batch)

    pinned = plan.document["lanes"][job.lane]["roles"][job.role]["sha256"]
    try:
        executable = Path(bindings.executable(job.lane, job.role))
        before = file_sha256(executable)
        watch = {name: bindings.resolve(name) for name in job.attributes.get("watch_files", [])}
        watched_before = _hash_all(watch)
    except (OSError, PlanError) as error:
        return _blocked(plan, batch, job, shard, directory, "unbound-or-unreadable-input",
                        validator={"error": getattr(error, "reason", type(error).__name__)})
    if pinned is not None and before != pinned:
        quarantine(root, job.lane, "executable-drift")
        return _blocked(plan, batch, job, shard, directory, "executable-drift",
                        binary_sha256=before)
    work = directory / "work"
    values = {"executable": str(executable), "job_dir": str(directory), "work_dir": str(work),
              "save_root": str(work / "save"), "runtime_artifact_dir": str(work / "artifacts"),
              "crash_dir": str(bindings.directories.get("crash", work / "crash")),
              **{name: str(bindings.resolve(name)) for name in watch}}
    values.update({f"dir_{name}": value for name, value in bindings.directories.items()})
    steps = job.steps()
    try:
        expanded = [expand_argv(job, values, step["argv"]) for step in steps]
        if job.role in CLIENT_EXECUTABLES:
            for argv in expanded:
                check_client_argv(argv, job.role)
    except NativeBatchError as error:
        return _blocked(plan, batch, job, shard, directory, f"argv-refused:{error.reason}",
                        binary_sha256=before)
    for fresh in job.attributes.get("fresh_paths", []):
        target = expand_text(fresh, values)
        if os.path.lexists(target):
            return _blocked(plan, batch, job, shard, directory, "stale-output", binary_sha256=before)
    for output in job.outputs:
        if os.path.lexists(directory / output.path):
            return _blocked(plan, batch, job, shard, directory, "stale-output", binary_sha256=before)
    work.mkdir()

    environment = {**os.environ, **bindings.environment}
    # A saved plan can run in a fresh interpreter. A direct gtest launch
    # bypasses the repeat producer's dump lock, WER preflight and receipt.
    if executor is None and job.family == "repeats":
        executor = plan_module.load_family(job.family).executor_for(bindings)
    executor = executor or SubprocessExecutor()
    wait = bindings.lock_wait_seconds
    gpu = bindings.locks.get("gpu", str(root / "locks" / "gpu.lock"))
    dump = job.attributes.get("dump_dir")
    owns_dump = getattr(executor, "collects_dumps", False)
    # A stepped job runs each step as its own process with its own timeout, in
    # order, in the same job directory; the first failing or timed-out step ends
    # the job and is named in the reason. An unstepped job is one unnamed step.
    executed = []
    log_names = []
    result = None
    failed_step = None
    try:
        with _maybe(job.role in GPU_ROLES, lambda: gpu_lock(gpu, wait)), \
                _maybe(bool(dump) and not owns_dump,
                       lambda: dump_lock(Path(bindings.directories.get("dump_locks", root / "locks"))
                                         / (job_directory_name(job.id) + ".dump.lock"), wait)):
            for step, argv in zip(steps, expanded):
                suffix = f".{step['name']}" if step["name"] else ""
                stdout_name, stderr_name = f"stdout{suffix}.log", f"stderr{suffix}.log"
                log_names += [stdout_name, stderr_name]
                request = ExecRequest(argv=tuple(argv), cwd=str(directory), environment=environment,
                                      timeout_seconds=step["timeout_seconds"], job_dir=directory,
                                      stdout_path=directory / stdout_name,
                                      stderr_path=directory / stderr_name, role=job.role)
                result = executor(request)
                executed.append((step, argv, result))
                if result.timed_out or result.exit_code != 0:
                    failed_step = step["name"]
                    break
    except LockBusy as error:
        return _blocked(plan, batch, job, shard, directory, f"lock-timeout:{error.reason}",
                        binary_sha256=before)
    after = file_sha256(executable)
    drifted = after != before or _hash_all(watch) != watched_before
    if drifted:
        quarantine(root, job.lane, "drift-during-run")
    artifacts = []
    for name in log_names:
        item = _artifact(directory, "log", name)
        if item is not None:
            artifacts.append(item)
    missing_required = False
    for output in job.outputs:
        item = _artifact(directory, output.role, output.path)
        if item is None:
            missing_required = missing_required or output.required
        else:
            artifacts.append(item)
    named = f":{failed_step}" if failed_step else ""
    if result.timed_out:
        status, reason = "timeout", f"timeout{named}"
    elif drifted:
        status, reason = "failed", "executable-or-configuration-changed-during-run"
    elif result.exit_code != 0:
        status, reason = "failed", f"nonzero-exit{named}"
    elif missing_required:
        status, reason = "failed", "missing-required-output"
    else:
        status, reason = "completed", ""
    fields = dict(artifacts=artifacts, binary_sha256=before, exit_code=result.exit_code,
                  signal=result.signal, timed_out=result.timed_out, status=status, reason=reason,
                  commands=[{"argv": list(step["argv"]),
                             "expanded_sha256": plan_module.canonical_digest(argv),
                             "executable_name": Path(argv[0]).name}
                            for step, argv, _ in executed],
                  validator={"stdout_truncated": any(item.stdout_truncated for *_, item in executed),
                             "stderr_truncated": any(item.stderr_truncated for *_, item in executed)})
    if result.exit_code is not None and result.exit_code > 255:
        fields["validator"]["exit_code_hex"] = f"0x{result.exit_code & 0xFFFFFFFF:08X}"
    return seal(directory, _receipt(plan, batch, job, shard, **fields))


def _run_inproc(plan, job, shard, bindings, directory, batch):
    name = job.argv[0].partition(":")[2]
    if name not in INPROC_HANDLERS and job.family in plan_module.FAMILY_MODULES:
        # Plan.load validates the jobs without importing their producer modules.
        plan_module.load_family(job.family)
    handler = INPROC_HANDLERS.get(name)
    if handler is None:
        return _blocked(plan, batch, job, shard, directory, "unknown-inproc-handler")
    produced = handler(job, {"resolve": bindings.resolve})
    for name, data in produced.items():
        plan_module.logical_path(name)
        atomic_write_bytes(directory / name, data, exclusive=True)
    artifacts = []
    missing_required = False
    for output in job.outputs:
        item = _artifact(directory, output.role, output.path)
        if item is None:
            missing_required = missing_required or output.required
        else:
            artifacts.append(item)
    status = "failed" if missing_required else "completed"
    return seal(directory, _receipt(plan, batch, job, shard, artifacts=artifacts, status=status,
                                    reason="missing-required-output" if missing_required else "",
                                    exit_code=0, commands=[{"argv": list(job.argv),
                                                            "expanded_sha256": plan_module.canonical_digest(list(job.argv)),
                                                            "executable_name": job.argv[0]}]))


@contextmanager
def _maybe(condition: bool, factory: Callable[[], Any]) -> Iterator[None]:
    if not condition:
        yield
        return
    with factory():
        yield


def seal_interrupted(plan: Plan, job: Job, root: Path | str, shard: str) -> dict:
    """Make an abandoned attempt visible: seal it `interrupted`. It is never resumed."""
    batch = open_batch(root, plan)
    return seal(job_dir(root, job.id), _receipt(plan, batch, job, shard, status="interrupted",
                                                reason="attempt-started-without-seal"))


def run_lane(plan: Plan, lane: str, shard: str, root: Path | str, bindings: Bindings,
             executor: Executor | None = None) -> dict[str, str]:
    """Run one shard queue: one attempt per job, continuing past independent failures.

    Resumes only unstarted work; an abandoned attempt is sealed `interrupted` and
    fails its required set. Dependents of anything not `completed` are blocked.
    Returns job id -> receipt status.
    """
    root = Path(root)
    jobs = {job.id: job for job in plan.lane_jobs(lane, shard)}
    shard_lock = FileLock(root / "lanes" / lane / f"{shard}.lock")
    (root / "lanes" / lane).mkdir(parents=True, exist_ok=True)
    shard_lock.acquire(0)
    try:
        open_batch(root, plan)
        statuses: dict[str, str] = {}
        for job_id in _topological(jobs):
            job = jobs[job_id]
            state = attempt_state(root, job_id)
            if state == "started":
                seal_interrupted(plan, job, root, shard)
                state = "sealed"
            if state == "sealed":
                statuses[job_id] = loads_strict((job_dir(root, job_id) / "receipt.json").read_bytes())["status"]
                continue
            receipt = run_job(plan, job, root, shard, bindings, executor, dependency_states=statuses)
            statuses[job_id] = receipt["status"]
        return statuses
    finally:
        shard_lock.release()


def _topological(jobs: Mapping[str, Job]) -> list[str]:
    ordered: list[str] = []
    seen: set[str] = set()

    def visit(job_id: str) -> None:
        if job_id in seen:
            return
        seen.add(job_id)
        for dependency in sorted(jobs[job_id].depends):
            visit(dependency)
        ordered.append(job_id)

    for job_id in sorted(jobs, key=lambda item: item.encode("utf-8")):
        visit(job_id)
    return ordered


def free_space_ok(path: Path | str, needed_bytes: int) -> bool:
    """Check space before dispatch; callers resolve `needed_bytes` from the plan."""
    return shutil.disk_usage(path).free >= needed_bytes
