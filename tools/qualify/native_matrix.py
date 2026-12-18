#!/usr/bin/env python3
"""Native evidence family `matrix`: shard the canonical set and reassemble it offline.

One job per canonical cell (36 rendering plus 32 far budget cells), produced from
`tools/perf/validate_qualification.recipes` and never from a report. A custom
executor launches each cell with the same `launch_request` the record mode uses,
seals the bytes the producer left behind, and `observe`/`reduce` re-derive every
verdict from those bytes. Nothing here publishes: the proposed `matrix.json` and
`native-identities.json` can only be written to an evidence folder outside the
checkout, and publication of reviewed data is a separate change.

Raw receipts keep the original lane path syntax and are never rewritten. Offline
checks rebuild the logical request from the plan template, expand it with the
sealed root strings in their own path syntax and compare it byte for byte with the
receipt command.
"""

from __future__ import annotations

import copy
import hashlib
import json
import os
import re
import struct
import sys
import types
from pathlib import Path
from typing import Any, Callable, Iterable, Mapping

HERE = Path(__file__).resolve().parent
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))

import native_plan as plan_module  # noqa: E402
from native_plan import (Job, NativeBatchError, OutputSpec, PlanError, Recipe,  # noqa: E402
                         canonical_bytes, canonical_digest, loads_strict)

FAMILY = "matrix"
ISSUES = (2227,)
SEAL_SCHEMA = "luminumbra.native_matrix_seal.v1"
REPORT_SCHEMA = "luminumbra.native_matrix_reassembly.v1"
PERF = HERE.parent / "perf"
EXECUTABLE = "{executable}"
MATRIX_ROOT = "{dir_matrix_root}"
RUNTIME_ROOT = "{dir_runtime_root}"
TIMEOUT_SOURCE = "run_qualification.DEFAULT_TIMEOUT_SECONDS"
MAX_EVIDENCE_BYTES = 64 * 1024 * 1024
SYNTHETIC_IMAGE = (4, 2)

# Evidence layout inside one job directory. The producer's own file names stay
# in the lane root; these are the sealed copies.
EVIDENCE = {
    "capture": "evidence/capture.json",
    "retained": "evidence/retained.json",
    "receipt": "evidence/receipt.json",
    "declaration": "evidence/render-overrides.json",
    "settings": "evidence/settings.json",
    "script": "evidence/workload.traversal",
    "screenshot": "evidence/screenshot.ppm",
    "log": "evidence/client.log",
}
FLAGS = ("seal_bound", "request_exact", "custody_exact", "capture_contract",
         "settings_exact", "script_pinned", "image_bound", "row_reproduced")
_ERRORS = (ValueError, KeyError, TypeError, IndexError, OSError, ArithmeticError,
           RecursionError, struct.error, UnicodeError)


class MatrixRefusal(NativeBatchError):
    """One cell's evidence is not exact."""


class JoinRefusal(NativeBatchError):
    """The per-cell rows do not join into one consistent canonical set."""

    def __init__(self, reason: str, message: str = "", cells: Iterable[str] = ()) -> None:
        super().__init__(reason, message)
        self.cells = sorted(cells)


# --------------------------------------------------------------------------
# Producers (loaded lazily; the data stays authoritative in tools/perf)
# --------------------------------------------------------------------------

_PERF_CACHE: list[Any] = []
_LOGICAL_CACHE: dict[str, Any] = {}


def perf() -> types.SimpleNamespace:
    """The read-only producer modules, imported on first use."""
    if not _PERF_CACHE:
        if str(PERF) not in sys.path:
            sys.path.insert(0, str(PERF))
        import far_budget
        import plan_qualification
        import qualification_matrix
        import render_contract
        import render_runner_process
        import run_far_budget
        import run_qualification
        import validate_qualification
        import validate_render_capture
        _PERF_CACHE.append(types.SimpleNamespace(
            far=far_budget, planner=plan_qualification, qm=qualification_matrix,
            contract=render_contract, process=render_runner_process, launcher=run_far_budget,
            runner=run_qualification, vq=validate_qualification, capture=validate_render_capture))
    return _PERF_CACHE[0]


def _loads() -> tuple[dict, dict, dict]:
    p = perf()
    return (p.qm.load_matrix(p.planner.DEFAULT_MATRIX), p.far.load_matrix(),
            p.vq.load(p.vq.DIRECTORY / "recording-poses.json"))


def real_jobs(matrix_root: str | Path, runtime_root: str | Path, client: str | Path) -> dict:
    """The producer requests for real roots (fresh data, no cache)."""
    matrix, budget, candidates = _loads()
    return perf().vq.recipes(matrix, budget, candidates, Path(matrix_root), str(client),
                             Path(runtime_root))


def logical_jobs() -> dict:
    """The producer requests with sentinel roots. Pure function of the repository data."""
    if "jobs" not in _LOGICAL_CACHE:
        _LOGICAL_CACHE["jobs"] = real_jobs(MATRIX_ROOT, RUNTIME_ROOT, EXECUTABLE)
    return _LOGICAL_CACHE["jobs"]


def logical_job(cell: str) -> dict:
    return copy.deepcopy(logical_jobs()[cell])


def reset_cache() -> None:
    _LOGICAL_CACHE.clear()


def digest(payload: bytes) -> str:
    return hashlib.sha256(payload).hexdigest()


def template_token(token: str) -> str:
    """Portable form of one producer token: separators after a root placeholder are '/'."""
    return token.replace("\\", "/") if "{dir_" in token else token


def template(argv: Iterable[str]) -> list[str]:
    return [template_token(token) for token in argv]


def _normalized(argv: Iterable[str]) -> list[str]:
    return [token.replace("\\", "/") for token in argv]


