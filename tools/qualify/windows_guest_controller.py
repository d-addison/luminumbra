#!/usr/bin/env python3
"""Lab controller for disposable Windows recovery guests (see native_lab).

It drives a guest that the owner already created, through command lines the owner configured.
It never creates, downloads, licenses or configures a machine, and it resets only the guest
whose toolchain, executable and volume match the binding. Runbook:
docs/plans/windows-recovery-lab.md.

    windows_guest_controller.py --config FILE red-control [--cell CASE.MECHANISM ...]
    windows_guest_controller.py --config FILE serve       [--cell CASE.MECHANISM ...]

`red-control` runs each cell with a broken commit point and records that the guest refused it.
`serve` then answers the host test's request for each cell with the five receipts.
"""

from __future__ import annotations

import argparse
import hashlib
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path
from typing import Any, Callable, Mapping, Sequence

HERE = Path(__file__).resolve().parent
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))

import native_lab as lab  # noqa: E402
from native_plan import canonical_bytes, loads_strict  # noqa: E402

CONFIG_SCHEMA = "luminumbra.windows_guest_lab.v1"
CONFIG_KEYS = {"schema", "disposable", "binding", "guest", "transport"}
GUEST_KEYS = {"executable", "volume", "work"}
# Placeholders each command line must use. `exec` runs a program in the guest and returns its
# exit status and output; `fetch` copies a guest file or directory to a host path; `terminate`
# kills one guest process; `reset` cuts the guest's power; `events` prints Kernel-Power 41
# events from the guest's System log as XML.
TRANSPORT = {"exec": ("{args}",), "fetch": ("{source}", "{destination}"),
             "terminate": ("{pid}",), "reset": (), "events": ()}
# Plain local paths only: they pass through a remote shell.
GUEST_PATH = re.compile(r"[A-Za-z]:(\\[A-Za-z0-9_.-]+)+")
RECORD_ID = re.compile(rb"<EventRecordID>(\d+)</EventRecordID>")
# The host waits 50 s per phase; no single step here may take longer.
STEP_SECONDS = 45.0
COMMAND_SECONDS = 20.0
POLL_SECONDS = 0.25


class LabError(RuntimeError):
    """The lab cannot produce this evidence; nothing is published for the step."""


def _load(path: Path) -> dict:
    document = loads_strict(path.read_bytes())
    if not isinstance(document, dict):
        raise LabError(f"{path}: not a JSON object")
    return document


def load_config(path: Path) -> tuple[dict, dict]:
    config = _load(path)
    if set(config) != CONFIG_KEYS or config["schema"] != CONFIG_SCHEMA:
        raise LabError("malformed config")
    if config["disposable"] is not True:
        raise LabError("the guest must be declared disposable: its power will be cut")
    guest, transport = config["guest"], config["transport"]
    if not isinstance(guest, dict) or set(guest) != GUEST_KEYS or not all(
            isinstance(value, str) and GUEST_PATH.fullmatch(value) for value in guest.values()):
        raise LabError("guest paths must be plain absolute Windows paths without spaces")
    if guest["work"][0].lower() == guest["volume"][0].lower():
        raise LabError("guest work directory must be on another drive than the test volume")
    if not isinstance(transport, dict) or set(transport) != set(TRANSPORT):
        raise LabError("transport needs exactly: " + ", ".join(sorted(TRANSPORT)))
    for name, placeholders in TRANSPORT.items():
        argv = transport[name]
        if (not isinstance(argv, list) or not argv
                or not all(isinstance(part, str) and part for part in argv)
                or any(not any(mark in part for part in argv) for mark in placeholders)):
            raise LabError(f"transport.{name} must be an argv list using {placeholders}")
    if "{args}" not in transport["exec"]:
        raise LabError("transport.exec needs {args} as an element of its own")
    binding = _load(Path(config["binding"]))
    if binding.get("lane") not in lab.WINDOWS_LANES:
        raise LabError("the binding is not for a Windows guest")
    for key in ("exchange", "red_control"):
        if not Path(str(binding.get(key, ""))).is_absolute():
            raise LabError(f"binding.{key} must be absolute")
    return config, binding


