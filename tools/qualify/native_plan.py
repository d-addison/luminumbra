#!/usr/bin/env python3
"""Plan model for the native evidence batch: jobs, recipes, plans and shards.

This module is the frozen foundation that every native evidence adapter consumes.
Nothing here starts a process, opens a display or needs a build tree.

Public API (stable; adapters import these names):

* Strict JSON: `loads_strict`, `canonical_bytes`, `canonical_digest`,
  `file_sha256`, `text_sha256`, `is_sha256`, `expect_int`.
* Logical names: `logical_path`, `validate_job_id`, `job_directory_name`.
* Model: `Job`, `OutputSpec`, `Recipe`, `Plan`, `Family`, constants `LANE_ROLES`
  (`BINARY_ROLES`), `JOB_KINDS`, `STATES`.
* Verdict helpers: `combine_states`, `observation`, `missing_observation`,
  `validate_observations`.
* Families: `load_family`, `register_family`, `FAMILY_MODULES`,
  `CAMPAIGN_FAMILIES`. A family module exports `FAMILY` (its name),
  `recipes(inputs)`, `observe(job, files)`, `reduce(plan, observations)` and
  `dry_fixtures()`; see `Family`.
* Planning: `build_plan`, `partition`, `validate_partition`,
  `ctest_job_groups`, `no_processes`.

The semantic plan holds no timestamp, machine path, scheduling order or random
run identifier. The same inputs reproduce the same canonical bytes whatever the
discovery order or host path convention.
"""

from __future__ import annotations

import hashlib
import importlib.util
import json
import math
import os
import re
import subprocess
import sys
from contextlib import contextmanager
from dataclasses import dataclass, field
from functools import cached_property
from pathlib import Path
from types import ModuleType
from typing import Any, Callable, Iterable, Iterator, Mapping

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]

PLAN_SCHEMA = "luminumbra.native_evidence_plan.v1"
INPUTS_SCHEMA = "luminumbra.native_evidence_inputs.v1"
OBSERVATIONS_SCHEMA = "luminumbra.native_observations.v1"

STATES = ("pass", "fail", "blocked", "pending_review")
# A hard failure dominates missing evidence, which dominates pending review.
_STATE_RANK = {"pass": 0, "pending_review": 1, "blocked": 2, "fail": 3}
JOB_KINDS = ("native", "diagnostic", "import")
PLAN_MODES = ("native", "dry")
# Binary roles. `inproc` jobs run a registered Python handler, never a process.
BINARY_ROLES = ("client", "client_qa", "server", "gtest", "python", "guest",
                "controller", "inproc")
LANE_ROLES = BINARY_ROLES
ROLE_REQUIREMENTS = ("required", "diagnostic", "import")
PLATFORMS = ("linux", "windows", "any")
MAX_JSON_DEPTH = 64
MAX_JSON_BYTES = 64 * 1024 * 1024
MAX_ID_LENGTH = 200
SEMANTIC_TOOLS = ("native_batch.py", "native_plan.py", "native_process.py",
                  "native_manifest.py", "native_images.py")
ZERO_SHA = "0" * 40

# Full campaign. Until the final integration task registers every family, a
# native plan that cannot resolve all of them is refused (incomplete campaign).
CAMPAIGN_FAMILIES = ("lab", "recovery", "repeats", "server", "matrix", "soak",
                     "regions", "fields", "cadence", "ladder", "night", "sweep")
# Explicit family -> module mapping. No globbing, so it behaves identically
# under `python -I`.
FAMILY_MODULES: dict[str, str] = {
    "lab": "native_lab",
    "recovery": "native_recovery",
    "repeats": "native_repeats",
    "server": "native_server",
    "matrix": "native_matrix",
    "soak": "native_soak",
    "regions": "native_regions",
    "fields": "native_fields",
    "cadence": "native_cadence",
    "ladder": "native_ladder",
    "night": "native_night",
    "sweep": "native_sweep",
}


class NativeBatchError(ValueError):
    """Refusal with a stable machine-readable reason code."""

    def __init__(self, reason: str, message: str = "") -> None:
        self.reason = reason
        super().__init__(f"{reason}: {message}" if message else reason)


class PlanError(NativeBatchError):
    """The plan or its inputs are invalid."""


class IncompleteCampaign(NativeBatchError):
    """Required families are missing; a native plan cannot be assembled."""


class FamilyUnavailable(NativeBatchError):
    """A family module is not present or does not satisfy the family contract."""


class ProcessCreationProhibited(RuntimeError):
    """A dry run reached a process API."""


# --------------------------------------------------------------------------
# Strict JSON and digests
# --------------------------------------------------------------------------

def _reject_constant(name: str) -> Any:
    raise PlanError("nonfinite-number", name)


def _unique_pairs(pairs: list[tuple[str, Any]]) -> dict[str, Any]:
    result: dict[str, Any] = {}
    for key, value in pairs:
        if key in result:
            raise PlanError("duplicate-key", key)
        result[key] = value
    return result


def _check_value(value: Any, depth: int = 0) -> None:
    if depth > MAX_JSON_DEPTH:
        raise PlanError("json-too-deep")
    if isinstance(value, float):
        if not math.isfinite(value):
            raise PlanError("nonfinite-number")
    elif isinstance(value, dict):
        for key, item in value.items():
            if not isinstance(key, str):
                raise PlanError("non-string-key", repr(key))
            _check_value(item, depth + 1)
    elif isinstance(value, (list, tuple)):
        for item in value:
            _check_value(item, depth + 1)
    elif value is not None and not isinstance(value, (str, bool, int)):
        raise PlanError("unsupported-json-type", type(value).__name__)


def loads_strict(data: bytes | str) -> Any:
    """Parse strict UTF-8 JSON: no BOM, duplicate keys or nonfinite numbers."""
    if isinstance(data, (bytes, bytearray)):
        if len(data) > MAX_JSON_BYTES:
            raise PlanError("json-too-large")
        if data.startswith(b"\xef\xbb\xbf"):
            raise PlanError("utf8-bom")
        try:
            text = bytes(data).decode("utf-8")
        except UnicodeDecodeError as error:
            raise PlanError("invalid-utf8", str(error)) from error
    else:
        text = data
    try:
        value = json.loads(text, object_pairs_hook=_unique_pairs,
                           parse_constant=_reject_constant)
    except RecursionError as error:
        raise PlanError("json-too-deep") from error
    except json.JSONDecodeError as error:
        raise PlanError("malformed-json", str(error)) from error
    _check_value(value)
    return value


