#!/usr/bin/env python3
"""Native evidence family `server`: the historical, candidate and promotion server smoke.

One lane carries five independent jobs:

* `history-import` reads the archived server-load qualification (command, log, JUnit
  and receipt) and the original build, server and test binaries through bindings, only
  to hash and copy them. Nothing archived is ever executed. The 50 same-debuggee
  iterations stay history; none of that is current qualification.
* `smoke-424242` runs `luminumbra_server_app --smoke` for seed 424242, preset default,
  radii 4 and 2, 90 ticks, autosave 30, under the unchanged 120 second guard.
* `smoke-1337` is an additional explicit seed-1337 smoke. It is not required and never
  stands in for the strict gate or the historical workload.
* `ci-strict` and `ci-promotion` import the receipts of the strict CI smoke and of the
  final main promotion smoke. CI work is reused only when the exact smoke name, argv,
  artifact, candidate and executable digest are bound and the producer is verified.
  Generic green CI proves nothing here.

The family never depends on `repeats`: promotion cannot be made to pass by the crash
campaign, and the campaign cannot change a server verdict. `join_qualification` is the
only place both meet. A complete join says `qualified` with `cause=unresolved`; only an
independently reviewed reproduction, fix and red/green regression resolves a cause, and
that is never decided here.

Family contract: `FAMILY`, `recipes`, `observe`, `reduce`, `dry_fixtures`.
"""

from __future__ import annotations

import hashlib
import importlib.util
import json
import re
import sys
import tempfile
import xml.etree.ElementTree as ET
from pathlib import Path
from typing import Any, Callable, Mapping, Sequence

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))

import native_plan as np_  # noqa: E402
import repeat_qualification as rq  # noqa: E402
from native_plan import (  # noqa: E402
    INPROC_HANDLERS, Job, OutputSpec, PlanError, Recipe, canonical_bytes, expect_int,
    expect_mapping, file_sha256, is_sha256, loads_strict, missing_observation, observation,
    observations_document,
)

FAMILY = "server"
ISSUES = (69,)
LANE_ROLE = "server"
RECEIPT_SCHEMA = "luminumbra.server_smoke_receipt.v1"
HISTORY_SCHEMA = "luminumbra.server_history_import.v1"
VERIFICATION_SCHEMA = "luminumbra.server_receipt_verification.v1"
ARTIFACT_SCHEMA = "luminumbra.server_tick.v1"
GATES = ("strict-ci", "main-promotion")
GUARD_SECONDS = int(rq.DEFAULT_TIMEOUT_SECONDS)
TIMEOUT_SOURCE = "repeat_qualification.DEFAULT_TIMEOUT_SECONDS"
MAX_COPY_BYTES = 8 * 1024 * 1024

STRICT_SEED = 424242
EXPLICIT_SEED = 1337
PRESET = "default"
SURFACE_RADIUS = 4
COLLISION_RADIUS = 2
TICKS = 90
AUTOSAVE_TICKS = 30
SERVER_NAME = "luminumbra_server_app"
ARTIFACT_NAME = "server-smoke.json"

# The mesh sub-hash is render-only and intentionally non-deterministic; the server
# itself does not require it to match, so neither does this gate.
SIM_SUB_HASHES = ("terrain", "water", "entities", "wind", "weather", "aether", "aether_state",
                  "scents", "ecology")
REGIONAL_HASHES = ("regions", "creatures", "items", "pages")

HISTORY_ROLES = {"cmd": "history-cmd.txt", "log": "history-log.txt",
                 "junit": "history-junit.xml", "receipt": "history-receipt.json"}
HISTORY_BINARIES = ("build", "server", "test")
NOTES = ("the archived command is read and hashed, never executed",
         "the 50 same-debuggee iterations are history only and are not current qualification",
         "an additional seed-1337 smoke never substitutes for the strict gate",
         "a complete join is qualified with cause unresolved until an independently reviewed "
         "reproduction, fix and red/green regression exists")


# --------------------------------------------------------------------------
# Smoke command
# --------------------------------------------------------------------------

def smoke_tail(seed: int) -> tuple[str, ...]:
    """The arguments after the executable, up to and including `--artifact`."""
    return ("--smoke", "--seed", str(seed), "--preset", PRESET, "--radius", str(SURFACE_RADIUS),
            "--collision-radius", str(COLLISION_RADIUS), "--ticks", str(TICKS),
            "--autosave-ticks", str(AUTOSAVE_TICKS), "--artifact")


def smoke_argv(seed: int) -> tuple[str, ...]:
    return ("{executable}", *smoke_tail(seed), "{job_dir}/" + ARTIFACT_NAME)


def argv_problem(argv: Any, seed: int) -> str | None:
    """Why a recorded smoke command is not the registered one, or None."""
    if not isinstance(argv, list) or not all(isinstance(item, str) for item in argv):
        return "argv-not-a-string-list"
    tail = smoke_tail(seed)
    if len(argv) != len(tail) + 2:
        return "argv-length"
    name = re.split(r"[\\/]", argv[0])[-1]
    if name.lower() not in (SERVER_NAME, SERVER_NAME + ".exe"):
        return "argv-executable-name"
    if tuple(argv[1:len(tail) + 1]) != tail:
        return "argv-arguments-differ"
    if not argv[-1]:
        return "argv-artifact-path-empty"
    return None


