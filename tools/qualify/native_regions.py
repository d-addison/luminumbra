#!/usr/bin/env python3
"""Native evidence family `regions`: the active-regions off/on and worker oracles.

Part of #136 and #138. The family contributes, per lane:

* `<state>.w<N>` cells (state `enabled` or `disabled`, N in 1, 2, 4). Each cell is one
  `cell` wrapper run (below) that executes the server record, replay and moving modes of
  `tools/perf/check_active_regions.commands` with a scrubbed environment and the worker
  and throttle overrides, plus `--version-json`. The regional gate is the ONLY
  difference between the two states: the disabled run uses a copy of
  `data/common/systems.json` whose structural diff is exactly `sim.active_regions.enabled`.
* `golden.<path>` jobs that hash the pinned devel-off golden bytes. The pins are plan
  inputs; goldens are never regenerated.
* `gtest.*` jobs that bind the named native tests.

The effective authority revision is read from the recording header's boot descriptor
(the existing identity API, `EffectiveAuthorityRulesRevision`) and from `--version-json`;
the expected values are plan inputs (`revisions`), never constants in this file.

The `observe` oracle is a scoped copy of the upstream per-worker predicates in
`check_active_regions.validate`. Only the off-state schedule rule differs: an enabled
schedule is never invented for a disabled run. Wall-clock fields are never scored.
"""

from __future__ import annotations

import argparse
import hashlib
import importlib
import json
import math
import os
import re
import struct
import subprocess
import sys
from pathlib import Path
from typing import Any, Mapping, Sequence

HERE = Path(__file__).resolve().parent
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))

import native_plan as np_  # noqa: E402
from native_plan import Job, OutputSpec, PlanError, Recipe  # noqa: E402

FAMILY = "regions"
ISSUES = (136, 138)
STATES = ("enabled", "disabled")
WORKERS = (1, 2, 4)
REGION_GATE = "sim.active_regions.enabled"
COMMANDS_SCHEMA = "luminumbra.regions_cell_commands.v1"
DELTA_SCHEMA = "luminumbra.regions_systems_delta.v1"
PROCESS_TIMEOUT = 600
CELL_TIMEOUT = 4 * PROCESS_TIMEOUT
CELL_TIMEOUT_SOURCE = "tools/perf/capture_active_regions.py invoke timeout=600 per process, 4 processes"
GTEST_TIMEOUT = 1500
GTEST_TIMEOUT_SOURCE = "CTest default test timeout 1500 s; these tests set no explicit TIMEOUT"
GOLDEN_TIMEOUT = 60
GOLDEN_TIMEOUT_SOURCE = "hashing one fixture file"

# Cell evidence compared across the three workers of one state.
WORKER_KEYS = ("start_world_hash", "end_world_hash", "engine_version", "schedule_digest",
               "moving_world_hash", "authority_digest", "effective_digest", "revision",
               "systems_baseline_sha256", "systems_modified_sha256", "preset", "seed", "ticks")
# Cell evidence compared between the two states.
STATE_KEYS = ("preset", "seed", "ticks", "systems_baseline_sha256", "effective_other_digest")

TEST_TARGETS = {
    "acceptance": ("common_tests", (
        "ActiveRegionAcceptance.DisabledInputsLeaveHashesAndSaveMembersUnchanged",
        "GameSessionHeadlessWorldTest.DisabledPlantRosterThenMultiRegionEditMatchesDevelHashAndExactSaveBytes",
        "Workers/ActiveRegionAcceptance.EnabledReplayMatchesAcrossWorkers/0",
        "Workers/ActiveRegionAcceptance.EnabledReplayMatchesAcrossWorkers/1",
        "Workers/ActiveRegionAcceptance.EnabledReplayMatchesAcrossWorkers/2")),
    "parity": ("world_open_refusal_test", (
        "ActiveRegions/SimBudgetWorldParity.Populated3600TicksPreserveWorldHashAndReplayWork/Disabled",
        "ActiveRegions/SimBudgetWorldParity.Populated3600TicksPreserveWorldHashAndReplayWork/Enabled")),
}

GOLDEN_PATHS = (
    "test/fixtures/active-regions/devel-off/r.0.0.lmr",
    "test/fixtures/active-regions/devel-off/world-manifest.json",
    "test/fixtures/active-regions/devel-off-plant-edit/hashes.json",
    "test/fixtures/active-regions/devel-off-plant-edit/plant-entities.json",
    "test/fixtures/active-regions/devel-off-plant-edit/r.0.0.lmr",
    "test/fixtures/active-regions/devel-off-plant-edit/world-manifest.json",
)


def _check_module() -> Any:
    directory = str(HERE.parent / "perf")
    if directory not in sys.path:
        sys.path.insert(0, directory)
    return importlib.import_module("check_active_regions")


def golden_pins(root: Path | str) -> list[dict]:
    """Pins for the reviewed goldens of a checkout. Used to prepare plan inputs only."""
    base = Path(root)
    pins = []
    for path in GOLDEN_PATHS:
        data = (base / path).read_bytes()
        pins.append({"path": path, "length": len(data), "sha256": hashlib.sha256(data).hexdigest()})
    return pins


# --------------------------------------------------------------------------
# Recording header (the existing identity API: the boot descriptor)
# --------------------------------------------------------------------------

# `ReplayStream.h` (`SupportedVersion`, `kLrec1PackagesVersion`) and `PackageIdentity.h`.
LREC_VERSIONS = range(3, 11)
LREC_PACKAGES_VERSION = 11
MAX_PACKAGES = 64
PACKAGE_ID = re.compile(r"[a-z0-9_.:-]{1,80}")
# Frozen prefix in AuthorityBootDescriptor.h, common to all descriptor versions.
BOOT_PREFIX = struct.Struct("<4sHIIII")
BOOT_IDENTITY_BYTES = 256
BOOT_GATE_COUNT = 25
BOOT_PARAM_COUNT = 46
BOOT_GATES = struct.Struct(f"<H{BOOT_GATE_COUNT}s")
BOOT_PARAMS = struct.Struct(f"<H{BOOT_PARAM_COUNT}d{3 * BOOT_PARAM_COUNT}f")
BOOT_SETTINGS = struct.Struct("<BiQIB5IQI4B")
BOOT_LIFETIMES = struct.Struct("<H4dB")
BOOT_LEGACY_MAX = (BOOT_PREFIX.size + BOOT_IDENTITY_BYTES + BOOT_GATES.size
                   + BOOT_PARAMS.size + BOOT_SETTINGS.size)

# BodyTickRecord.cpp appends a framed BodyHello, session epoch, roster and digest.
BODY_HELLO = struct.Struct("<BI5sHIBHII128x4HQBIB")
BODY_ROSTER = struct.Struct("<IB")
BODY_KEY = struct.Struct("<BQI")
BODY_SPAWN = struct.Struct("<IBQIB3iB")
BODY_OWNERS = 64
BODY_MAX = (BODY_HELLO.size + BODY_ROSTER.size + BODY_OWNERS * BODY_SPAWN.size
            + (BODY_OWNERS - 1) * BODY_KEY.size + 8)


def _fnv1a64(data: bytes) -> int:
    checksum = 14695981039346656037
    for byte in data:
        checksum = ((checksum ^ byte) * 1099511628211) & (2**64 - 1)
    return checksum


