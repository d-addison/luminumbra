#!/usr/bin/env python3
"""Capture repeatable populated simulation measurements without enforcing budgets."""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import re
import os
from pathlib import Path
import subprocess
from typing import Any

from capture_identity import source_dirty
from fixture_hash import fixture_hash
from fixture_paths import open_regular, read_text, resolve_reference
from resolved_fixture import PRESETS, resolved_fixture_hash as capture_fixture_hash


STAGES = (
    "server_physics", "animation", "instinct", "perception", "scent", "locomotion",
    "creatures", "wind", "weather", "wind_weather", "aether", "energy", "irrigation", "soil", "plants",
    "pollination", "disease", "crops", "fire", "grazing", "lifespan", "alarm", "decay",
    "circadian", "territory", "packs", "migration", "events", "server_streaming",
    "server_water",
)
REGION_STAGES = ("region_schedule", "field_pages", "regional_water")
WORK_ITEMS = (
    "water_cells", "streaming_generation", "streaming_meshing", "physics_bodies",
    "physics_characters", "active_region_records", "active_region_due", "snapshot_copies",
    "activation_queries",
)


def integer(value: Any) -> bool:
    return type(value) is int and 0 <= value < 2**64


def validate_region_stages(block: Any, ticks: int) -> None:
    """Validate the additive region phases. Phases that had nothing to do may skip ticks."""
    if not isinstance(block, dict) or block.get("schema") != "luminumbra.sim_region_stages.v1":
        raise ValueError("missing or unsupported region_stages schema")
    stages = block.get("stages")
    if (not isinstance(stages, list) or any(not isinstance(s, dict) for s in stages)
            or [s.get("name") for s in stages] != list(REGION_STAGES)):
        raise ValueError("missing, duplicate, reordered or unsupported region stage")
    for stage in stages:
        trace = stage.get("work_trace")
        if (not isinstance(trace, list) or len(trace) > ticks
                or not integer(stage.get("samples")) or stage["samples"] != len(trace)):
            raise ValueError(f"invalid region stage trace: {stage['name']}")
        previous = 0
        for sample in trace:
            if (not isinstance(sample, dict) or not integer(sample.get("tick"))
                    or not previous < sample["tick"] <= ticks or not integer(sample.get("work"))):
                raise ValueError(f"invalid region stage sample: {stage['name']}")
            previous = sample["tick"]
        if (not integer(stage.get("work_total"))
                or stage["work_total"] != sum(s["work"] for s in trace)):
            raise ValueError(f"invalid region stage total: {stage['name']}")
        duration = stage.get("duration_ms")
        if not trace:
            if duration is not None:
                raise ValueError(f"unexpected region stage duration: {stage['name']}")
            continue
        if not isinstance(duration, dict):
            raise ValueError(f"missing region stage duration: {stage['name']}")
        values = [duration.get(key) for key in ("p50", "p95", "p99", "maximum")]
        if (any(type(v) not in (int, float) or not math.isfinite(v) or v < 0 for v in values)
                or values != sorted(values)):
            raise ValueError(f"invalid region stage duration: {stage['name']}")


def validate_work_items(work: Any, ticks: int) -> None:
    """Validate the additive diagnostic extension without accepting partial coverage."""
    if not isinstance(work, dict) or work.get("schema") != "luminumbra.sim_work.v1":
        raise ValueError("missing or unsupported work_items schema")
    counters = work.get("counters")
    if (not isinstance(counters, list) or len(counters) != len(WORK_ITEMS)
            or any(not isinstance(c, dict) for c in counters)
            or [c.get("name") for c in counters] != list(WORK_ITEMS)):
        raise ValueError("missing, duplicate, reordered or unsupported work_items counter")
    # Nine traces, each bounded by the requested capture tick count. Never
    # materialize a tick range or copy the traces during validation.
    for counter in counters:
        trace = counter.get("work_trace")
        if not isinstance(trace, list) or len(trace) != ticks:
            raise ValueError(f"incomplete work_items trace: {counter['name']}")
        for tick, sample in enumerate(trace, start=1):
            if (not isinstance(sample, dict) or not integer(sample.get("tick"))
                    or sample["tick"] != tick or not integer(sample.get("work"))):
                raise ValueError(f"invalid work_items sample: {counter['name']}")