class Roots:
    """The private lane roots as strings, in the lane's own path syntax."""

    def __init__(self, matrix: str, runtime: str, client: str) -> None:
        for name, value in (("matrix", matrix), ("runtime", runtime), ("client", client)):
            if not isinstance(value, str) or not value or "\x00" in value:
                raise MatrixRefusal("bad-root", name)
        self.matrix, self.runtime, self.client = matrix, runtime, client
        self.syntax = "windows" if (re.match(r"^[A-Za-z]:[\\/]", matrix) or "\\" in matrix) else "posix"

    def to_json(self) -> dict:
        return {"client": self.client, "matrix": self.matrix, "runtime": self.runtime,
                "syntax": self.syntax}

    @classmethod
    def from_json(cls, value: Any) -> "Roots":
        plan_module.expect_mapping(value, "roots", ("client", "matrix", "runtime", "syntax"),
                                   ("client", "matrix", "runtime", "syntax"))
        roots = cls(value["matrix"], value["runtime"], value["client"])
        if roots.syntax != value["syntax"]:
            raise MatrixRefusal("root-syntax-mismatch")
        return roots

    def expand(self, token: str) -> str:
        found = re.match(r"^\{(executable|dir_matrix_root|dir_runtime_root)\}(.*)$", token, re.S)
        if not found:
            return token
        base = {"executable": self.client, "dir_matrix_root": self.matrix,
                "dir_runtime_root": self.runtime}[found.group(1)]
        rest = found.group(2)
        return base + (rest.replace("/", "\\") if self.syntax == "windows" else rest)

    def argv(self, tokens: Iterable[str]) -> list[str]:
        return [self.expand(token) for token in tokens]


# --------------------------------------------------------------------------
# Recipes
# --------------------------------------------------------------------------

def cell_kind(job: Mapping[str, Any]) -> str:
    cell = job["cell"]
    if "world" in cell:
        return "far"
    return "fixed_view" if cell["workload"] in perf().vq.VIEWS else "traversal"


def image_dims(job: Mapping[str, Any], synthetic: bool) -> tuple[int, int] | None:
    if cell_kind(job) != "fixed_view":
        return None
    return SYNTHETIC_IMAGE if synthetic else (job["cell"]["width"], job["cell"]["height"])


def required_roles(job: Mapping[str, Any]) -> tuple[str, ...]:
    roles = ["capture", "retained", "receipt", "declaration"]
    if job["cell"].get("graphics_preset"):
        roles.append("settings")
    if job["source"]:
        roles.append("script")
    if cell_kind(job) == "fixed_view":
        roles.append("screenshot")
    return tuple(roles)


def job_id(lane: str, cell: str) -> str:
    return f"{lane}/{FAMILY}/{cell}"


def recipes(inputs: Mapping[str, Any]) -> list[Recipe]:
    """One job per canonical cell, exclusive subtree per ID, no splitting of a bake."""
    config = inputs["families"][FAMILY]
    plan_module.expect_mapping(config, FAMILY, ("lane", "issues", "synthetic"), ("lane",))
    lane = config["lane"]
    plan_module.validate_job_id(f"{lane}/x")
    issues = tuple(config.get("issues", ISSUES))
    synthetic = config.get("synthetic", False)
    if not isinstance(synthetic, bool):
        raise PlanError("bad-synthetic-flag")
    if synthetic and inputs["candidate"] != plan_module.ZERO_SHA:
        raise PlanError("synthetic-matrix-in-native-plan",
                        "only a dry plan with the placeholder candidate may be synthetic")
    p = perf()
    matrix, budget, _ = _loads()
    timeout = plan_module.resolve_timeout(p.runner.DEFAULT_TIMEOUT_SECONDS,
                                          inputs.get("budgets", {}).get(FAMILY))
    pins = {"far_matrix_sha256": p.vq.identity(budget), "matrix_sha256": p.vq.identity(matrix)}
    jobs = []
    for name, producer in logical_jobs().items():
        argv, _, overrides = producer["request"]
        tokens = template(argv)
        paths = p.launcher.paths(Path(MATRIX_ROOT), producer["cell"])
        fresh = [template_token(str(path)) for path in paths.values()]
        fresh.append(f"{MATRIX_ROOT}/work/{name}")
        if cell_kind(producer) == "fixed_view":
            fresh.append(f"{MATRIX_ROOT}/cells/{name}.ppm")
        outputs = [OutputSpec("seal", "seal.json")]
        for role in EVIDENCE:
            outputs.append(OutputSpec(role, EVIDENCE[role], role in required_roles(producer)))
        dims = image_dims(producer, synthetic)
        attributes: dict[str, Any] = {
            "candidate": inputs["candidate"], "cell": name,
            "checkpoint": producer["plan"].get("checkpoint"),
            "fresh_paths": sorted(set(fresh)),
            "graphics_preset": producer["cell"].get("graphics_preset") or "",
            "image": None if dims is None else {"height": dims[1], "width": dims[0]},
            "kind": cell_kind(producer),
            "overrides": {key: template_token(value) for key, value in overrides.items()},
            "pins": pins, "request_sha256": canonical_digest(tokens),
            "script_sha256": producer["source"]["script_sha256"] if producer["source"] else "",
            "workload": producer["cell"]["workload"], "world": producer["world"]["id"],
        }
        if synthetic:
            attributes["synthetic"] = True
        jobs.append(Job(
            id=job_id(lane, name), family=FAMILY, issues=issues, kind="native", role="client",
            argv=tuple(tokens), outputs=tuple(outputs), timeout_seconds=timeout,
            timeout_source=TIMEOUT_SOURCE, seed=producer["world"]["seed"], attributes=attributes))
    if len(jobs) != 68:
        raise PlanError("matrix-cell-count", str(len(jobs)))
    return [Recipe(id="canonical", family=FAMILY, issues=issues, jobs=tuple(jobs),
                   description="36 rendering and 32 far budget cells, one client each")]


# --------------------------------------------------------------------------
# Image, custody and capture checks (path independent)
# --------------------------------------------------------------------------