def _check_body_boot(data: bytes, revision: int, avatars: int) -> None:
    """Check the complete wire frame. Replay checks the compiled profile pins."""
    (kind, size, magic, wire, rules, resident, rate, position, angle, features, state,
     length, events, _, modules, policy, lead) = BODY_HELLO.unpack_from(data)
    if ((kind, size, magic, wire, rules) != (0x10, BODY_HELLO.size - 5, b"BODY1", 1, revision)
            or (resident, rate, position, angle) != (1, 30, 1000, 1000)
            or not all((features, state, length, events)) or modules > 1 or policy != 1
            or lead > 8):
        raise ValueError("bad body boot identity")
    epoch, count = BODY_ROSTER.unpack_from(data, BODY_HELLO.size)
    if not epoch or not count or count + avatars > BODY_OWNERS:
        raise ValueError("bad body boot roster")
    offset = BODY_HELLO.size + BODY_ROSTER.size
    parents = {}
    previous = 0
    for _ in range(count):
        source, kind, ident, generation, ai, x, y, z, parent = BODY_SPAWN.unpack_from(data, offset)
        offset += BODY_SPAWN.size
        key = kind, ident, generation
        if (source <= previous or kind not in (1, 2, 3) or key in parents
                or ai > 1 or (ai and kind != 2) or parent > 1
                or max(abs(x), abs(y), abs(z)) > 1 << 16):
            raise ValueError("bad body boot spawn")
        previous = source
        parents[key] = BODY_KEY.unpack_from(data, offset) if parent else None
        if parent:
            offset += BODY_KEY.size
    for key in parents:
        node = key
        for _ in range(count):
            if node not in parents:
                raise ValueError("missing body boot parent")
            node = parents[node]
            if node is None:
                break
        else:
            raise ValueError("cyclic body boot roster")
    if len(data) != offset + 8 or struct.unpack_from("<Q", data, offset)[0] != _fnv1a64(data[:offset]):
        raise ValueError("bad body boot length or digest")


def _parse_boot(data: bytes, identity: str, bodies: bool) -> dict:
    """All reads are confined to the declared descriptor, including variable-length bodies."""
    magic, version, revision, seed, conversion, length = BOOT_PREFIX.unpack_from(data)
    if magic != b"AUBD" or version not in (1, 2, 3) or not revision or conversion > 1:
        raise ValueError("bad boot descriptor")
    offset = BOOT_PREFIX.size + length
    if (not 1 <= length <= BOOT_IDENTITY_BYTES
            or data[BOOT_PREFIX.size:offset] != identity.encode("utf-8")):
        raise ValueError("bad boot descriptor identity")
    count, gates = BOOT_GATES.unpack_from(data, offset)
    if count != BOOT_GATE_COUNT or any(gate > 1 for gate in gates):
        raise ValueError("bad boot descriptor gates")
    offset += BOOT_GATES.size
    count, *values = BOOT_PARAMS.unpack_from(data, offset)
    if count != BOOT_PARAM_COUNT or not all(map(math.isfinite, values)):
        raise ValueError("bad boot descriptor parameters")
    offset += BOOT_PARAMS.size
    (hydrology, _, _, hold, shift, day, year, numerator, denominator, lunar, _, avatars,
     *flags) = BOOT_SETTINGS.unpack_from(data, offset)
    if (hydrology > 1 or any(flag > 1 for flag in flags) or not hold or not 1 <= shift <= 16
            or avatars > 1024 or not 1 <= day < 1 << 31 or not 1 <= year <= 366
            or not 1 <= numerator < denominator <= 65535 or math.gcd(numerator, denominator) != 1
            or not 1 <= lunar <= 366):
        raise ValueError("bad boot descriptor settings")
    offset += BOOT_SETTINGS.size
    has_bodies = version == 2
    if version == 3:
        count, *lifetimes, has_bodies = BOOT_LIFETIMES.unpack_from(data, offset)
        # The native reader compares the four default bit patterns, including signed zero.
        if (count != 4 or not all(map(math.isfinite, lifetimes)) or has_bodies > 1
                or struct.pack("<4d", *lifetimes) == struct.pack("<4d", 0, 0, 75, 0)):
            raise ValueError("bad boot descriptor lifetimes")
        offset += BOOT_LIFETIMES.size
    if bool(has_bodies) != bodies:
        raise ValueError("boot descriptor disagrees with recording version")
    if bodies:
        _check_body_boot(data[offset:], revision, avatars)
    elif offset != len(data):
        raise ValueError("trailing boot descriptor bytes")
    return {"version": version, "authority_rules_revision": revision,
            "resolved_world_seed": seed, "seed_conversion_version": conversion,
            "system_config_identity": identity}


def parse_lrec_header(raw: bytes) -> dict:
    """Parse the fixed header of an LREC1 recording, including the boot descriptor.

    Layout from `ReplayStream.cpp` (`AppendHeader`, `EncodeBootDescriptor`): little-endian,
    an optional package list and six u32-length-prefixed strings after the fixed fields, then
    a u32-length blob that starts with `AUBD`, a u16 version, and the u32 authority rules
    revision. A file version of 11 announces the package list, which starts with the version
    of the rest of the layout; `version` in the result is always that inner version.
    """
    if not raw.startswith(b"LREC1") or len(raw) < 42:
        raise ValueError("not an LREC1 recording")
    version = struct.unpack_from("<H", raw, 6)[0]
    if version >= 5 and raw[5] != 0:
        raise ValueError("nonzero recording reserved byte")
    position = 42

    def number(layout: str) -> int:
        nonlocal position
        size = struct.calcsize(layout)
        if position + size > len(raw):
            raise ValueError("truncated recording header")
        (value,) = struct.unpack_from(layout, raw, position)
        position += size
        return value

    def string() -> str:
        nonlocal position
        size = number("<I")
        if size > 1 << 20 or position + size > len(raw):
            raise ValueError("bad recording header string")
        text = raw[position:position + size].decode("utf-8")
        position += size
        return text

    packages: list[dict] = []
    if version == LREC_PACKAGES_VERSION:
        version = number("<H")
        count = number("<I")
        if not 1 <= count <= MAX_PACKAGES:
            raise ValueError("bad recording package count")
        for _ in range(count):
            packages.append({"id": string(), "digest": number("<Q")})
        if (any(not PACKAGE_ID.fullmatch(entry["id"]) or not entry["digest"] for entry in packages)
                or len({entry["id"] for entry in packages}) != count):
            raise ValueError("bad recording package list")
    if version not in LREC_VERSIONS:
        raise ValueError("unsupported recording version")

    header: dict[str, Any] = {"version": version, "packages": packages}
    for name in ("seed_string", "preset", "start_world_hash", "engine_version",
                 "system_config_identity", "preset_content_hash"):
        header[name] = string()
    if version in (7, 8):
        string()
    header["authority_boot"] = None
    if version in (5, 6, 9, 10):
        size = number("<I")
        bodies = version in (9, 10)
        limit = BOOT_LEGACY_MAX + (BOOT_LIFETIMES.size + BODY_MAX if bodies else 0)
        if size > limit or position + size > len(raw):
            raise ValueError("bad boot descriptor")
        try:
            boot = _parse_boot(raw[position:position + size], header["system_config_identity"], bodies)
        except struct.error as error:
            raise ValueError("truncated boot descriptor") from error
        if bodies and (struct.unpack_from("<H", raw, 8)[0] != 30
                       or struct.unpack_from("<Q", raw, 18)[0] != (1 << 32 | boot["resolved_world_seed"])):
            raise ValueError("bad body recording tick rate or seed")
        header["authority_boot"] = boot
    return header


