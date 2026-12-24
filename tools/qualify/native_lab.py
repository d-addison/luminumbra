#!/usr/bin/env python3
"""Native evidence family "lab": the recovery lab exchange, read back offline.

One job per recovery cell (six cases x three interruption mechanisms). Each job runs
exactly one lab CTest selector of the `native_recovery_controller_test` target, which only
exists in builds configured with LUMINUMBRA_RECOVERY_LAB, and only against the explicit
external binding named by LUMINUMBRA_RECOVERY_LAB_BINDING. General CI never runs it.

The host test writes one fresh request per cell and requires the owner-provided lab
controller to publish five receipts in order (ready, cut acknowledged, interruption
observed, inspection, retry). The host side runs as four phases (`PHASES`), each its own
process with its own timeout: the cut phase writes the request and waits for the cut
acknowledgement, the interruption and inspection phases wait for their receipts (a VM reset
and the reboot that follows each get a whole budget), and the verdict phase, the job's own
selector, waits for the retry and writes the verdict. A phase that times out writes a
blocked verdict naming itself (`phase-timeout:<phase>`) and the later phases leave it. Each receipt echoes the request nonce and digest and chains
the digest of the receipt before it. This module re-validates that exchange from the job's
outputs and agrees with the host verdict, or blocks:

- `injected_fault` must report the failed barrier at the cut, inside one guest boot;
- `process_termination` must report controller-confirmed termination of the guest worker
  held at the cut, inside one guest boot, with no in-process fault in the trace;
- `abrupt_vm_reset` must carry the controller's external log, no graceful shutdown, a new
  guest boot after the cut and the same persistent test volume.

There is no fallback to simulation. A synthetic exchange (binding class "synthetic") is
strictly diagnostic: it can satisfy the dry contract check, never a native plan.

The host lane is always Linux; a Windows host is planned as blocked (`windows-guest-seam`).
`guest_lane` selects the guest: `posix` (default), `windows-msvc` or `windows-ucrt64`, one
plan each. A Windows cell also carries its red control: the same cut on the same guest with a
deliberately broken commit point, which the guest must have refused before the request.
"""

from __future__ import annotations

import hashlib
from collections import Counter
from typing import Any, Mapping

import native_plan
from native_plan import (Job, OutputSpec, PlanError, Recipe, canonical_bytes, expect_mapping,
                         is_sha256, loads_strict, missing_observation, observation,
                         observations_document)

FAMILY = "lab"
ISSUES_DEFAULT = (508,)
TARGET = "native_recovery_controller_test"
BINDING_VARIABLE = "LUMINUMBRA_RECOVERY_LAB_BINDING"

CASES = ("matching_restore", "absent_create", "abort_previous_commit",
         "abort_initial_creation", "cleanup_committed_journal",
         "cleanup_directory_retirement")
MECHANISMS = ("injected_fault", "process_termination", "abrupt_vm_reset")
# The fixture's cut for each case (test/persistence/native_recovery_fixture.cpp).
CUT_STEPS = {
    "matching_restore": "crash-before-restoration-completion",
    "absent_create": "crash-artifact-removed",
    "abort_previous_commit": "before-replace",
    "abort_initial_creation": "before-replace",
    "cleanup_committed_journal": "commit-point",
    "cleanup_directory_retirement": "journal-unlinked",
}
# These cases first stop at the publish, then cut the recovery that follows.
CUT_DURING_RECOVERY = frozenset({"matching_restore", "absent_create"})
POSIX_LANE = "posix"
WINDOWS_LANES = ("windows-msvc", "windows-ucrt64")
STAGES = ("ready", "cut_acknowledged", "interruption_observed", "inspection", "retry")

REQUEST_SCHEMA = "luminumbra.recovery_lab_request.v1"
RECEIPT_SCHEMA = "luminumbra.recovery_lab_receipt.v1"
RED_CONTROL_SCHEMA = "luminumbra.recovery_lab_red_control.v1"
RED_CONTROL_REASON = "retired-before-retry"
# Written by the lab controller from an event newer than the reset.
UNEXPECTED_SHUTDOWN = b"Kernel-Power 41 record "
VERDICT_SCHEMA = "luminumbra.recovery_lab_host_verdict.v1"
BINDING_CLASSES = ("lab", "synthetic")
MAX_JSON_BYTES = 64 * 1024
MAX_FILE_BYTES = 1024 * 1024
TIMEOUT_SECONDS = 60
TIMEOUT_SOURCE = "test/CMakeLists.txt recovery worker guard TIMEOUT, per host phase"
# The host phases, in order; the last one is the cell's own selector and CTest.
PHASES = ("cut", "interruption", "inspection", "verdict")