def check_ppm(data: bytes, width: int, height: int) -> str:
    """Return the digest of a P6 frame of exactly the expected size."""
    header = f"P6\n{width} {height}\n255\n".encode("ascii")
    if len(data) != len(header) + width * height * 3 or not data.startswith(header):
        raise MatrixRefusal("invalid-image", "not a P6 frame of the expected size")
    return digest(data)


def expected_overrides(attributes: Mapping[str, Any], roots: Roots) -> dict:
    return {key: roots.expand(value) for key, value in attributes["overrides"].items()}


def check_request(job: Job, seal: Mapping[str, Any], roots: Roots) -> list[str]:
    """The logical request, expanded in the lane's syntax, equals what was launched."""
    cell = job.attributes["cell"]
    if canonical_digest(list(job.argv)) != job.attributes["request_sha256"]:
        raise MatrixRefusal("plan-template-changed", cell)
    if list(job.argv) != template(logical_jobs()[cell]["request"][0]):
        raise MatrixRefusal("template-differs-from-producer", cell)
    argv = roots.argv(job.argv)
    if seal["request"] != argv:
        raise MatrixRefusal("request-differs-from-template", cell)
    return argv


def check_custody(job: Job, argv: list[str], roots: Roots, build: Mapping[str, Any],
                  files: Mapping[str, bytes]) -> dict:
    """Path independent form of the producer's process custody and ownership checks."""
    p = perf()
    cell = job.attributes["cell"]
    receipt = p.far.decode(files["receipt"])
    if not isinstance(receipt, dict) or receipt.get("schema") != p.process.RECEIPT_SCHEMA:
        raise MatrixRefusal("receipt-malformed")
    if (receipt.get("capture_status") != "retained" or receipt.get("outcome") != "returned"
            or receipt.get("return_code") != 0 or receipt.get("binary_identity_status") != "verified"
            or receipt.get("evidence_errors")):
        raise MatrixRefusal("receipt-unsuccessful")
    if receipt.get("capture_path") != f"cells/{cell}.artifact.json":
        raise MatrixRefusal("retained-path-mismatch")
    if (receipt.get("command") != argv or receipt.get("client_path") != argv[0]
            or receipt.get("runtime_root") != argv[argv.index("--runtime-root") + 1]
            or receipt.get("save_root") != argv[argv.index("--save-root") + 1]):
        raise MatrixRefusal("receipt-command-differs", "raw command not equal to the expanded request")
    if argv.count("--render-benchmark") != 1:
        raise MatrixRefusal("capture-command-malformed")
    retained = p.far.digest(files["retained"])
    if retained != receipt.get("capture_sha256") or retained != p.far.digest(files["capture"]):
        raise MatrixRefusal("retained-hash-mismatch")
    client = receipt.get("client")
    if (not isinstance(client, dict) or client.get("kind") != "native"
            or client.get("native_build") is not True or client.get("sha256_verified") is not True
            or client.get("sha256") != client.get("build_manifest_client_sha256")
            or client.get("sha256") != receipt.get("binary_sha256")):
        raise MatrixRefusal("native-build-identity-unavailable")
    config = receipt.get("systems_config")
    if not isinstance(config, dict) or config.get("sha256_verified") is not True:
        raise MatrixRefusal("systems-config-unavailable")
    overrides = expected_overrides(job.attributes, roots)
    if (client.get("build_revision") != build["revision"] or client["sha256"] != build["client_sha256"]
            or client.get("build_manifest_sha256") != build["build_manifest_sha256"]
            or client.get("systems_config_sha256") != build["systems_config_sha256"]
            or config.get("sha256") != build["systems_config_sha256"]
            or config.get("path") != overrides["cli:--systems-config"]):
        raise MatrixRefusal("wrong-native-build")
    if not job.attributes.get("synthetic") and build["revision"] != job.attributes["candidate"]:
        raise MatrixRefusal("build-is-not-the-candidate")
    return receipt


def derive_row(job: Job, files: Mapping[str, bytes], roots: Roots, receipt_sha256: str):
    """The producer's capture-side `observe`, from bytes only."""
    p = perf()
    attrs = job.attributes
    producer = logical_job(attrs["cell"])
    cell = producer["cell"]
    overrides = expected_overrides(attrs, roots)
    data = p.far.decode(files["capture"])
    effective = data["settings"]["effective_render"]
    if (effective["window_mode"] != "headless" or effective["window_visible"] is not False
            or data["debug_overrides"] != dict(active=overrides, declared=overrides)):
        raise MatrixRefusal("wrong-visibility-or-overrides")
    observed = p.vq.world_identity(data["workload"])
    if (observed != p.vq.world_identity(producer["world"])
            or data["world_content_identity"] != observed["content_identity"]):
        raise MatrixRefusal("capture-world-identity-mismatch")
    source = producer["source"]
    if source and p.far.digest(data["workload"]["script"].encode("utf-8")) != source["script_sha256"]:
        raise MatrixRefusal("embedded-script-digest-mismatch")
    if not attrs.get("synthetic"):
        path = p.far.ROOT / source["script"] if source else None
        if "world" in cell:
            p.far.validate_capture(data, _loads()[1], cell, producer["world"], path)
        else:
            pose = cell["pose"]
            p.vq.capture.validate(data, _namespace(cell, pose, path, "checkpoint" in producer["plan"]))
    row = dict(capture_sha256=p.far.digest(files["capture"]), receipt_sha256=receipt_sha256)
    if "checkpoint" in producer["plan"]:
        row["checkpoint"] = data["workload"]["checkpoint"]
        p.contract.validate_checkpoint(row["checkpoint"], producer["manifest"], p.runner.CANONICAL_WARMUP)
    measured = None
    if attrs["kind"] == "fixed_view":
        dims = attrs["image"]
        row["screenshot_sha256"] = check_ppm(files["screenshot"], dims["width"], dims["height"])
        camera = data["camera"]
        measured = dict(zip(p.qm.POSE_KEYS, map(float, [*camera["position"], camera["yaw"], camera["pitch"]])))
        if p.vq.camera_values(measured) != p.vq.camera_values(cell["pose"]):
            raise MatrixRefusal("reported-camera-differs-from-request")
    return row, measured, observed