def canonical_bytes(value: Any) -> bytes:
    """Sorted keys, compact separators, UTF-8 and one final LF."""
    _check_value(value)
    text = json.dumps(value, sort_keys=True, separators=(",", ":"),
                      ensure_ascii=False, allow_nan=False)
    return text.encode("utf-8") + b"\n"


def canonical_digest(value: Any) -> str:
    return hashlib.sha256(canonical_bytes(value)).hexdigest()


def is_sha256(value: Any) -> bool:
    return isinstance(value, str) and re.fullmatch(r"[0-9a-f]{64}", value) is not None


def file_sha256(path: Path | str, chunk: int = 1 << 20) -> str:
    """Stream a regular file; special files are refused."""
    handle = open(path, "rb")
    try:
        if not _is_regular(os.fstat(handle.fileno()).st_mode):
            raise PlanError("not-a-regular-file", Path(path).name)
        digest = hashlib.sha256()
        while True:
            block = handle.read(chunk)
            if not block:
                return digest.hexdigest()
            digest.update(block)
    finally:
        handle.close()


def _is_regular(mode: int) -> bool:
    import stat
    return stat.S_ISREG(mode)


def text_sha256(path: Path | str) -> str:
    """Hash a source text with line endings normalised to LF."""
    data = Path(path).read_bytes().replace(b"\r\n", b"\n")
    return hashlib.sha256(data).hexdigest()


def expect_int(value: Any, name: str = "value", *, minimum: int | None = None) -> int:
    if isinstance(value, bool) or not isinstance(value, int):
        raise PlanError("not-an-integer", name)
    if minimum is not None and value < minimum:
        raise PlanError("integer-below-minimum", f"{name}={value}")
    return value


def expect_mapping(value: Any, name: str, allowed: Iterable[str],
                   required: Iterable[str] = ()) -> dict:
    """Reject non-objects, unexpected fields and missing required fields."""
    if not isinstance(value, dict):
        raise PlanError("not-an-object", name)
    extra = sorted(set(value) - set(allowed))
    if extra:
        raise PlanError("unexpected-field", f"{name}: {', '.join(extra)}")
    missing = sorted(set(required) - set(value))
    if missing:
        raise PlanError("missing-field", f"{name}: {', '.join(missing)}")
    return value


def atomic_write_bytes(path: Path | str, data: bytes, *, exclusive: bool = False) -> None:
    """Publish a file atomically: temporary sibling, fsync, then rename.

    With `exclusive`, an existing destination is never replaced and
    `FileExistsError` is raised instead (a hard link is the atomic claim).
    """
    destination = Path(path)
    temporary = destination.with_name(f".{destination.name}.tmp{os.getpid()}")
    descriptor = os.open(temporary, os.O_WRONLY | os.O_CREAT | os.O_EXCL | getattr(os, "O_BINARY", 0),
                         0o644)
    try:
        with os.fdopen(descriptor, "wb") as handle:
            handle.write(data)
            handle.flush()
            os.fsync(handle.fileno())
        if exclusive:
            os.link(temporary, destination)
        else:
            os.replace(temporary, destination)
    finally:
        try:
            os.unlink(temporary)
        except FileNotFoundError:
            pass


# --------------------------------------------------------------------------
# Logical names
# --------------------------------------------------------------------------

_RESERVED_DEVICE = re.compile(r"(?i)^(con|prn|aux|nul|com[1-9]|lpt[1-9])(\..*)?$")
_SEGMENT = re.compile(r"[A-Za-z0-9_][A-Za-z0-9._-]*")


def logical_path(text: Any, *, max_length: int = 240) -> str:
    """Validate a relative, portable, slash-separated logical path.

    Platform aliases are refused outright: backslashes, drive letters, absolute
    paths, `.` and `..`, device names, trailing dots or spaces, streams (`:`)
    and 8.3 short-name tildes. A path valid here names the same file on every host.
    """
    if not isinstance(text, str) or not text or len(text) > max_length:
        raise PlanError("bad-logical-path", "empty, oversized or not text")
    if "\\" in text or ":" in text or text.startswith("/") or "\x00" in text:
        raise PlanError("bad-logical-path", "platform path alias")
    parts = text.split("/")
    for part in parts:
        if part in ("", ".", ".."):
            raise PlanError("bad-logical-path", "empty or relative segment")
        if part.endswith((".", " ")) or part.startswith(" "):
            raise PlanError("bad-logical-path", "trailing dot or space")
        if any(ord(char) < 32 or char in '<>"|?*' for char in part):
            raise PlanError("bad-logical-path", "control or reserved character")
        if _RESERVED_DEVICE.match(part) or re.search(r"~\d", part):
            raise PlanError("bad-logical-path", "device or short-name alias")
    return text


def validate_job_id(job_id: Any) -> str:
    """Stable IDs look like `win-ref/matrix/ground-settled.quality.3840x1600`."""
    if not isinstance(job_id, str) or len(job_id) > MAX_ID_LENGTH:
        raise PlanError("bad-job-id", "not text or too long")
    logical_path(job_id)
    parts = job_id.split("/")
    if len(parts) < 2:
        raise PlanError("bad-job-id", "needs a lane and a name")
    for part in parts:
        if not _SEGMENT.fullmatch(part):
            raise PlanError("bad-job-id", f"segment {part!r}")
    return job_id


def _check_steps(job: "Job") -> None:
    """A stepped job runs each step as its own process under its own timeout, in order.

    No step may exceed the job's timeout, which stays the per-process bound; the last step is
    the job's own argv, so the job keeps its identity and outputs.
    """
    steps = job.attributes["steps"]
    if not isinstance(steps, (list, tuple)) or not steps:
        raise PlanError("bad-steps", job.id)
    names = set()
    for step in steps:
        if (not isinstance(step, Mapping) or set(step) != {"name", "argv", "timeout_seconds"}
                or not isinstance(step["name"], str) or not _SEGMENT.fullmatch(step["name"])
                or step["name"] in names
                or not isinstance(step["argv"], (list, tuple)) or not step["argv"]
                or not all(isinstance(item, str) and item and "\x00" not in item
                           for item in step["argv"])
                or isinstance(step["timeout_seconds"], bool)
                or not isinstance(step["timeout_seconds"], int)
                or not 1 <= step["timeout_seconds"] <= job.timeout_seconds):
            raise PlanError("bad-steps", job.id)
        names.add(step["name"])
    if list(steps[-1]["argv"]) != list(job.argv):
        raise PlanError("bad-steps", f"{job.id}: the last step must be the job argv")