# --------------------------------------------------------------------------
# Artifact validation through the shared perf validator
# --------------------------------------------------------------------------

_PERF: Any = None


def _validators() -> tuple[Callable, Callable]:
    """Use the shared smoke and authority validators, including neutral state encodings."""
    global _PERF
    if _PERF is None:
        directory = ROOT / "tools" / "perf"
        previous = sys.path[:]
        sys.path.insert(0, str(directory))
        try:
            from check_active_regions import authority_digest
            spec = importlib.util.spec_from_file_location("_native_server_perf", directory / "perf.py")
            module = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(module)
            _PERF = (module.validate_server_smoke_evidence, authority_digest)
        finally:
            sys.path[:] = previous
    return _PERF


def artifact_problems(raw: bytes | None, seed: int) -> list[str]:
    """Problems with a smoke artifact: the perf validator plus the full-hash rules."""
    if raw is None:
        return ["artifact-absent"]
    try:
        document = loads_strict(raw)
    except (ValueError, UnicodeDecodeError, np_.NativeBatchError):
        return ["artifact-not-strict-json"]
    if not isinstance(document, dict):
        return ["artifact-not-an-object"]
    problems: list[str] = []
    try:
        validate_smoke, authority_digest = _validators()
    except (OSError, ImportError) as error:
        return ["perf-validator-unavailable:" + type(error).__name__]
    try:
        with tempfile.TemporaryDirectory(prefix="server-smoke-") as scratch:
            path = Path(scratch) / ARTIFACT_NAME
            path.write_bytes(raw)
            validate_smoke(path, {
                "ticks": TICKS, "surface_radius": SURFACE_RADIUS,
                "collision_radius": COLLISION_RADIUS, "seed": seed, "world_preset": PRESET})
    except ValueError as error:
        problems.append("perf-validator:" + str(error)[:160])
    except (OSError, ImportError) as error:
        problems.append("perf-validator-unavailable:" + type(error).__name__)
    runs = document.get("runs")
    if document.get("sub_hashes_match") is not True:
        problems.append("sub-hashes-not-matching")
    first, replay = document.get("sub_hashes"), document.get("sub_hashes_replay")
    if not isinstance(first, dict) or not isinstance(replay, dict):
        problems.append("sub-hashes-absent")
    else:
        for name in SIM_SUB_HASHES:
            if not authority_digest(name, first.get(name)) or first.get(name) != replay.get(name):
                problems.append(f"sub-hash-differs:{name}")
    if isinstance(runs, list) and len(runs) == 2 and all(isinstance(run, dict) for run in runs):
        # Older smoke artifacts omit regional names. Once present, require every
        # checkpoint to agree, including the empty identity for absent rosters.
        sections = (first, replay, *(run.get("sub_hashes") for run in runs))
        if any(key in sub for sub in sections if isinstance(sub, dict) for key in REGIONAL_HASHES):
            for name in (*REGIONAL_HASHES, "plants"):
                values = [sub.get(name) if isinstance(sub, dict) else None for sub in sections]
                if not isinstance(values[0], str) or any(value != values[0] for value in values):
                    problems.append(f"sub-hash-differs:{name}")
        if (not authority_digest("world_hash", document.get("world_hash"))
                or any(run.get("world_hash") != document.get("world_hash") for run in runs)):
            problems.append("run-world_hash-differs")
        # SmokeArtifact writes plants only inside the per-run records. Require
        # both copies of every simulation component, even when neutral.
        original, repeated = (run.get("sub_hashes") for run in runs)
        if not all(isinstance(item, dict) for item in (original, repeated, first, replay)):
            problems.append("run-sub-hashes-absent")
        else:
            for name in SIM_SUB_HASHES:
                if original.get(name) != first.get(name) or repeated.get(name) != replay.get(name):
                    problems.append(f"run-sub-hash-differs:{name}")
            if (not authority_digest("plants", original.get("plants"))
                    or original.get("plants") != repeated.get("plants")):
                problems.append("run-sub-hash-differs:plants")
        if document.get("ticks_requested") != TICKS:
            problems.append("ticks-requested")
    return problems


# --------------------------------------------------------------------------
# Recipes
# --------------------------------------------------------------------------

def _outputs(*names: str, optional: Sequence[str] = ()) -> tuple[OutputSpec, ...]:
    return tuple([OutputSpec("result", name) for name in names]
                 + [OutputSpec("diagnostic", name, False) for name in optional])


def _logical(value: Any, what: str) -> str:
    try:
        return np_.logical_path(value)
    except PlanError:
        raise PlanError("bad-logical-file", what) from None


