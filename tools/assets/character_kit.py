#!/usr/bin/env python3
"""Compiles a character source into an installable pack: game-assets/characters/<race>/.

The sources (a skinned GLB, its .body_rig_source.json and three PNG maps) are made elsewhere
and are never committed. Run this again whenever a new GLB with the same skeleton arrives:

    python3 -I -B tools/assets/character_kit.py lowhead \
        --source /build/luminumbra/characters/lowhead --asset-processor <path>/asset_processor

The recipe tools/assets/character_kits/<race>.json names the files, the corrections applied to
the rig source and the checks. The tool

* writes a corrected copy of the rig source (the delivered file is never edited),
* compiles the GLB with `asset_processor --skinned-morph`,
* encodes the three maps to KTX2 (largest side 4096, the Ultra limit),
* puts the triangles of the hide joint (the neck, head included) first at every detail level and
  records the one run for the player's own view; it refuses a run that is not one from index 0,
* writes character.json, runs tools/check_model_pack.py on the result, and
* measures the eye in the idle, crouch and crawl clips against data/common/game/races.json.
"""

from __future__ import annotations

import argparse
import json
import math
import os
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
RECIPES = Path(__file__).resolve().parent / "character_kits"
PACK_SCHEMA = "luminumbra.character_pack.v1"
MAX_SIDE = 4096  # the Ultra limit of moving models
STANCES = ("stand", "crouch", "crawl")
STANCE_CLIPS = {"stand": "idle", "crouch": "crouch", "crawl": "crawl"}


def fnv1a(name: str) -> int:
    value = 2166136261
    for byte in name.encode():
        value = ((value ^ byte) * 16777619) & 0xFFFFFFFF
    return value


# --- LMS2 (compiled mesh) and LANM (compiled clip) readers ---------------------------------


def read_lmesh(path: Path) -> dict:
    """Joints and the geometry of every detail level of a compiled skinned mesh."""
    data = path.read_bytes()
    if data[:4] != b"LMS2":
        raise ValueError(f"{path.name}: not an LMS2 mesh")
    version, vertex_count, index_count, joint_count = struct.unpack_from("<IIII", data, 4)
    if version not in (2, 3):
        raise ValueError(f"{path.name}: LMS2 version {version} has no detail levels")
    offset = 36
    vertices = [data[offset + 40 * i : offset + 40 * (i + 1)] for i in range(vertex_count)]
    offset += 40 * vertex_count
    indices = struct.unpack_from(f"<{index_count}I", data, offset)
    base_index_offset = offset
    offset += 4 * index_count
    joints = []
    for i in range(joint_count):
        record = struct.unpack_from("<Ii16f3f4f3f", data, offset + 112 * i)
        joints.append({"hash": record[0], "parent": record[1], "t": record[18:21], "q": record[21:25],
                       "s": record[25:28]})
    offset += 112 * joint_count
    role, levels = struct.unpack_from("<II", data, offset)
    offset += 8
    result = [{"slots": None, "vertices": vertices, "indices": indices, "index_offset": base_index_offset}]
    for _ in range(1, levels):
        slots_n, vertices_n, indices_n = struct.unpack_from("<III", data, offset)
        offset += 12
        slots = struct.unpack_from(f"<{slots_n}I", data, offset)
        offset += 4 * slots_n
        level_vertices = [data[offset + 40 * i : offset + 40 * (i + 1)] for i in range(vertices_n)]
        offset += 40 * vertices_n
        level_indices = struct.unpack_from(f"<{indices_n}I", data, offset)
        index_offset = offset
        offset += 4 * indices_n
        result.append({"slots": slots, "vertices": level_vertices, "indices": level_indices,
                       "index_offset": index_offset})
    return {"joints": joints, "levels": result, "role": role}