def _namespace(cell: Mapping[str, Any], pose: Mapping[str, Any] | None, path: Any, checkpoint: bool):
    import argparse
    p = perf()
    return argparse.Namespace(
        position=[pose[k] for k in ("x", "y", "z")] if pose else None,
        yaw=pose and pose["yaw"], pitch=pose and pose["pitch"],
        tod=pose and cell["time_of_day"], fov=pose and p.runner.EXPECTED_FOV,
        profile=cell["profile"], width=cell["width"], height=cell["height"],
        warmup_frames=cell["warmup_frames"], frames=cell["measured_frames"],
        workload_kind=p.qm.scripted_kind(cell) or cell["kind"], traversal=path,
        graphics_preset=cell["graphics_preset"], qualified_renderer=p.runner.CANONICAL_RENDERER,
        require_geometry=bool(pose), require_settled=bool(pose), require_camera_chunk=bool(pose),
        require_controller=False, require_distinct_controller=False,
        require_checkpoint=checkpoint)


def expected_settings(preset: str) -> bytes:
    return (json.dumps(perf().qm.settings_overlay(preset)) + "\n").encode("utf-8")


# --------------------------------------------------------------------------
# Seal
# --------------------------------------------------------------------------

def make_seal(job_id_: str, cell: str, roots: Roots, request: list[str], build: Mapping[str, Any],
              evidence: Mapping[str, bytes], observed: Any, observe_error: str,
              launch_errors: Iterable[str] = (), image: Mapping[str, Any] | None = None) -> dict:
    """The document sealed immediately after launch. Hashes bind every retained byte."""
    files = {role: {"bytes": len(data), "path": EVIDENCE[role], "sha256": digest(data)}
             for role, data in sorted(evidence.items())}
    document = {
        "build": dict(build), "cell": cell, "files": files, "image": image, "job": job_id_,
        "launch_errors": list(launch_errors), "observe_error": observe_error,
        "observed": observed, "request": list(request), "roots": roots.to_json(),
        "schema": SEAL_SCHEMA,
    }
    return document


def _seal_shape(value: Any, job: Job) -> dict:
    keys = ("build", "cell", "files", "image", "job", "launch_errors", "observe_error",
            "observed", "request", "roots", "schema")
    plan_module.expect_mapping(value, "seal", keys, keys)
    if value["schema"] != SEAL_SCHEMA or value["job"] != job.id or value["cell"] != job.attributes["cell"]:
        raise MatrixRefusal("seal-for-another-job")
    plan_module.expect_mapping(value["build"], "build", ("revision", "client_sha256",
                               "build_manifest_sha256", "systems_config_sha256"),
                               ("revision", "client_sha256", "build_manifest_sha256",
                                "systems_config_sha256"))
    if not isinstance(value["files"], dict) or not isinstance(value["request"], list):
        raise MatrixRefusal("seal-malformed")
    return value


class Inspection:
    """Per-cell verdict inputs: one reason string per failed flag, and what was derived."""

    def __init__(self) -> None:
        self.refusals: dict[str, str] = {}
        self.missing: dict[str, str] = {}
        self.derived: dict[str, Any] | None = None
        self.build: dict | None = None
        self.digests: dict[str, str] = {}

    def refuse(self, flag: str, error: BaseException) -> None:
        reason = getattr(error, "reason", type(error).__name__)
        text = str(error)
        self.refusals[flag] = (reason if reason == text else f"{reason}: {text}")[:300]


def inspect(job: Job, files: Mapping[str, bytes]) -> Inspection:
    """Re-derive every flag for one cell from the sealed bytes."""
    result = Inspection()
    raw = files.get("seal.json")
    if raw is None:
        result.missing = {flag: "seal.json absent" for flag in FLAGS if _applies(job, flag)}
        return result
    try:
        seal = _seal_shape(loads_strict(raw), job)
        roots = Roots.from_json(seal["roots"])
    except (_ERRORS + (NativeBatchError,)) as error:
        for flag in FLAGS:
            if _applies(job, flag):
                result.refuse(flag, error)
        return result
    result.build = dict(seal["build"])
    attrs = job.attributes
    producer_roles = required_roles(logical_job(attrs["cell"]))
    local: dict[str, bytes] = {}
    # seal_bound: every required role was sealed, present, and rehashes to the seal.
    try:
        for role, sealed in seal["files"].items():
            if role not in EVIDENCE or sealed.get("path") != EVIDENCE[role]:
                raise MatrixRefusal("unknown-sealed-file", role)
        for role in producer_roles:
            sealed = seal["files"].get(role)
            if sealed is None:
                raise MatrixRefusal("required-file-not-sealed", role)
            data = files.get(EVIDENCE[role])
            if data is None:
                raise MatrixRefusal("sealed-file-missing", role)
            if digest(data) != sealed["sha256"] or len(data) != sealed["bytes"]:
                raise MatrixRefusal("sealed-bytes-changed", role)
            local[role] = data
            result.digests[role] = sealed["sha256"]
        if seal["launch_errors"]:
            raise MatrixRefusal("launch-errors", "; ".join(map(str, seal["launch_errors"]))[:200])
        if "log" in seal["files"] and files.get(EVIDENCE["log"]) is not None:
            if digest(files[EVIDENCE["log"]]) != seal["files"]["log"]["sha256"]:
                raise MatrixRefusal("sealed-bytes-changed", "log")
    except _ERRORS + (NativeBatchError,) as error:
        result.refuse("seal_bound", error)
    if "seal_bound" in result.refusals:
        # Nothing after this can be trusted; the remaining flags are not evaluated.
        for flag in FLAGS:
            if flag != "seal_bound" and _applies(job, flag):
                result.refusals.setdefault(flag, "not evaluated: sealed bytes are not exact")
        return result
    argv: list[str] = []
    try:
        argv = check_request(job, seal, roots)
    except _ERRORS + (NativeBatchError,) as error:
        result.refuse("request_exact", error)
    receipt: dict = {}
    if argv:
        try:
            receipt = check_custody(job, argv, roots, seal["build"], local)
        except _ERRORS + (NativeBatchError,) as error:
            result.refuse("custody_exact", error)
    else:
        result.refusals["custody_exact"] = "not evaluated: request is not exact"
    try:
        expected = p_canonical(expected_overrides(attrs, roots))
        if local["declaration"] != expected:
            raise MatrixRefusal("declaration-differs", "render override declaration changed")
        if attrs["graphics_preset"] and local["settings"] != expected_settings(attrs["graphics_preset"]):
            raise MatrixRefusal("settings-differ", "isolated settings differ from the preset overlay")
    except _ERRORS + (NativeBatchError,) as error:
        result.refuse("settings_exact", error)
    if attrs["script_sha256"]:
        try:
            if perf().far.digest(local["script"]) != attrs["script_sha256"]:
                raise MatrixRefusal("script-digest-mismatch", "traversal bytes differ from the pin")
        except _ERRORS + (NativeBatchError,) as error:
            result.refuse("script_pinned", error)
    derived = None
    if "request_exact" not in result.refusals and "custody_exact" not in result.refusals:
        try:
            derived = derive_row(job, local, roots, perf().far.digest(local["receipt"]))
        except _ERRORS + (NativeBatchError,) as error:
            flag = "image_bound" if getattr(error, "reason", "") in (
                "invalid-image", "reported-camera-differs-from-request") else "capture_contract"
            result.refuse(flag, error)
    else:
        result.refusals["capture_contract"] = "not evaluated: request or custody is not exact"
    if derived is not None:
        row, pose, world = derived
        observed = seal["observed"]
        if seal["observe_error"] or observed is None:
            result.refusals["row_reproduced"] = ("lane observe refused: " + str(seal["observe_error"]))[:300]
        else:
            same = (observed.get("row") == row and observed.get("pose") == pose
                    and observed.get("world") == world)
            if not same:
                result.refusals["row_reproduced"] = "re-derived row differs from the sealed lane row"
        result.derived = {"pose": pose, "row": row, "world": world}
    return result