_REQUEST_KEYS = ("schema", "binding_class", "plan_digest", "lane", "nonce", "case", "mechanism",
                 "cut_step", "candidate", "controller_id", "host_executable_sha256",
                 "host_boot_id", "guest_executable_sha256", "guest_id", "volume_id",
                 "storage_fingerprint")
_COMMON_KEYS = ("schema", "stage", "seq", "nonce", "request_sha256", "previous_sha256",
                "guest_id", "boot_id", "volume_id", "storage_fingerprint")
# Fields a red control shares with the request it admits.
_RED_SHARED_KEYS = ("case", "mechanism", "plan_digest", "lane", "candidate", "guest_id",
                    "guest_executable_sha256", "volume_id", "storage_fingerprint",
                    "controller_id")
_RED_KEYS = _RED_SHARED_KEYS + ("schema", "boot_before", "boot_after", "inspect_exit",
                                "inspect_reason", "trace_sha256")
_VERDICT_KEYS = ("schema", "binding_class", "case", "mechanism", "nonce", "request_sha256",
                 "status", "reasons")


def selector(case: str, mechanism: str) -> str:
    return f"RecoveryQualification_{case}.{mechanism}"


def ctest_name(case: str, mechanism: str) -> str:
    return f"RecoveryQualification.{case}.{mechanism}"


def phase_selector(case: str, mechanism: str, phase: str) -> str:
    if phase == PHASES[-1]:
        return selector(case, mechanism)
    return f"{selector(case, mechanism)}_{phase}"


def phase_ctest_name(case: str, mechanism: str, phase: str) -> str:
    if phase == PHASES[-1]:
        return ctest_name(case, mechanism)
    return f"{ctest_name(case, mechanism)}.{phase}"


def phase_steps(case: str, mechanism: str) -> list[dict]:
    return [{"name": phase,
             "argv": ["{executable}", f"--gtest_filter={phase_selector(case, mechanism, phase)}"],
             "timeout_seconds": TIMEOUT_SECONDS} for phase in PHASES]


def cell_directory(case: str, mechanism: str) -> str:
    return f"exchange/{case}.{mechanism}"


def receipt_name(index: int) -> str:
    return f"{index + 1}-{STAGES[index]}.json"


def request_keys(lane: Any) -> tuple[str, ...]:
    return _REQUEST_KEYS + (("red_control_sha256",) if lane in WINDOWS_LANES else ())


def receipt_keys(index: int, mechanism: str, lane: str = POSIX_LANE) -> tuple[str, ...]:
    extra: tuple[str, ...]
    if index == 0:
        extra = ("guest_executable_sha256", "prepare_exit")
        if lane in WINDOWS_LANES:
            extra += ("guest_toolchain",)
    elif index == 1:
        extra = ("cut_step", "guest_pid", "hold")
    elif index == 2:
        extra = ("mechanism",) + {
            "injected_fault": ("failed_barrier", "arm_exit"),
            "process_termination": ("terminated_pid", "terminated_by"),
            "abrupt_vm_reset": ("reset_from_boot", "graceful_shutdown", "controller_log"),
        }[mechanism]
    elif index == 3:
        extra = ("inspect_exit", "recovery_pending")
    else:
        extra = ("retry_exit",)
    return _COMMON_KEYS + extra


def expected_events(case: str, mechanism: str) -> list[str]:
    events = ["prepare_started", "oracle_ready", "seeded", "arming"]
    events += ["cut_reached"] * (2 if case in CUT_DURING_RECOVERY else 1)
    # Only an in-process fault returns from the cut and records "armed".
    if mechanism == "injected_fault":
        events.append("armed")
    return events + ["inspected", "retry_started", "retry_complete"]


def red_control_events(case: str, mechanism: str) -> list[str]:
    events = expected_events(case, mechanism)
    events = events[:events.index("inspected")]
    armed = ["armed"] if mechanism == "injected_fault" else []
    return events[:len(events) - len(armed)] + ["commit_point_broken"] + armed