def hidden_triangles(mesh: dict, joint_name: str, majority: float = 0.5) -> list[list[int]]:
    """Per detail level: the triangles whose vertices are mostly weighted to the joint or
    something below it, in index order."""
    joints = mesh["joints"]
    index_of = {joint["hash"]: i for i, joint in enumerate(joints)}
    target = index_of.get(fnv1a(joint_name))
    if target is None:
        raise ValueError(f"the mesh has no joint called {joint_name}")
    below = []
    for i in range(len(joints)):
        walker = i
        while walker >= 0 and walker != target:
            walker = joints[walker]["parent"]
        below.append(walker == target)
    result = []
    for level in mesh["levels"]:
        weight = []
        for vertex in level["vertices"]:
            joint_ids, weights = vertex[32:36], vertex[36:40]
            sum_below = 0
            for joint_id, w in zip(joint_ids, weights):
                skeleton_joint = level["slots"][joint_id] if level["slots"] else joint_id
                sum_below += w if below[skeleton_joint] else 0
            weight.append(sum_below / 255.0)
        indices = level["indices"]
        flagged = [t for t in range(len(indices) // 3)
                   if sum(weight[indices[3 * t + k]] for k in range(3)) / 3.0 > majority]
        if not flagged:
            raise ValueError("a detail level has no triangles for the hidden joint")
        result.append(flagged)
    return result


def head_ranges(mesh: dict, head_name: str, majority: float = 0.5) -> list[dict]:
    """Per detail level: the smallest run of triangles that holds every triangle whose
    vertices are mostly weighted to the joint or something below it."""
    ranges = []
    for flagged in hidden_triangles(mesh, head_name, majority):
        first, last = flagged[0], flagged[-1]
        ranges.append({"first": 3 * first, "count": 3 * (last - first + 1), "head": len(flagged),
                       "covered": last - first + 1})
    return ranges


def hide_first(path: Path, joint_name: str, majority: float = 0.5) -> None:
    """Rewrite the compiled mesh so that, at every detail level, the triangles of the joint
    and everything below it come first, in their old order, followed by the rest.

    The mesh compiler reorders triangles for the vertex cache and overdraw, and when it builds
    the lower detail levels, so the order of the GLB does not survive into the .lmesh. A run
    found afterwards would carry body triangles with it. Only the index arrays change, in place;
    vertices, joints and the file size stay."""
    mesh = read_lmesh(path)
    data = bytearray(path.read_bytes())
    for level, flagged in zip(mesh["levels"], hidden_triangles(mesh, joint_name, majority)):
        indices = level["indices"]
        chosen = set(flagged)
        order = flagged + [t for t in range(len(indices) // 3) if t not in chosen]
        moved = [indices[3 * t + k] for t in order for k in range(3)]
        struct.pack_into(f"<{len(moved)}I", data, level["index_offset"], *moved)
    path.write_bytes(bytes(data))


def check_hidden_run(ranges: list[dict], where: str = "") -> None:
    """The hidden run must start at index 0 and hold nothing but the joint's triangles: one
    range, no body hidden with it. Anything else means the order was lost."""
    for level, r in enumerate(ranges):
        if r["first"] != 0 or r["covered"] != r["head"]:
            raise ValueError(
                f"{where}detail {level}: the hidden triangles are not one run from index 0 "
                f"(first {r['first'] // 3}, run {r['covered']}, hidden {r['head']})")


def read_lanim(path: Path) -> dict:
    data = path.read_bytes()
    magic, version, tracks, duration = struct.unpack_from("<4sIIf", data, 0)
    if magic != b"LANM" or version < 2:
        raise ValueError(f"{path.name}: not a LANM v2 clip")
    offset = 16
    result = {"duration": duration, "tracks": {}}
    for _ in range(tracks):
        hash_, target, keys, components, _interp = struct.unpack_from("<5I", data, offset)
        offset += 20
        times = struct.unpack_from(f"<{keys}f", data, offset)
        offset += 4 * keys
        count = keys * components * (3 if _interp == 3 else 1)
        values = struct.unpack_from(f"<{count}f", data, offset)
        offset += 4 * count
        result["tracks"][(hash_, target)] = (times, values, components, _interp)
    return result


def _sample(track, time):
    times, values, components, interp = track
    stride = components * (3 if interp == 3 else 1)
    pick = (lambda k: values[k * stride + (components if interp == 3 else 0):][:components])
    if time <= times[0] or len(times) == 1:
        return list(pick(0))
    for k in range(1, len(times)):
        if time <= times[k]:
            a, b = pick(k - 1), pick(k)
            f = (time - times[k - 1]) / max(times[k] - times[k - 1], 1e-9)
            return [x + (y - x) * f for x, y in zip(a, b)]
    return list(pick(len(times) - 1))


def _matrix(t, q, s):
    x, y, z, w = q
    n = math.sqrt(x * x + y * y + z * z + w * w) or 1.0
    x, y, z, w = x / n, y / n, z / n, w / n
    r = [[1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)],
         [2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)],
         [2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)]]
    return [[r[i][j] * s[j] for j in range(3)] + [t[i]] for i in range(3)] + [[0, 0, 0, 1]]


def _mul(a, b):
    return [[sum(a[i][k] * b[k][j] for k in range(4)) for j in range(4)] for i in range(4)]