def recipes(inputs: Mapping[str, Any]) -> list[Recipe]:
    config = inputs["families"][FAMILY]
    expect_mapping(config, FAMILY, ("lane", "history", "ci"), ("lane", "history", "ci"))
    lane = config["lane"]
    dry = inputs["candidate"] == np_.ZERO_SHA
    candidate = inputs["candidate"]
    record = inputs["lanes"].get(lane)
    if record is None or LANE_ROLE not in record["roles"]:
        raise PlanError("server-lane-lacks-server-role", lane)
    pinned = record["roles"][LANE_ROLE].get("sha256")
    if pinned is None and not dry:
        raise PlanError("server-binary-unpinned", "bind the candidate server digest in the lane role")

    history = config["history"]
    expect_mapping(history, "history", ("files", "digests", "binaries", "binary_digests"),
                   ("files", "digests", "binaries", "binary_digests"))
    expect_mapping(history["files"], "history files", tuple(HISTORY_ROLES), tuple(HISTORY_ROLES))
    expect_mapping(history["digests"], "history digests", tuple(HISTORY_ROLES), tuple(HISTORY_ROLES))
    expect_mapping(history["binaries"], "history binaries", HISTORY_BINARIES, HISTORY_BINARIES)
    expect_mapping(history["binary_digests"], "history binary digests", HISTORY_BINARIES, HISTORY_BINARIES)
    for table in (history["digests"], history["binary_digests"]):
        if not all(is_sha256(value) for value in table.values()):
            raise PlanError("bad-expected-digest", "history")
    files = {role: _logical(history["files"][role], f"history {role}") for role in HISTORY_ROLES}
    binaries = {role: _logical(history["binaries"][role], f"history {role} binary")
                for role in HISTORY_BINARIES}

    ci = config["ci"]
    expect_mapping(ci, "ci", ("smoke_name", "strict", "promotion"), ("smoke_name", "strict", "promotion"))
    smoke_name = ci["smoke_name"]
    if not isinstance(smoke_name, str) or not re.fullmatch(r"[A-Za-z0-9_.:/-]{1,200}", smoke_name):
        raise PlanError("bad-smoke-name")

    def gate_attributes(key: str, gate: str) -> dict:
        entry = ci[key]
        expect_mapping(entry, key, ("receipt", "artifact", "junit", "executable_sha256", "chain"),
                       ("receipt", "artifact", "junit", "executable_sha256"))
        if not is_sha256(entry["executable_sha256"]):
            raise PlanError("bad-expected-digest", key)
        chain = entry.get("chain", [])
        if not isinstance(chain, list):
            raise PlanError("bad-chain", key)
        return {"gate": gate, "smoke_name": smoke_name, "candidate_sha": candidate,
                "seed": STRICT_SEED, "expected_executable_sha256": entry["executable_sha256"],
                "files": {name: _logical(entry[name], f"{key} {name}")
                          for name in ("receipt", "artifact", "junit")},
                "chain": [_logical(item, f"{key} chain") for item in chain]}

    def workload(seed: int) -> dict:
        return {"seed": seed, "preset": PRESET, "surface_radius": SURFACE_RADIUS,
                "collision_radius": COLLISION_RADIUS, "ticks": TICKS, "autosave_ticks": AUTOSAVE_TICKS}

    jobs = [
        Job(id=f"{lane}/{FAMILY}/history-import", family=FAMILY, issues=ISSUES, kind="import",
            role="inproc", argv=("inproc:server_history",),
            outputs=_outputs("history.json", *HISTORY_ROLES.values()),
            timeout_seconds=GUARD_SECONDS, timeout_source=TIMEOUT_SOURCE,
            seed_note="not applicable: archived evidence is hashed, no world is generated",
            attributes={"role": "history", "files": files, "binaries": binaries,
                        "expected_digests": dict(history["digests"]),
                        "expected_binary_digests": dict(history["binary_digests"]),
                        "history_only": True}),
        Job(id=f"{lane}/{FAMILY}/smoke-{STRICT_SEED}", family=FAMILY, issues=ISSUES, kind="native",
            role=LANE_ROLE, argv=smoke_argv(STRICT_SEED), outputs=_outputs(ARTIFACT_NAME),
            timeout_seconds=GUARD_SECONDS, timeout_source=TIMEOUT_SOURCE, seed=STRICT_SEED,
            seed_note="the smoke seed is the world seed",
            attributes={"role": "smoke", "gate": "strict-candidate", "workload": workload(STRICT_SEED),
                        "exe_sha256": pinned, "seed": STRICT_SEED}),
        Job(id=f"{lane}/{FAMILY}/smoke-{EXPLICIT_SEED}", family=FAMILY, issues=ISSUES, kind="native",
            role=LANE_ROLE, argv=smoke_argv(EXPLICIT_SEED), outputs=_outputs(ARTIFACT_NAME),
            timeout_seconds=GUARD_SECONDS, timeout_source=TIMEOUT_SOURCE, seed=EXPLICIT_SEED,
            seed_note="the smoke seed is the world seed", required=False,
            attributes={"role": "smoke", "gate": "additional-explicit",
                        "workload": workload(EXPLICIT_SEED), "exe_sha256": pinned,
                        "seed": EXPLICIT_SEED, "substitutes_for": []}),
    ]
    for key, gate, name in (("strict", "strict-ci", "ci-strict"), ("promotion", "main-promotion", "ci-promotion")):
        jobs.append(Job(
            id=f"{lane}/{FAMILY}/{name}", family=FAMILY, issues=ISSUES, kind="import",
            role="inproc", argv=("inproc:server_ci_receipt",),
            outputs=_outputs("ci-receipt.json", "ci-artifact.json", "ci-junit.xml", "verification.json"),
            timeout_seconds=GUARD_SECONDS, timeout_source=TIMEOUT_SOURCE,
            seed_note="not applicable: a recorded CI receipt is verified, no world is generated",
            attributes={"role": "ci", **gate_attributes(key, gate)}))
    return [Recipe(id="server", family=FAMILY, issues=ISSUES, jobs=tuple(jobs),
                   description="historical import, candidate smoke, strict CI and main-promotion smoke")]


