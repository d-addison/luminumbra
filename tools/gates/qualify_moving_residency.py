"""Qualify the fixed 20 km server route. CTest calls the same driver on its inner loop."""
import argparse
from collections import Counter
import json
from math import isqrt
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[2]
SCHEMA = "luminumbra.moving_residency.v1"
HOME = (-504, -504)


def require(condition, message):
    if not condition:
        raise ValueError(message)


def route(profile):
    # Independent of the server's station index arithmetic. Both loops start the
    # second world at HOME, reach a distinct region, then retrace to the edit.
    if profile == "full":
        straight = [(-8104 + i * 500, -5304) for i in range(8)]
        outbound = straight + [(HOME[0] + 300 * i, HOME[1] + 400 * i) for i in range(-12, 0)]
        turn = 10
    else:
        require(profile == "slice", "unknown route")
        outbound = [(-1104, -1304), (-804, -904)]
        turn = 2
    diagonal = [(HOME[0] + 300 * i, HOME[1] + 400 * i) for i in range(turn + 1)]
    return outbound, diagonal + diagonal[-2::-1]


def region_counts(waypoints):
    # A region leaves only when its last resident chunk is gone. Reset at the
    # swap so neither shutdown nor a first arrival in another world counts.
    previous, last_seed = set(), None
    seen = set()
    evictions, reentries = Counter(), Counter()
    for point in waypoints:
        seed = point["seed"]
        current = {(seed, x, z) for x, z in point["resident_regions"]}
        if seed != last_seed:
            previous.clear()
        evictions.update(previous - current)
        reentries.update((current - previous) & seen)
        seen.update(current)
        previous, last_seed = current, seed
    return [{"seed": seed, "x": x, "z": z, "evictions": evictions[seed, x, z],
             "reentries": reentries[seed, x, z]} for seed, x, z in sorted(seen)]


def same_final_world(first, second):
    return first["final"]["world_hash"] == second["final"]["world_hash"]


def validate_run(run, profile):
    outbound, loop = route(profile)
    points = run["waypoints"]
    require(len(points) == run["waypoints_reached"] == len(outbound) + len(loop),
            "incomplete route")
    for i, (point, expected) in enumerate(zip(points, outbound + loop)):
        x, z = point["x"], point["z"]
        require((x, z) == expected, f"wrong waypoint {i}")
        returning = i >= len(outbound)
        require(point["seed"] == ("7331" if returning else "1337"), "wrong world at waypoint")
        tick = (i - len(outbound) + 1 if returning else i + 1) * 4
        require(point["tick"] == tick, "incomplete simulation ticks")
        require([x // 512, z // 512] in point["resident_regions"], "missing resident anchor")
        trace = point["availability"]
        require(len(trace) == 4 and all(re.fullmatch("[0-9a-f]{16}", h) for h in trace),
                "incomplete availability trace")
        if returning:
            state = "live" if expected == HOME else "parked"
            require(point["edit"] == state, f"missing {state} edit at waypoint {i}")
    distance = sum(isqrt((a["x"] - b["x"]) ** 2 + (a["z"] - b["z"]) ** 2)
                   for a, b in zip(points, points[1:]))
    require(distance == run["distance_m"] == (20000 if profile == "full" else 3000),
            "wrong measured distance")
    observed = region_counts(points)
    home = next(r for r in observed if (r["seed"], r["x"], r["z"]) == ("7331", -1, -1))
    require(home["evictions"] and home["reentries"], "missing home eviction or re-entry")
    require(run.get("regions") == observed, "missing or incorrect regional evictions or reentries")
    for checkpoint in ("pre_swap", "final"):
        for key in ("chunk_hash", "world_hash"):
            require(re.fullmatch("[0-9a-f]{16}", run[checkpoint][key]), f"missing {key}")


def validate(evidence, profile="full"):
    require(evidence["schema"] == SCHEMA and evidence["profile"] == profile, "wrong route profile")
    first, second, control = evidence["runs"]
    for run, throttle, radius in ((first, 0, 2), (second, 42, 2), (control, 0, 3)):
        require(run["job_throttle"] == throttle and run["edit_radius_m"] == radius,
                "wrong scheduling or terrain edit input")
        validate_run(run, profile)
    require(first["pre_swap"] == second["pre_swap"] == control["pre_swap"],
            "pre-swap authority mismatch")
    pair_match = same_final_world(first, second)
    control_match = same_final_world(first, control)
    require(pair_match, "final world hash mismatch")
    require(first["final"]["chunk_hash"] == second["final"]["chunk_hash"], "final chunk hash mismatch")
    require(not control_match, "control failed to change final world hash")
    require(first["final"]["chunk_hash"] != control["final"]["chunk_hash"],
            "control failed to change chunk authority")
    return {"paired_world_hash_match": pair_match, "control_world_hash_match": control_match,
            "availability_trace_match": all(a["availability"] == b["availability"]
                                            for a, b in zip(first["waypoints"], second["waypoints"]))}


def qualify(server, profile="full"):
    runs = []
    with tempfile.TemporaryDirectory(prefix="moving-residency-") as directory:
        root = Path(directory)
        for relative in ("data/common", "worlds/atlas/presets"):
            shutil.copytree(ROOT / relative, root / relative)
        for mode, throttle in ((profile, 0), (profile, 42), (profile + "-control", 0)):
            artifact = root / f"run-{len(runs)}.json"
            env = dict(os.environ, LUMINUMBRA_JOB_WORKERS="1", LUMINUMBRA_JOB_THROTTLE=str(throttle))
            subprocess.run([str(server), "--root", str(root), "--no-audio", "--residency-route",
                            mode, "--artifact", str(artifact)], check=True, cwd=root, env=env)
            run = json.loads(artifact.read_text(encoding="utf-8"))
            run["regions"] = region_counts(run["waypoints"])
            runs.append(run)
    evidence = {"schema": SCHEMA, "profile": profile, "runs": runs}
    evidence["comparison"] = validate(evidence, profile)
    evidence["passed"] = True
    return evidence


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", type=Path, required=True)
    parser.add_argument("--artifact", type=Path, required=True)
    args = parser.parse_args()
    evidence = qualify(args.server.resolve())
    args.artifact.parent.mkdir(parents=True, exist_ok=True)
    args.artifact.write_text(json.dumps(evidence, indent=2) + "\n", encoding="utf-8")
    first, _, control = evidence["runs"]
    print(f'MovingResidency passed {first["waypoints_reached"]} waypoints, {first["distance_m"]} m, '
          f'paired world hash {first["final"]["world_hash"]}, '
          f'rejected control {control["final"]["world_hash"]}')


if __name__ == "__main__":
    main()