def build_lrec(*, revision: int, preset: str, seed: str, engine_version: str, start_hash: str,
               identity: str, version: int = 5, packages: Sequence[tuple[str, int]] = (),
               lifetimes: Sequence[float] = (), body_boot: bytes = b"") -> bytes:
    """A header-only recording for fixtures: the same bytes layout the engine writes."""
    def text(value: str) -> bytes:
        data = value.encode("utf-8")
        return struct.pack("<I", len(data)) + data
    out = bytearray(b"LREC1\x00")
    out += struct.pack("<HHQQQII", LREC_PACKAGES_VERSION if packages else version,
                       30, 0, (1 << 32 | 1337) if body_boot else 1337, 0, 1, 1)
    if packages:
        out += struct.pack("<HI", version, len(packages))
        for name, digest in packages:
            out += text(name) + struct.pack("<Q", digest)
    for value in (seed, preset, start_hash, engine_version, identity, "c" * 16):
        out += text(value)
    if version not in (5, 6, 9, 10):
        return bytes(out)
    descriptor = 3 if lifetimes else 2 if body_boot else 1
    blob = (b"AUBD" + struct.pack("<HIII", descriptor, revision, 1337, 1) + text(identity)
            + BOOT_GATES.pack(BOOT_GATE_COUNT, bytes(BOOT_GATE_COUNT))
            + struct.pack("<H", BOOT_PARAM_COUNT) + bytes(BOOT_PARAM_COUNT * (8 + 3 * 4))
            + BOOT_SETTINGS.pack(1, 25, 2**64 - 1, 30, 1, 162000, 8, 2, 3, 8,
                                 256 << 20, 0, 0, 0, 0, 0))
    if lifetimes:
        blob += BOOT_LIFETIMES.pack(4, *lifetimes, bool(body_boot))
    blob += body_boot
    out += struct.pack("<I", len(blob)) + blob
    return bytes(out)


# --------------------------------------------------------------------------
# Wrapper: one cell (scrubbed environment, per-state systems config)
# --------------------------------------------------------------------------

def _leaves(value: Any, prefix: str = "") -> dict[str, Any]:
    if isinstance(value, dict):
        out: dict[str, Any] = {}
        for key, item in value.items():
            out.update(_leaves(item, f"{prefix}.{key}" if prefix else key))
        return out or {prefix: {}}
    return {prefix: value}


def systems_delta(baseline: bytes, modified: bytes, state: str, check: Any) -> dict:
    before = _leaves(check.parse(baseline))
    after = _leaves(check.parse(modified))
    delta = {path: [before.get(path), after.get(path)]
             for path in sorted(set(before) | set(after)) if before.get(path) != after.get(path)}
    return {"schema": DELTA_SCHEMA, "state": state,
            "baseline_sha256": hashlib.sha256(baseline).hexdigest(),
            "modified_sha256": hashlib.sha256(modified).hexdigest(), "delta": delta}


def disable_regions(baseline: bytes, check: Any) -> bytes:
    """Rewrite only `sim.active_regions.enabled`; keep a leading BOM if the baseline has one."""
    document = check.parse(baseline)
    if document["sim"]["active_regions"]["enabled"] is not True:
        raise ValueError("baseline systems config does not enable active regions")
    document["sim"]["active_regions"]["enabled"] = False
    text = json.dumps(document, indent=2, ensure_ascii=False) + "\n"
    return (b"\xef\xbb\xbf" if baseline.startswith(b"\xef\xbb\xbf") else b"") + text.encode("utf-8")


def _scrubbed_environment(server: Path) -> dict[str, str]:
    env = {key: value for key, value in os.environ.items()
           if not key.upper().startswith("LUMINUMBRA_")
           and (os.name == "nt" or (key not in ("LD_LIBRARY_PATH", "LD_PRELOAD", "LD_AUDIT")
                                    and not key.startswith("DYLD_")))}
    if sys.platform.startswith("linux"):
        env["LD_LIBRARY_PATH"] = str(server.parent)
    return env


def run_cell(args: argparse.Namespace) -> int:
    check = _check_module()
    out, work = Path(args.out), Path(args.work)
    server, runtime = Path(args.server), Path(args.runtime)
    config = {"preset": args.preset, "seed": args.seed, "ticks": args.ticks,
              "surface_radius": 1, "collision_radius": 1, "autosave_ticks": 30}
    check.configuration(config)
    baseline = (runtime / "data/common/systems.json").read_bytes()
    modified = baseline if args.state == "enabled" else disable_regions(baseline, check)
    systems_path = work / "systems.json"
    systems_path.write_bytes(modified)
    (out / "systems-delta.json").write_bytes(
        np_.canonical_bytes(systems_delta(baseline, modified, args.state, check)))
    argvs = check.commands(server.as_posix(), runtime.as_posix(), out.as_posix(), config)
    for argv in argvs.values():
        argv[argv.index("--systems-config") + 1] = systems_path.as_posix()
    base_env = _scrubbed_environment(server)
    overrides = {"LUMINUMBRA_JOB_WORKERS": str(args.workers), "LUMINUMBRA_JOB_THROTTLE": "0"}
    processes: dict[str, dict] = {}
    complete = True

    def invoke(name: str, argv: list[str], environment: Mapping[str, str], *, stdout_name: str) -> None:
        nonlocal complete
        env = dict(base_env, **environment)
        returncode: int | None
        timed_out = False
        with open(out / (name + ".log" if stdout_name == "log" else stdout_name), "xb") as log:
            try:
                returncode = subprocess.run(argv, cwd=out, env=env, stdout=log,
                                            stderr=subprocess.STDOUT if stdout_name == "log"
                                            else subprocess.DEVNULL,
                                            check=False, timeout=PROCESS_TIMEOUT).returncode
            except subprocess.TimeoutExpired:
                returncode, timed_out = 124, True
        complete = complete and returncode == 0
        processes[name] = {"command": argv, "returncode": returncode, "environment": dict(environment),
                           "log": name + ".log", "timed_out": timed_out}

    invoke("version", [server.as_posix(), "--version-json"], {}, stdout_name="version.json")
    for mode in ("record", "replay", "moving"):
        if not complete:
            break
        invoke(mode, argvs[mode], overrides, stdout_name="log")
    document = {"schema": COMMANDS_SCHEMA, "state": args.state, "workers": args.workers,
                "config": config, "server": server.as_posix(), "runtime": runtime.as_posix(),
                "out": out.as_posix(), "systems_config": systems_path.as_posix(),
                "processes": processes}
    (out / "commands.json").write_bytes(np_.canonical_bytes(document))
    return 0 if complete else 1


def run_golden(args: argparse.Namespace) -> int:
    data = Path(args.file).read_bytes()
    result = {"path": args.name, "length": len(data), "sha256": hashlib.sha256(data).hexdigest()}
    Path(args.out).write_bytes(np_.canonical_bytes(result))
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = parser.add_subparsers(dest="command", required=True)
    cell = sub.add_parser("cell")
    cell.add_argument("--state", choices=STATES, required=True)
    cell.add_argument("--workers", type=int, choices=WORKERS, required=True)
    for name in ("server", "runtime", "out", "work"):
        cell.add_argument("--" + name, required=True)
    cell.add_argument("--preset", required=True)
    cell.add_argument("--seed", required=True)
    cell.add_argument("--ticks", type=int, required=True)
    golden = sub.add_parser("golden")
    for name in ("file", "name", "out"):
        golden.add_argument("--" + name, required=True)
    args = parser.parse_args(argv)
    return run_cell(args) if args.command == "cell" else run_golden(args)