# --------------------------------------------------------------------------
# In-process producers (read only)
# --------------------------------------------------------------------------

def _read_capped(path: Path) -> bytes:
    with open(path, "rb") as handle:
        data = handle.read(MAX_COPY_BYTES + 1)
    if len(data) > MAX_COPY_BYTES:
        raise OSError("file-too-large")
    return data


def _history_handler(job: Job, context: Mapping[str, Any]) -> dict[str, bytes]:
    resolve = context["resolve"]
    produced: dict[str, bytes] = {}
    report: dict[str, Any] = {"schema": HISTORY_SCHEMA, "files": {}, "binaries": {}, "errors": []}
    for role, name in HISTORY_ROLES.items():
        try:
            data = _read_capped(resolve(job.attributes["files"][role]))
        except (OSError, PlanError) as error:
            report["errors"].append({"role": role, "error": type(error).__name__})
            continue
        produced[name] = data
        report["files"][role] = {"sha256": hashlib.sha256(data).hexdigest(), "size": len(data)}
    for role in HISTORY_BINARIES:
        try:
            path = resolve(job.attributes["binaries"][role])
            report["binaries"][role] = {"sha256": file_sha256(path), "size": Path(path).stat().st_size}
        except (OSError, PlanError) as error:
            report["errors"].append({"role": role + "-binary", "error": type(error).__name__})
    produced["history.json"] = canonical_bytes(report)
    return produced


def _default_producer_verifier(document: Any) -> None:
    sys.path.insert(0, str(ROOT / "tools" / "ci"))
    try:
        import qualification_capture  # type: ignore
    finally:
        sys.path.remove(str(ROOT / "tools" / "ci"))
    qualification_capture.verify_producer(document)


def _default_chain_validator(expected: str, paths: Sequence[Any]) -> None:
    sys.path.insert(0, str(ROOT / "tools" / "ci"))
    try:
        import qualification_capture  # type: ignore
    finally:
        sys.path.remove(str(ROOT / "tools" / "ci"))
    qualification_capture.validate_chain(expected, [str(path) for path in paths])


# Replaced in tests; the defaults use the GitHub API and git and so need a network host.
PRODUCER_VERIFIER: Callable[[Any], Any] = _default_producer_verifier
CHAIN_VALIDATOR: Callable[[str, Sequence[Any]], Any] = _default_chain_validator


def _outcome(call: Callable[[], Any]) -> dict:
    try:
        call()
    except Exception as error:  # a verifier may raise anything; its outcome is the evidence
        return {"ok": False, "error": f"{type(error).__name__}: {str(error)[:200]}"}
    return {"ok": True}


def _ci_handler(job: Job, context: Mapping[str, Any]) -> dict[str, bytes]:
    resolve = context["resolve"]
    attrs = job.attributes
    produced: dict[str, bytes] = {}
    names = {"receipt": "ci-receipt.json", "artifact": "ci-artifact.json", "junit": "ci-junit.xml"}
    errors: list[dict] = []
    for role, name in names.items():
        try:
            produced[name] = _read_capped(resolve(attrs["files"][role]))
        except (OSError, PlanError) as error:
            errors.append({"role": role, "error": type(error).__name__})
    verification: dict[str, Any] = {"schema": VERIFICATION_SCHEMA, "errors": errors,
                                    "producer": None, "chain": None}
    receipt = None
    if "ci-receipt.json" in produced:
        try:
            receipt = loads_strict(produced["ci-receipt.json"])
        except (ValueError, UnicodeDecodeError, np_.NativeBatchError):
            receipt = None
    if isinstance(receipt, dict) and isinstance(receipt.get("producer"), dict):
        verification["producer"] = _outcome(lambda: PRODUCER_VERIFIER(receipt["producer"]))
    if attrs["chain"] and isinstance(receipt, dict):
        try:
            paths = [resolve(item) for item in attrs["chain"]]
            verification["chain"] = _outcome(lambda: CHAIN_VALIDATOR(attrs["candidate_sha"], paths))
        except (PlanError, OSError) as error:
            verification["chain"] = {"ok": False, "error": type(error).__name__}
    produced["verification.json"] = canonical_bytes(verification)
    return produced


INPROC_HANDLERS["server_history"] = _history_handler
INPROC_HANDLERS["server_ci_receipt"] = _ci_handler


# --------------------------------------------------------------------------
# Observation
# --------------------------------------------------------------------------

def _flag(name: str, ok: bool | None, reason: str = "") -> dict:
    if ok is None:
        return missing_observation(name, "flag", reason or "not observed")
    return observation(name, 1 if ok else 0, "flag", kind="flag", rule="equals", limit=1,
                       limit_source="native_server contract")


def _json(raw: bytes | None) -> Any:
    if raw is None:
        return None
    try:
        return loads_strict(raw)
    except (ValueError, UnicodeDecodeError, np_.NativeBatchError):
        return None


def _digest(raw: bytes) -> str:
    return hashlib.sha256(raw).hexdigest()