def lane_of(job_id: str) -> str:
    return job_id.split("/", 1)[0]


def job_directory_name(job_id: str) -> str:
    """Directory name for a job below `lanes/<lane>/jobs/`; injective and portable."""
    validate_job_id(job_id)
    rest = job_id.split("/", 1)[1]
    return rest.replace("%", "%25").replace("/", "%2F")


# --------------------------------------------------------------------------
# Model
# --------------------------------------------------------------------------

@dataclass(frozen=True)
class OutputSpec:
    """One expected output of a job, by role and logical relative path."""

    role: str
    path: str
    required: bool = True

    def __post_init__(self) -> None:
        if not isinstance(self.role, str) or not re.fullmatch(r"[a-z][a-z0-9_]*", self.role):
            raise PlanError("bad-output-role", repr(self.role))
        logical_path(self.path)
        if not isinstance(self.required, bool):
            raise PlanError("bad-output-required")

    def to_json(self) -> dict:
        return {"path": self.path, "required": self.required, "role": self.role}


@dataclass(frozen=True)
class Job:
    """One atomic unit of work. `argv` is an argv array template; never a shell string."""

    id: str
    family: str
    issues: tuple[int, ...]
    kind: str
    role: str
    argv: tuple[str, ...]
    outputs: tuple[OutputSpec, ...]
    timeout_seconds: int
    timeout_source: str
    depends: tuple[str, ...] = ()
    group: str = ""
    seed: int | None = None
    sampling_seed: int | None = None
    seed_note: str = ""
    required: bool = True
    blocked_reason: str = ""
    attributes: Mapping[str, Any] = field(default_factory=dict)

    def __post_init__(self) -> None:
        validate_job_id(self.id)
        if not isinstance(self.family, str) or not re.fullmatch(r"[a-z][a-z0-9_]*", self.family):
            raise PlanError("bad-family", repr(self.family))
        if not self.issues or any(isinstance(n, bool) or not isinstance(n, int) or n < 1
                                  for n in self.issues):
            raise PlanError("bad-issues", self.id)
        if self.kind not in JOB_KINDS:
            raise PlanError("bad-job-kind", f"{self.id}: {self.kind}")
        if self.role not in BINARY_ROLES:
            raise PlanError("bad-binary-role", f"{self.id}: {self.role}")
        if (not isinstance(self.argv, tuple) or not self.argv
                or not all(isinstance(item, str) and item and "\x00" not in item
                           for item in self.argv)):
            raise PlanError("bad-argv", self.id)
        expect_int(self.timeout_seconds, f"{self.id} timeout", minimum=1)
        if not isinstance(self.timeout_source, str) or not self.timeout_source:
            raise PlanError("missing-timeout-source", self.id)
        if len({output.path for output in self.outputs}) != len(self.outputs):
            raise PlanError("duplicate-output", self.id)
        for seed in (self.seed, self.sampling_seed):
            if seed is not None:
                expect_int(seed, f"{self.id} seed", minimum=0)
        if self.seed is None and not self.seed_note:
            # A job must bind a seed or say explicitly that none applies.
            raise PlanError("seed-or-inapplicability-required", self.id)
        if not isinstance(self.required, bool):
            raise PlanError("bad-required", self.id)
        if not isinstance(self.blocked_reason, str):
            raise PlanError("bad-blocked-reason", self.id)
        for dependency in self.depends:
            validate_job_id(dependency)
            if lane_of(dependency) != lane_of(self.id):
                raise PlanError("cross-lane-dependency", f"{self.id} -> {dependency}")
            if dependency == self.id:
                raise PlanError("self-dependency", self.id)
        if len(set(self.depends)) != len(self.depends):
            raise PlanError("duplicate-dependency", self.id)
        if self.group:
            validate_job_id(self.group)
            if lane_of(self.group) != lane_of(self.id):
                raise PlanError("cross-lane-group", f"{self.id} -> {self.group}")
        _check_value(dict(self.attributes))
        if "steps" in self.attributes:
            _check_steps(self)

    @property
    def lane(self) -> str:
        return lane_of(self.id)

    def steps(self) -> list[dict]:
        """The processes of the job, in order. A job without `steps` is its one argv."""
        if "steps" in self.attributes:
            return [dict(step) for step in self.attributes["steps"]]
        return [{"name": "", "argv": list(self.argv), "timeout_seconds": self.timeout_seconds}]

    def to_json(self) -> dict:
        return {
            "argv": list(self.argv),
            "attributes": dict(self.attributes),
            "blocked_reason": self.blocked_reason,
            "depends": sorted(self.depends),
            "family": self.family,
            "group": self.group,
            "id": self.id,
            "issues": sorted(self.issues),
            "kind": self.kind,
            "outputs": [output.to_json() for output in sorted(self.outputs, key=lambda o: o.path)],
            "required": self.required,
            "role": self.role,
            "sampling_seed": self.sampling_seed,
            "seed": self.seed,
            "seed_note": self.seed_note,
            "timeout_seconds": self.timeout_seconds,
            "timeout_source": self.timeout_source,
        }

    @classmethod
    def from_json(cls, data: Any) -> "Job":
        keys = ("argv", "attributes", "blocked_reason", "depends", "family", "group", "id",
                "issues", "kind", "outputs", "required", "role", "sampling_seed", "seed",
                "seed_note", "timeout_seconds", "timeout_source")
        expect_mapping(data, "job", keys, keys)
        outputs = []
        for output in data["outputs"]:
            expect_mapping(output, "output", ("path", "required", "role"),
                           ("path", "required", "role"))
            outputs.append(OutputSpec(output["role"], output["path"], output["required"]))
        if not all(isinstance(data[name], list) for name in ("argv", "depends", "issues")):
            raise PlanError("bad-job-lists", str(data.get("id")))
        if not isinstance(data["attributes"], dict):
            raise PlanError("bad-job-attributes", str(data.get("id")))
        return cls(
            id=data["id"], family=data["family"], issues=tuple(data["issues"]),
            kind=data["kind"], role=data["role"], argv=tuple(data["argv"]),
            outputs=tuple(outputs), timeout_seconds=data["timeout_seconds"],
            timeout_source=data["timeout_source"], depends=tuple(data["depends"]),
            group=data["group"], seed=data["seed"], sampling_seed=data["sampling_seed"],
            seed_note=data["seed_note"], required=data["required"],
            blocked_reason=data["blocked_reason"], attributes=data["attributes"])


