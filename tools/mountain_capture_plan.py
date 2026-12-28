#!/usr/bin/env python3
"""Write six matched capture scenes per mountain candidate, from its survey report.

The survey report (mountain_probe JSON) names the heights, so each camera stands on
sampled ground. The same six views are made for every candidate and seed:

  valley_floor  a walkable start, looking at the landmark that start sees
  pass          the first walkable pass, looking at the highest summit
  summit        the survey's suggested camera for the highest summit
  distant       the start with the longest walk to its landmark, from 20 m up
  dusk          the valley floor view at solar time 0.25
  mist          the valley floor view in fog

Nothing is run. The commands go to commands.txt for the orchestrator.
"""

import argparse
import json
import math
from pathlib import Path
import shlex
import sys

EYE_M = 1.7
HEIGHT_FOR_DISTANT_M = 20.0
VIEWS = ("valley_floor", "pass", "summit", "distant", "dusk", "mist")


def aim(eye, target):
    dx, dy, dz = (target[k] - eye[k] for k in "xyz")
    if dx == dz == 0:
        raise ValueError("camera has no horizontal direction")
    return {
        "pos": [eye["x"], eye["y"], eye["z"]],
        "yaw": math.degrees(math.atan2(dz, dx)),
        "pitch": math.degrees(math.atan2(dy, math.hypot(dx, dz))),
    }


def raised(point, metres):
    return {"x": point["x"], "y": point["y"] + metres, "z": point["z"]}


def scenes(report, shot_dir):
    """Return {view: scene-config dict}; raise ValueError when a view has no subject."""
    peaks = report.get("peaks") or []
    examples = report.get("landmarks", {}).get("examples") or []
    passes = report.get("passes", {}).get("walkable_passes_listed") or []
    if not peaks:
        raise ValueError("survey has no summit")
    if not examples:
        raise ValueError("survey found no start with a landmark in sight")
    if not passes:
        raise ValueError("survey found no walkable pass")
    # The survey lists examples from the shortest walk to the longest; the valley view
    # takes the one in the lower half, the distant view the longest walk.
    by_walk = sorted(examples, key=lambda e: e["path_m"])
    near = by_walk[(len(by_walk) - 1) // 2]
    far = by_walk[-1]
    summit = peaks[0]

    def scene(view, camera, time_of_day=0.0, weather=None):
        return {
            "camera": {**camera, "fov": 70.0},
            "time_of_day": time_of_day,
            "weather": weather or {"type": "none", "intensity": 0},
            "screenshot": (shot_dir / f"{view}.ppm").as_posix(),
        }

    valley = aim(raised(near["start_m"], EYE_M), near["summit_m"])
    return {
        "valley_floor": scene("valley_floor", valley),
        "pass": scene("pass", aim(raised(passes[0]["position_m"], EYE_M), summit["position_m"])),
        "summit": scene("summit", aim(summit["camera_m"], summit["position_m"])),
        "distant": scene(
            "distant",
            aim(raised(far["start_m"], HEIGHT_FOR_DISTANT_M), far["summit_m"])),
        "dusk": scene("dusk", valley, time_of_day=0.25),
        "mist": scene("mist", valley, weather={"type": "fog", "intensity": 0.6}),
    }


def command(client, fixture, save_root, scene_path):
    return shlex.join([
        client, "--hidden-window", "--no-audio", "--no-ui", "--no-menu-backdrop",
        "--auto-create-world", "--auto-enter-world", "--save-root", save_root,
        "--preset-json", fixture, "--scene-config", scene_path, "--capture-size", "1920x1080",
    ])


def write(report_path, fixture, out, client):
    report = json.loads(Path(report_path).read_text(encoding="utf-8"))
    out.mkdir(parents=True, exist_ok=True)
    save_root = (out / "runtime").resolve().as_posix()
    lines = []
    for view, scene in scenes(report, out.resolve()).items():
        path = out / f"{view}.json"
        path.write_text(json.dumps(scene, indent=2, sort_keys=True) + "\n", encoding="utf-8")
        lines.append(command(client, fixture, save_root, path.resolve().as_posix()) + "\n")
    (out / "commands.txt").write_text("".join(lines), encoding="utf-8")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("report", help="mountain_probe JSON for one candidate and seed")
    parser.add_argument("fixture", help="the candidate preset the report was made from")
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--client", default="build/release/bin/luminumbra_client_app")
    args = parser.parse_args()
    try:
        write(args.report, args.fixture, args.out, args.client)
    except (OSError, ValueError, KeyError) as error:
        print(f"mountain_capture_plan: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