def _observe_smoke(job: Job, files: Mapping[str, bytes]) -> dict:
    seed = job.attributes["seed"]
    raw = files.get(ARTIFACT_NAME)
    evidence: dict[str, Any] = {"gate": job.attributes["gate"], "workload": job.attributes["workload"],
                                "job_argv": list(job.argv), "exe_sha256": job.attributes["exe_sha256"],
                                "problems": []}
    if raw is None:
        entries = [_flag(name, None, "server-smoke.json absent")
                   for name in ("artifact_valid", "hashes_match", "argv_exact")]
        evidence["problems"].append("artifact-absent")
        return observations_document(job.id, entries, evidence)
    problems = artifact_problems(raw, seed)
    evidence["problems"] = problems
    evidence["artifact_sha256"] = _digest(raw)
    hash_problems = [item for item in problems if "hash" in item]
    entries = [_flag("artifact_valid", not problems),
               _flag("hashes_match", not hash_problems),
               _flag("argv_exact", argv_problem(["luminumbra_server_app", *job.argv[1:-1], "x"], seed) is None)]
    return observations_document(job.id, entries, evidence)


def _observe_history(job: Job, files: Mapping[str, bytes]) -> dict:
    attrs = job.attributes
    report = _json(files.get("history.json"))
    evidence: dict[str, Any] = {"role": "history", "history_only": True, "notes": list(NOTES[:2]),
                                "problems": []}
    if not isinstance(report, dict) or report.get("schema") != HISTORY_SCHEMA:
        evidence["problems"].append("history-report-absent")
        entries = [_flag(name, None, "history.json absent") for name in
                   ("files_pinned", "binaries_match", "receipt_readable", "complete")]
        return observations_document(job.id, entries, evidence)
    seen = report.get("files", {}) if isinstance(report.get("files"), dict) else {}
    binaries = report.get("binaries", {}) if isinstance(report.get("binaries"), dict) else {}
    pinned = True
    for role in HISTORY_ROLES:
        copy = files.get(HISTORY_ROLES[role])
        want = attrs["expected_digests"][role]
        if copy is None or seen.get(role, {}).get("sha256") != want or _digest(copy) != want:
            pinned = False
            evidence["problems"].append(f"history-{role}-digest")
    matched = True
    for role in HISTORY_BINARIES:
        if binaries.get(role, {}).get("sha256") != attrs["expected_binary_digests"][role]:
            matched = False
            evidence["problems"].append(f"history-{role}-binary-digest")
    receipt = _json(files.get(HISTORY_ROLES["receipt"]))
    readable = isinstance(receipt, dict) and receipt.get("schema") == "luminumbra.repeat_qualification.v1"
    if readable:
        iterations = receipt.get("iterations")
        evidence["same_debuggee_iterations"] = len(iterations) if isinstance(iterations, list) else None
        evidence["archived_status"] = receipt.get("status") if isinstance(receipt.get("status"), str) else None
    else:
        evidence["problems"].append("history-receipt-unreadable")
    evidence["errors"] = report.get("errors", [])
    complete = not report.get("errors")
    if not complete:
        evidence["problems"].append("history-read-errors")
    entries = [_flag("files_pinned", pinned), _flag("binaries_match", matched),
               _flag("receipt_readable", readable), _flag("complete", complete)]
    return observations_document(job.id, entries, evidence)


def junit_problems(raw: bytes | None, smoke_name: str) -> list[str]:
    """The exact smoke case must run and finish; the CTest skip rules apply to every case."""
    if raw is None:
        return ["junit-absent"]
    try:
        root = ET.fromstring(raw)
    except ET.ParseError:
        return ["junit-unparseable"]
    cases = list(root.iter("testcase"))
    if not cases:
        return ["junit-has-no-cases"]
    sys.path.insert(0, str(ROOT / "tools" / "ci"))
    try:
        import check_ctest_junit  # type: ignore
    finally:
        sys.path.remove(str(ROOT / "tools" / "ci"))
    problems: list[str] = []
    named = [case for case in cases if case.get("name") == smoke_name]
    if len(named) != 1:
        problems.append("smoke-case-missing" if not named else "smoke-case-duplicated")
    for case in cases:
        if (case.get("status") not in (None, "run") or case.get("result") not in (None, "completed")
                or case.find("failure") is not None or case.find("error") is not None):
            problems.append("case-not-run:" + str(case.get("name")))
        elif case.find("skipped") is not None and not check_ctest_junit.skip_is_allowed(case):
            problems.append("case-skipped:" + str(case.get("name")))
    return problems