# --------------------------------------------------------------------------
# Shared helpers (kept local so each family module is self-contained)
# --------------------------------------------------------------------------

def _flag(name: str, ok: bool, source: str) -> dict:
    return np_.observation(name, 1 if ok else 0, "flag", kind="flag", rule="equals", limit=1,
                           limit_source=source)


def _verdict(document: Mapping[str, Any], checks: Mapping[str, tuple[str, Any]]) -> str:
    """Per-job state from planned limits: missing evidence is blocked, a miss is a fail."""
    by_name = {entry["name"]: entry for entry in document["observations"]}
    states = []
    for name, (operator, limit) in checks.items():
        entry = by_name.get(name)
        if entry is None or entry["status"] != "observed":
            states.append("blocked")
            continue
        value = entry["value"]
        if operator == "eq":
            good = value == limit
        elif operator == "le":
            good = value <= limit
        else:
            good = value >= limit
        states.append("pass" if good else "fail")
    return np_.combine_states(states)


def _gtest_job(lane: str, name: str, target: str, filter_text: str, expected: tuple[str, ...],
               min_tests: int, budget: int | None) -> Job:
    return Job(
        id=f"{lane}/{FAMILY}/gtest.{name}", family=FAMILY, issues=ISSUES, kind="native",
        role="gtest",
        argv=("{gtest_" + target + "}", "--gtest_filter=" + filter_text,
              "--gtest_output=json:{job_dir}/gtest.json"),
        outputs=(OutputSpec("gtest", "gtest.json"),),
        timeout_seconds=np_.resolve_timeout(GTEST_TIMEOUT, budget), timeout_source=GTEST_TIMEOUT_SOURCE,
        seed_note="fixed inside the named native tests",
        attributes={"unit": "gtest", "test_target": target, "ctest_names": list(expected),
                    "watch_files": ["gtest_" + target],
                    "gtest": {"expected": list(expected), "min_tests": min_tests}})


def _gtest_entries(job: Job, files: Mapping[str, bytes]) -> list[dict]:
    names = ("tests_run", "tests_failed", "tests_skipped", "expected_missing")
    raw = files.get("gtest.json")
    if raw is None:
        return [np_.missing_observation(name, "count", "gtest.json absent") for name in names]
    document = np_.loads_strict(raw)
    results = {}
    for suite in document["testsuites"]:
        for case in suite["testsuite"]:
            results[f"{suite['name']}.{case['name']}"] = case
    spec = job.attributes["gtest"]

    def skipped(case: Mapping[str, Any]) -> bool:
        return case.get("result") in ("SKIPPED", "SUPPRESSED") or case.get("status") == "NOTRUN"

    def failed(case: Mapping[str, Any]) -> bool:
        return bool(case.get("failures")) or (not skipped(case) and case.get("result") != "COMPLETED")

    ran = [name for name, case in results.items() if not skipped(case) and not failed(case)]
    missing = [name for name in spec["expected"] if name not in results]
    return [
        np_.observation("tests_run", len(ran), "tests", rule="at_least", limit=spec["min_tests"],
                        limit_source="plan"),
        np_.observation("tests_failed", sum(1 for case in results.values() if failed(case)), "tests",
                        rule="equals", limit=0, limit_source="plan"),
        np_.observation("tests_skipped", sum(1 for case in results.values() if skipped(case)), "tests",
                        rule="equals", limit=0, limit_source="plan"),
        np_.observation("expected_missing", len(missing), "tests", rule="equals", limit=0,
                        limit_source="plan"),
    ]


def _gtest_checks(job: Job) -> dict[str, tuple[str, Any]]:
    return {"tests_run": ("ge", job.attributes["gtest"]["min_tests"]), "tests_failed": ("eq", 0),
            "tests_skipped": ("eq", 0), "expected_missing": ("eq", 0)}


# --------------------------------------------------------------------------
# Plan
# --------------------------------------------------------------------------

def recipes(inputs: Mapping[str, Any]) -> list[Recipe]:
    config = inputs["families"][FAMILY]
    np_.expect_mapping(config, FAMILY, ("lane", "revisions", "goldens", "issues", "preset", "seed",
                                        "ticks"), ("lane", "revisions", "goldens"))
    lane = config["lane"]
    np_.validate_job_id(f"{lane}/x")
    revisions = config["revisions"]
    np_.expect_mapping(revisions, "revisions", STATES, STATES)
    for state in STATES:
        np_.expect_int(revisions[state], f"revision {state}", minimum=1)
    if revisions["enabled"] == revisions["disabled"]:
        raise PlanError("regions-revisions-equal", "the two states must differ in effective revision")
    goldens = config["goldens"]
    if not isinstance(goldens, list) or not goldens:
        raise PlanError("regions-goldens-required")
    issues = tuple(config.get("issues", ISSUES))
    preset, seed, ticks = config.get("preset", "default"), config.get("seed", "1337"), config.get("ticks", 90)
    _check_module().configuration({"preset": preset, "seed": seed, "ticks": ticks, "surface_radius": 1,
                                   "collision_radius": 1, "autosave_ticks": 30})
    budget = inputs.get("budgets", {}).get(FAMILY)
    jobs: list[Job] = []
    for state in STATES:
        for worker in WORKERS:
            jobs.append(Job(
                id=f"{lane}/{FAMILY}/{state}.w{worker}", family=FAMILY, issues=issues, kind="native",
                role="python",
                argv=("{executable}", "-B", "{regions_tool}", "cell", "--state", state,
                      "--workers", str(worker), "--server", "{regions_server}",
                      "--runtime", "{dir_runtime_root}", "--preset", preset, "--seed", seed,
                      "--ticks", str(ticks), "--out", "{job_dir}", "--work", "{work_dir}"),
                outputs=(OutputSpec("commands", "commands.json"), OutputSpec("record_log", "record.log"),
                         OutputSpec("replay_log", "replay.log"), OutputSpec("moving_log", "moving.log"),
                         OutputSpec("recording", "session.lrec"),
                         OutputSpec("schedule", "session.lrec.regions.json", state == "enabled"),
                         OutputSpec("replay", "replay.json"), OutputSpec("moving", "moving.json"),
                         OutputSpec("systems_delta", "systems-delta.json"),
                         OutputSpec("version", "version.json")),
                timeout_seconds=np_.resolve_timeout(CELL_TIMEOUT, budget),
                timeout_source=CELL_TIMEOUT_SOURCE,
                seed=int(seed) if seed.isdigit() else None,
                seed_note="" if seed.isdigit() else "string seed passed to the server unchanged",
                attributes={"unit": "cell", "state": state, "worker": worker, "ticks": ticks,
                            "preset": preset, "seed": seed,
                            "expected_revision": revisions[state],
                            "expected_binary_revision": revisions["enabled"],
                            "watch_files": ["regions_tool", "regions_server"]}))
    for index, entry in enumerate(sorted(goldens, key=lambda item: item["path"] if isinstance(item, dict) else "")):
        np_.expect_mapping(entry, "golden", ("length", "path", "sha256"), ("length", "path", "sha256"))
        path = np_.logical_path(entry["path"])
        if not np_.is_sha256(entry["sha256"]):
            raise PlanError("bad-expected-digest", path)
        np_.expect_int(entry["length"], "length", minimum=0)
        jobs.append(Job(
            id=f"{lane}/{FAMILY}/golden.{path.replace('/', '.')}", family=FAMILY, issues=issues,
            kind="native", role="python",
            argv=("{executable}", "-B", "{regions_tool}", "golden", "--file", "{golden_%d}" % index,
                  "--name", path, "--out", "{job_dir}/golden.json"),
            outputs=(OutputSpec("golden", "golden.json"),),
            timeout_seconds=np_.resolve_timeout(GOLDEN_TIMEOUT, budget), timeout_source=GOLDEN_TIMEOUT_SOURCE,
            seed_note="not applicable: a pinned file is hashed, no world is generated",
            attributes={"unit": "golden", "path": path, "expected_length": entry["length"],
                        "expected_sha256": entry["sha256"],
                        "watch_files": ["regions_tool", "golden_%d" % index]}))
    for name, (target, expected) in TEST_TARGETS.items():
        jobs.append(_gtest_job(lane, name, target, ":".join(expected), expected, len(expected), budget))
    return [Recipe(id=FAMILY, family=FAMILY, issues=issues, jobs=tuple(jobs),
                   description="active regions: off bytes, enabled worker oracle, native tests")]