def shipping_simulation_gates() -> tuple[str, ...]:
    """Use the engine's and the game's shipping documents, ignoring comment entries."""
    common = Path(__file__).resolve().parents[2] / "data/common"
    path = resolve_reference(common, "systems.json")
    systems = json.loads(read_text(path.parent, path, encoding="utf-8-sig"))
    path = resolve_reference(common, "game/systems.json")
    game = json.loads(read_text(path.parent, path, encoding="utf-8-sig"))
    # The game's file only tunes: a gate it names is on unless the engine's file turns it off.
    return tuple(sorted({name for name, gate in systems["sim"].items()
                         if isinstance(gate, dict) and "enabled" in gate} |
                        {name for name, gate in game["sim"].items() if isinstance(gate, dict)}))


def validate_smoke_identity(data: dict[str, Any], preset: str, seed: str, ticks: int) -> None:
    """Validate the shared telemetry-on/off smoke identity and shipping gates."""
    for field in ("world_hash", "world_hash_replay"):
        value = data.get(field)
        if not isinstance(value, str) or re.fullmatch(r"[0-9a-f]{16}", value) is None:
            raise ValueError(f"invalid checksum: {field}")
    if (data.get("schema") != "luminumbra.server_tick.v1"
            or data.get("preset") != preset or data.get("seed") != seed
            or not integer(data.get("ticks_requested")) or data["ticks_requested"] != ticks
            or data.get("passed") is not True
            or data.get("world_hash") != data.get("world_hash_replay")):
        raise ValueError("smoke identity, tick count or replay verdict mismatch")
    effective = data.get("effective_simulation")
    required = shipping_simulation_gates() + ("finite_hydrology", "weather_rain")
    if not isinstance(effective, dict) or any(effective.get(key) is not True for key in required):
        raise ValueError("capture did not activate the shipping simulation defaults")


def validate_artifact(data: dict[str, Any], preset: str, seed: str, ticks: int) -> None:
    """Ignore unknown object keys; refuse incomplete, corrupt or future evidence."""
    validate_smoke_identity(data, preset, seed, ticks)
    budget = data.get("sim_budget")
    if not isinstance(budget, dict) or budget.get("schema") != "luminumbra.sim_budget.v2":
        raise ValueError("missing or unsupported sim_budget schema")
    if budget.get("work_replay_match") is not True:
        raise ValueError("simulation work counts did not reproduce")
    # Historical v2 captures predate this optional extension. Present but invalid
    # data is always refused, including null; absence alone remains compatible.
    if "work_items" in budget:
        validate_work_items(budget["work_items"], ticks)
    if "region_stages" in budget:
        validate_region_stages(budget["region_stages"], ticks)
    stages = budget.get("stages")
    if (not isinstance(stages, list) or any(not isinstance(s, dict) for s in stages)
            or [s.get("name") for s in stages] != list(STAGES)):
        raise ValueError("missing, duplicate, reordered or unsupported simulation stage")
    by_name = {stage["name"]: stage for stage in stages}
    combined = by_name["wind_weather"].get("samples") == ticks
    unexecuted = {"wind", "weather"} if combined else {"wind_weather"}
    for stage in stages:
        if stage["name"] in unexecuted:
            if (type(stage.get("samples")) is not int or stage["samples"] != 0
                    or type(stage.get("work_total")) is not int or stage["work_total"] != 0
                    or stage.get("work_trace") != [] or "duration_ms" not in stage
                    or stage["duration_ms"] is not None):
                raise ValueError(f"unexpected wind/weather path coverage: {stage['name']}")
            continue
        if not integer(stage.get("samples")) or stage["samples"] != ticks:
            raise ValueError(f"incomplete timer coverage: {stage['name']}")
        trace = stage.get("work_trace")
        if not isinstance(trace, list) or len(trace) != ticks:
            raise ValueError(f"incomplete work trace: {stage['name']}")
        for tick, sample in enumerate(trace, start=1):
            if (not isinstance(sample, dict) or not integer(sample.get("tick")) or sample["tick"] != tick
                    or not integer(sample.get("work"))):
                raise ValueError(f"invalid work sample: {stage['name']}")
        if (not integer(stage.get("work_total"))
                or stage["work_total"] != sum(s["work"] for s in trace)):
            raise ValueError(f"invalid work total: {stage['name']}")
        duration = stage.get("duration_ms")
        if not isinstance(duration, dict):
            raise ValueError(f"missing duration distribution: {stage['name']}")
        values = [duration.get(key) for key in ("p50", "p95", "p99", "maximum")]
        if (any(type(v) not in (int, float) or not math.isfinite(v) or v < 0 for v in values)
                or values != sorted(values)):
            raise ValueError(f"invalid duration distribution: {stage['name']}")
    # The capture command promises populated simulation, not just a successful empty tick.
    totals = {stage["name"]: stage["work_total"] for stage in stages}
    required_work = ("creatures", "plants", "scent") + (
        ("wind_weather",) if combined else ("wind", "weather"))
    if any(totals[name] == 0 for name in required_work):
        raise ValueError("capture did not exercise the populated simulation")