def cell_outputs(case: str, mechanism: str, lane: str = POSIX_LANE) -> tuple[OutputSpec, ...]:
    base = cell_directory(case, mechanism)
    outputs = [OutputSpec("request", f"{base}/request.json"),
               OutputSpec("verdict", f"{base}/host-verdict.json"),
               OutputSpec("trace", f"{base}/trace/external-trace.jsonl")]
    outputs += [OutputSpec(f"receipt_{stage}", f"{base}/receipts/{receipt_name(index)}")
                for index, stage in enumerate(STAGES)]
    if mechanism == "abrupt_vm_reset":
        outputs.append(OutputSpec("controller_log", f"{base}/controller.log"))
    if lane in WINDOWS_LANES:
        outputs += [OutputSpec("red_control", f"{base}/red-control.json"),
                    OutputSpec("red_control_trace", f"{base}/red-control-trace.jsonl")]
    return tuple(outputs)


# --------------------------------------------------------------------------
# Recipes
# --------------------------------------------------------------------------

def recipes(inputs: Mapping[str, Any]) -> list[Recipe]:
    config = inputs["families"][FAMILY]
    expect_mapping(config, "lab", ("issues", "lane", "guest_lane"), ("lane",))
    lane = config["lane"]
    if lane not in inputs["lanes"]:
        raise PlanError("lab-lane-unknown", str(lane))
    issues = tuple(config.get("issues", ISSUES_DEFAULT))
    guest_lane = config.get("guest_lane", POSIX_LANE)
    if guest_lane != POSIX_LANE and guest_lane not in WINDOWS_LANES:
        raise PlanError("lab-guest-lane-unknown", str(guest_lane))
    # The posix plan keeps its former ids and attributes.
    posix = guest_lane == POSIX_LANE
    prefix = f"{lane}/lab" if posix else f"{lane}/lab/{guest_lane}"
    guest = {} if posix else {"guest_lane": guest_lane}
    # Windows guests are driven from a Linux host; a Windows host is not supported.
    windows = inputs["lanes"][lane]["platform"] == "windows"
    jobs = []
    for case in CASES:
        for mechanism in MECHANISMS:
            jobs.append(Job(
                id=f"{prefix}/{case}/{mechanism}", family=FAMILY, issues=issues,
                kind="native", role="gtest",
                argv=("{executable}", f"--gtest_filter={selector(case, mechanism)}"),
                outputs=cell_outputs(case, mechanism, guest_lane),
                timeout_seconds=TIMEOUT_SECONDS, timeout_source=TIMEOUT_SOURCE,
                seed_note="not applicable: the fixture inputs are fixed per case",
                required=not windows,
                blocked_reason="windows-guest-seam" if windows else "",
                attributes={"case": case, "mechanism": mechanism, "cut_step": CUT_STEPS[case],
                            "ctest": ctest_name(case, mechanism), "target": TARGET,
                            "binding_variable": BINDING_VARIABLE,
                            "steps": phase_steps(case, mechanism), **guest}))
    return [Recipe(id="lab.recovery", family=FAMILY, issues=issues, jobs=tuple(jobs),
                   description="recovery lab exchange, one cell per case and mechanism")]


# --------------------------------------------------------------------------
# Exchange validation
# --------------------------------------------------------------------------

def _document(raw: bytes | None, limit: int = MAX_JSON_BYTES) -> Any:
    if raw is None or len(raw) > limit:
        return None
    try:
        return loads_strict(raw)
    except (native_plan.NativeBatchError, ValueError):
        return None


def _exact(document: Any, keys: tuple[str, ...]) -> bool:
    return isinstance(document, dict) and set(document) == set(keys)


def _int_is(value: Any, expected: int) -> bool:
    return isinstance(value, int) and not isinstance(value, bool) and value == expected


def _field(value: Any) -> bool:
    return (isinstance(value, str) and 0 < len(value) <= 200
            and all(ch >= " " for ch in value))


def _hex(value: Any, length: int) -> bool:
    return (isinstance(value, str) and len(value) == length
            and all(ch in "0123456789abcdef" for ch in value))


def _check_request(request: Any, case: str, mechanism: str, lane: str,
                   reasons: list[str]) -> bool:
    if (not isinstance(request, dict) or not isinstance(request.get("lane"), str)
            or not _exact(request, request_keys(request["lane"])) or request["schema"] != REQUEST_SCHEMA
            or request["binding_class"] not in BINDING_CLASSES
            or not _hex(request["nonce"], 32) or not is_sha256(request["plan_digest"])
            or not _hex(request["candidate"], 40)
            or not is_sha256(request["host_executable_sha256"])
            or not is_sha256(request["guest_executable_sha256"])
            or not all(_field(request[key]) for key in ("lane", "controller_id", "host_boot_id",
                                                        "guest_id", "volume_id",
                                                        "storage_fingerprint"))):
        reasons.append("malformed-request")
        return False
    if (request["case"], request["mechanism"]) != (case, mechanism):
        reasons.append("request-for-another-cell")
    if request["cut_step"] != CUT_STEPS[case]:
        reasons.append("wrong-cut-step")
    if request["lane"] != lane:
        reasons.append("windows-guest-seam" if lane == POSIX_LANE else "wrong-guest-lane")
    volume = request["volume_id"]
    if request["lane"] in WINDOWS_LANES and not (volume.startswith("ntfs:")
                                                 and _hex(volume[5:], 32)):
        reasons.append("volume-not-ntfs")
    return True