def _observe_ci(job: Job, files: Mapping[str, bytes]) -> dict:
    attrs = job.attributes
    receipt = _json(files.get("ci-receipt.json"))
    verification = _json(files.get("verification.json"))
    evidence: dict[str, Any] = {"gate": attrs["gate"], "smoke_name": attrs["smoke_name"],
                                "problems": []}
    problems: list[str] = evidence["problems"]
    names = ("receipt_valid", "gate_matches", "candidate_matches", "smoke_name_exact", "argv_exact",
             "artifact_bound", "artifact_valid", "executable_matches", "junit_clean",
             "producer_verified")
    if not isinstance(receipt, dict) or receipt.get("schema") != RECEIPT_SCHEMA:
        problems.append("receipt-absent-or-invalid")
        return observations_document(job.id, [_flag(name, None, "ci receipt absent") for name in names],
                                     evidence)
    smoke = receipt.get("smoke") if isinstance(receipt.get("smoke"), dict) else {}
    artifact = files.get("ci-artifact.json")
    junit = files.get("ci-junit.xml")
    entries = [_flag("receipt_valid", True)]

    def check(name: str, ok: bool, reason: str) -> None:
        if not ok:
            problems.append(reason)
        entries.append(_flag(name, ok))

    check("gate_matches", receipt.get("gate") == attrs["gate"], "gate-differs")
    check("candidate_matches", receipt.get("candidate_sha") == attrs["candidate_sha"], "candidate-differs")
    check("smoke_name_exact", smoke.get("name") == attrs["smoke_name"], "smoke-name-differs")
    reason = argv_problem(smoke.get("argv"), attrs["seed"])
    check("argv_exact", reason is None, reason or "")
    bound = (artifact is not None and is_sha256(smoke.get("artifact_sha256"))
             and _digest(artifact) == smoke.get("artifact_sha256"))
    check("artifact_bound", bound, "artifact-digest-not-bound")
    artifact_issues = artifact_problems(artifact, attrs["seed"])
    problems.extend(artifact_issues)
    entries.append(_flag("artifact_valid", not artifact_issues))
    check("executable_matches",
          receipt.get("executable_sha256") == attrs["expected_executable_sha256"], "executable-differs")
    issues = junit_problems(junit, attrs["smoke_name"])
    junit_bound = junit is not None and receipt.get("junit_sha256") == _digest(junit)
    if not junit_bound:
        issues.append("junit-digest-not-bound")
    problems.extend(issues)
    entries.append(_flag("junit_clean", not issues))
    producer = verification.get("producer") if isinstance(verification, dict) else None
    if not isinstance(producer, dict) or "ok" not in producer:
        entries.append(_flag("producer_verified", None, "producer verification absent"))
        problems.append("producer-unverified")
    else:
        check("producer_verified", producer["ok"] is True, "producer-rejected")
    if attrs["chain"]:
        chain = verification.get("chain") if isinstance(verification, dict) else None
        if not isinstance(chain, dict) or "ok" not in chain:
            entries.append(_flag("chain_validated", None, "chain validation absent"))
            problems.append("chain-unvalidated")
        else:
            check("chain_validated", chain["ok"] is True, "chain-rejected")
    return observations_document(job.id, entries, evidence)


def observe(job: Job, files: Mapping[str, bytes]) -> dict:
    role = job.attributes["role"]
    if role == "smoke":
        return _observe_smoke(job, files)
    if role == "history":
        return _observe_history(job, files)
    return _observe_ci(job, files)


# --------------------------------------------------------------------------
# Reduction and the join with the crash campaign
# --------------------------------------------------------------------------

def _state(document: Mapping[str, Any] | None) -> str:
    if document is None:
        return "blocked"
    entries = document["observations"]
    if not entries or any(item["status"] == "missing" for item in entries):
        return "blocked"
    return "pass" if all(item["value"] == 1 for item in entries) else "fail"


def gates(plan: Any, states: Mapping[str, str]) -> dict[str, dict]:
    result: dict[str, dict] = {}
    for job in plan.jobs:
        if job.family != FAMILY:
            continue
        item = result.setdefault(job.lane, {"lane": job.lane, "jobs": {}})
        item["jobs"][job.attributes["role"] if job.attributes["role"] != "smoke"
                     else f"smoke-{job.attributes['seed']}"] = {"job": job.id, "state": states[job.id]}
    for item in result.values():
        ci = [entry for entry in plan.jobs if entry.family == FAMILY and entry.lane == item["lane"]
              and entry.attributes["role"] == "ci"]
        item["gates"] = {entry.attributes["gate"]: states[entry.id] for entry in ci}
        item["history"] = item["jobs"].get("history", {}).get("state", "blocked")
        item["candidate_smoke"] = item["jobs"].get(f"smoke-{STRICT_SEED}", {}).get("state", "blocked")
        item["additional_seed_1337"] = item["jobs"].get(f"smoke-{EXPLICIT_SEED}", {}).get("state", "blocked")
        item["complete"] = (item["history"] == "pass" and item["candidate_smoke"] == "pass"
                            and all(item["gates"].get(gate) == "pass" for gate in GATES))
        item["notes"] = list(NOTES)
    return result


def reduce(plan: Any, observations: Mapping[str, dict]) -> dict:
    states = {job.id: _state(observations.get(job.id)) for job in plan.jobs if job.family == FAMILY}
    return {"jobs": states, "gates": gates(plan, states)}