def validate_neutrality(traced: dict[str, Any], disabled: dict[str, Any],
                        preset: str, seed: str, ticks: int) -> None:
    """Compare an already validated trace with its ordinary smoke counterpart."""
    validate_smoke_identity(disabled, preset, seed, ticks)
    if "sim_budget" in disabled:
        raise ValueError("telemetry-disabled artifact contains sim_budget")
    if any(disabled[field] != traced["world_hash"]
           for field in ("world_hash", "world_hash_replay")):
        raise ValueError("telemetry neutrality world hash mismatch")
    if (disabled["effective_simulation"] != traced["effective_simulation"]
            or any(type(value) is not bool for data in (traced, disabled)
                   for value in data["effective_simulation"].values())):
        raise ValueError("telemetry neutrality effective gates mismatch")
    # Exactly two smoke runs, each bounded by the requested tick count.
    for data in (traced, disabled):
        runs = data.get("runs")
        if (not isinstance(runs, list) or len(runs) != 2
                or any(not isinstance(run, dict)
                       or not integer(run.get("ticks_executed"))
                       or run["ticks_executed"] != ticks for run in runs)):
            raise ValueError("telemetry neutrality requires two complete smoke runs")


def command(binary: Path, root: Path, artifact: Path, preset: str,
            seed: str, ticks: int, radius: int, collision_radius: int) -> list[str]:
    return [str(binary), "--root", str(root), "--smoke", "--no-audio", "--sim-budget",
            "--ecology-roster", "--planted-roster", "--preset", preset, "--seed", seed,
            "--ticks", str(ticks), "--autosave-ticks", "30", "--radius", str(radius),
            "--collision-radius",
            str(collision_radius), "--artifact", str(artifact)]


def positive_int(value: str) -> int:
    parsed = int(value)
    if parsed <= 0:
        raise argparse.ArgumentTypeError("must be positive")
    return parsed