def _check_controller_log(reference: Any, log: bytes | None, nonce: str, lane: str,
                          reasons: list[str]) -> None:
    if (not _exact(reference, ("path", "length", "sha256"))
            or reference["path"] != "controller.log" or log is None
            or len(log) > MAX_FILE_BYTES):
        reasons.append("missing-controller-log")
        return
    if not _int_is(reference["length"], len(log)) or reference["sha256"] != hashlib.sha256(log).hexdigest():
        reasons.append("controller-log-digest")
        return
    if nonce.encode("ascii") not in log:
        reasons.append("controller-log-unbound")
    # Windows itself records at the next boot that it went down without a shutdown.
    if lane in WINDOWS_LANES and UNEXPECTED_SHUTDOWN not in log:
        reasons.append("unexpected-shutdown-unproven")


def _check_stage(index: int, receipt: dict, request: dict, receipts: list, log: bytes | None,
                 reasons: list[str]) -> None:
    mechanism = request["mechanism"]
    cut_step = CUT_STEPS[request["case"]]
    stage = STAGES[index]
    if index == 0:
        if receipt["guest_executable_sha256"] != request["guest_executable_sha256"]:
            reasons.append("guest-executable-mismatch")
        if not _int_is(receipt["prepare_exit"], 0):
            reasons.append(f"nonzero-exit:{stage}")
        if request["lane"] in WINDOWS_LANES and receipt["guest_toolchain"] != request["lane"]:
            reasons.append("wrong-guest-toolchain")
    elif index == 1:
        if receipt["cut_step"] != cut_step:
            reasons.append("wrong-cut-step")
        pid = receipt["guest_pid"]
        if not isinstance(pid, int) or isinstance(pid, bool) or pid < 1:
            reasons.append(f"malformed-receipt:{stage}")
        # Kill and reset need a guest held at the cut; a fault needs none.
        if receipt["hold"] is not (mechanism != "injected_fault"):
            reasons.append("hold-mismatch")
    elif index == 2:
        if receipt["mechanism"] != mechanism:
            reasons.append("wrong-mechanism")
        elif mechanism == "injected_fault":
            if receipt["failed_barrier"] != cut_step:
                reasons.append("wrong-barrier")
            if not _int_is(receipt["arm_exit"], 0):
                reasons.append(f"nonzero-exit:{stage}")
        elif mechanism == "process_termination":
            cut = receipts[1]
            if cut is None or receipt["terminated_pid"] != cut["guest_pid"]:
                reasons.append("wrong-terminated-pid")
            if receipt["terminated_by"] != "controller":
                reasons.append("termination-not-controller")
        else:
            if receipt["graceful_shutdown"] is not False:
                reasons.append("graceful-shutdown")
            _check_controller_log(receipt["controller_log"], log, request["nonce"],
                                  request["lane"], reasons)
    elif index == 3:
        if not _int_is(receipt["inspect_exit"], 0):
            reasons.append(f"nonzero-exit:{stage}")
        if receipt["recovery_pending"] is not True:
            reasons.append("recovery-not-pending")
    elif not _int_is(receipt["retry_exit"], 0):
        reasons.append(f"nonzero-exit:{stage}")


def _check_boots(mechanism: str, receipts: list, reasons: list[str]) -> None:
    """Fault and kill stay in one guest boot; a reset moves to a new boot of the same guest."""
    if any(receipt is None for receipt in receipts):
        return
    boots = [receipt["boot_id"] for receipt in receipts]
    if mechanism != "abrupt_vm_reset":
        if any(boot != boots[0] for boot in boots):
            reasons.append("kill-crossed-boot" if mechanism == "process_termination"
                           else "fault-crossed-boot")
        return
    if boots[0] != boots[1]:
        reasons.append("boot-changed-before-cut")
    if receipts[2]["reset_from_boot"] != boots[1]:
        reasons.append("reset-from-wrong-boot")
    if boots[2] == boots[1]:
        reasons.append("reset-same-boot")
    if boots[3] != boots[2] or boots[4] != boots[2]:
        reasons.append("boot-changed-after-reset")