@dataclass(frozen=True)
class Recipe:
    """The jobs one family contributes for one acceptance subject."""

    id: str
    family: str
    issues: tuple[int, ...]
    jobs: tuple[Job, ...]
    expansions: tuple[Mapping[str, Any], ...] = ()
    description: str = ""

    def __post_init__(self) -> None:
        if not isinstance(self.id, str) or not re.fullmatch(r"[a-z][a-z0-9_.-]*", self.id):
            raise PlanError("bad-recipe-id", repr(self.id))
        for job in self.jobs:
            if job.family != self.family:
                raise PlanError("job-family-mismatch", job.id)
        for rule in self.expansions:
            expect_mapping(rule, "expansion", ("algorithm", "bounds", "parent", "queries"),
                           ("algorithm", "bounds", "parent"))
            validate_job_id(rule["parent"])


class Family:
    """Documentation of the family module contract (a module, not a subclass).

    `FAMILY`: the family name.
    `recipes(inputs) -> list[Recipe]`: pure, from vetted producers and the private
    inputs; never from commands supplied by reports.
    `observe(job, files) -> dict`: `files` maps logical output paths to bytes.
    Returns a document accepted by `validate_observations`.
    `reduce(plan, observations) -> dict`: `{"jobs": {id: state}}` plus optional
    `"issues"`; states come from `STATES`.
    `dry_fixtures() -> dict`: `{"inputs": ..., "files": {job_id: {path: bytes}},
    "broken": [{"name", "job", "files"}]}` using real producer data shapes. A dry
    fixture never creates a native proof.
    """


def check_family(module: ModuleType, name: str) -> ModuleType:
    if getattr(module, "FAMILY", None) != name:
        raise FamilyUnavailable("family-name-mismatch", name)
    for function in ("recipes", "observe", "reduce", "dry_fixtures"):
        if not callable(getattr(module, function, None)):
            raise FamilyUnavailable("family-contract", f"{name} lacks {function}")
    return module


_FAMILY_CACHE: dict[str, ModuleType] = {}


def register_family(name: str, module: ModuleType) -> None:
    """Register an already-imported family module (built in or test double)."""
    _FAMILY_CACHE[name] = check_family(module, name)


def load_family(name: str) -> ModuleType:
    """Resolve a family through the explicit mapping; never by directory scan."""
    if name in _FAMILY_CACHE:
        return _FAMILY_CACHE[name]
    module_name = FAMILY_MODULES.get(name)
    if module_name is None:
        raise FamilyUnavailable("unknown-family", name)
    path = HERE / f"{module_name}.py"
    if not path.is_file():
        raise FamilyUnavailable("family-not-present", name)
    spec = importlib.util.spec_from_file_location(module_name, path)
    if spec is None or spec.loader is None:
        raise FamilyUnavailable("family-not-loadable", name)
    module = importlib.util.module_from_spec(spec)
    sys.modules[module_name] = module
    try:
        spec.loader.exec_module(module)
    except BaseException:
        sys.modules.pop(module_name, None)
        raise
    _FAMILY_CACHE[name] = check_family(module, name)
    return module


def available_families() -> list[str]:
    """Campaign families whose module exists plus registered families."""
    names = {name for name, module in FAMILY_MODULES.items() if (HERE / f"{module}.py").is_file()}
    return sorted(names | set(_FAMILY_CACHE))


# --------------------------------------------------------------------------
# Verdict helpers and observations
# --------------------------------------------------------------------------

def combine_states(states: Iterable[str]) -> str:
    """Hard failure dominates missing evidence, which dominates pending review."""
    result = "pass"
    seen = False
    for state in states:
        seen = True
        if state not in _STATE_RANK:
            raise PlanError("unknown-state", repr(state))
        if _STATE_RANK[state] > _STATE_RANK[result]:
            result = state
    # An empty required set is missing evidence, never a pass.
    return result if seen else "blocked"


def observation(name: str, value: Any, unit: str, *, kind: str = "count",
                rule: str = "", limit: Any = None, limit_source: str = "",
                series_digest: str = "", series_range: Any = None) -> dict:
    """One typed observed value. Missing evidence uses `missing_observation`."""
    if value is None or isinstance(value, bool) and kind != "flag":
        raise PlanError("observation-needs-value", name)
    return {"kind": kind, "limit": limit, "limit_source": limit_source, "name": name,
            "rule": rule, "series_digest": series_digest, "series_range": series_range,
            "status": "observed", "unit": unit, "value": value}


def missing_observation(name: str, unit: str, reason: str) -> dict:
    """Missing evidence stays missing; it is never turned into zero."""
    return {"kind": "missing", "limit": None, "limit_source": "", "name": name,
            "reason": reason, "rule": "", "series_digest": "", "series_range": None,
            "status": "missing", "unit": unit, "value": None}


_OBS_FIELDS = ("kind", "limit", "limit_source", "name", "rule", "series_digest",
               "series_range", "status", "unit", "value")


def validate_observations(document: Any, job_id: str | None = None) -> dict:
    expect_mapping(document, "observations",
                   ("schema", "job", "observations", "evidence"), ("schema", "job", "observations"))
    if document["schema"] != OBSERVATIONS_SCHEMA:
        raise PlanError("wrong-observations-schema")
    if job_id is not None and document["job"] != job_id:
        raise PlanError("observations-for-another-job", f"{document['job']} != {job_id}")
    entries = document["observations"]
    if not isinstance(entries, list):
        raise PlanError("bad-observations")
    names = set()
    for entry in entries:
        expect_mapping(entry, "observation", _OBS_FIELDS + ("reason",), _OBS_FIELDS)
        if entry["name"] in names:
            raise PlanError("duplicate-observation", entry["name"])
        names.add(entry["name"])
        if entry["status"] == "missing":
            if entry["value"] is not None:
                raise PlanError("missing-observation-has-value", entry["name"])
        elif entry["status"] == "observed":
            value = entry["value"]
            if value is None or (isinstance(value, float) and not math.isfinite(value)):
                raise PlanError("observed-value-invalid", entry["name"])
        else:
            raise PlanError("bad-observation-status", entry["name"])
        if entry["series_digest"] and not is_sha256(entry["series_digest"]):
            raise PlanError("bad-series-digest", entry["name"])
    return document