def p_canonical(value: Any) -> bytes:
    return perf().far.canonical(value)


def _applies(job: Job, flag: str) -> bool:
    if flag == "script_pinned":
        return bool(job.attributes["script_sha256"])
    if flag == "image_bound":
        return job.attributes["kind"] == "fixed_view"
    return True


def observe(job: Job, files: Mapping[str, bytes]) -> dict:
    result = inspect(job, files)
    entries = []
    for flag in FLAGS:
        if not _applies(job, flag):
            continue
        if flag in result.missing:
            entries.append(plan_module.missing_observation(flag, "flag", result.missing[flag]))
            continue
        ok = flag not in result.refusals
        if flag == "image_bound" and "image_bound" not in result.refusals:
            ok = result.derived is not None
        entries.append(plan_module.observation(
            flag, 1 if ok else 0, "flag", kind="flag", rule="equals", limit=1,
            limit_source="native_matrix exact reconciliation"))
    evidence = {"build": result.build, "cell": job.attributes["cell"], "derived": result.derived,
                "digests": result.digests, "refusals": result.refusals}
    return plan_module.observations_document(job.id, entries, evidence)


# --------------------------------------------------------------------------
# Reduce and the set level joins
# --------------------------------------------------------------------------

def _flag_state(document: Mapping[str, Any]) -> str:
    entries = document["observations"]
    if any(entry["status"] == "missing" for entry in entries):
        return "blocked"
    if any(entry["value"] != 1 for entry in entries):
        return "fail"
    return "pass"


def assemble(derived: Mapping[str, Any], build: Mapping[str, Any]) -> tuple[dict, dict, dict]:
    """Second half of `ingest` from derived rows: one consistent canonical set or a refusal."""
    p = perf()
    jobs = logical_jobs()
    missing = sorted(set(jobs) - set(derived))
    extra = sorted(set(derived) - set(jobs))
    if missing or extra:
        raise JoinRefusal("cells-incomplete", f"missing {len(missing)}, unknown {len(extra)}",
                          missing + extra)
    matrix, budget, _ = _loads()
    cells, poses, worlds = {}, {}, {}
    for name, producer in jobs.items():
        row, pose, world = derived[name]
        cells[name] = row
        cell = producer["cell"]
        if pose and poses.setdefault(cell["workload"], pose) != pose:
            raise JoinRefusal("cameras-disagree", cell["workload"],
                              [n for n, j in jobs.items() if j["cell"]["workload"] == cell["workload"]])
        if "world" in cell and worlds.setdefault(cell["world"], world) != world:
            raise JoinRefusal("worlds-disagree", cell["world"],
                              [n for n, j in jobs.items() if j["cell"].get("world") == cell["world"]])
    for view in matrix["workloads"]:
        key = view["id"]
        if key in p.vq.VIEWS:
            if key not in p.vq.SCENES:
                view["pose"] = poses[key]
            view["pose_provenance"] = p.vq.provenance(cells, key)
    try:
        p.qm.validate_matrix(matrix)
        native = dict(schema=p.vq.SCHEMA, poses=poses, worlds=worlds,
                      run=dict(build, cells=cells, cells_sha256=p.vq.identity(cells),
                               matrix_sha256=p.vq.identity(matrix),
                               far_matrix_sha256=p.vq.identity(budget)))
        pending = p.vq.validate(matrix, budget, native, jobs, build["revision"])
    except _ERRORS as error:
        raise JoinRefusal("join-validation-failed", str(error)[:300], jobs) from error
    if pending:
        raise JoinRefusal("incomplete-native-recording", ", ".join(pending), jobs)
    summary = {
        "cells": len(cells),
        "checkpoints": sum(1 for row in cells.values() if "checkpoint" in row),
        "far": sum(1 for j in jobs.values() if "world" in j["cell"]),
        "frames": sum(1 for row in cells.values() if "screenshot_sha256" in row),
        "pending": pending, "poses": len(poses),
        "rendering": sum(1 for j in jobs.values() if "world" not in j["cell"]),
        "worlds": len(worlds),
    }
    return matrix, native, summary