def _check_receipts(files: Mapping[str, bytes], base: str, request: dict, request_sha256: str,
                    reasons: list[str]) -> None:
    expected = {f"{base}/receipts/{receipt_name(index)}" for index in range(len(STAGES))}
    for path in files:
        if path.startswith(f"{base}/receipts/") and path not in expected:
            reasons.append("unexpected-receipt")
    log = files.get(f"{base}/controller.log")
    receipts: list[dict | None] = [None] * len(STAGES)
    previous = request_sha256
    for index, stage in enumerate(STAGES):
        raw = files.get(f"{base}/receipts/{receipt_name(index)}")
        if raw is None:
            reasons.append("missing-acknowledgement" if index == 1 else f"missing-receipt:{stage}")
            continue
        receipt = _document(raw)
        if (not _exact(receipt, receipt_keys(index, request["mechanism"], request["lane"]))
                or receipt["schema"] != RECEIPT_SCHEMA or not _field(receipt["boot_id"])):
            reasons.append(f"malformed-receipt:{stage}")
            continue
        if (receipt["stage"] != stage or not _int_is(receipt["seq"], index + 1)
                or receipt["previous_sha256"] != previous):
            reasons.append("out-of-order")
        previous = hashlib.sha256(raw).hexdigest()
        if receipt["nonce"] != request["nonce"]:
            reasons.append("stale-nonce")
        if receipt["request_sha256"] != request_sha256:
            reasons.append("request-digest-mismatch")
        if receipt["guest_id"] != request["guest_id"]:
            reasons.append("foreign-guest")
        if (receipt["volume_id"] != request["volume_id"]
                or receipt["storage_fingerprint"] != request["storage_fingerprint"]):
            reasons.append("cross-volume")
        if receipt["boot_id"] == request["host_boot_id"]:
            reasons.append("guest-is-host")
        _check_stage(index, receipt, request, receipts, log, reasons)
        receipts[index] = receipt
    _check_boots(request["mechanism"], receipts, reasons)


def _trace_lines(raw: bytes | None) -> list[dict] | None:
    if raw is None or not raw or len(raw) > MAX_FILE_BYTES or not raw.endswith(b"\n"):
        return None
    lines = []
    for number, text in enumerate(raw[:-1].split(b"\n"), start=1):
        line = _document(text)
        if (not _exact(line, ("seq", "event", "detail")) or not _int_is(line["seq"], number)
                or not isinstance(line["event"], str) or not isinstance(line["detail"], str)):
            return None
        lines.append(line)
    return lines


def _check_trace(raw: bytes | None, case: str, mechanism: str, reasons: list[str]) -> None:
    lines = _trace_lines(raw)
    if lines is None:
        reasons.append("trace-malformed")
        return
    events = [line["event"] for line in lines]
    if events != expected_events(case, mechanism):
        # A killed or reset guest cannot have recorded "armed": a substituted fault.
        substituted = mechanism != "injected_fault" and "armed" in events
        reasons.append("substituted-fault" if substituted else "trace-sequence")
        return
    cuts = [line["detail"] for line in lines if line["event"] == "cut_reached"]
    if cuts[-1] != CUT_STEPS[case] or (len(cuts) == 2 and cuts[0] != "before-replace"):
        reasons.append("wrong-cut-step")


def _check_red_control(files: Mapping[str, bytes], base: str, request: dict,
                       reasons: list[str]) -> None:
    """The broken commit point was refused on this guest, before this very request."""
    raw = files.get(f"{base}/red-control.json")
    trace = files.get(f"{base}/red-control-trace.jsonl")
    if raw is None or trace is None:
        reasons.append("red-control-missing")
        return
    if hashlib.sha256(raw).hexdigest() != request["red_control_sha256"]:
        reasons.append("red-control-unbound")
    record = _document(raw)
    lines = _trace_lines(trace)
    case, mechanism = request["case"], request["mechanism"]
    if (not _exact(record, _RED_KEYS) or record["schema"] != RED_CONTROL_SCHEMA
            or any(record[key] != request[key] for key in _RED_SHARED_KEYS)
            or not _int_is(record["inspect_exit"], 1)
            or record["inspect_reason"] != RED_CONTROL_REASON
            or not _field(record["boot_before"]) or not _field(record["boot_after"])
            or request["host_boot_id"] in (record["boot_before"], record["boot_after"])
            or (record["boot_before"] != record["boot_after"]) != (mechanism == "abrupt_vm_reset")
            or record["trace_sha256"] != hashlib.sha256(trace).hexdigest()
            or lines is None
            or [line["event"] for line in lines] != red_control_events(case, mechanism)
            or lines[0]["detail"] != case):
        reasons.append("red-control-not-red")