def binary_sha256(binary: Path) -> str:
    digest = hashlib.sha256()
    with open_regular(binary.parent, binary) as stream:
        # One MiB per read; hash the stream from this same open descriptor.
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def main() -> int:
    root = Path(__file__).resolve().parents[2]
    parser = argparse.ArgumentParser(description=__doc__)
    binary_name = "luminumbra_server_app.exe" if os.name == "nt" else "luminumbra_server_app"
    parser.add_argument("--binary", type=Path, default=root / "build/perf/bin" / binary_name)
    parser.add_argument("--evidence-dir", type=Path, required=True)
    parser.add_argument("--ticks", type=positive_int, default=3600)
    parser.add_argument("--seed", default="1337")
    parser.add_argument("--radius", type=positive_int, default=1)
    parser.add_argument("--collision-radius", type=positive_int, default=1)
    parser.add_argument("--check-neutrality", action="store_true",
                        help="also capture telemetry-off smoke runs and require matching hashes/gates")
    args = parser.parse_args()
    binary = args.binary.resolve()
    evidence = args.evidence_dir.resolve()
    if not binary.is_file():
        parser.error(f"server executable does not exist: {binary}")
    if evidence.exists():
        parser.error(f"evidence directory already exists: {evidence}")
    if args.check_neutrality and evidence.is_relative_to(root):
        parser.error("neutrality evidence directory must be outside the checkout")
    if not args.seed:
        parser.error("seed must be explicit and nonempty")
    try:
        input_hash = capture_fixture_hash(root)
        preset_hash = fixture_hash(resolve_reference(root, "worlds/atlas/presets"),
                                   reference_root=resolve_reference(root, "data"))
    except (OSError, ValueError) as exc:
        parser.exit(1, f"Capture refused: {exc}\n")
    evidence.mkdir(parents=True)
    # Every server start opens a crash report (crash-<pid>.txt), even for a clean run. Its
    # default, logs/crash under the working directory, would leave untracked files in the
    # checkout, and qualification refuses a dirty checkout. The capture directory itself
    # must hold only files, so the reports go to a sibling directory.
    server_env = {**os.environ, "LUMINUMBRA_CRASH_DIR": str(evidence.with_name(evidence.name + "-crash"))}
    binary_digest = binary_sha256(binary)
    manifest = {
        "schema": "luminumbra.sim_budget_capture.v1",
        "revision": subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=root, text=True).strip(),
        "source_dirty": source_dirty(
            lambda *options: subprocess.check_output(["git", *options], cwd=root, text=True)),
        "binary_sha256": binary_digest,
        "fixture_hash": input_hash,
        "preset_hash": preset_hash,
        "seed": args.seed, "ticks": args.ticks, "surface_radius": args.radius,
        "collision_radius": args.collision_radius, "runs": [],
    }
    try:
        for preset in PRESETS:
            artifact = evidence / f"{preset}.json"
            argv = command(binary, root, artifact, preset, args.seed, args.ticks,
                           args.radius, args.collision_radius)
            print(f"Capturing {preset}: {args.ticks} ticks per replay", flush=True)
            with (evidence / f"{preset}.log").open("wb") as log:
                subprocess.run(argv, cwd=root, env=server_env, stdout=log, stderr=subprocess.STDOUT, check=True)
            data = json.loads(read_text(evidence, resolve_reference(evidence, artifact.name), encoding="utf-8-sig"))
            validate_artifact(data, preset, args.seed, args.ticks)
            run = {"preset": preset, "artifact": artifact.name, "command": argv}
            if args.check_neutrality:
                counterpart = evidence / f"{preset}-telemetry-off.json"
                # Derive from the exact traced command: only telemetry and output differ.
                disabled_argv = argv.copy()
                disabled_argv.remove("--sim-budget")
                disabled_argv[-1] = str(counterpart)
                print(f"Checking telemetry neutrality for {preset}", flush=True)
                with counterpart.with_suffix(".log").open("wb") as log:
                    subprocess.run(disabled_argv, cwd=root, env=server_env, stdout=log,
                                   stderr=subprocess.STDOUT, check=True)
                disabled = json.loads(read_text(evidence, resolve_reference(evidence, counterpart.name),
                                                encoding="utf-8-sig"))
                validate_neutrality(data, disabled, preset, args.seed, args.ticks)
                run["telemetry_off"] = {"artifact": counterpart.name, "command": disabled_argv}
            manifest["runs"].append(run)
        final_input_hash = capture_fixture_hash(root)
        final_preset_hash = fixture_hash(resolve_reference(root, "worlds/atlas/presets"),
                                         reference_root=resolve_reference(root, "data"))
        if (final_input_hash, final_preset_hash) != (input_hash, preset_hash):
            raise ValueError("fixture hashes changed during capture")
        if binary_sha256(binary) != binary_digest:
            raise ValueError("executable digest changed during capture")
        (evidence / "capture.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    except (OSError, ValueError, TypeError, KeyError, AttributeError, subprocess.CalledProcessError) as exc:
        parser.exit(1, f"Capture refused: {exc}; incomplete evidence retained in {evidence}\n")
    print(f"Validated all three captures in {evidence}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