def eye_position(mesh: dict, clip: dict | None, time: float, head_name: str, eye_local) -> tuple[float, float]:
    """The eye's height and its distance in front of the body axis, in metres. +Z is forward."""
    joints = mesh["joints"]
    world: list = [None] * len(joints)

    def build(i):
        if world[i] is not None:
            return world[i]
        joint = joints[i]
        t, q, s = list(joint["t"]), list(joint["q"]), list(joint["s"])
        if clip:
            for target, value in ((0, t), (1, q), (2, s)):
                track = clip["tracks"].get((joint["hash"], target))
                if track:
                    value[:] = _sample(track, time)
        local = _matrix(t, q, s)
        world[i] = local if joint["parent"] < 0 else _mul(build(joint["parent"]), local)
        return world[i]

    head = next(i for i, joint in enumerate(joints) if joint["hash"] == fnv1a(head_name))
    m = build(head)
    p = [sum(m[r][c] * v for c, v in enumerate((*eye_local, 1.0))) for r in range(3)]
    return p[1], p[2]


# --- recipe, rig correction, pack --------------------------------------------------------


def load_recipe(race: str) -> dict:
    path = RECIPES / f"{race}.json"
    if not path.is_file():
        raise SystemExit(f"no recipe for race '{race}' ({path})")
    return json.loads(path.read_text(encoding="utf-8"))


def correct_rig_source(source: Path, destination: Path, corrections: list[dict]) -> None:
    rig = json.loads(source.read_text(encoding="utf-8"))
    for correction in corrections:
        role = next((r for r in rig["roles"] if r["id"] == correction["role"]), None)
        if role is None:
            raise SystemExit(f"rig correction: the rig source has no role {correction['role']}")
        role.setdefault("local", {"q": [0, 0, 0, 1], "t": [0, 0, 0]})["t"] = list(correction["t"])
    destination.write_text(json.dumps(rig, indent=2) + "\n", encoding="utf-8")


def png_side(path: Path) -> tuple[int, int]:
    head = path.read_bytes()[:24]
    if head[:8] != b"\x89PNG\r\n\x1a\n":
        raise SystemExit(f"{path}: not a PNG")
    return struct.unpack(">II", head[16:24])


def run(command: list[str]) -> None:
    done = subprocess.run(command, capture_output=True, text=True, encoding="utf-8")
    if done.returncode != 0:
        raise SystemExit(f"{' '.join(command[:3])} failed ({done.returncode}):\n{done.stdout[-600:]}{done.stderr[-600:]}")


def stance_eyes(pack_dir: Path, stem: str, recipe: dict) -> dict:
    mesh = read_lmesh(pack_dir / f"{stem}.lmesh")
    eye = recipe["rig_corrections"][0]["t"]
    result = {}
    for stance, clip_name in STANCE_CLIPS.items():
        clip_path = pack_dir / f"{stem}.{clip_name}.lanim"
        clip = read_lanim(clip_path) if clip_path.is_file() else None
        result[stance] = eye_position(mesh, clip, 0.0, recipe["head_joint"], eye)
    return result


def compare_with_races(measured: dict, races_file: Path, race: str) -> list[str]:
    entry = json.loads(races_file.read_text(encoding="utf-8"))["races"][race]
    lines = []
    for index, stance in enumerate(STANCES):
        height, forward = measured[stance]
        want_h = entry["stance_eye_mm"][index] / 1000.0
        want_f = entry["stance_forward_mm"][index] / 1000.0
        lines.append(f"{stance}: eye {height * 1000:.0f} mm (race {want_h * 1000:.0f}, "
                     f"{(height - want_h) * 1000:+.0f}), forward {forward * 1000:.0f} mm "
                     f"(race {want_f * 1000:.0f}, {(forward - want_f) * 1000:+.0f})")
    return lines