def validate_exchange(case: str, mechanism: str, files: Mapping[str, bytes],
                      lane: str = POSIX_LANE) -> tuple[list[str], dict]:
    """Reasons the exchange for one cell blocks (empty when it holds), plus its identity."""
    base = cell_directory(case, mechanism)
    reasons: list[str] = []
    info = {"binding_class": "", "nonce": "", "host_status": ""}
    raw_request = files.get(f"{base}/request.json")
    request = _document(raw_request)
    if raw_request is None:
        return ["missing-request"], info
    if not _check_request(request, case, mechanism, lane, reasons):
        return reasons, info
    info["binding_class"] = request["binding_class"]
    info["nonce"] = request["nonce"]
    request_sha256 = hashlib.sha256(raw_request).hexdigest()
    if request["lane"] in WINDOWS_LANES:
        _check_red_control(files, base, request, reasons)
    _check_receipts(files, base, request, request_sha256, reasons)
    _check_trace(files.get(f"{base}/trace/external-trace.jsonl"), case, mechanism, reasons)
    verdict = _document(files.get(f"{base}/host-verdict.json"))
    if (not _exact(verdict, _VERDICT_KEYS) or verdict["schema"] != VERDICT_SCHEMA
            or not isinstance(verdict["reasons"], list)):
        reasons.append("missing-host-verdict")
    else:
        info["host_status"] = verdict["status"]
        if (verdict["nonce"], verdict["request_sha256"], verdict["case"], verdict["mechanism"],
                verdict["binding_class"]) != (request["nonce"], request_sha256, case, mechanism,
                                              request["binding_class"]):
            reasons.append("verdict-for-another-request")
        elif verdict["status"] == "blocked" or verdict["reasons"]:
            reasons.extend(f"host:{reason}" for reason in verdict["reasons"]
                           if isinstance(reason, str))
            reasons.append("host-blocked")
        else:
            expected = "pass" if request["binding_class"] == "lab" else "diagnostic"
            if not reasons and verdict["status"] != expected:
                reasons.append("verdict-disagrees")
            elif reasons and verdict["status"] != "blocked":
                reasons.append("verdict-disagrees")
    return sorted(set(reasons)), info


# --------------------------------------------------------------------------
# Family contract
# --------------------------------------------------------------------------

def observe(job: Job, files: Mapping[str, bytes]) -> dict:
    case, mechanism = job.attributes["case"], job.attributes["mechanism"]
    reasons, info = validate_exchange(case, mechanism, files,
                                      job.attributes.get("guest_lane", POSIX_LANE))
    if "missing-request" in reasons:
        entries = [missing_observation("exchange_reasons", "count", "request.json absent"),
                   missing_observation("lab_bound", "flag", "request.json absent")]
        status = "blocked"
    else:
        lab = info["binding_class"] == "lab"
        status = "blocked" if reasons else ("pass" if lab else "diagnostic")
        entries = [observation("exchange_reasons", len(reasons), "count", rule="equals", limit=0,
                               limit_source="native_lab exchange contract"),
                   observation("lab_bound", 1 if lab else 0, "flag", kind="flag", rule="equals",
                               limit=1, limit_source="native_lab binding class")]
    evidence = {"binding_class": info["binding_class"], "nonce": info["nonce"],
                "reasons": reasons, "status": status}
    return observations_document(job.id, entries, evidence)


def reduce(plan: native_plan.Plan, observations: Mapping[str, dict]) -> dict:
    """Native plans pass only lab-bound exchanges; synthetic ones stay diagnostic.

    In a dry plan a valid synthetic exchange reduces to "pass" so the contract check can
    tell it from a broken one; dry plans never emit a native pass.
    """
    jobs = [job for job in plan.jobs if job.family == FAMILY]
    nonces = Counter(observations[job.id].get("evidence", {}).get("nonce", "")
                     for job in jobs if job.id in observations)
    states = {}
    for job in jobs:
        document = observations.get(job.id)
        if document is None or job.blocked_reason:
            states[job.id] = "blocked"
            continue
        evidence = document.get("evidence", {})
        status = evidence.get("status")
        nonce = evidence.get("nonce", "")
        if nonce and nonces[nonce] > 1:
            # One request answered for two cells: a replayed exchange.
            states[job.id] = "fail"
        elif plan.mode == "native":
            states[job.id] = "pass" if status == "pass" else "blocked"
        else:
            states[job.id] = "pass" if status in ("pass", "diagnostic") else "blocked"
    return {"jobs": states}