def observations_document(job_id: str, entries: list[dict], evidence: dict | None = None) -> dict:
    document: dict[str, Any] = {"schema": OBSERVATIONS_SCHEMA, "job": job_id,
                                "observations": sorted(entries, key=lambda e: e["name"])}
    if evidence is not None:
        document["evidence"] = evidence
    return validate_observations(document, job_id)


# --------------------------------------------------------------------------
# Inputs
# --------------------------------------------------------------------------

_INPUT_FIELDS = ("schema", "candidate", "lanes", "policy", "pins", "references", "reviewers",
                 "shards", "budgets", "families", "ctest", "controllers", "expansions")


def validate_inputs(inputs: Any, *, mode: str) -> dict:
    """Validate the private plan inputs; private paths never enter the plan."""
    expect_mapping(inputs, "inputs", _INPUT_FIELDS, ("schema", "candidate", "lanes"))
    if inputs["schema"] != INPUTS_SCHEMA:
        raise PlanError("wrong-inputs-schema")
    candidate = inputs["candidate"]
    if not isinstance(candidate, str) or not re.fullmatch(r"[0-9a-f]{40}", candidate):
        raise PlanError("bad-candidate", "needs a full lowercase SHA")
    if mode == "native" and candidate == ZERO_SHA:
        raise PlanError("bad-candidate", "placeholder candidate in a native plan")
    if not isinstance(inputs["lanes"], dict) or not inputs["lanes"]:
        raise PlanError("no-lanes")
    for lane, record in inputs["lanes"].items():
        validate_job_id(f"{lane}/x")
        expect_mapping(record, f"lane {lane}", ("platform", "reference", "roles"),
                       ("platform", "roles"))
        if record["platform"] not in PLATFORMS:
            raise PlanError("bad-platform", lane)
        if not isinstance(record["roles"], dict):
            raise PlanError("bad-lane-roles", lane)
        for role, requirement in record["roles"].items():
            if role not in BINARY_ROLES:
                raise PlanError("unknown-lane-role", f"{lane}: {role}")
            expect_mapping(requirement, f"{lane} role {role}", ("requirement", "sha256"),
                           ("requirement",))
            if requirement["requirement"] not in ROLE_REQUIREMENTS:
                raise PlanError("bad-role-requirement", f"{lane}: {role}")
            digest = requirement.get("sha256")
            if digest is not None and not is_sha256(digest):
                raise PlanError("bad-role-digest", f"{lane}: {role}")
    for name in ("policy", "pins", "references", "reviewers", "budgets", "shards", "families",
                 "controllers", "expansions"):
        if name in inputs and not isinstance(inputs[name], dict):
            raise PlanError("not-an-object", name)
    for lane, count in inputs.get("shards", {}).items():
        if lane not in inputs["lanes"]:
            raise PlanError("shards-for-unknown-lane", lane)
        expect_int(count, f"shards {lane}", minimum=1)
    for name, seconds in inputs.get("budgets", {}).items():
        expect_int(seconds, f"budget {name}", minimum=1)
    return inputs


# --------------------------------------------------------------------------
# Partition
# --------------------------------------------------------------------------

def job_groups(jobs: Iterable[Job]) -> dict[str, list[str]]:
    """Inseparable groups: dependency closure plus explicit `group` hints.

    Returns group id (the smallest member ID in UTF-8 order) -> sorted members.
    """
    by_id = {job.id: job for job in jobs}
    parent = {job_id: job_id for job_id in by_id}

    def find(item: str) -> str:
        while parent[item] != item:
            parent[item] = parent[parent[item]]
            item = parent[item]
        return item

    def join(left: str, right: str) -> None:
        a, b = find(left), find(right)
        if a != b:
            parent[max(a, b, key=_utf8)] = min(a, b, key=_utf8)

    for job in by_id.values():
        for dependency in job.depends:
            if dependency not in by_id:
                raise PlanError("unknown-dependency", f"{job.id} -> {dependency}")
            join(job.id, dependency)
        if job.group:
            if job.group not in by_id:
                raise PlanError("unknown-group-anchor", f"{job.id} -> {job.group}")
            join(job.id, job.group)
    groups: dict[str, list[str]] = {}
    for job_id in by_id:
        groups.setdefault(find(job_id), []).append(job_id)
    result = {}
    for members in groups.values():
        members.sort(key=_utf8)
        result[members[0]] = members
    return dict(sorted(result.items(), key=lambda item: _utf8(item[0])))


def _utf8(text: str) -> bytes:
    return text.encode("utf-8")


def _check_acyclic(jobs: Mapping[str, Job]) -> None:
    for job in jobs.values():
        for need in job.depends:
            if need not in jobs:
                raise PlanError("dependency-missing", f"{job.id} -> {need}")
    state: dict[str, int] = {}
    for start in sorted(jobs, key=_utf8):
        if state.get(start):
            continue
        stack = [(start, iter(sorted(jobs[start].depends, key=_utf8)))]
        state[start] = 1
        while stack:
            node, children = stack[-1]
            for child in children:
                if state.get(child) == 1:
                    raise PlanError("dependency-cycle", f"{node} -> {child}")
                if not state.get(child):
                    state[child] = 1
                    stack.append((child, iter(sorted(jobs[child].depends, key=_utf8))))
                    break
            else:
                state[node] = 2
                stack.pop()


def partition(jobs: Iterable[Job], shard_counts: Mapping[str, int] | None = None) -> dict:
    """Assign every inseparable group once to a named shard of its lane.

    Deterministic and independent of discovery order. Returns
    `{lane: {shard_name: [job ids sorted by UTF-8]}}`.
    """
    jobs = list(jobs)
    by_id = {job.id: job for job in jobs}
    if len(by_id) != len(jobs):
        raise PlanError("duplicate-job-id")
    _check_acyclic(by_id)
    weight = {job.id: sum(step["timeout_seconds"] for step in job.steps()) for job in jobs}
    lanes: dict[str, dict[str, list[str]]] = {}
    for group_id, members in job_groups(jobs).items():
        lanes.setdefault(lane_of(group_id), {})[group_id] = members
    result: dict[str, dict[str, list[str]]] = {}
    for lane in sorted(lanes):
        groups = lanes[lane]
        count = min((shard_counts or {}).get(lane, 1), len(groups))
        loads = [0] * count
        shards: list[list[str]] = [[] for _ in range(count)]
        order = sorted(groups.items(), key=lambda item: (-sum(weight[m] for m in item[1]),
                                                         _utf8(item[0])))
        for _, members in order:
            index = min(range(count), key=lambda i: (loads[i], i))
            loads[index] += sum(weight[m] for m in members)
            shards[index].extend(members)
        result[lane] = {f"s{index + 1:02d}": sorted(members, key=_utf8)
                        for index, members in enumerate(shards)}
    return result