# --------------------------------------------------------------------------
# Observation
# --------------------------------------------------------------------------

CELL_FLAGS = ("commands_ok", "threads_ok", "record_ok", "replay_ok", "moving_ok", "effective_gate_ok",
              "schedule_ok", "header_ok", "systems_delta_ok")
CELL_NEEDS = {
    "commands_ok": ("commands.json",),
    "threads_ok": ("record.log", "replay.log", "moving.log"),
    "record_ok": ("session.lrec", "record.log"),
    "replay_ok": ("replay.json", "record.log"),
    "moving_ok": ("moving.json",),
    "effective_gate_ok": ("moving.json",),
    "schedule_ok": ("record.log",),
    "header_ok": ("session.lrec",),
    "systems_delta_ok": ("systems-delta.json",),
    "authority_revision": ("session.lrec",),
    "binary_regional_revision": ("version.json",),
}


def _require(condition: Any, message: str) -> None:
    if not condition:
        raise ValueError(message)


def _text(files: Mapping[str, bytes], name: str) -> str:
    return files[name].decode("utf-8", errors="replace")


def _check_commands(job: Job, files: Mapping[str, bytes], ctx: dict, check: Any) -> None:
    attrs = job.attributes
    document = check.parse(files["commands.json"])
    _require(document.get("schema") == COMMANDS_SCHEMA and document.get("state") == attrs["state"]
             and document.get("workers") == attrs["worker"], "cell identity mismatch")
    config = ctx["config"]
    _require(document.get("config") == config, "cell configuration mismatch")
    expected = check.commands(document["server"], document["runtime"], document["out"], config)
    for argv in expected.values():
        argv[argv.index("--systems-config") + 1] = document["systems_config"]
    processes = document["processes"]
    for mode in ("record", "replay", "moving"):
        receipt = processes[mode]
        check.process(receipt, attrs["worker"])
        _require(receipt["command"] == expected[mode], "capture command mismatch")
        _require(receipt.get("log") == mode + ".log", "worker log binding mismatch")
    version = processes["version"]
    _require(version["returncode"] == 0 and version["command"] == [document["server"], "--version-json"]
             and version["environment"] == {}, "version probe mismatch")


def _check_threads(job: Job, files: Mapping[str, bytes], ctx: dict, check: Any) -> None:
    for name in ("record.log", "replay.log", "moving.log"):
        starts = re.findall(r"JobSystem started with ([0-9]+) threads", _text(files, name))
        _require(starts and all(int(count) == job.attributes["worker"] for count in starts),
                 "effective worker mismatch")


def _check_record(job: Job, files: Mapping[str, bytes], ctx: dict, check: Any) -> None:
    _require(files["session.lrec"].startswith(b"LREC1"), "missing replay stream")
    ends = re.findall(r"record: wrote .* \(([0-9]+) ticks, [0-9]+ input records, "
                      r"[0-9]+ checkpoints, end_hash=([0-9a-f]{16})\)", _text(files, "record.log"))
    _require(len(ends) == 1 and int(ends[0][0]) == job.attributes["ticks"], "incomplete recorder completion")
    ctx["record_end_hash"] = ends[0][1]


def _check_replay(job: Job, files: Mapping[str, bytes], ctx: dict, check: Any) -> None:
    ticks, config = job.attributes["ticks"], ctx["config"]
    ends = re.findall(r"record: wrote .* \(([0-9]+) ticks, [0-9]+ input records, "
                      r"[0-9]+ checkpoints, end_hash=([0-9a-f]{16})\)", _text(files, "record.log"))
    _require(len(ends) == 1, "incomplete recorder completion")
    replay = check.parse(files["replay.json"])
    _require(isinstance(replay, dict) and replay.get("schema") == "luminumbra.replay_roundtrip.v1"
             and replay.get("passed") is True and replay.get("diverged") is False
             and replay.get("start_world_hash_match") is True and replay.get("end_hash_match") is True
             and replay.get("engine_version") == replay.get("replayed_engine_version")
             and isinstance(replay.get("engine_version"), str) and replay["engine_version"]
             and replay.get("preset") == config["preset"] and replay.get("seed") == config["seed"]
             and all(type(replay.get(key)) is int and replay[key] == ticks
                     for key in ("tick_count", "ticks_replayed", "input_records"))
             and type(replay.get("checkpoints_verified")) is int
             and replay["checkpoints_verified"] == (ticks + 29) // 30
             and check.hex_string(replay.get("start_world_hash"), 16)
             and replay.get("end_world_hash") == ends[0][1], "invalid replay roundtrip")
    ctx.update(start_world_hash=replay["start_world_hash"], end_world_hash=replay["end_world_hash"],
               engine_version=replay["engine_version"])


def _moving(job: Job, files: Mapping[str, bytes], ctx: dict, check: Any) -> dict:
    if "moving" in ctx:
        return ctx["moving"]
    ticks, config = job.attributes["ticks"], ctx["config"]
    moving = check.parse(files["moving.json"])
    _require(isinstance(moving, dict) and moving.get("schema") == "luminumbra.server_tick.v1"
             and all(moving.get(key) is True for key in ("passed", "deterministic", "sub_hashes_match"))
             and check.hex_string(moving.get("world_hash"), 16)
             and moving.get("world_hash_replay") == moving["world_hash"]
             and isinstance(moving.get("effective_simulation"), dict) and moving["effective_simulation"]
             and all(type(value) is bool for value in moving["effective_simulation"].values())
             and moving.get("preset") == config["preset"] and moving.get("seed") == config["seed"]
             and type(moving.get("ticks_requested")) is int and moving["ticks_requested"] == ticks
             and type(moving.get("surface_radius")) is int and type(moving.get("collision_radius")) is int
             and moving["surface_radius"] == moving["collision_radius"] == 1, "invalid moving replay/identity")
    ctx["moving"] = moving
    return moving