def _derived_of(document: Mapping[str, Any]) -> tuple | None:
    value = (document.get("evidence") or {}).get("derived")
    return None if not value else (value["row"], value["pose"], value["world"])


def reduce(plan: Any, observations: Mapping[str, dict]) -> dict:
    """Per job verdicts, then the joins that need the whole set.

    A fixed view stays `pending_review` even when every machine check passes: the
    scene content per pose and aspect is a human approval, not a machine verdict.
    """
    mine = [job for job in plan.jobs if job.family == FAMILY]
    states: dict[str, str] = {}
    for job in mine:
        document = observations.get(job.id)
        if document is None:
            continue
        states[job.id] = _flag_state(document)
    joins: dict[str, Any] = {"complete": len(observations) >= len(mine) and all(
        job.id in observations for job in mine)}
    if joins["complete"] and all(state == "pass" for state in states.values()):
        builds = {canonical_digest(observations[job.id]["evidence"]["build"]) for job in mine}
        derived = {job.attributes["cell"]: _derived_of(observations[job.id]) for job in mine}
        try:
            if len(builds) != 1 or any(value is None for value in derived.values()):
                raise JoinRefusal("builds-disagree", "cells came from different builds",
                                  [job.attributes["cell"] for job in mine])
            build = observations[mine[0].id]["evidence"]["build"]
            _, native, summary = assemble(derived, build)
            joins.update(ok=True, summary=summary, native_sha256=canonical_digest(native))
        except JoinRefusal as refusal:
            joins.update(ok=False, reason=refusal.reason, cells=refusal.cells)
            hit = set(refusal.cells) or {job.attributes["cell"] for job in mine}
            for job in mine:
                if job.attributes["cell"] in hit:
                    states[job.id] = "fail"
    for job in mine:
        if states.get(job.id) == "pass" and job.attributes["kind"] == "fixed_view":
            states[job.id] = "pending_review"
    return {"jobs": states, "joins": joins}


# --------------------------------------------------------------------------
# Lane execution
# --------------------------------------------------------------------------

def _read_regular(path: Path) -> bytes:
    status = os.lstat(path)
    if not (status.st_mode & 0o170000) == 0o100000 or status.st_size > MAX_EVIDENCE_BYTES:
        raise MatrixRefusal("evidence-not-a-bounded-regular-file", path.name)
    return path.read_bytes()


def disk_layout(producer: Mapping[str, Any], root: Path) -> dict[str, Path]:
    """Where the producer leaves each sealed role inside the lane root."""
    p = perf()
    selected = p.launcher.paths(root, producer["cell"])
    work = root / "work" / producer["cell"]["id"]
    layout = {"capture": selected["capture"], "retained": selected["retained"],
              "receipt": selected["receipt"], "log": selected["log"],
              "declaration": work / "render-overrides.json"}
    if producer["cell"].get("graphics_preset"):
        layout["settings"] = p.qm.settings_overlay_path(work)
    if producer["source"]:
        layout["script"] = work / "workload.traversal"
    if cell_kind(producer) == "fixed_view":
        layout["screenshot"] = root / "cells" / (producer["cell"]["id"] + ".ppm")
    return layout


class MatrixExecutor:
    """Run one cell the way `record` does, then seal what the producer left behind.

    `collects_dumps` is false: the shared dump lock applies. The executor maps the
    job directory back to its cell, refuses a request that differs from the
    producer's own request for the real roots, and never retries.
    """

    collects_dumps = False

    def __init__(self, jobs: Iterable[Job], matrix_root: str | Path, runtime_root: str | Path, *,
                 build_manifest: str | Path, expected_revision: str,
                 launch: Callable[..., list] | None = None,
                 native_build: Callable[..., tuple] | None = None) -> None:
        self.cells = {plan_module.job_directory_name(job.id): (job.id, job.attributes["cell"])
                      for job in jobs if job.family == FAMILY}
        self.matrix_root = Path(matrix_root)
        self.runtime_root = Path(runtime_root)
        self.build_manifest = build_manifest
        self.expected_revision = expected_revision
        self._launch = launch
        self._native_build = native_build
        self._built: tuple | None = None
        self._real: dict | None = None

    def build(self, client: Path) -> tuple:
        if self._built is None:
            p = perf()
            args = types.SimpleNamespace(build_manifest=Path(self.build_manifest),
                                         expected_revision=self.expected_revision)
            build_fn = self._native_build or p.vq.native_build
            self._built = build_fn(args, client, self.runtime_root, _loads()[1])
        return self._built

    def __call__(self, request: Any) -> Any:
        import native_process
        p = perf()
        try:
            identity, cell = self.cells[request.job_dir.name]
        except KeyError:
            raise MatrixRefusal("unknown-job-directory", request.job_dir.name) from None
        client = Path(request.argv[0])
        if self._real is None:
            self._real = real_jobs(self.matrix_root, self.runtime_root, client)
        producer = self._real[cell]
        argv = producer["request"][0]
        if _normalized(request.argv) != _normalized(argv):
            raise MatrixRefusal("request-differs-from-producer", cell)
        manifest, build = self.build(client)
        launch = self._launch or p.launcher.launch_request
        (self.matrix_root / "cells").mkdir(parents=True, exist_ok=True)
        errors = launch(self.matrix_root, producer["cell"], producer["request"], producer["source"],
                        client=client, runtime_root=self.runtime_root, build_manifest=manifest,
                        timeout=min(p.runner.DEFAULT_TIMEOUT_SECONDS, request.timeout_seconds),
                        preset=producer["cell"].get("graphics_preset"))
        errors = list(errors or [])
        evidence: dict[str, bytes] = {}
        for role, path in disk_layout(producer, self.matrix_root).items():
            try:
                evidence[role] = _read_regular(path)
            except OSError:
                continue
        observed, observe_error = None, ""
        try:
            row, pose, world = p.vq.observe(self.matrix_root, producer, _loads()[1], build)
            observed = {"pose": pose, "row": row, "world": world}
        except _ERRORS as error:
            observe_error = f"{type(error).__name__}: {error}"[:300]
        for role, data in evidence.items():
            target = request.job_dir / EVIDENCE[role]
            target.parent.mkdir(parents=True, exist_ok=True)
            plan_module.atomic_write_bytes(target, data, exclusive=True)
        roots = Roots(str(self.matrix_root), str(self.runtime_root), str(client))
        dims = image_dims(producer, False)
        seal = make_seal(identity, cell, roots, argv, build, evidence, observed, observe_error, errors,
                         None if dims is None else {"height": dims[1], "width": dims[0]})
        plan_module.atomic_write_bytes(request.job_dir / "seal.json", canonical_bytes(seal),
                                       exclusive=True)
        return native_process.ExecResult(exit_code=0 if not errors and not observe_error else 1)