def _ctest_shards() -> ModuleType:
    path = ROOT / "tools" / "ci" / "ctest_shards.py"
    module = sys.modules.get("ctest_shards")
    if module is not None:
        return module
    spec = importlib.util.spec_from_file_location("ctest_shards", path)
    if spec is None or spec.loader is None:
        raise PlanError("ctest-shards-unavailable")
    module = importlib.util.module_from_spec(spec)
    sys.modules["ctest_shards"] = module
    try:
        spec.loader.exec_module(module)
    except BaseException:
        sys.modules.pop("ctest_shards", None)
        raise
    return module


def ctest_job_groups(all_tests: list[dict], eligible: list[str], profile: str = "gcc") -> list[list[str]]:
    """CTest selection semantics, from `ctest_shards.relationship_groups`.

    Returns sorted groups of eligible test names that must share one job.
    """
    try:
        raw = _ctest_shards().relationship_groups(all_tests, eligible, profile)
    except ValueError as error:
        raise PlanError("ctest-selection", str(error)) from error
    seen: dict[frozenset, list[str]] = {}
    for name in eligible:
        members = frozenset(raw[name])
        seen[members] = sorted(members & set(eligible), key=_utf8)
    return sorted(seen.values(), key=lambda group: _utf8(group[0]))


def validate_partition(jobs: Iterable[Job], shards: Mapping[str, Mapping[str, list[str]]]) -> None:
    """Exact union, no overlap, no omission, dependencies and groups kept together.

    CTest-backed shards go through `ctest_shards.validate_union` for its overlap
    and union semantics.
    """
    jobs = list(jobs)
    by_id = {job.id: job for job in jobs}
    if len(by_id) != len(jobs):
        raise PlanError("duplicate-job-id")
    _check_acyclic(by_id)
    placed: dict[str, tuple[str, str]] = {}
    union = _ctest_shards().validate_union
    for lane, named in shards.items():
        parts = [list(members) for _, members in sorted(named.items())]
        expected = sorted((job.id for job in jobs if job.lane == lane), key=_utf8)
        try:
            union(expected, parts)
        except ValueError as error:
            raise PlanError("partition-not-exact", f"{lane}: {error}") from error
        for shard, members in named.items():
            for member in members:
                placed[member] = (lane, shard)
    missing = set(by_id) - set(placed)
    if missing:
        raise PlanError("partition-omits-jobs", ", ".join(sorted(missing)[:5]))
    for job in jobs:
        for dependency in job.depends:
            if dependency not in by_id:
                raise PlanError("unknown-dependency", f"{job.id} -> {dependency}")
            if placed[dependency] != placed[job.id]:
                raise PlanError("dependency-split-across-shards", f"{job.id} -> {dependency}")
    for group_id, members in job_groups(jobs).items():
        if len({placed[m] for m in members}) != 1:
            raise PlanError("group-split-across-shards", group_id)


# --------------------------------------------------------------------------
# Plan
# --------------------------------------------------------------------------

_PLAN_FIELDS = ("schema", "mode", "candidate", "recipe_hashes", "tool_hashes", "lanes",
                "pins", "policy", "budgets", "reviewers", "references", "jobs", "order",
                "groups", "shards", "expansion_rules", "recipes", "families")


@dataclass(frozen=True)
class Plan:
    """A validated plan document. Build with `build_plan`; reload with `Plan.load`."""

    document: Mapping[str, Any]
    jobs: tuple[Job, ...]

    @property
    def mode(self) -> str:
        return self.document["mode"]

    @property
    def candidate(self) -> str:
        return self.document["candidate"]

    @cached_property
    def digest(self) -> str:
        # Computed once per plan. Receipts, batch opens and blocked jobs all ask
        # for it, and re-hashing the whole document each time is O(N^2) on a
        # large lane. The document is not changed after the plan is built.
        return hashlib.sha256(self.to_bytes()).hexdigest()

    def to_bytes(self) -> bytes:
        return canonical_bytes(self.document)

    def job(self, job_id: str) -> Job:
        for job in self.jobs:
            if job.id == job_id:
                return job
        raise PlanError("unknown-job", job_id)

    def lane_jobs(self, lane: str, shard: str | None = None) -> list[Job]:
        shards = self.document["shards"].get(lane)
        if shards is None:
            raise PlanError("unknown-lane", lane)
        if shard is None:
            wanted = {member for members in shards.values() for member in members}
        else:
            if shard not in shards:
                raise PlanError("unknown-shard", f"{lane}/{shard}")
            wanted = set(shards[shard])
        return [job for job in self.jobs if job.id in wanted]

    def required_set(self, issue: int) -> list[str]:
        return [job.id for job in self.jobs if issue in job.issues and job.required]

    @classmethod
    def load(cls, data: bytes) -> "Plan":
        """Parse and re-validate a plan; the bytes must already be canonical."""
        document = loads_strict(data)
        plan = cls.from_document(document)
        if plan.to_bytes() != bytes(data):
            raise PlanError("plan-not-canonical")
        return plan

    @classmethod
    def from_document(cls, document: Any) -> "Plan":
        expect_mapping(document, "plan", _PLAN_FIELDS, _PLAN_FIELDS)
        if document["schema"] != PLAN_SCHEMA:
            raise PlanError("wrong-plan-schema")
        if document["mode"] not in PLAN_MODES:
            raise PlanError("bad-plan-mode")
        if not isinstance(document["jobs"], list):
            raise PlanError("bad-plan-jobs")
        jobs = tuple(Job.from_json(item) for item in document["jobs"])
        ids = [job.id for job in jobs]
        if ids != sorted(ids, key=_utf8) or document["order"] != ids:
            raise PlanError("plan-order-not-sorted")
        folded = {job_directory_name(job.id).casefold() + "|" + job.lane for job in jobs}
        if len(folded) != len(jobs):
            raise PlanError("job-id-alias", "IDs collide on a case-insensitive host")
        validate_partition(jobs, document["shards"])
        if document["groups"] != job_groups(jobs):
            raise PlanError("plan-groups-differ")
        known = {job.id for job in jobs}
        for rule in document["expansion_rules"]:
            if rule.get("parent") not in known:
                raise PlanError("expansion-parent-unknown", str(rule.get("parent")))
        for job in jobs:
            if job.lane not in document["lanes"]:
                raise PlanError("job-in-unknown-lane", job.id)
            if job.role != "inproc" and job.role not in document["lanes"][job.lane]["roles"]:
                raise PlanError("lane-lacks-role", f"{job.id}: {job.role}")
            if job.role in ("client", "client_qa"):
                _client_contract(job)
            limit = document["budgets"].get(job.family)
            if limit is not None and job.timeout_seconds > limit:
                raise PlanError("timeout-exceeds-budget", job.id)
        return cls(document=document, jobs=jobs)