def _check_moving(job: Job, files: Mapping[str, bytes], ctx: dict, check: Any) -> None:
    ticks = job.attributes["ticks"]
    moving = _moving(job, files, ctx, check)
    runs = moving.get("runs")
    _require(isinstance(runs, list) and len(runs) == 2, "incomplete moving runs")
    keys = {"terrain", "water", "entities", "wind", "weather", "aether", "aether_state", "scents",
            "ecology", "plants"}
    authority = None
    for run in runs:
        _require(isinstance(run, dict) and run.get("ok") is True and type(run.get("ticks_executed")) is int
                 and run["ticks_executed"] == ticks and run.get("world_hash") == moving["world_hash"],
                 "incomplete moving run")
        sub = run.get("sub_hashes")
        _require(isinstance(sub, dict) and keys <= sub.keys()
                 and all(check.authority_digest(key, sub[key]) for key in keys), "incomplete moving authority")
        current = {key: sub[key] for key in sorted(keys)}
        _require(authority is None or current == authority, "moving sub-hash mismatch")
        authority = current
    availability = moving.get("availability_trace")
    _require(isinstance(availability, list) and len(availability) == ticks
             and type(moving.get("availability_trace_match")) is bool, "missing moving availability observation")
    for tick, row in enumerate(availability, 1):
        _require(isinstance(row, dict) and type(row.get("tick")) is int and row["tick"] == tick
                 and check.hex_string(row.get("avail"), 16), "incomplete availability observation")
    ctx.update(moving_world_hash=moving["world_hash"], authority_digest=np_.canonical_digest(authority))


def _check_effective(job: Job, files: Mapping[str, bytes], ctx: dict, check: Any) -> None:
    effective = _moving(job, files, ctx, check)["effective_simulation"]
    state = job.attributes["state"]
    _require(effective.get("active_regions") is (state == "enabled"), "regional gate does not match the state")
    _require(all(effective.get(name) is True for name in ("finite_hydrology", "weather_rain")),
             "finite hydrology and weather rain must stay enabled")
    ctx.update(effective_digest=np_.canonical_digest(effective),
               effective_other_digest=np_.canonical_digest(
                   {key: value for key, value in effective.items() if key != "active_regions"}))


def _check_schedule(job: Job, files: Mapping[str, bytes], ctx: dict, check: Any) -> None:
    raw = files.get("session.lrec.regions.json")
    if raw is None:
        # An enabled run needs the schedule (reported as missing before this point). A
        # disabled run has none to compare, and one is never invented.
        ctx.update(schedule_digest="")
        return
    rows = check.schedule(check.parse(raw), job.attributes["ticks"])
    ctx.update(schedule_digest=np_.canonical_digest(rows))


def _check_header(job: Job, files: Mapping[str, bytes], ctx: dict, check: Any) -> None:
    header = parse_lrec_header(files["session.lrec"])
    config = ctx["config"]
    _require(header["preset"] == config["preset"] and header["seed_string"] == config["seed"]
             and header["authority_boot"] is not None, "recording header does not match the cell")
    ctx.update(header=header)
    if "engine_version" in ctx:
        _require(header["engine_version"] == ctx["engine_version"], "header engine version mismatch")


def _check_delta(job: Job, files: Mapping[str, bytes], ctx: dict, check: Any) -> None:
    document = check.parse(files["systems-delta.json"])
    state = job.attributes["state"]
    _require(isinstance(document, dict) and document.get("schema") == DELTA_SCHEMA
             and document.get("state") == state and check.hex_string(document.get("baseline_sha256"))
             and check.hex_string(document.get("modified_sha256")), "invalid systems delta")
    if state == "enabled":
        _require(document["delta"] == {} and document["baseline_sha256"] == document["modified_sha256"],
                 "enabled run must use the unmodified systems config")
    else:
        _require(document["delta"] == {REGION_GATE: [True, False]}
                 and document["baseline_sha256"] != document["modified_sha256"],
                 "disabled run must differ from the baseline in the regional gate only")
    ctx.update(systems_baseline_sha256=document["baseline_sha256"],
               systems_modified_sha256=document["modified_sha256"])


CELL_CHECKS = {"commands_ok": _check_commands, "threads_ok": _check_threads, "record_ok": _check_record,
               "replay_ok": _check_replay, "moving_ok": _check_moving, "effective_gate_ok": _check_effective,
               "schedule_ok": _check_schedule, "header_ok": _check_header, "systems_delta_ok": _check_delta}


def _observe_cell(job: Job, files: Mapping[str, bytes]) -> dict:
    check = _check_module()
    attrs = job.attributes
    ctx: dict[str, Any] = {"config": {"preset": attrs["preset"], "seed": attrs["seed"], "ticks": attrs["ticks"],
                                      "surface_radius": 1, "collision_radius": 1, "autosave_ticks": 30}}
    entries: list[dict] = []
    refusals: dict[str, str] = {}
    for name in CELL_FLAGS:
        absent = [need for need in CELL_NEEDS[name] if need not in files]
        if name == "schedule_ok" and attrs["state"] == "enabled" and "session.lrec.regions.json" not in files:
            absent = ["session.lrec.regions.json"]
        if absent:
            entries.append(np_.missing_observation(name, "flag", absent[0] + " absent"))
            continue
        try:
            CELL_CHECKS[name](job, files, ctx, check)
            entries.append(_flag(name, True, "check_active_regions.validate"))
        except (ValueError, KeyError, TypeError, IndexError, AttributeError) as error:
            refusals[name] = f"{type(error).__name__}: {error}"[:200]
            entries.append(_flag(name, False, "check_active_regions.validate"))
    if "session.lrec" in files:
        try:
            revision = parse_lrec_header(files["session.lrec"])["authority_boot"]["authority_rules_revision"]
            entries.append(np_.observation("authority_revision", revision, "revision", rule="equals",
                                           limit=attrs["expected_revision"], limit_source="plan input"))
            ctx["revision"] = revision
        except (ValueError, KeyError, TypeError) as error:
            refusals["authority_revision"] = f"{type(error).__name__}: {error}"[:200]
            entries.append(np_.observation("authority_revision", -1, "revision", rule="equals",
                                           limit=attrs["expected_revision"], limit_source="plan input"))
    else:
        entries.append(np_.missing_observation("authority_revision", "revision", "session.lrec absent"))
    if "version.json" in files:
        try:
            binary = check.parse(files["version.json"])["authority_rules_revision"]
            _require(type(binary) is int, "revision is not an integer")
        except (ValueError, KeyError, TypeError) as error:
            refusals["binary_regional_revision"] = f"{type(error).__name__}: {error}"[:200]
            binary = -1
        entries.append(np_.observation("binary_regional_revision", binary, "revision", rule="equals",
                                       limit=attrs["expected_binary_revision"], limit_source="plan input"))
    else:
        entries.append(np_.missing_observation("binary_regional_revision", "revision", "version.json absent"))
    evidence: dict[str, Any] = {"unit": "cell", "state": attrs["state"], "worker": attrs["worker"],
                                "refusals": refusals}
    for key in WORKER_KEYS + ("effective_other_digest",):
        if key in ctx:
            evidence[key] = ctx[key]
    evidence["preset"], evidence["seed"], evidence["ticks"] = attrs["preset"], attrs["seed"], attrs["ticks"]
    if "header" in ctx:
        evidence["system_config_identity"] = ctx["header"]["authority_boot"]["system_config_identity"]
    return np_.observations_document(job.id, entries, evidence)