# --------------------------------------------------------------------------
# Lane reconcile and offline reassembly (proposals only, never published)
# --------------------------------------------------------------------------

def export_proposals(evidence_dir: str | Path, matrix: Mapping[str, Any], native: Mapping[str, Any],
                     report: Mapping[str, Any]) -> dict[str, str]:
    """Write the proposals to an evidence folder outside the checkout, nowhere else."""
    p = perf()
    target = p.launcher.outside_tree(evidence_dir)
    target.mkdir(parents=True, exist_ok=True)
    written = {}
    for name, value in (("matrix.json", matrix), ("native-identities.json", native),
                        ("matrix-reassembly.json", report)):
        p.vq.publish(target / name, value)
        written[name] = digest((target / name).read_bytes())
    return written


def reconcile(matrix_root: str | Path, runtime_root: str | Path, client: str | Path,
              build: Mapping[str, Any], evidence_dir: str | Path) -> dict:
    """Lane side reconcile: the producer's own `ingest` over the original paths and build."""
    p = perf()
    jobs = real_jobs(matrix_root, runtime_root, client)
    matrix, budget, _ = _loads()
    matrix, native = p.vq.ingest(Path(matrix_root), jobs, matrix, budget, dict(build))
    report = {"mode": "lane-ingest", "native_sha256": canonical_digest(native),
              "pending": p.vq.validate(matrix, budget, native, jobs, build["revision"]),
              "schema": REPORT_SCHEMA}
    report["files"] = export_proposals(evidence_dir, matrix, native, report)
    return report


def load_job_files(plan: Any, jobs_root: Callable[[str], Path]) -> dict[str, dict[str, bytes]]:
    """Read the declared outputs of every matrix job from sealed job directories."""
    result: dict[str, dict[str, bytes]] = {}
    for job in plan.jobs:
        if job.family != FAMILY:
            continue
        directory = jobs_root(job.id)
        files = {}
        for output in job.outputs:
            try:
                files[output.path] = _read_regular(directory / output.path)
            except OSError:
                continue
        result[job.id] = files
    return result


def reassemble(plan: Any, files_by_job: Mapping[str, Mapping[str, bytes]],
               evidence_dir: str | Path | None = None) -> dict:
    """Offline: rehash, rebuild every logical request, re-derive, join, validate, then export.

    Raises `MatrixRefusal` naming each failed cell and flag; `JoinRefusal` for the set
    level reasons (a dropped cell, disagreeing poses or worlds, a failed validate).
    """
    mine = [job for job in plan.jobs if job.family == FAMILY]
    absent = sorted(job.attributes["cell"] for job in mine if job.id not in files_by_job)
    if absent:
        raise JoinRefusal("cells-incomplete", f"{len(absent)} cells have no evidence", absent)
    derived, failures, builds = {}, {}, set()
    for job in mine:
        result = inspect(job, files_by_job[job.id])
        problems = {**{f: r for f, r in result.missing.items()}, **result.refusals}
        if problems:
            failures[job.attributes["cell"]] = problems
            continue
        derived[job.attributes["cell"]] = (result.derived["row"], result.derived["pose"],
                                           result.derived["world"])
        builds.add(canonical_digest(result.build))
    if failures:
        first = sorted(failures)[0]
        error = MatrixRefusal("cells-refused", f"{len(failures)} cells; first {first}: {failures[first]}")
        error.failures = failures  # type: ignore[attr-defined]
        raise error
    if len(builds) != 1:
        raise JoinRefusal("builds-disagree", "cells came from different builds", derived)
    build = inspect(mine[0], files_by_job[mine[0].id]).build
    matrix, native, summary = assemble(derived, build)
    report = {"native_sha256": canonical_digest(native), "plan_sha256": plan.digest,
              "schema": REPORT_SCHEMA, "summary": summary}
    if evidence_dir is not None:
        report["files"] = export_proposals(evidence_dir, matrix, native, report)
    return {"matrix": matrix, "native": native, "report": report}


# --------------------------------------------------------------------------
# Synthetic evidence (dry fixtures and tests; never a native proof)
# --------------------------------------------------------------------------

SYNTHETIC_ROOTS = ("/dry-run/matrix-root", "/dry-run/runtime-root", "/dry-run/client/luminumbra_client_app")
SYNTHETIC_BUILD = {"build_manifest_sha256": "b" * 64, "client_sha256": "a" * 64,
                   "revision": "1" * 40, "systems_config_sha256": "c" * 64}