def _client_contract(job: Job) -> None:
    """Check client argv templates at plan time with the shared process contract."""
    here = str(HERE)
    if here not in sys.path:
        sys.path.insert(0, here)
    import native_process  # noqa: E402  (sibling; loaded lazily to avoid a cycle)
    try:
        native_process.check_client_argv(job.argv, job.role)
    except NativeBatchError as error:
        raise PlanError("client-argv-contract", f"{job.id}: {error.reason}") from error


def tool_hashes() -> dict[str, str]:
    return {name: text_sha256(HERE / name) for name in SEMANTIC_TOOLS if (HERE / name).is_file()}


def recipe_hashes(families: Iterable[str]) -> dict[str, str]:
    result = {}
    for name in sorted(set(families)):
        module = _FAMILY_CACHE.get(name)
        source = getattr(module, "__file__", None) if module is not None else None
        if source:
            result[name] = text_sha256(source)
    return result


def resolve_timeout(producer_limit: int, enclosing_budget: int | None) -> int:
    """The smaller of a producer limit and its enclosing budget. Never raises either."""
    expect_int(producer_limit, "producer limit", minimum=1)
    if enclosing_budget is None:
        return producer_limit
    return min(producer_limit, expect_int(enclosing_budget, "budget", minimum=1))


def build_plan(inputs: Any, *, mode: str = "native",
               families: Iterable[str] | None = None,
               required_families: Iterable[str] | None = None,
               platform: str = "all", only: str | None = None) -> Plan:
    """Assemble and validate a plan from private inputs.

    A native plan must resolve every name in `required_families` (default
    `CAMPAIGN_FAMILIES`); otherwise the campaign is incomplete and refused.
    `families` selects which families contribute recipes (default: all that are
    required plus any built in family named in the inputs).
    """
    if mode not in PLAN_MODES:
        raise PlanError("bad-plan-mode", mode)
    if only is not None and mode == "native":
        raise PlanError("only-refused-for-native", "--only selects dry-run subtrees only")
    inputs = validate_inputs(inputs, mode=mode)
    required = tuple(CAMPAIGN_FAMILIES if required_families is None else required_families)
    wanted = list(required) if families is None else list(families)
    for name in sorted(inputs.get("families", {})):
        if name not in wanted:
            wanted.append(name)
    if mode == "native":
        missing = []
        for name in required:
            try:
                load_family(name)
            except FamilyUnavailable:
                missing.append(name)
            else:
                if name not in inputs.get("families", {}):
                    missing.append(name)
        if missing:
            raise IncompleteCampaign("incomplete-campaign", "missing families: " + ", ".join(sorted(missing)))
    recipes: list[Recipe] = []
    used = []
    for name in sorted(set(wanted)):
        try:
            module = load_family(name)
        except FamilyUnavailable:
            if mode == "native":
                raise
            continue
        if mode == "dry" and name not in inputs.get("families", {}):
            continue
        used.append(name)
        recipes.extend(module.recipes(inputs))
    jobs = [job for recipe in recipes for job in recipe.jobs]
    if platform != "all":
        platforms = {lane for lane, record in inputs["lanes"].items()
                     if record["platform"] in (platform, "any")}
        jobs = [job for job in jobs if job.lane in platforms]
    if only is not None:
        jobs = [job for job in jobs if job.id == only or job.id.startswith(only.rstrip("/") + "/")]
        if not jobs:
            raise PlanError("only-matches-nothing", only)
        keep = {job.id for job in jobs}
        for job in jobs:
            if not set(job.depends) <= keep:
                raise PlanError("only-breaks-dependencies", job.id)
    if not jobs:
        raise PlanError("empty-plan")
    if len({job.id for job in jobs}) != len(jobs):
        raise PlanError("duplicate-job-id")
    jobs.sort(key=lambda job: _utf8(job.id))
    ids = [job.id for job in jobs]
    lanes = {}
    for lane, record in sorted(inputs["lanes"].items()):
        if platform != "all" and record["platform"] not in (platform, "any"):
            continue
        lanes[lane] = {"platform": record["platform"],
                       "reference": bool(record.get("reference", False)),
                       "roles": {role: {"requirement": item["requirement"],
                                        "sha256": item.get("sha256")}
                                 for role, item in sorted(record["roles"].items())}}
    shard_counts = inputs.get("shards", {})
    shards = partition(jobs, shard_counts)
    document = {
        "schema": PLAN_SCHEMA,
        "mode": mode,
        "candidate": inputs["candidate"],
        "recipe_hashes": recipe_hashes(used),
        "tool_hashes": tool_hashes(),
        "lanes": lanes,
        "pins": dict(inputs.get("pins", {})),
        "policy": dict(inputs.get("policy", {})),
        "budgets": dict(inputs.get("budgets", {})),
        "reviewers": dict(inputs.get("reviewers", {})),
        "references": dict(inputs.get("references", {})),
        "jobs": [job.to_json() for job in jobs],
        "order": ids,
        "groups": job_groups(jobs),
        "shards": shards,
        "expansion_rules": sorted((dict(rule) for recipe in recipes for rule in recipe.expansions),
                                  key=lambda rule: _utf8(rule["parent"])),
        "recipes": sorted((recipe.id for recipe in recipes), key=_utf8),
        "families": sorted(used),
    }
    return Plan.from_document(json.loads(canonical_bytes(document).decode("utf-8")))


# --------------------------------------------------------------------------
# Dry-run process prohibition
# --------------------------------------------------------------------------

