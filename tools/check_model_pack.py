#!/usr/bin/env python3
"""Check a finished character or animal model against what the game loads.

    check_model_pack.py kit      <body_rig.manifest.json>
    check_model_pack.py character <pack dir> [--races data/common/game/races.json]
    check_model_pack.py creature <species dir> <species id> [--own FILE | --presentation FILE]

A pack dir is what is installed below game-assets/characters/<name>/ (it holds
character.json) or game-assets/creatures/<species>/. The contract is in
docs/character-assets.md. Prints one line for each problem and exits 1 when any is an error.
Warnings (a clip a model could still add) do not fail it. What it cannot see, and the model
agents must look at themselves: which way the model faces (+Z, +Y up), the triangle ranges of
the head against the mesh, and whether the textures look right.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import re
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent / "assets"))
import action_set  # noqa: E402

CHARACTER_SCHEMA = "luminumbra.character_pack.v1"
KIT_SCHEMA = "luminumbra.body_rig.manifest.v2"
ROLES = ("player", "visitor", "villager")
# A biped kit needs these. `stance` is the crouched hold; a `crouch` clip does the same work.
CORE_CLIPS = ("idle", "run", "stance", "walk")
CORE_STANDINS = {"stance": "crouch"}
# Chosen by speed and stance. A missing one falls back to the nearest, so it only warns.
MOVE_CLIPS = ("crouch", "crouch_walk", "crawl", "grip", "wall_pull")
# Played at ground speed / the speed they were authored at (clip_speeds_m_s of character.json).
# The jog is optional; every one of these that a kit has needs a speed.
LOCOMOTION_CLIPS = ("walk", "jog", "run", "crouch_walk", "crawl")
MAX_CLIP_SPEED = 20.0  # metres per second
FLIGHT_CLIPS = ("unfold", "take_off", "fly", "glide", "land", "fold")
# The game picks 512 to 4096 pixels by graphics preset and by size on screen, so the file holds
# the largest size and every smaller one.
MIN_SIDE, MAX_SIDE = 4, 4096
# Plates of this side may come as .ltex without mip levels: the game makes them.
PLATE_SIDE = 256
TEXTURES = ("albedo", "normal", "orm")
KTX2_MAGIC = b"\xabKTX 20\xbb\r\n\x1a\n"
KTX2_TRANSFER = {1: "linear", 2: "sRGB"}
ID = re.compile(r"^[a-z][a-z0-9_]{0,31}$")
FILE = re.compile(r"^[A-Za-z0-9_][A-Za-z0-9_.-]*$")
LTEX_MAGIC = b"LTEX"


class Report:
    def __init__(self) -> None:
        self.errors: list[str] = []
        self.warnings: list[str] = []

    def error(self, text: str) -> None:
        self.errors.append(text)

    def warn(self, text: str) -> None:
        self.warnings.append(text)


def sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def inside(base: Path, name: str, report: Report, what: str) -> Path | None:
    """The file `name` of the pack, or None when it escapes the pack or is not there."""
    parts = Path(name).parts
    if not name or Path(name).is_absolute() or ".." in parts or "\\" in name:
        report.error(f"{what}: '{name}' must stay inside the pack")
        return None
    path = base.joinpath(*parts)
    if not path.is_file():
        report.error(f"{what}: '{name}' is not there")
        return None
    return path


def check_texture(path: Path, report: Report, what: str, kind: str) -> None:
    """A square .ktx2 or RGBA .ltex with every mip level, as SkinnedPageStore::problem asks."""
    data = path.read_bytes()
    if data[:12] == KTX2_MAGIC and len(data) >= 80:
        _format, _type, width, height, depth, layers, faces, mips = struct.unpack_from(
            "<8I", data, 12
        )
        if depth or layers or faces != 1:
            report.error(f"{what}: {path.name} is not one flat image")
            return
        descriptor = struct.unpack_from("<I", data, 48)[0]
        transfer = data[descriptor + 14] if descriptor + 14 < len(data) else 0
        wanted = 2 if kind == "albedo" else 1
        if transfer != wanted:
            report.error(
                f"{what}: {path.name} is {KTX2_TRANSFER.get(transfer, 'damaged')} and must be "
                f"{KTX2_TRANSFER[wanted]}; encode it with --encode-ktx2 "
                f"{'color' if kind == 'albedo' else kind}"
            )
        suffix = ".ktx2"
    elif data[:4] == LTEX_MAGIC and len(data) >= 17:
        version, mips, width, height, channels = struct.unpack_from("<HHIIB", data, 4)
        if version != 1:
            report.error(f"{what}: {path.name} is .ltex version {version}, the game reads 1")
            return
        if channels != 4:
            report.error(f"{what}: {path.name} has {channels} channels, the game reads 4")
        suffix = ".ltex"
    else:
        report.error(f"{what}: {path.name} is not a .ktx2 or .ltex file")
        return
    if path.suffix != suffix:
        report.error(f"{what}: {path.name} holds {suffix} data, so its name must end in {suffix}")
    if width != height or not MIN_SIDE <= width <= MAX_SIDE or width & (width - 1):
        report.error(
            f"{what}: {path.name} is {width}x{height}; it must be square, with a power of two "
            f"from {MIN_SIDE} to {MAX_SIDE} as its side"
        )
    elif mips != width.bit_length() and (suffix != ".ltex" or width != PLATE_SIDE):
        report.error(
            f"{what}: {path.name} has {mips} mip levels and needs all {width.bit_length()}"
        )


def check_kit(manifest_path: Path, report: Report, what: str) -> set[str]:
    """Verifies one body kit and returns the names of its clips."""
    try:
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    except (OSError, ValueError) as error:
        report.error(f"{what}: {manifest_path.name} cannot be read: {error}")
        return set()
    if manifest.get("schema") != KIT_SCHEMA:
        report.error(f"{what}: schema must be {KIT_SCHEMA}")
        return set()
    base = manifest_path.parent
    mesh = manifest.get("mesh", {}).get("file", "")
    stem = Path(mesh).stem + "."
    listed = [manifest.get("mesh", {}), manifest.get("companion", {})]
    listed += manifest.get("clips", [])
    for entry in listed:
        path = inside(base, entry.get("file", ""), report, what)
        if path is None:
            continue
        if sha256(path) != entry.get("sha256"):
            report.error(f"{what}: {entry['file']} is not the file the manifest was made for")
        if path.stat().st_size != entry.get("bytes"):
            report.error(f"{what}: {entry['file']} has another size than the manifest says")
    names: set[str] = set()
    for entry in manifest.get("clips", []):
        file = entry.get("file", "")
        if not (file.startswith(stem) and file.endswith(".lanim") and len(file) > len(stem) + 6):
            report.error(f"{what}: clip {file} must be named <mesh stem>.<clip>.lanim")
            continue
        names.add(file[len(stem) : -len(".lanim")])
    for clip in CORE_CLIPS:
        if clip not in names and CORE_STANDINS.get(clip) not in names:
            report.error(f"{what}: the kit has no '{clip}' clip, which every body kit needs")
    for clip in MOVE_CLIPS:
        if clip not in names:
            report.warn(f"{what}: no '{clip}' clip; the nearest clip is drawn instead")
    return names


def check_head_hidden(entry: object, report: Report, what: str) -> None:
    if not isinstance(entry, list) or not entry:
        report.warn(f"{what}: no head_hidden ranges; the own view would show the inside of the head")
        return
    for index, item in enumerate(entry):
        ok = (
            isinstance(item, dict)
            and set(item) == {"first", "count"}
            and all(isinstance(item[k], int) and not isinstance(item[k], bool) for k in item)
            and item["first"] >= 0
            and item["count"] > 0
        )
        if not ok:
            report.error(f"{what}: head_hidden[{index}] must be {{first, count}}, whole triangles")


def check_clip_speeds(speeds: object, report: Report) -> dict:
    """Verifies the authored speeds of character.json and returns the valid ones."""
    if speeds is None:
        return {}
    if not isinstance(speeds, dict):
        report.error("character.json: clip_speeds_m_s must name a speed for each locomotion clip")
        return {}
    valid = {}
    for name, value in speeds.items():
        what = f"character.json: clip_speeds_m_s.{name}"
        if name not in LOCOMOTION_CLIPS:
            report.error(f"{what}: not a locomotion clip ({', '.join(LOCOMOTION_CLIPS)})")
        elif (isinstance(value, bool) or not isinstance(value, (int, float)) or not math.isfinite(value)
              or not 0 < value <= MAX_CLIP_SPEED):
            report.error(f"{what} must be a speed above 0 and at most {MAX_CLIP_SPEED:g} m/s")
        else:
            valid[name] = value
    return valid


def check_character(root: Path, races: Path | None, report: Report) -> None:
    pack_file = root / "character.json"
    try:
        pack = json.loads(pack_file.read_text(encoding="utf-8"))
    except (OSError, ValueError) as error:
        report.error(f"character.json cannot be read: {error}")
        return
    if pack.get("schema") != CHARACTER_SCHEMA:
        report.error(f"character.json: schema must be {CHARACTER_SCHEMA}")
    race = pack.get("race", "")
    if not isinstance(race, str) or not ID.match(race):
        report.error("character.json: race must be a race id such as lowhead or dipsnout")
    elif races is not None:
        known = json.loads(races.read_text(encoding="utf-8")).get("races", {})
        if race not in known:
            report.error(f"character.json: race '{race}' is not in {races.name}")
    scale = pack.get("scale", 1.0)
    if not isinstance(scale, (int, float)) or not 0.1 <= scale <= 10:
        report.error("character.json: scale must be between 0.1 and 10")
    speeds = check_clip_speeds(pack.get("clip_speeds_m_s"), report)
    if pack.get("action_style", "realistic") not in action_set.STYLES:
        report.error("character.json: action_style must be realistic or animated")
    roles = pack.get("roles", {})
    if not isinstance(roles, dict) or not roles:
        report.error("character.json: roles must name at least one role")
        return
    for name, role in roles.items():
        what = f"role {name}"
        if name not in ROLES:
            report.error(f"{what}: the roles are {', '.join(ROLES)}")
            continue
        kit = inside(root, role.get("kit", ""), report, what + " kit")
        if kit is not None:
            clips = check_kit(kit, report, what)
            if "actions" in role:
                try:
                    pin = role["actions"]
                    action_set.require(isinstance(pin, dict) and set(pin) == {"file", "sha256"}
                                       and isinstance(pin["file"], str)
                                       and len(pin["file"]) <= 200
                                       and not any(c in pin["file"] for c in ":\0")
                                       and all(p not in ("", ".") for p in pin["file"].split("/")),
                                       "invalid action pin")
                    path = inside(root, pin["file"], report, what + " actions")
                    if path is not None:
                        action_set.require(path.stat().st_size <= 4 << 20 and
                                           sha256(path) == pin["sha256"], "action hash mismatch")
                        action_set.validate(action_set.read(path), kit,
                                            role.get("hand", "grip_r"))
                except (OSError, ValueError, KeyError, TypeError, IndexError, OverflowError) as error:
                    report.error(f"{what}: invalid actions: {error}")
            for clip in LOCOMOTION_CLIPS:
                if clip in clips and clip not in speeds:
                    report.error(f"{what}: the kit has a {clip} clip but character.json gives no "
                                 f"clip_speeds_m_s.{clip}; its feet would slide")
        if "albedo" not in role and ("normal" in role or "orm" in role):
            report.error(f"{what}: normal and orm need an albedo")
        for key in TEXTURES:
            if key not in role:
                if key != "orm":
                    report.warn(f"{what}: no {key} texture; the body is drawn flat")
                continue
            path = inside(root, role[key], report, f"{what} {key}")
            if path is not None:
                check_texture(path, report, f"{what} {key}", key)
        if name == "player":
            check_head_hidden(role.get("head_hidden"), report, what)
            if "hand" in role and not (isinstance(role["hand"], str) and ID.match(role["hand"])):
                report.error(f"{what}: hand must be the id of a socket of the kit")


def check_creature(root: Path, species: str, own: dict, report: Report) -> None:
    what = f"species {species}"
    for key in ("mesh", "idle_clip", "walk_clip", *TEXTURES, "gait"):
        if key not in own:
            if key == "orm":
                continue
            report.error(f"{what}: the own entry has no '{key}'")
            continue
        path = inside(root, own[key], report, f"{what} {key}")
        if path is None:
            continue
        if key in TEXTURES:
            check_texture(path, report, f"{what} {key}", key)
        if key == "gait":
            try:
                gait = json.loads(path.read_text(encoding="utf-8"))
            except ValueError as error:
                report.error(f"{what}: {own[key]} is not JSON: {error}")
                continue
            if species not in gait.get("species", {}):
                report.error(f"{what}: {own[key]} has no entry for '{species}' under 'species'")
    clips = own.get("clips", {})
    for clip, file in clips.items():
        if clip not in FLIGHT_CLIPS:
            report.error(f"{what}: clips has unknown clip '{clip}'")
        else:
            inside(root, file, report, f"{what} clip {clip}")
    if clips:
        for clip in FLIGHT_CLIPS:
            if clip not in clips:
                report.warn(f"{what}: no '{clip}' clip; a neighbouring flight clip is drawn")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    sub = parser.add_subparsers(dest="what", required=True)
    kit = sub.add_parser("kit")
    kit.add_argument("manifest", type=Path)
    character = sub.add_parser("character")
    character.add_argument("pack", type=Path)
    character.add_argument("--races", type=Path)
    creature = sub.add_parser("creature")
    creature.add_argument("pack", type=Path)
    creature.add_argument("species")
    creature.add_argument("--own", type=Path, help="JSON file holding the own entry")
    creature.add_argument(
        "--presentation",
        type=Path,
        default=Path(__file__).resolve().parents[1] / "data/common/creatures/presentation.json",
    )
    args = parser.parse_args()
    report = Report()
    if args.what == "kit":
        check_kit(args.manifest, report, args.manifest.name)
    elif args.what == "character":
        check_character(args.pack, args.races, report)
    else:
        if args.own is not None:
            own = json.loads(args.own.read_text(encoding="utf-8"))
        else:
            row = json.loads(args.presentation.read_text(encoding="utf-8")).get("species", {}).get(args.species)
            own = (row or {}).get("own")
        if not isinstance(own, dict):
            report.error(f"species {args.species}: there is no own entry to check against")
        else:
            check_creature(args.pack, args.species, own, report)
    for line in report.errors:
        print("error:", line)
    for line in report.warnings:
        print("warning:", line)
    print(f"{len(report.errors)} errors, {len(report.warnings)} warnings")
    return 1 if report.errors else 0


if __name__ == "__main__":
    sys.exit(main())