def join_qualification(repeats: Mapping[str, Any], server: Mapping[str, Any]) -> dict[str, dict]:
    """Join the crash campaign and the server gates per lane. Neither can fix the other.

    `repeats` and `server` are the outputs of each family's `reduce`. A lane is
    `qualified` only when its 100 x 20 campaign is entirely clean and the history import,
    candidate smoke, strict CI smoke and main-promotion smoke all pass. The cause stays
    `unresolved`: only an independently reviewed reproduction, fix and red/green
    regression resolves it, and that is not evidence this adapter can produce.
    """
    campaigns = repeats.get("campaigns", {}) if isinstance(repeats, Mapping) else {}
    server_gates = server.get("gates", {}) if isinstance(server, Mapping) else {}
    joined: dict[str, dict] = {}
    for lane in sorted(set(campaigns) | set(server_gates)):
        campaign, gate = campaigns.get(lane), server_gates.get(lane)
        clean = bool(campaign and campaign.get("clean") is True and campaign.get("mode") == "native")
        complete = bool(gate and gate.get("complete") is True)
        if clean and complete:
            verdict = "qualified"
        elif (campaign and campaign.get("failed")) or (gate and "fail" in (
                [gate.get("history"), gate.get("candidate_smoke"), *gate.get("gates", {}).values()])):
            verdict = "not_qualified"
        else:
            verdict = "incomplete"
        joined[lane] = {
            "lane": lane, "verdict": verdict, "cause": "unresolved",
            "repeats": {"clean": clean, "planned": (campaign or {}).get("planned"),
                        "passed": (campaign or {}).get("passed"),
                        "first_fault": (campaign or {}).get("first_fault")},
            "server": {"complete": complete,
                       "history": (gate or {}).get("history", "blocked"),
                       "candidate_smoke": (gate or {}).get("candidate_smoke", "blocked"),
                       "gates": (gate or {}).get("gates", {})},
            "resolution": "requires an independently reviewed reproduction, fix and red/green regression",
            "notes": list(NOTES)}
    return joined


# --------------------------------------------------------------------------
# Dry fixtures
# --------------------------------------------------------------------------

FIXTURE_LANE = "dry-msvc"
FIXTURE_CANDIDATE = np_.ZERO_SHA
FIXTURE_EXE = b"dry server binary\n"
FIXTURE_EXE_SHA = hashlib.sha256(FIXTURE_EXE).hexdigest()
FIXTURE_SMOKE_NAME = "dry_server_smoke_seed_424242"
FIXTURE_HISTORY_TEXT = {
    "cmd": b"dry archived command, never executed\n",
    "log": b"dry archived log\n",
    "junit": b'<testsuite><testcase name="dry"/></testsuite>\n',
    "receipt": canonical_bytes({"schema": "luminumbra.repeat_qualification.v1", "status": "passed",
                                "iterations": [{"index": 1, "status": "exit:0"}]})}
FIXTURE_BINARIES = {"build": b"dry original build\n", "server": b"dry original server\n",
                    "test": b"dry original test\n"}


def synthetic_artifact(seed: int, *, ticks: int = TICKS, sub_hash_drift: bool = False,
                       one_run: bool = False) -> bytes:
    sub = {name: format(index + 1, "016x") for index, name in enumerate(SIM_SUB_HASHES)}
    replay = dict(sub)
    if sub_hash_drift:
        replay["terrain"] = "f" * 16
    run = {"ok": True, "ticks_executed": ticks, "chunks_streamed": 5, "world_hash": "0123456789abcdef",
           "sub_hashes": {**sub, "plants": "", "mesh": "aaaaaaaaaaaaaaaa"}}
    second = {**run, "sub_hashes": {**replay, "plants": "", "mesh": "bbbbbbbbbbbbbbbb"}}
    document = {
        "schema": ARTIFACT_SCHEMA, "passed": True, "deterministic": True, "seed": str(seed),
        "preset": PRESET, "ticks_requested": ticks, "surface_radius": SURFACE_RADIUS,
        "collision_radius": COLLISION_RADIUS, "runs": [run] if one_run else [run, second],
        "world_hash": "0123456789abcdef", "world_hash_replay": "0123456789abcdef",
        "sub_hashes": {**sub, "mesh": "aaaaaaaaaaaaaaaa"},
        "sub_hashes_replay": {**replay, "mesh": "bbbbbbbbbbbbbbbb"},
        "sub_hashes_match": not sub_hash_drift, "generated_by": "luminumbra_server_app --smoke ()"}
    return canonical_bytes(document)


def synthetic_junit(name: str, *, skipped: bool = False) -> bytes:
    child = "<skipped/>" if skipped else ""
    return (f'<testsuite tests="1"><testcase name="{name}" status="run">{child}</testcase></testsuite>'
            ).encode("utf-8")


def synthetic_ci(gate: str, *, candidate: str = FIXTURE_CANDIDATE, name: str = FIXTURE_SMOKE_NAME,
                 ticks: int = TICKS, executable: str = FIXTURE_EXE_SHA, skipped: bool = False,
                 producer_ok: bool = True, tamper_artifact: bool = False) -> dict[str, bytes]:
    artifact = synthetic_artifact(STRICT_SEED, ticks=ticks)
    junit = synthetic_junit(name, skipped=skipped)
    argv = ["C:\\ci\\luminumbra_server_app.exe", *smoke_tail(STRICT_SEED), "smoke.json"]
    if ticks != TICKS:
        argv[argv.index("--ticks") + 1] = str(ticks)
    receipt = {"schema": RECEIPT_SCHEMA, "gate": gate, "candidate_sha": candidate,
               "smoke": {"name": name, "argv": argv, "artifact_sha256": _digest(artifact)},
               "executable_sha256": executable, "junit_sha256": _digest(junit),
               "producer": {"run_id": 1, "run_attempt": 1, "candidate_sha": candidate,
                            "workflow_path": ".github/workflows/dry.yml", "job_name": "dry",
                            "lane": "windows-msvc"}}
    if tamper_artifact:
        artifact = synthetic_artifact(STRICT_SEED, ticks=ticks, sub_hash_drift=True)
    verification = {"schema": VERIFICATION_SCHEMA, "errors": [], "chain": None,
                    "producer": {"ok": True} if producer_ok else {"ok": False, "error": "RuntimeError: dry"}}
    return {"ci-receipt.json": canonical_bytes(receipt), "ci-artifact.json": artifact,
            "ci-junit.xml": junit, "verification.json": canonical_bytes(verification)}