@contextmanager
def no_processes() -> Iterator[None]:
    """Make every process-creation API raise until the block exits."""
    targets: list[tuple[Any, str]] = [
        (subprocess, "Popen"), (subprocess, "run"), (subprocess, "call"),
        (subprocess, "check_call"), (subprocess, "check_output"),
        (os, "system"), (os, "popen"), (os, "fork"), (os, "posix_spawn"),
        (os, "posix_spawnp"), (os, "startfile"),
    ]
    for prefix in ("spawn", "exec"):
        for suffix in ("l", "le", "lp", "lpe", "v", "ve", "vp", "vpe"):
            targets.append((os, prefix + suffix))
    saved = []

    def refuse(*_args: Any, **_kwargs: Any) -> Any:
        raise ProcessCreationProhibited("a dry run reached a process API")

    for owner, name in targets:
        if hasattr(owner, name):
            saved.append((owner, name, getattr(owner, name)))
            setattr(owner, name, refuse)
    try:
        yield
    finally:
        for owner, name, original in reversed(saved):
            setattr(owner, name, original)


# --------------------------------------------------------------------------
# Built-in family: file verification
# --------------------------------------------------------------------------

FILE_VERIFY_ISSUES_DEFAULT = (2227,)
INPROC_HANDLERS: dict[str, Callable[..., dict[str, bytes]]] = {}


def _file_verify_recipes(inputs: Mapping[str, Any]) -> list[Recipe]:
    config = inputs["families"]["file_verify"]
    expect_mapping(config, "file_verify", ("files", "issues", "lane"), ("files", "lane"))
    lane = config["lane"]
    issues = tuple(config.get("issues", FILE_VERIFY_ISSUES_DEFAULT))
    jobs = []
    for entry in config["files"]:
        expect_mapping(entry, "file_verify file", ("length", "path", "sha256"),
                       ("length", "path", "sha256"))
        path = logical_path(entry["path"])
        if not is_sha256(entry["sha256"]):
            raise PlanError("bad-expected-digest", path)
        expect_int(entry["length"], "length", minimum=0)
        name = path.replace("/", ".")
        jobs.append(Job(
            id=f"{lane}/file_verify/{name}", family="file_verify", issues=issues,
            kind="native", role="inproc", argv=("inproc:file_verify",),
            outputs=(OutputSpec("result", "result.json"),),
            timeout_seconds=60, timeout_source="native_plan.FILE_VERIFY_TIMEOUT",
            seed_note="not applicable: a file is hashed, no world is generated",
            attributes={"expected_length": entry["length"], "expected_sha256": entry["sha256"],
                        "path": path}))
    return [Recipe(id="file_verify", family="file_verify", issues=issues, jobs=tuple(jobs))]


def _file_verify_handler(job: Job, context: Mapping[str, Any]) -> dict[str, bytes]:
    """In-process producer. `context["resolve"](logical)` maps to a private host path."""
    target = context["resolve"](job.attributes["path"])
    result: dict[str, Any] = {"path": job.attributes["path"]}
    try:
        result["length"] = Path(target).stat().st_size
        result["sha256"] = file_sha256(target)
    except OSError as error:
        result["error"] = type(error).__name__
    return {"result.json": canonical_bytes(result)}


def _file_verify_observe(job: Job, files: Mapping[str, bytes]) -> dict:
    raw = files.get("result.json")
    if raw is None:
        entries = [missing_observation("length", "bytes", "result.json absent"),
                   missing_observation("sha256_match", "flag", "result.json absent")]
        return observations_document(job.id, entries)
    result = loads_strict(raw)
    if "sha256" not in result:
        entries = [missing_observation("length", "bytes", "unreadable file"),
                   missing_observation("sha256_match", "flag", "unreadable file")]
        return observations_document(job.id, entries)
    expected = job.attributes
    entries = [
        observation("length", result["length"], "bytes", rule="equals",
                    limit=expected["expected_length"], limit_source="plan input"),
        observation("sha256_match", 1 if result["sha256"] == expected["expected_sha256"] else 0,
                    "flag", kind="flag", rule="equals", limit=1, limit_source="plan input"),
    ]
    return observations_document(job.id, entries)


def _file_verify_reduce(plan: Plan, observations: Mapping[str, dict]) -> dict:
    states = {}
    for job in plan.jobs:
        if job.family != "file_verify":
            continue
        document = observations.get(job.id)
        if document is None:
            states[job.id] = "blocked"
            continue
        by_name = {entry["name"]: entry for entry in document["observations"]}
        if any(entry["status"] == "missing" for entry in by_name.values()):
            states[job.id] = "blocked"
        elif (by_name["length"]["value"] == job.attributes["expected_length"]
              and by_name["sha256_match"]["value"] == 1):
            states[job.id] = "pass"
        else:
            states[job.id] = "fail"
    return {"jobs": states}


def _file_verify_fixtures() -> dict:
    payload = b"native evidence fixture\n"
    digest = hashlib.sha256(payload).hexdigest()
    good = canonical_bytes({"length": len(payload), "path": "fixtures/sample.bin",
                            "sha256": digest})
    bad = canonical_bytes({"length": len(payload), "path": "fixtures/sample.bin",
                           "sha256": "0" * 64})
    job = "dry-linux/file_verify/fixtures.sample.bin"
    return {
        "inputs": {
            "lanes": {"dry-linux": {"platform": "linux", "roles": {"inproc": {"requirement": "required"}}}},
            "families": {"file_verify": {
                "lane": "dry-linux",
                "files": [{"path": "fixtures/sample.bin", "length": len(payload), "sha256": digest}]}},
        },
        "files": {job: {"result.json": good}},
        "broken": [{"name": "swapped-digest", "job": job, "files": {"result.json": bad}},
                   {"name": "absent-result", "job": job, "files": {}}],
    }


class _FileVerify:
    """Module-shaped adapter so the built-in family satisfies the family contract."""

    __file__ = str(Path(__file__).resolve())
    FAMILY = "file_verify"
    recipes = staticmethod(_file_verify_recipes)
    observe = staticmethod(_file_verify_observe)
    reduce = staticmethod(_file_verify_reduce)
    dry_fixtures = staticmethod(_file_verify_fixtures)


INPROC_HANDLERS["file_verify"] = _file_verify_handler
_FAMILY_CACHE["file_verify"] = _FileVerify  # type: ignore[assignment]