def build(race: str, source: Path, out: Path, processor: Path, rig_source: Path | None) -> Path:
    recipe = load_recipe(race)
    stem = recipe["name"]
    glb = source / recipe["glb"]
    rig = rig_source or source / recipe["rig_source"]
    for needed in (glb, rig):
        if not needed.is_file():
            raise SystemExit(f"missing source file {needed}")
    maps = {kind: source / name for kind, name in recipe["textures"].items()}
    for kind, path in maps.items():
        width, height = png_side(path)
        if width != height or width & (width - 1) or not 4 <= width <= MAX_SIDE:
            raise SystemExit(f"{path.name}: {width}x{height}; maps are square, a power of two, at most {MAX_SIDE}")
    out.parent.mkdir(parents=True, exist_ok=True)
    stage = Path(tempfile.mkdtemp(prefix=".kit-", dir=out.parent))
    try:
        work = Path(tempfile.mkdtemp(prefix=".src-", dir=out.parent))
        try:
            shutil.copyfile(glb, work / f"{stem}.glb")
            correct_rig_source(rig, work / f"{stem}.body_rig_source.json", recipe["rig_corrections"])
            run([str(processor), str(work / f"{stem}.glb"), str(stage / f"{stem}.lmesh"), "--skinned-morph"])
        finally:
            shutil.rmtree(work)
        for kind, suffix in (("albedo", "color"), ("normal", "normal"), ("orm", "orm")):
            run([str(processor), "--encode-ktx2", suffix, str(maps[kind]), str(stage / f"{stem}_{kind}.ktx2")])
        mesh = read_lmesh(stage / f"{stem}.lmesh")
        hide = recipe.get("hide_joint", recipe["head_joint"])
        hide_first(stage / f"{stem}.lmesh", hide)
        mesh = read_lmesh(stage / f"{stem}.lmesh")
        ranges = head_ranges(mesh, hide)
        check_hidden_run(ranges, f"{stem}: ")
        player = {"kit": f"{stem}.body_rig.manifest.json", "albedo": f"{stem}_albedo.ktx2",
                  "normal": f"{stem}_normal.ktx2", "orm": f"{stem}_orm.ktx2",
                  "head_hidden": [{"first": r["first"], "count": r["count"]} for r in ranges],
                  "hand": recipe["hand"]}
        pack = {"schema": PACK_SCHEMA, "race": race, "scale": recipe.get("scale", 1.0),
                "roles": {"player": player, "visitor": {k: v for k, v in player.items() if k != "head_hidden"}}}
        (stage / "character.json").write_text(json.dumps(pack, indent=2) + "\n", encoding="utf-8")
        for level, r in enumerate(ranges):
            print(f"detail {level}: head triangles {r['head']}, hidden run {r['covered']} "
                  f"(first {r['first'] // 3}), {r['covered'] - r['head']} others inside")
        if out.exists():
            shutil.rmtree(out)
        os.replace(stage, out)
    except BaseException:
        shutil.rmtree(stage, ignore_errors=True)
        raise
    return out


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("race")
    parser.add_argument("--source", type=Path, required=True,
                        help="the character folder: out/ holds the GLB and rig source, tex/ the PNG maps")
    parser.add_argument("--rig-source", type=Path, help="rig source file, when the GLB folder has none")
    parser.add_argument("--asset-processor", type=Path, required=True)
    parser.add_argument("--root", type=Path, default=ROOT, help="game root; the pack goes to <root>/game-assets/characters/<race>")
    parser.add_argument("--races", type=Path, default=None, help="default <root>/data/common/game/races.json")
    parser.add_argument("--eye-tolerance-mm", type=float, default=None,
                        help="fail when a stance eye differs from races.json by more; default: only report")
    args = parser.parse_args(argv)
    recipe = load_recipe(args.race)
    out = args.root / "game-assets" / "characters" / args.race
    build(args.race, args.source, out, args.asset_processor, args.rig_source)
    races = args.races or args.root / "data/common/game/races.json"
    checker = ROOT / "tools" / "check_model_pack.py"
    done = subprocess.run([sys.executable, "-I", "-B", str(checker), "character", str(out), "--races", str(races)],
                          capture_output=True, text=True, encoding="utf-8")
    print(done.stdout.strip())
    if done.returncode != 0:
        print(done.stderr.strip(), file=sys.stderr)
        return done.returncode
    measured = stance_eyes(out, recipe["name"], recipe)
    worst = 0.0
    for line in compare_with_races(measured, races, args.race):
        print(line)
    entry = json.loads(races.read_text(encoding="utf-8"))["races"][args.race]
    for index, stance in enumerate(STANCES):
        height, forward = measured[stance]
        worst = max(worst, abs(height * 1000 - entry["stance_eye_mm"][index]),
                    abs(forward * 1000 - entry["stance_forward_mm"][index]))
    if args.eye_tolerance_mm is not None and worst > args.eye_tolerance_mm:
        print(f"eye differs from races.json by up to {worst:.0f} mm (limit {args.eye_tolerance_mm:.0f})",
              file=sys.stderr)
        return 3
    return 0


if __name__ == "__main__":
    sys.exit(main())
