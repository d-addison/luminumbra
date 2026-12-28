#!/usr/bin/env python3
"""Scene files and client commands for three pictures of each land preset.

Reads the output of land_look_report and writes, for each preset, a wide view, a valley-floor
view and a night view of the first window of one seed, plus commands.txt with one client command
for each picture. The poses follow the measured start and landmark of that window, so the pictures
show what the limits measured.

  python3 tools/land_look_pictures.py REPORT.json OUT_DIR [--client PATH] [--seed N] [--start N]
"""

import argparse
import json
import math
from pathlib import Path
import shlex
import sys

DEFAULT_SEED = 424242  # the seed a fresh world takes when a scene names none
DAY = 0.04
NIGHT = 0.5
FOV = 110
EYE_M = 1.7
WIDE_RISE_M = 60
PITCH_LIMITS = (-30.0, 15.0)
FALLBACK_YAW = 35.0  # the heading of the existing elevated pose when no landmark is in sight
VIEWS = ("wide", "valley", "night")


def look_at(eye, target):
    """Yaw and pitch in degrees, yaw = atan2(dz, dx), pitch up positive."""
    dx, dy, dz = (t - e for t, e in zip(target, eye, strict=True))
    if dx == 0 and dz == 0:
        raise ValueError("camera has no horizontal direction")
    return math.degrees(math.atan2(dz, dx)), math.degrees(math.atan2(dy, math.hypot(dx, dz)))


def pick_row(report, preset, seed, start):
    rows = report.get(preset)
    if not isinstance(rows, list):
        raise ValueError(f"report has no rows for preset {preset}")
    for row in rows:
        if row.get("seed") == seed and row.get("start_index") == start:
            return row
    raise ValueError(f"no row for preset {preset} seed {seed} start {start}")


def scenes(row):
    """The three scene configs of one measured window, without screenshot paths."""
    start = row["start"]
    ground = (start["x"], start["y"], start["z"])
    landmark = row.get("landmark")
    wide_eye = (ground[0], ground[1] + WIDE_RISE_M, ground[2])
    floor_eye = (ground[0], ground[1] + EYE_M, ground[2])
    result = {}
    for name, eye, time_of_day in (("wide", wide_eye, DAY), ("valley", floor_eye, DAY),
                                   ("night", floor_eye, NIGHT)):
        if landmark:
            # Aim at the middle of the landmark so its foot and its top both stay in frame.
            target = (landmark["x"], landmark["y"] - landmark["rise_m"] / 2, landmark["z"])
            yaw, pitch = look_at(eye, target)
        else:
            yaw, pitch = FALLBACK_YAW, 0.0
        pitch = min(max(pitch, PITCH_LIMITS[0]), PITCH_LIMITS[1])
        result[name] = {
            "camera": {"pos": list(eye), "yaw": yaw, "pitch": pitch, "fov": FOV},
            "time_of_day": time_of_day,
            "weather": {"type": "none", "intensity": 0},
        }
    return result


def client_argv(client, preset, scene_path):
    return [client, "--hidden-window", "--no-audio", "--no-ui", "--no-menu-backdrop",
            "--auto-create-world", "--auto-enter-world", "--world-preset", preset,
            "--window-mode", "windowed", "--resolution", "1920x1080",
            "--scene-config", scene_path]


def write_pictures(report, out_dir, client, seed, start):
    """Write scene files and commands.txt; return the command lines."""
    out_dir = Path(out_dir).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    commands = []
    for preset in sorted(report):
        for view, scene in scenes(pick_row(report, preset, seed, start)).items():
            stem = f"{preset}-{view}"
            scene["screenshot"] = (out_dir / f"{stem}.ppm").as_posix()
            path = out_dir / f"{stem}.json"
            path.write_text(json.dumps(scene, indent=2, allow_nan=False) + "\n", encoding="utf-8")
            commands.append(shlex.join(client_argv(client, preset, path.as_posix())))
    (out_dir / "commands.txt").write_text("\n".join(commands) + "\n", encoding="utf-8")
    return commands


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("report", type=Path)
    parser.add_argument("out_dir", type=Path)
    parser.add_argument("--client", default="luminumbra_client_app")
    parser.add_argument("--seed", type=int, default=DEFAULT_SEED)
    parser.add_argument("--start", type=int, default=0)
    args = parser.parse_args(argv)
    report = json.loads(args.report.read_text(encoding="utf-8"))
    for line in write_pictures(report, args.out_dir, args.client, args.seed, args.start):
        print(line)
    return 0


if __name__ == "__main__":
    sys.exit(main())
