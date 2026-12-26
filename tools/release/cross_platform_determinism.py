#!/usr/bin/env python3
"""Capture Release server evidence or compare four bundles for one qualified commit."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(HERE))
import validate_release_gates as gates

CONTRACT = HERE / "v1_determinism.json"
SCENARIOS = ("historical", "shipping")
HASH_FIELDS = ("start_world_hash", "end_world_hash", "world_hash", "world_hash_replay")
LANE_FIELDS = {"schema", "toolchain", "commit", "binary_sha256", "hash_revision", *SCENARIOS}
DIGEST_FIELDS = ("replay_sha256", "smoke_authority_sha256")
RESULT_FIELDS = {"authority_rules_revision", "checkpoints_verified", *DIGEST_FIELDS, *HASH_FIELDS}
SMOKE_HASHES = {"terrain", "water", "entities", "wind", "weather", "aether", "aether_state",
                "scents", "ecology", "plants", "components", "containers", "destruction",
                "trace_fields"}


def load_contract() -> dict:
    pins = gates.read_json(str(CONTRACT), gates.RECORD_LIMIT)
    # Refuse even unanimous evidence for a weakened or accidentally edited release contract.
    required = {
        "schema": "luminumbra.cross_platform_determinism.v1",
        "toolchains": ["linux-gcc", "linux-clang", "windows-msvc", "windows-ucrt64"],
        "hash_revision": 1,
        "world_hash_schema": "luminumbra.persistence.world_hash.v1",
        "world_hash_algorithm": "fnv1a_64_stable_json",
        "lrec1_boot_version": 5,
        "ticks": 90,
        "checkpoints": 3,
    }
    check_fields(pins, required, "contract")
    check_fields(pins.get("historical"), {
        "authority_rules_revision": 22, "release_world_hash": "a8b294d5135ce3f4",
        "seed": "424242", "surface_radius": 4, "collision_radius": 2,
        "systems": "test/fixtures/historical-defaults-off.json",
        "preset": "worlds/atlas/presets-rev6/default.json",
    }, "historical")
    check_fields(pins.get("shipping"), {
        "authority_rules_revision": 27, "seed": "1337", "surface_radius": 1, "collision_radius": 1,
        "systems": "data/common/systems.json", "preset": "worlds/atlas/presets/default.json",
    }, "shipping")
    return pins


def check_fields(value, expected: dict, label: str) -> None:
    gates.require(type(value) is dict, f"{label}: expected an object")
    for key, pin in expected.items():
        actual = value.get(key)
        gates.require(type(actual) is type(pin) and actual == pin,
                      f"{label}.{key}: expected {pin!r}, got {actual!r}")


def check_hash(value, width: int, label: str) -> None:
    gates.require(type(value) is str and re.fullmatch(rf"[0-9a-f]{{{width}}}", value) is not None,
                  f"{label}: expected {width} lowercase hex digits")


def validate_lane(bundle: object, commit: str, pins: dict) -> str:
    gates.require(type(bundle) is dict and set(bundle) == LANE_FIELDS, "invalid bundle fields")
    lane = bundle["toolchain"]
    gates.require(lane in pins["toolchains"], f"unknown toolchain: {lane!r}")
    check_fields(bundle, {"schema": pins["schema"], "commit": commit,
                          "hash_revision": pins["hash_revision"]}, lane)
    check_hash(bundle["binary_sha256"], 64, f"{lane}.binary_sha256")
    for name in SCENARIOS:
        result = bundle[name]
        label = f"{lane}.{name}"
        fields = RESULT_FIELDS | {"schedule_sha256"} if name == "shipping" else RESULT_FIELDS
        gates.require(type(result) is dict and set(result) == fields,
                      f"{label}: invalid result fields")
        check_fields(result, {
            "authority_rules_revision": pins[name]["authority_rules_revision"],
            "checkpoints_verified": pins["checkpoints"],
            "world_hash_replay": result["world_hash"],
        }, label)
        for field in HASH_FIELDS:
            check_hash(result[field], 16, f"{label}.{field}")
        for field in DIGEST_FIELDS:
            check_hash(result[field], 64, f"{label}.{field}")
        if name == "historical":
            golden = pins[name]["release_world_hash"]
            check_fields(result, {"world_hash": golden, "end_world_hash": golden}, label)
        else:
            check_hash(result["schedule_sha256"], 64, f"{label}.schedule_sha256")
    return lane


def validate_bundles(bundles: object, commit: str) -> list[dict]:
    """Return the full evidence in contract order, independent of input order."""
    pins = load_contract()
    check_hash(commit, 40, "candidate commit")
    gates.require(type(bundles) is list, "cross-platform determinism requires evidence bundles")
    lanes = {}
    binaries = set()
    for bundle in bundles:
        lane = validate_lane(bundle, commit, pins)
        gates.require(lane not in lanes, f"duplicate toolchain: {lane}")
        gates.require(bundle["binary_sha256"] not in binaries, f"{lane}: reused server binary")
        binaries.add(bundle["binary_sha256"])
        lanes[lane] = bundle
    missing = [lane for lane in pins["toolchains"] if lane not in lanes]
    gates.require(not missing, f"missing toolchains: {', '.join(missing)}")
    ordered = [lanes[lane] for lane in pins["toolchains"]]
    for bundle in ordered[1:]:
        for name in SCENARIOS:
            check_fields(bundle[name], ordered[0][name], f"{bundle['toolchain']}.{name}")
    return ordered


def smoke_authority(run: dict, name: str) -> dict:
    # Match the native verdict. Render mesh order depends on worker scheduling.
    hashes = run.get("sub_hashes")
    required = SMOKE_HASHES
    if name == "shipping":
        required = required | {"regions", "creatures", "items", "pages"}
    gates.require(type(hashes) is dict and required <= hashes.keys(),
                  f"{name}: missing simulation sub-hashes")
    authority = {key: value for key, value in hashes.items() if key != "mesh"}
    gates.require(all(type(value) is str for value in authority.values()),
                  f"{name}: invalid simulation sub-hashes")
    check_hash(authority["terrain"], 16, f"{name}.terrain")
    return authority


def summarize(recording: Path, replay: dict, smoke: dict, pins: dict, name: str, version: str) -> dict:
    # Reuse the qualification reader for the effective revision, including regions-off boots.
    directory = str(ROOT / "tools/qualify")
    if directory not in sys.path:
        sys.path.insert(0, directory)
    from native_regions import parse_lrec_header

    scenario = pins[name]
    ticks = pins["ticks"]
    raw = recording.read_bytes()
    header = parse_lrec_header(raw)
    # LREC1 fixed fields preceding the length-prefixed header strings.
    rate, count, surface, collision = struct.unpack_from("<HQ16xII", raw, 8)
    gates.require((rate, count, surface, collision) ==
                  (30, ticks, scenario["surface_radius"], scenario["collision_radius"]),
                  f"{name}: recording workload mismatch")
    check_fields(header, {"version": pins["lrec1_boot_version"], "preset": "default",
                          "seed_string": scenario["seed"], "engine_version": version}, name)
    boot = header["authority_boot"]
    check_fields(boot, {"authority_rules_revision": scenario["authority_rules_revision"],
                        "system_config_identity": header["system_config_identity"]}, name)
    check_fields(replay, {
        "schema": "luminumbra.replay_roundtrip.v1", "passed": True, "diverged": False,
        "engine_version": version, "replayed_engine_version": version,
        "preset": "default", "seed": scenario["seed"], "tick_count": ticks,
        "ticks_replayed": ticks, "input_records": ticks, "checkpoints_verified": pins["checkpoints"],
        "start_world_hash": header["start_world_hash"], "start_world_hash_match": True,
        "end_hash_match": True,
    }, f"{name}.replay")
    check_fields(smoke, {
        "schema": "luminumbra.server_tick.v1", "passed": True, "deterministic": True,
        "sub_hashes_match": True, "preset": "default", "seed": scenario["seed"],
        "ticks_requested": ticks, "surface_radius": scenario["surface_radius"],
        "collision_radius": scenario["collision_radius"],
    }, f"{name}.smoke")
    check_fields(smoke.get("effective_simulation"), {"active_regions": name == "shipping"}, name)
    runs = smoke.get("runs")
    gates.require(type(runs) is list and len(runs) == 2, f"{name}: incomplete smoke")
    for run in runs:
        check_fields(run, {"ok": True, "ticks_executed": ticks,
                           "world_hash": smoke.get("world_hash")}, name)
    authority = smoke_authority(runs[0], name)
    gates.require(authority == smoke_authority(runs[1], name), f"{name}: smoke sub-hash mismatch")
    encoded = json.dumps(authority, sort_keys=True, separators=(",", ":")).encode("utf-8")
    result = {
        "authority_rules_revision": boot["authority_rules_revision"],
        "start_world_hash": replay["start_world_hash"],
        "end_world_hash": replay.get("end_world_hash"),
        "checkpoints_verified": replay["checkpoints_verified"],
        # Includes every verified checkpoint and its terrain, water and entity hashes.
        "replay_sha256": hashlib.sha256(raw).hexdigest(),
        "smoke_authority_sha256": hashlib.sha256(encoded).hexdigest(),
        "world_hash": smoke.get("world_hash"),
        "world_hash_replay": smoke.get("world_hash_replay"),
    }
    if name == "shipping":
        # Active-region playback checks each tick against a companion to the LREC1 file.
        sys.path.insert(0, str(ROOT / "tools/perf"))
        from check_active_regions import canonical, schedule

        trace = gates.read_json(str(recording) + ".regions.json", gates.CHECKS_LIMIT)
        rows = schedule(trace, ticks)
        result["schedule_sha256"] = hashlib.sha256(canonical(rows).encode("ascii")).hexdigest()
    return result


def checkout_hash_revision(pins: dict) -> int:
    source = ROOT / "src/luminumbra_common/persistence/WorldPersistenceRoundtrip.cpp"
    text = source.read_text(encoding="utf-8")
    for key, field in (("kWorldHashSchema", "world_hash_schema"),
                       ("kWorldHashAlgorithm", "world_hash_algorithm")):
        declarations = re.findall(rf'\b{key}\s*=\s*"([^"]+)";', text)
        gates.require(declarations == [pins[field]], f"checkout differs from {field} pin")
    return int(pins["world_hash_schema"].rsplit(".v", 1)[1])


def capture(server: Path, lane: str, commit: str) -> dict:
    pins = load_contract()
    check_hash(commit, 40, "candidate commit")
    gates.require(lane in pins["toolchains"], f"unknown toolchain: {lane}")
    head = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=ROOT, timeout=30)
    gates.require(head.strip() == commit.encode("ascii"), "checkout differs from candidate commit")
    revision = checkout_hash_revision(pins)
    server = server.resolve(strict=True)
    identity = subprocess.check_output([str(server), "--version-json"], timeout=30)
    binary = gates.parse_json(identity, gates.RECORD_LIMIT)
    check_fields(binary, {"git_sha": commit[:12],
                          "authority_rules_revision": pins["shipping"]["authority_rules_revision"]},
                 "server")
    version = binary.get("version")
    gates.require(type(version) is str and bool(version), "missing server version")
    digest = hashlib.sha256()
    with server.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    bundle = {"schema": pins["schema"], "toolchain": lane, "commit": commit,
              "binary_sha256": digest.hexdigest(), "hash_revision": revision}
    env = dict(os.environ, LUMINUMBRA_JOB_WORKERS="1", LUMINUMBRA_JOB_THROTTLE="0")
    for name in SCENARIOS:
        scenario = pins[name]
        common = [str(server), "--root", str(ROOT), "--no-audio",
                  "--systems-config", str(ROOT / scenario["systems"]),
                  "--preset-json", str(ROOT / scenario["preset"])]
        workload = ["--preset", "default", "--seed", scenario["seed"],
                    "--ticks", str(pins["ticks"]), "--radius", str(scenario["surface_radius"]),
                    "--collision-radius", str(scenario["collision_radius"]), "--autosave-ticks", "30"]
        with tempfile.TemporaryDirectory() as directory:
            base = Path(directory)
            recording = str(base / "session.lrec")
            replay = str(base / "replay.json")
            smoke = str(base / "smoke.json")
            mode = "--smoke-moving" if name == "shipping" else "--smoke"
            for arguments in (workload + ["--record", recording],
                              ["--replay", recording, "--artifact", replay],
                              workload + [mode, "--artifact", smoke]):
                subprocess.run(common + arguments, cwd=ROOT, env=env, check=True, timeout=600)
            bundle[name] = summarize(Path(recording),
                                     gates.read_json(replay, gates.CHECKS_LIMIT),
                                     gates.read_json(smoke, gates.CHECKS_LIMIT), pins, name, version)
    validate_lane(bundle, commit, pins)
    return bundle


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    producer = commands.add_parser("capture")
    producer.add_argument("--server", required=True, type=Path)
    producer.add_argument("--toolchain", required=True)
    producer.add_argument("--commit", default=os.environ.get("GITHUB_SHA"),
                          help="qualified checkout SHA (defaults to GITHUB_SHA in Actions)")
    producer.add_argument("--output", required=True, type=Path)
    compare = commands.add_parser("compare")
    compare.add_argument("--commit", required=True)
    compare.add_argument("files", nargs="+")
    args = parser.parse_args(argv)
    try:
        if args.command == "capture":
            result = capture(args.server, args.toolchain, args.commit)
            args.output.write_text(json.dumps(result, sort_keys=True) + "\n", encoding="utf-8")
        else:
            bundles = [gates.read_json(path, gates.RECORD_LIMIT) for path in args.files]
            evidence = validate_bundles(bundles, args.commit)
            print(json.dumps({"id": gates.DETERMINISM_GATE, "status": "passed",
                              "evidence": evidence}, sort_keys=True))
    except (OSError, ValueError, struct.error, subprocess.SubprocessError) as error:
        print(f"cross-platform determinism: FAIL: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