class CommandTransport:
    """Runs the owner's command lines. No shell is involved on the host."""

    def __init__(self, commands: Mapping[str, Sequence[str]]):
        self.commands = commands

    def _argv(self, name: str, **values: str) -> list[str]:
        argv = []
        for part in self.commands[name]:
            for key, value in values.items():
                part = part.replace("{" + key + "}", value)
            argv.append(part)
        return argv

    def _exec_argv(self, args: Sequence[str]) -> list[str]:
        position = self.commands["exec"].index("{args}")
        argv = list(self.commands["exec"])
        return argv[:position] + list(args) + argv[position + 1:]

    @staticmethod
    def _run(argv: list[str]) -> tuple[int, bytes, bytes]:
        try:
            done = subprocess.run(argv, stdin=subprocess.DEVNULL, capture_output=True,
                                  timeout=COMMAND_SECONDS, check=False)
        except subprocess.TimeoutExpired:
            return -1, b"", b"command timed out"
        return done.returncode, done.stdout, done.stderr

    def run(self, args: Sequence[str]) -> tuple[int, bytes, bytes]:
        return self._run(self._exec_argv(args))

    def start(self, args: Sequence[str]) -> Callable[[], None]:
        """Starts a held guest process; the result ends the local end of the connection."""
        process = subprocess.Popen(self._exec_argv(args), stdin=subprocess.DEVNULL,
                                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

        def close() -> None:
            try:
                process.wait(timeout=2)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
        return close

    def fetch(self, source: str, destination: Path) -> bool:
        return self._run(self._argv("fetch", source=source,
                                    destination=str(destination)))[0] == 0

    def terminate(self, pid: int) -> bool:
        return self._run(self._argv("terminate", pid=str(pid)))[0] == 0

    def reset(self) -> bool:
        return self._run(self._argv("reset"))[0] == 0

    def events(self) -> tuple[int, bytes]:
        code, out, _err = self._run(self._argv("events"))
        return code, out


class Controller:
    def __init__(self, config: Mapping[str, Any], binding: Mapping[str, Any], transport: Any,
                 clock: Callable[[], float] = time.monotonic,
                 sleep: Callable[[float], None] = time.sleep):
        self.guest = config["guest"]
        self.binding = binding
        self.transport = transport
        self.clock = clock
        self.sleep = sleep

    def _await(self, what: str, probe: Callable[[], Any], seconds: float = STEP_SECONDS) -> Any:
        deadline = self.clock() + seconds
        while True:
            value = probe()
            if value is not None:
                return value
            if self.clock() >= deadline:
                raise LabError(f"timed out waiting for {what}")
            self.sleep(POLL_SECONDS)

    # -- the guest ---------------------------------------------------------

    def identify(self) -> dict | None:
        """The guest's identity, None while it is unreachable; a wrong guest is an error."""
        code, out, _err = self.transport.run(
            [self.guest["executable"], "--identify", "--volume", self.guest["volume"]])
        if code != 0:
            return None
        try:
            identity = loads_strict(out)
        except ValueError as error:
            raise LabError("unreadable guest identity") from error
        expected = {"toolchain": self.binding["lane"], "volume_id": self.binding["volume_id"],
                    "executable_sha256": self.binding["guest_executable_sha256"]}
        for key, value in expected.items():
            if not isinstance(identity, dict) or identity.get(key) != value:
                raise LabError(f"the guest is not the bound one: {key}")
        if not isinstance(identity.get("boot_id"), str) or not identity["boot_id"]:
            raise LabError("the guest reports no boot identity")
        return identity

    def _event_records(self) -> set[int] | None:
        code, out = self.transport.events()
        return {int(value) for value in RECORD_ID.findall(out)} if code == 0 else None

    def _phase_args(self, cell: "Cell", phase: str, *extra: str) -> list[str]:
        return [self.guest["executable"], "--case", cell.case, "--phase", phase,
                "--volume", cell.volume, "--trace", cell.trace, *extra]

    def _fetch_bytes(self, source: str, scratch: Path) -> bytes | None:
        target = scratch / "fetched"
        target.unlink(missing_ok=True)
        if not self.transport.fetch(source, target) or not target.is_file():
            return None
        return target.read_bytes()

    def _pid(self, cell: "Cell", scratch: Path) -> int | None:
        raw = self._fetch_bytes(cell.pid_file, scratch)
        text = (raw or b"").strip()
        return int(text) if text.isdigit() and int(text) > 0 else None

    def _held(self, cell: "Cell", scratch: Path) -> bool | None:
        """True once the trace ends at the cut (or at the broken commit point)."""
        raw = self._fetch_bytes(cell.trace + "\\external-trace.jsonl", scratch)
        if not raw or not raw.endswith(b"\n"):
            return None
        try:
            events = [loads_strict(line)["event"] for line in raw.splitlines()]
        except (ValueError, KeyError, TypeError):
            return None
        return True if events == cell.held_events() else None

    def arm(self, cell: "Cell", scratch: Path) -> tuple[int, Callable[[], None]]:
        """Brings the guest to the cut; returns its worker's pid and the connection's end."""
        extra = ["--pid-file", cell.pid_file]
        if cell.broken:
            extra.append("--break-commit-point")
        if cell.mechanism == "injected_fault":
            code, _out, err = self.transport.run(self._phase_args(cell, "arm", *extra))
            if code != 0:
                raise LabError(f"arm failed: {err.decode('utf-8', 'replace').strip()}")
            return self._await("the worker pid", lambda: self._pid(cell, scratch)), lambda: None
        close = self.transport.start(self._phase_args(cell, "arm", "--hold", *extra))
        try:
            self._await("the guest to hold at the cut", lambda: self._held(cell, scratch))
            return self._await("the worker pid", lambda: self._pid(cell, scratch)), close
        except BaseException:
            close()
            raise

    def interrupt(self, cell: "Cell", pid: int, boot: str) -> tuple[str, list[str]]:
        """Kills the worker or cuts the power; returns the boot after it and log lines."""
        if cell.mechanism == "injected_fault":
            return boot, []
        if cell.mechanism == "process_termination":
            if not self.transport.terminate(pid):
                raise LabError("the worker was not terminated")
            return boot, []
        # Right before the power is cut, prove once more that this is the bound guest.
        now = self.identify()
        if now is None or now["boot_id"] != boot:
            raise LabError("the guest changed before the reset")
        known = self._event_records()
        if known is None:
            raise LabError("the guest's System log is unreadable")
        if not self.transport.reset():
            raise LabError("the reset command failed")
        deadline = self.clock() + STEP_SECONDS

        def rebooted() -> str | None:
            identity = self.identify()
            return identity["boot_id"] if identity and identity["boot_id"] != boot else None
        after = self._await("the guest to come back in a new boot", rebooted)

        def shutdown_event() -> int | None:
            records = self._event_records()
            fresh = (records or set()) - known
            return max(fresh) if fresh else None
        record = self._await("a new Kernel-Power 41 event", shutdown_event,
                             max(0.0, deadline - self.clock()))
        return after, [f"reset {boot} -> {after}", f"Kernel-Power 41 record {record}"]

    # -- the two runs of a cell --------------------------------------------

    def red_control(self, name: str) -> None:
        cell = Cell(name, self.guest, "red", os.urandom(4).hex(), broken=True)
        root = Path(self.binding["red_control"]) / name
        if root.exists():
            raise LabError(f"{root} already exists")
        identity = self._await("the guest", self.identify)
        partial = root.with_name(f".{name}.partial")
        shutil.rmtree(partial, ignore_errors=True)
        partial.mkdir(parents=True)
        self._phase(cell, "prepare")
        pid, close = self.arm(cell, partial)
        try:
            boot_after, _log = self.interrupt(cell, pid, identity["boot_id"])
        finally:
            close()
        code, _out, err = self.transport.run(self._phase_args(cell, "inspect"))
        reasons = err.decode("utf-8", "replace").split()
        if code != 1 or lab.RED_CONTROL_REASON not in reasons:
            raise LabError(f"{name}: the broken commit point was not refused (exit {code})")
        (partial / "fetched").unlink(missing_ok=True)
        self._fetch_trace(cell, partial / "trace")
        trace = (partial / "trace" / "external-trace.jsonl").read_bytes()
        record = {key: self.binding[key] for key in (
            "plan_digest", "lane", "candidate", "guest_id", "guest_executable_sha256",
            "volume_id", "storage_fingerprint", "controller_id")}
        record.update({"schema": lab.RED_CONTROL_SCHEMA, "case": cell.case,
                       "mechanism": cell.mechanism, "boot_before": identity["boot_id"],
                       "boot_after": boot_after, "inspect_exit": code,
                       "inspect_reason": lab.RED_CONTROL_REASON,
                       "trace_sha256": hashlib.sha256(trace).hexdigest()})
        (partial / "red-control.json").write_bytes(canonical_bytes(record))
        partial.rename(root)

    def _phase(self, cell: "Cell", phase: str) -> None:
        code, _out, err = self.transport.run(self._phase_args(cell, phase))
        if code != 0:
            raise LabError(f"{phase} failed: {err.decode('utf-8', 'replace').strip()}")

    def _fetch_trace(self, cell: "Cell", destination: Path) -> None:
        if (not self.transport.fetch(cell.trace, destination)
                or not (destination / "external-trace.jsonl").is_file()):
            raise LabError("the guest trace could not be copied out")

    def serve(self, name: str, wait_seconds: float) -> None:
        directory = Path(self.binding["exchange"]) / name
        request_file = directory / "request.json"
        self._await(f"the host's request for {name}",
                    lambda: True if request_file.is_file() else None, wait_seconds)
        raw = request_file.read_bytes()
        request = loads_strict(raw)
        cell = Cell(name, self.guest, "run", request["nonce"][:8])
        shared = ("plan_digest", "lane", "candidate", "guest_id", "guest_executable_sha256",
                  "volume_id", "storage_fingerprint", "controller_id")
        if (any(request[key] != self.binding[key] for key in shared)
                or (request["case"], request["mechanism"]) != (cell.case, cell.mechanism)):
            raise LabError("the request is not for this binding and cell")
        if any((directory / "receipts").iterdir()):
            raise LabError("the request has already been answered")
        receipts = Receipts(directory, request, hashlib.sha256(raw).hexdigest())
        scratch = directory.parent / f".{name}.controller"
        shutil.rmtree(scratch, ignore_errors=True)
        scratch.mkdir()
        try:
            self._serve_cell(cell, request, receipts, scratch, directory)
        finally:
            shutil.rmtree(scratch, ignore_errors=True)

    def _serve_cell(self, cell: "Cell", request: Mapping[str, Any], receipts: "Receipts",
                    scratch: Path, directory: Path) -> None:
        identity = self._await("the guest", self.identify)
        boot = identity["boot_id"]
        self._phase(cell, "prepare")
        receipts.publish(0, boot, {"guest_executable_sha256": identity["executable_sha256"],
                                   "guest_toolchain": identity["toolchain"], "prepare_exit": 0})
        pid, close = self.arm(cell, scratch)
        try:
            receipts.publish(1, boot, {"cut_step": lab.CUT_STEPS[cell.case], "guest_pid": pid,
                                       "hold": cell.mechanism != "injected_fault"})
            after, log = self.interrupt(cell, pid, boot)
        finally:
            close()
        body: dict[str, Any] = {"mechanism": cell.mechanism}
        if cell.mechanism == "injected_fault":
            body.update({"failed_barrier": lab.CUT_STEPS[cell.case], "arm_exit": 0})
        elif cell.mechanism == "process_termination":
            body.update({"terminated_pid": pid, "terminated_by": "controller"})
        else:
            text = "\n".join([f"nonce {request['nonce']}", *log, ""]).encode("utf-8")
            (directory / "controller.log").write_bytes(text)
            body.update({"reset_from_boot": boot, "graceful_shutdown": False,
                         "controller_log": {"path": "controller.log", "length": len(text),
                                            "sha256": hashlib.sha256(text).hexdigest()}})
        receipts.publish(2, after, body)
        # The guest's inspection exits 0 only when recovery is still pending.
        self._phase(cell, "inspect")
        receipts.publish(3, self._boot(), {"inspect_exit": 0, "recovery_pending": True})
        self._phase(cell, "retry")
        last_boot = self._boot()
        self._fetch_trace(cell, directory / "trace")
        receipts.publish(4, last_boot, {"retry_exit": 0})

    def _boot(self) -> str:
        return self._await("the guest", self.identify)["boot_id"]


class Cell:
    """One cell's own directories in the guest: nothing there is ever deleted or reused."""

    def __init__(self, name: str, guest: Mapping[str, str], run: str, tag: str,
                 broken: bool = False):
        self.case, _, self.mechanism = name.partition(".")
        if self.case not in lab.CASES or self.mechanism not in lab.MECHANISMS:
            raise LabError(f"unknown cell {name}")
        self.broken = broken
        unique = f"{name}.{run}-{tag}"
        self.volume = f"{guest['volume']}\\{unique}"
        self.trace = f"{guest['work']}\\{unique}"
        self.pid_file = f"{guest['work']}\\{unique}.pid"

    def held_events(self) -> list[str]:
        if self.broken:
            return lab.red_control_events(self.case, self.mechanism)
        events = lab.expected_events(self.case, self.mechanism)
        return events[:events.index("inspected")]


class Receipts:
    def __init__(self, directory: Path, request: Mapping[str, Any], request_sha256: str):
        self.directory = directory
        self.request = request
        self.request_sha256 = request_sha256
        self.previous = request_sha256

    def publish(self, index: int, boot: str, body: Mapping[str, Any]) -> None:
        receipt = dict(body, schema=lab.RECEIPT_SCHEMA, stage=lab.STAGES[index], seq=index + 1,
                       nonce=self.request["nonce"], request_sha256=self.request_sha256,
                       previous_sha256=self.previous, boot_id=boot,
                       guest_id=self.request["guest_id"], volume_id=self.request["volume_id"],
                       storage_fingerprint=self.request["storage_fingerprint"])
        raw = canonical_bytes(receipt)
        # Written beside the receipts directory: the host refuses unknown names inside it.
        partial = self.directory / ".receipt.partial"
        partial.write_bytes(raw)
        partial.rename(self.directory / "receipts" / lab.receipt_name(index))
        self.previous = hashlib.sha256(raw).hexdigest()


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n", 1)[0])
    parser.add_argument("--config", type=Path, required=True)
    parser.add_argument("--wait-seconds", type=float, default=3600.0,
                        help="how long serve waits for the host to ask for each cell")
    parser.add_argument("command", choices=("red-control", "serve"))
    parser.add_argument("--cell", action="append")
    options = parser.parse_args(argv)
    cells = options.cell or [f"{case}.{mechanism}" for case in lab.CASES
                             for mechanism in lab.MECHANISMS]
    try:
        config, binding = load_config(options.config)
        controller = Controller(config, binding, CommandTransport(config["transport"]))
        for name in cells:
            if options.command == "red-control":
                controller.red_control(name)
            else:
                controller.serve(name, options.wait_seconds)
            print(f"{options.command} {name}: done", flush=True)
    except (LabError, OSError, KeyError, ValueError) as error:
        print(f"windows-guest-lab: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