# --------------------------------------------------------------------------
# Synthetic exchange (dry fixtures and tests)
# --------------------------------------------------------------------------

FORGERIES = ("stale_nonce", "reset_same_boot", "cross_volume_retry", "missing_acknowledgement",
             "kill_across_boots", "substituted_fault")
WINDOWS_FORGERIES = ("missing_red_control", "red_control_passed", "red_control_swapped",
                     "other_toolchain", "no_unexpected_shutdown")


def _sha(text: str) -> str:
    return hashlib.sha256(text.encode("utf-8")).hexdigest()


def _synthetic_red_control(request: Mapping[str, Any], base: str,
                           forgery: str | None) -> dict[str, bytes]:
    case, mechanism = request["case"], request["mechanism"]
    trace = b"".join(
        canonical_bytes({"seq": seq, "event": event,
                         "detail": case if event == "prepare_started" else "synthetic"})
        for seq, event in enumerate(red_control_events(case, mechanism), start=1))
    record = {key: request[key] for key in _RED_SHARED_KEYS}
    record.update({
        "schema": RED_CONTROL_SCHEMA, "boot_before": "synthetic-red-boot-1",
        "boot_after": ("synthetic-red-boot-2" if mechanism == "abrupt_vm_reset"
                       else "synthetic-red-boot-1"),
        "inspect_exit": 0 if forgery == "red_control_passed" else 1,
        "inspect_reason": RED_CONTROL_REASON,
        "trace_sha256": hashlib.sha256(trace).hexdigest()})
    return {f"{base}/red-control.json": canonical_bytes(record),
            f"{base}/red-control-trace.jsonl": trace}