def synthetic_cell(job: Job, roots: Roots, build: Mapping[str, Any] = SYNTHETIC_BUILD,
                   tweak: Callable[[dict], None] | None = None) -> dict[str, bytes]:
    """Producer shaped evidence for one cell. `tweak` edits the capture before it is written."""
    p = perf()
    attrs = job.attributes
    producer = logical_job(attrs["cell"])
    cell = producer["cell"]
    argv = roots.argv(job.argv)
    overrides = expected_overrides(attrs, roots)
    workload = p.vq.world_identity(producer["world"])
    if producer["source"]:
        workload["script"] = (p.far.ROOT / producer["source"]["script"]).read_bytes().decode("utf-8")
    if "checkpoint" in producer["plan"]:
        manifest = producer["manifest"]
        tick = manifest["commit_and_bake"]
        edit = manifest["actions"][-1]["tick"]
        warmup = p.runner.CANONICAL_WARMUP
        workload["checkpoint"] = dict(
            edit=manifest["actions"][-1],
            edit_tick=edit, edit_frame=warmup + edit - 1, tick=tick, frame=warmup + tick - 1,
            committed=True, previous_generation=2, generation=3, snapshot_digest="fnv1a64:" + "a" * 16,
            tiers=[dict(tier=i, generation=3, tiles=2, bricks=5, digest="fnv1a64:" + str(i) * 16)
                   for i in range(1, 6)])
    data = dict(settings=dict(effective_render=dict(window_mode="headless", window_visible=False)),
                debug_overrides=dict(active=overrides, declared=overrides), workload=workload,
                world_content_identity=workload["content_identity"])
    if attrs["kind"] == "fixed_view":
        pose = cell["pose"]
        data["camera"] = dict(position=[pose[k] for k in ("x", "y", "z")], yaw=pose["yaw"],
                              pitch=pose["pitch"])
    if tweak is not None:
        tweak(data)
    capture = p.far.canonical(data)
    receipt = dict(
        schema=p.process.RECEIPT_SCHEMA, outcome="returned", return_code=0,
        binary_identity_status="verified", binary_sha256=build["client_sha256"], evidence_errors=[],
        command=argv, client_path=argv[0], runtime_root=argv[argv.index("--runtime-root") + 1],
        save_root=argv[argv.index("--save-root") + 1], capture_status="retained",
        capture_path=f"cells/{cell['id']}.artifact.json", capture_sha256=p.far.digest(capture),
        client=dict(kind="native", native_build=True, sha256_verified=True,
                    sha256=build["client_sha256"], build_revision=build["revision"],
                    build_manifest_client_sha256=build["client_sha256"],
                    build_manifest_sha256=build["build_manifest_sha256"],
                    systems_config_sha256=build["systems_config_sha256"]),
        systems_config=dict(path=overrides["cli:--systems-config"], sha256_verified=True,
                            sha256=build["systems_config_sha256"]))
    evidence = {"capture": capture, "retained": capture, "receipt": p.far.canonical(receipt),
                "declaration": p.far.canonical(overrides)}
    if attrs["graphics_preset"]:
        evidence["settings"] = expected_settings(attrs["graphics_preset"])
    if producer["source"]:
        evidence["script"] = workload["script"].encode("utf-8")
    if attrs["kind"] == "fixed_view":
        width, height = attrs["image"]["width"], attrs["image"]["height"]
        body = bytes((index * 7 + len(cell["id"])) % 251 for index in range(width * height * 3))
        evidence["screenshot"] = f"P6\n{width} {height}\n255\n".encode("ascii") + body
    return evidence


def synthetic_files(job: Job, roots: Roots, build: Mapping[str, Any] = SYNTHETIC_BUILD,
                    tweak: Callable[[dict], None] | None = None) -> dict[str, bytes]:
    """The declared output files of one synthetic job, seal included.

    Like the lane, the seal records the producer verdict: a capture that the
    contract refuses is sealed with the refusal and no row.
    """
    evidence = synthetic_cell(job, roots, build, tweak)
    files = {EVIDENCE[role]: data for role, data in evidence.items()}
    observed, refusal = None, ""
    try:
        row, pose, world = derive_row(job, evidence, roots, perf().far.digest(evidence["receipt"]))
        observed = {"pose": pose, "row": row, "world": world}
    except _ERRORS + (NativeBatchError,) as error:
        refusal = f"{type(error).__name__}: {error}"[:300]
    seal = make_seal(job.id, job.attributes["cell"], roots, roots.argv(job.argv), build, evidence,
                     observed, refusal, (), job.attributes["image"])
    files["seal.json"] = canonical_bytes(seal)
    return files


def dry_fixtures() -> dict:
    """Passing fixtures use non image cells (images stay pending review by design)."""
    lane = "dry-win"
    inputs = {
        "lanes": {lane: {"platform": "windows", "roles": {"client": {"requirement": "required"}}}},
        "families": {FAMILY: {"lane": lane, "synthetic": True}},
    }
    jobs = {job.id: job for recipe in recipes(dict(inputs, candidate=plan_module.ZERO_SHA))
            for job in recipe.jobs}
    roots = Roots(*SYNTHETIC_ROOTS)
    chosen = [job_id(lane, name) for name in (
        "edited.quality.3840x1600.traversal", "default.quality.3840x1600.settled")
        if job_id(lane, name) in jobs]
    if not chosen:
        chosen = [identity for identity, job in sorted(jobs.items())
                  if job.attributes["kind"] != "fixed_view"][:2]
    files = {identity: synthetic_files(jobs[identity], roots) for identity in chosen}
    target = chosen[0]
    good = files[target]
    script = dict(good)
    if EVIDENCE["script"] in script:
        script[EVIDENCE["script"]] = script[EVIDENCE["script"]] + b" "
    else:
        script[EVIDENCE["capture"]] = script[EVIDENCE["capture"]] + b" "
    return {"inputs": inputs, "files": files, "broken": [
        {"name": "changed-evidence-byte", "job": target, "files": script},
        {"name": "absent-seal", "job": target,
         "files": {path: data for path, data in good.items() if path != "seal.json"}},
    ]}