def _observe_golden(job: Job, files: Mapping[str, bytes]) -> dict:
    raw = files.get("golden.json")
    if raw is None:
        return np_.observations_document(job.id, [
            np_.missing_observation("length", "bytes", "golden.json absent"),
            np_.missing_observation("sha256_match", "flag", "golden.json absent")])
    result = np_.loads_strict(raw)
    attrs = job.attributes
    same = result.get("path") == attrs["path"] and result.get("sha256") == attrs["expected_sha256"]
    return np_.observations_document(job.id, [
        np_.observation("length", result["length"], "bytes", rule="equals", limit=attrs["expected_length"],
                        limit_source="plan input"),
        _flag("sha256_match", same, "plan input")])


def observe(job: Job, files: Mapping[str, bytes]) -> dict:
    unit = job.attributes["unit"]
    if unit == "cell":
        return _observe_cell(job, files)
    if unit == "golden":
        return _observe_golden(job, files)
    return np_.observations_document(job.id, _gtest_entries(job, files))


# --------------------------------------------------------------------------
# Reduction
# --------------------------------------------------------------------------

def _local_state(job: Job, document: Mapping[str, Any]) -> str:
    unit = job.attributes["unit"]
    if unit == "golden":
        return _verdict(document, {"length": ("eq", job.attributes["expected_length"]),
                                   "sha256_match": ("eq", 1)})
    if unit == "gtest":
        return _verdict(document, _gtest_checks(job))
    checks: dict[str, tuple[str, Any]] = {name: ("eq", 1) for name in CELL_FLAGS}
    checks["authority_revision"] = ("eq", job.attributes["expected_revision"])
    checks["binary_regional_revision"] = ("eq", job.attributes["expected_binary_revision"])
    return _verdict(document, checks)


def reduce(plan: Any, observations: Mapping[str, dict]) -> dict:
    states: dict[str, str] = {}
    cells: dict[str, list[tuple[Job, Mapping[str, Any]]]] = {state: [] for state in STATES}
    for job in plan.jobs:
        if job.family != FAMILY:
            continue
        document = observations.get(job.id)
        if document is None:
            states[job.id] = "blocked"
            continue
        states[job.id] = _local_state(job, document)
        if job.attributes["unit"] == "cell" and states[job.id] == "pass":
            cells[job.attributes["state"]].append((job, document.get("evidence", {})))
    unobserved = [job for job in plan.jobs if job.family == FAMILY and job.attributes["unit"] == "cell"
                  and observations.get(job.id) is None]
    if unobserved:
        # The worker and state comparisons are only meaningful over every cell.
        for group in cells.values():
            for job, _ in group:
                states[job.id] = "blocked"
        return {"jobs": states}
    broken: set[str] = set()
    for state, group in cells.items():
        for key in WORKER_KEYS:
            if len({json.dumps(evidence.get(key), sort_keys=True) for _, evidence in group}) > 1:
                broken.update(job.id for job, _ in group)
    both = [evidence for state in STATES for _, evidence in cells[state][:1]]
    if len(both) == 2:
        if any(both[0].get(key) != both[1].get(key) for key in STATE_KEYS):
            broken.update(job.id for state in STATES for job, _ in cells[state])
        if both[0].get("revision") == both[1].get("revision"):
            broken.update(job.id for state in STATES for job, _ in cells[state])
    for job_id in broken:
        states[job_id] = "fail"
    return {"jobs": states}


# --------------------------------------------------------------------------
# Dry fixtures
# --------------------------------------------------------------------------

DRY_LANE = "dry-linux"
DRY_REVISIONS = {"enabled": 19, "disabled": 17}
DRY_TICKS = 90
DRY_SERVER = "/runs/server/luminumbra_server"
DRY_RUNTIME = "/runs/runtime"


def _hex16(*parts: Any) -> str:
    return hashlib.sha256("|".join(str(part) for part in parts).encode()).hexdigest()[:16]


def _systems_baseline() -> bytes:
    document = {"_comment": "shipping defaults",
                "sim": {name: {"enabled": True} for name in ("active_regions", "plant_growth", "erosion")}}
    return b"\xef\xbb\xbf" + (json.dumps(document, indent=2) + "\n").encode()