def synthetic_exchange(case: str, mechanism: str, *, forgery: str | None = None,
                       binding_class: str = "synthetic", lane: str = "posix") -> dict[str, bytes]:
    """The files one cell's exchange leaves behind, from a synthetic controller.

    The trace stands in for the guest fixture's external trace; images are checked by the
    host test, whose verdict is reproduced here.
    """
    windows = lane in WINDOWS_LANES
    if forgery is not None and forgery not in FORGERIES + (WINDOWS_FORGERIES if windows else ()):
        raise ValueError(forgery)
    base = cell_directory(case, mechanism)
    nonce = _sha(f"nonce {case} {mechanism}")[:32]
    request = {"schema": REQUEST_SCHEMA, "binding_class": binding_class,
               "plan_digest": _sha("synthetic plan"), "lane": lane, "nonce": nonce,
               "case": case, "mechanism": mechanism, "cut_step": CUT_STEPS[case],
               "candidate": "0" * 40, "controller_id": "synthetic-controller",
               "host_executable_sha256": _sha("synthetic host executable"),
               "host_boot_id": "synthetic-host-boot",
               "guest_executable_sha256": _sha("synthetic guest executable"),
               "guest_id": "synthetic-guest", "volume_id": "synthetic-volume",
               "storage_fingerprint": "synthetic-storage"}
    red_files: dict[str, bytes] = {}
    if windows:
        request["volume_id"] = "ntfs:" + "a" * 32
        red_files = _synthetic_red_control(request, base, forgery)
        request["red_control_sha256"] = hashlib.sha256(
            red_files[f"{base}/red-control.json"]).hexdigest()
        if forgery == "missing_red_control":
            red_files = {}
        elif forgery == "red_control_swapped":
            red_files[f"{base}/red-control.json"] += b"\n"
    raw_request = canonical_bytes(request)
    request_sha256 = hashlib.sha256(raw_request).hexdigest()
    files = {f"{base}/request.json": raw_request, **red_files}
    first, second = "synthetic-guest-boot-1", "synthetic-guest-boot-2"
    guest_pid = 4242
    previous = request_sha256

    def publish(index: int, body: dict) -> None:
        nonlocal previous
        receipt = dict(body)
        receipt.update({
            "schema": RECEIPT_SCHEMA, "stage": STAGES[index], "seq": index + 1,
            "nonce": ("0123456789abcdef0123456789abcdef"
                      if forgery == "stale_nonce" and index >= 2 else nonce),
            "request_sha256": request_sha256, "previous_sha256": previous,
            "guest_id": request["guest_id"],
            "volume_id": ("synthetic-other-volume"
                          if forgery == "cross_volume_retry" and index == 4
                          else request["volume_id"]),
            "storage_fingerprint": request["storage_fingerprint"]})
        raw = canonical_bytes(receipt)
        files[f"{base}/receipts/{receipt_name(index)}"] = raw
        previous = hashlib.sha256(raw).hexdigest()

    ready = {"boot_id": first, "guest_executable_sha256": request["guest_executable_sha256"],
             "prepare_exit": 0}
    if windows:
        ready["guest_toolchain"] = POSIX_LANE if forgery == "other_toolchain" else lane
    publish(0, ready)
    if forgery != "missing_acknowledgement":
        publish(1, {"boot_id": first, "cut_step": CUT_STEPS[case], "guest_pid": guest_pid,
                    "hold": mechanism != "injected_fault"})
    later = first
    interruption: dict[str, Any] = {"mechanism": mechanism}
    if mechanism == "injected_fault":
        interruption.update({"failed_barrier": CUT_STEPS[case], "arm_exit": 0})
    elif mechanism == "process_termination":
        if forgery == "kill_across_boots":
            later = second
        interruption.update({"terminated_pid": guest_pid, "terminated_by": "controller"})
    else:
        if forgery != "reset_same_boot":
            later = second
        log = f"synthetic controller log\nnonce {nonce}\nreset {first} -> {later}\n".encode()
        if windows and forgery != "no_unexpected_shutdown":
            log += UNEXPECTED_SHUTDOWN + b"7\n"
        files[f"{base}/controller.log"] = log
        interruption.update({"reset_from_boot": first, "graceful_shutdown": False,
                             "controller_log": {"path": "controller.log", "length": len(log),
                                                "sha256": hashlib.sha256(log).hexdigest()}})
    interruption["boot_id"] = later
    publish(2, interruption)
    publish(3, {"boot_id": later, "inspect_exit": 0, "recovery_pending": True})
    publish(4, {"boot_id": later, "retry_exit": 0})

    events = list(expected_events(case, mechanism))
    if forgery == "substituted_fault" and "armed" not in events:
        events.insert(events.index("inspected"), "armed")
    cuts = iter((["before-replace"] if case in CUT_DURING_RECOVERY else []) + [CUT_STEPS[case]])
    lines = []
    for seq, event in enumerate(events, start=1):
        if event == "cut_reached":
            detail = next(cuts)
        elif event in ("prepare_started", "arming"):
            detail = case
        elif event == "armed":
            detail = CUT_STEPS[case]
        else:
            detail = "synthetic"
        lines.append(canonical_bytes({"seq": seq, "event": event, "detail": detail}))
    files[f"{base}/trace/external-trace.jsonl"] = b"".join(lines)

    # The host verdict the controller test writes for this exchange.
    files[f"{base}/host-verdict.json"] = b""
    reasons, _info = validate_exchange(case, mechanism, files, lane)
    host_reasons = sorted(reason for reason in reasons
                          if reason not in ("missing-host-verdict", "verdict-disagrees"))
    status = ("blocked" if host_reasons else "pass" if binding_class == "lab" else "diagnostic")
    files[f"{base}/host-verdict.json"] = canonical_bytes({
        "schema": VERDICT_SCHEMA, "binding_class": binding_class, "case": case,
        "mechanism": mechanism, "nonce": nonce, "request_sha256": request_sha256,
        "status": status, "reasons": host_reasons})
    return files


DRY_LANE = "dry-linux"


def dry_fixtures() -> dict:
    files = {f"{DRY_LANE}/lab/{case}/{mechanism}": synthetic_exchange(case, mechanism)
             for case in CASES for mechanism in MECHANISMS}
    kill = f"{DRY_LANE}/lab/abort_previous_commit/process_termination"
    reset = f"{DRY_LANE}/lab/abort_previous_commit/abrupt_vm_reset"
    broken = []
    for forgery in FORGERIES:
        mechanism = ("abrupt_vm_reset" if forgery in ("reset_same_boot", "cross_volume_retry")
                     else "process_termination")
        broken.append({"name": forgery, "job": reset if mechanism == "abrupt_vm_reset" else kill,
                       "files": synthetic_exchange("abort_previous_commit", mechanism,
                                                   forgery=forgery)})
    broken.append({"name": "absent-exchange", "job": kill, "files": {}})
    return {
        "inputs": {
            "lanes": {DRY_LANE: {"platform": "linux",
                                 "roles": {"gtest": {"requirement": "required"}}}},
            "families": {FAMILY: {"lane": DRY_LANE}},
        },
        "files": files,
        "broken": broken,
    }