def synthetic_history(*, tamper: str = "") -> dict[str, bytes]:
    files = {HISTORY_ROLES[role]: data for role, data in FIXTURE_HISTORY_TEXT.items()}
    report = {"schema": HISTORY_SCHEMA, "errors": [],
              "files": {role: {"sha256": _digest(data), "size": len(data)}
                        for role, data in FIXTURE_HISTORY_TEXT.items()},
              "binaries": {role: {"sha256": _digest(data), "size": len(data)}
                           for role, data in FIXTURE_BINARIES.items()}}
    if tamper == "binary":
        report["binaries"]["server"]["sha256"] = "0" * 64
    if tamper == "log":
        files[HISTORY_ROLES["log"]] = b"edited archived log\n"
    return {**files, "history.json": canonical_bytes(report)}


def dry_fixtures() -> dict:
    ci_files = {"receipt": "dry/ci-{}-receipt.json", "artifact": "dry/ci-{}-artifact.json",
                "junit": "dry/ci-{}-junit.xml"}

    def gate(key: str) -> dict:
        return {**{name: pattern.format(key) for name, pattern in ci_files.items()},
                "executable_sha256": FIXTURE_EXE_SHA}

    inputs = {
        "lanes": {FIXTURE_LANE: {"platform": "windows", "roles": {
            LANE_ROLE: {"requirement": "required", "sha256": FIXTURE_EXE_SHA}}}},
        "families": {FAMILY: {
            "lane": FIXTURE_LANE,
            "history": {"files": {role: f"dry/history-{role}" for role in HISTORY_ROLES},
                        "digests": {role: _digest(data) for role, data in FIXTURE_HISTORY_TEXT.items()},
                        "binaries": {role: f"dry/original-{role}" for role in HISTORY_BINARIES},
                        "binary_digests": {role: _digest(data) for role, data in FIXTURE_BINARIES.items()}},
            "ci": {"smoke_name": FIXTURE_SMOKE_NAME, "strict": gate("strict"), "promotion": gate("promotion")}}}}
    base = f"{FIXTURE_LANE}/{FAMILY}"
    files = {
        f"{base}/history-import": synthetic_history(),
        f"{base}/smoke-{STRICT_SEED}": {ARTIFACT_NAME: synthetic_artifact(STRICT_SEED)},
        f"{base}/smoke-{EXPLICIT_SEED}": {ARTIFACT_NAME: synthetic_artifact(EXPLICIT_SEED)},
        f"{base}/ci-strict": synthetic_ci("strict-ci"),
        f"{base}/ci-promotion": synthetic_ci("main-promotion")}
    broken = [
        {"name": "history-binary-digest", "job": f"{base}/history-import",
         "files": synthetic_history(tamper="binary")},
        {"name": "history-log-edited", "job": f"{base}/history-import",
         "files": synthetic_history(tamper="log")},
        {"name": "smoke-sub-hash-drift", "job": f"{base}/smoke-{STRICT_SEED}",
         "files": {ARTIFACT_NAME: synthetic_artifact(STRICT_SEED, sub_hash_drift=True)}},
        {"name": "smoke-89-ticks", "job": f"{base}/smoke-{STRICT_SEED}",
         "files": {ARTIFACT_NAME: synthetic_artifact(STRICT_SEED, ticks=89)}},
        {"name": "smoke-one-run", "job": f"{base}/smoke-{STRICT_SEED}",
         "files": {ARTIFACT_NAME: synthetic_artifact(STRICT_SEED, one_run=True)}},
        {"name": "smoke-wrong-seed", "job": f"{base}/smoke-{STRICT_SEED}",
         "files": {ARTIFACT_NAME: synthetic_artifact(EXPLICIT_SEED)}},
        {"name": "ci-different-executable", "job": f"{base}/ci-strict",
         "files": synthetic_ci("strict-ci", executable="1" * 64)},
        {"name": "ci-89-ticks", "job": f"{base}/ci-strict", "files": synthetic_ci("strict-ci", ticks=89)},
        {"name": "ci-other-test-name", "job": f"{base}/ci-promotion",
         "files": synthetic_ci("main-promotion", name="some_other_green_test")},
        {"name": "ci-skipped", "job": f"{base}/ci-promotion",
         "files": synthetic_ci("main-promotion", skipped=True)},
        {"name": "ci-producer-rejected", "job": f"{base}/ci-promotion",
         "files": synthetic_ci("main-promotion", producer_ok=False)},
        {"name": "ci-wrong-gate", "job": f"{base}/ci-promotion", "files": synthetic_ci("strict-ci")},
        {"name": "ci-artifact-not-bound", "job": f"{base}/ci-strict",
         "files": synthetic_ci("strict-ci", tamper_artifact=True)},
        {"name": "ci-absent", "job": f"{base}/ci-promotion", "files": {}},
    ]
    return {"inputs": inputs, "files": files, "broken": broken}