def _cell_files(state: str, worker: int, check: Any, *, ticks: int = DRY_TICKS) -> dict[str, bytes]:
    enabled = state == "enabled"
    revision = DRY_REVISIONS[state]
    out = f"/runs/{state}.w{worker}"
    config = {"preset": "default", "seed": "1337", "ticks": ticks, "surface_radius": 1,
              "collision_radius": 1, "autosave_ticks": 30}
    systems_path = f"/runs/{state}.w{worker}/work/systems.json"
    argvs = check.commands(DRY_SERVER, DRY_RUNTIME, out, config)
    for argv in argvs.values():
        argv[argv.index("--systems-config") + 1] = systems_path
    overrides = {"LUMINUMBRA_JOB_WORKERS": str(worker), "LUMINUMBRA_JOB_THROTTLE": "0"}
    processes = {"version": {"command": [DRY_SERVER, "--version-json"], "returncode": 0,
                             "environment": {}, "log": "version.log", "timed_out": False}}
    for mode in ("record", "replay", "moving"):
        processes[mode] = {"command": argvs[mode], "returncode": 0, "environment": overrides,
                           "log": mode + ".log", "timed_out": False}
    commands = {"schema": COMMANDS_SCHEMA, "state": state, "workers": worker, "config": config,
                "server": DRY_SERVER, "runtime": DRY_RUNTIME, "out": out, "systems_config": systems_path,
                "processes": processes}
    baseline = _systems_baseline()
    modified = baseline if enabled else disable_regions(baseline, check)
    start, end, world = _hex16(state, "start"), _hex16(state, "end"), _hex16(state, "world")
    sub = {key: _hex16(state, key) for key in ("terrain", "water", "entities", "wind", "weather", "aether",
                                               "ecology")}
    sub["water"] += "|waterSimCursor:v1:" + _hex16(state, "cursor")
    sub.update(aether_state="", scents="", plants="")
    effective = {"active_regions": enabled, "plant_growth": True, "erosion": True,
                 "finite_hydrology": True, "weather_rain": True}
    threads = f"JobSystem started with {worker} threads.\r\n"
    record_log = threads + (f"record: wrote stream ({ticks} ticks, {ticks} input records, "
                            f"{(ticks + 29) // 30} checkpoints, end_hash={end})\r\n")
    replay = {"schema": "luminumbra.replay_roundtrip.v1", "passed": True, "diverged": False,
              "engine_version": "0.3.4", "replayed_engine_version": "0.3.4",
              "start_world_hash_match": True, "end_hash_match": True, "preset": "default", "seed": "1337",
              "tick_count": ticks, "ticks_replayed": ticks, "input_records": ticks,
              "checkpoints_verified": (ticks + 29) // 30, "start_world_hash": start, "end_world_hash": end}
    run = {"ok": True, "ticks_executed": ticks, "world_hash": world, "sub_hashes": sub}
    moving = {"schema": "luminumbra.server_tick.v1", "passed": True, "deterministic": True,
              "sub_hashes_match": True, "world_hash": world, "world_hash_replay": world,
              "effective_simulation": effective, "preset": "default", "seed": "1337", "surface_radius": 1,
              "collision_radius": 1, "ticks_requested": ticks, "runs": [run, dict(run)],
              "availability_trace_match": False,
              "availability_trace": [{"tick": tick, "avail": _hex16("avail", worker, tick)}
                                     for tick in range(1, ticks + 1)]}
    version = {"version": "0.3.4", "numeric": "0.3.4", "prerelease": "", "git_sha": "a" * 40,
               "authority_rules_revision": DRY_REVISIONS["enabled"]}
    files = {
        "commands.json": np_.canonical_bytes(commands), "record.log": record_log.encode(),
        "replay.log": threads.encode(), "moving.log": threads.encode(),
        "session.lrec": build_lrec(revision=revision, preset="default", seed="1337", engine_version="0.3.4",
                                   start_hash=start, identity=_hex16(state, "identity")),
        "replay.json": np_.canonical_bytes(replay), "moving.json": np_.canonical_bytes(moving),
        "systems-delta.json": np_.canonical_bytes(systems_delta(baseline, modified, state, check)),
        "version.json": np_.canonical_bytes(version),
    }
    if enabled:
        rows = [{"tick": tick, "digest": _hex16("schedule", tick)} for tick in range(1, ticks + 1)]
        encoded = check.canonical({"schema": "luminumbra.region_schedule_trace.v1", "ticks": rows})
        checksum = _fnv1a64(encoded.encode())
        files["session.lrec.regions.json"] = np_.canonical_bytes(
            {"schema": "luminumbra.region_schedule_trace.v1", "checksum": f"{checksum:016x}", "ticks": rows})
    return files


def _gtest_json(names: tuple[str, ...], *, fail: str | None = None, skip: str | None = None,
                drop: str | None = None) -> bytes:
    suites: dict[str, list[dict]] = {}
    for full in names:
        if full == drop:
            continue
        suite, _, test = full.partition(".")
        case = {"name": test, "status": "RUN", "result": "COMPLETED", "time": "0s", "classname": suite}
        if full == fail:
            case["failures"] = [{"failure": "Expected equality", "type": ""}]
        if full == skip:
            case.update(status="RUN", result="SKIPPED")
        suites.setdefault(suite, []).append(case)
    return np_.canonical_bytes({"tests": len(names), "failures": 0, "disabled": 0, "errors": 0,
                                "testsuites": [{"name": name, "tests": len(cases), "testsuite": cases}
                                               for name, cases in sorted(suites.items())]})


def _golden_inputs() -> list[dict]:
    root = HERE.parents[1]
    try:
        return golden_pins(root)
    except OSError:
        return [{"path": path, "length": 8, "sha256": hashlib.sha256(path.encode()).hexdigest()}
                for path in GOLDEN_PATHS]


def dry_fixtures() -> dict:
    check = _check_module()
    goldens = _golden_inputs()
    inputs = {
        "lanes": {DRY_LANE: {"platform": "linux", "roles": {
            "python": {"requirement": "required"}, "gtest": {"requirement": "required"}}}},
        "families": {FAMILY: {"lane": DRY_LANE, "revisions": dict(DRY_REVISIONS), "goldens": goldens}},
    }
    files: dict[str, dict[str, bytes]] = {}
    for state in STATES:
        for worker in WORKERS:
            files[f"{DRY_LANE}/{FAMILY}/{state}.w{worker}"] = _cell_files(state, worker, check)
    for entry in goldens:
        files[f"{DRY_LANE}/{FAMILY}/golden.{entry['path'].replace('/', '.')}"] = {
            "golden.json": np_.canonical_bytes(entry)}
    for name, (_, expected) in TEST_TARGETS.items():
        files[f"{DRY_LANE}/{FAMILY}/gtest.{name}"] = {"gtest.json": _gtest_json(expected)}
    broken = _broken_cases(files, goldens)
    return {"inputs": inputs, "files": files, "broken": broken}


def _broken_cases(files: Mapping[str, Mapping[str, bytes]], goldens: list[dict]) -> list[dict]:
    check = _check_module()
    lane = f"{DRY_LANE}/{FAMILY}/"
    on, off = lane + "enabled.w2", lane + "disabled.w1"
    golden = lane + "golden." + goldens[0]["path"].replace("/", ".")
    parity = lane + "gtest.parity"
    good_on, good_off = dict(files[on]), dict(files[off])

    def edited(base: Mapping[str, bytes], name: str, change) -> dict[str, bytes]:
        document = check.parse(base[name])
        change(document)
        return dict(base, **{name: np_.canonical_bytes(document)})

    cases = []

    def add(name: str, job: str, data: Mapping[str, bytes]) -> None:
        cases.append({"name": name, "job": job, "files": dict(data)})

    # Off bytes: the golden digest no longer matches (the pinned off-state bytes changed).
    add("golden-bytes-changed", golden,
        {"golden.json": np_.canonical_bytes(dict(goldens[0], sha256="0" * 64))})
    add("golden-absent", golden, {})
    # Worker oracle: one worker disagrees with the others.
    add("worker-end-hash-differs", on, dict(
        edited(good_on, "replay.json", lambda d: d.update(end_world_hash="f" * 16)),
        **{"record.log": good_on["record.log"].replace(
            _end_hash(good_on), b"ffffffffffffffff")}))
    add("moving-authority-differs", on,
        edited(good_on, "moving.json", lambda d: d["runs"][1]["sub_hashes"].update(terrain="e" * 16)))
    add("schedule-checksum-wrong", on,
        edited(good_on, "session.lrec.regions.json", lambda d: d.update(checksum="0" * 16)))
    add("schedule-missing-for-enabled", on, {k: v for k, v in good_on.items() if k != "session.lrec.regions.json"})
    add("worker-count-mismatch", on, dict(good_on, **{"moving.log": b"JobSystem started with 3 threads.\r\n"}))
    add("record-incomplete", on, dict(good_on, **{"record.log": b"JobSystem started with 2 threads.\r\n"}))
    # Off state: the gate is not the only difference, or is not off at all.
    add("disabled-gate-still-on", off,
        edited(good_off, "moving.json", lambda d: d["effective_simulation"].update(active_regions=True)))
    add("disabled-systems-extra-change", off,
        edited(good_off, "systems-delta.json",
               lambda d: d["delta"].update({"sim.plant_growth.enabled": [True, False]})))
    add("enabled-systems-modified", on,
        edited(good_on, "systems-delta.json", lambda d: d.update(modified_sha256="1" * 64)))
    # Revision: read through the identity API, never assumed.
    add("revision-stale", on, dict(good_on, **{"session.lrec": build_lrec(
        revision=DRY_REVISIONS["disabled"], preset="default", seed="1337", engine_version="0.3.4",
        start_hash=check.parse(good_on["replay.json"])["start_world_hash"], identity="x")}))
    add("binary-revision-stale", on,
        edited(good_on, "version.json", lambda d: d.update(authority_rules_revision=18)))
    add("version-probe-absent", on, {k: v for k, v in good_on.items() if k != "version.json"})
    # Native tests.
    add("parity-test-failed", parity, {"gtest.json": _gtest_json(
        TEST_TARGETS["parity"][1], fail=TEST_TARGETS["parity"][1][0])})
    add("parity-test-not-run", parity, {"gtest.json": _gtest_json(
        TEST_TARGETS["parity"][1], drop=TEST_TARGETS["parity"][1][1])})
    add("parity-test-skipped", parity, {"gtest.json": _gtest_json(
        TEST_TARGETS["parity"][1], skip=TEST_TARGETS["parity"][1][1])})
    return cases


def _end_hash(files: Mapping[str, bytes]) -> bytes:
    match = re.search(rb"end_hash=([0-9a-f]{16})", files["record.log"])
    return match.group(1)  # type: ignore[union-attr]


if __name__ == "__main__":
    raise SystemExit(main())
