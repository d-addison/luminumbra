#!/usr/bin/env python3
"""Checks hands and held items against the shared hand standard (#3053).

Every playable people keeps its own hands, but one tool and one movement must fit all of them.
The numbers and joint names are in tools/assets/hand_standard.json. This tool measures and says,
in plain words, what breaks the standard.

    python3 -I -B tools/assets/hand_standard.py MODEL.glb [MODEL.glb ...]
    python3 -I -B tools/assets/hand_standard.py --people lowhead=DIR --people dipsnout=DIR
    python3 -I -B tools/assets/hand_standard.py MODEL.glb --item ITEM.json [--item-model ITEM.glb]
    python3 -I -B tools/assets/hand_standard.py --item ITEM.json --item-model ITEM.glb

MODEL.glb is a character model or just its skeleton. --people RACE=DIR checks the model that the
recipe tools/assets/character_kits/RACE.json names inside DIR, and says which playable people of
data/common/game/races.json was left out.

ITEM.json is either a grip sheet or an item contract:

* a grip sheet (schema luminumbra.item_grip.v1) names the model, the grip sockets and the
  controls (a trigger, a switch) of one item,
* an item contract (tools/assets/item_contract.schema.json) already names the grip socket of each
  action, the part held there and its controls; the grips and controls are taken from it.

Either way the model is read with item_geometry.Scene, the reader the contract checks use, and a
skeleton is read with the GLB reader of tools/blender/validate_glb.py.

--legacy-names accepts the digit names index/middle/ring of the first delivered hands as the
pointer, the hold and its follower. That is reported as a note: the standard names are the ones
the tool model data will use. --measure prints the measured numbers as well.

Exit status 1 when anything breaks the standard, 2 for a file that cannot be read.
"""

from __future__ import annotations

import argparse
import json
import math
import re
import sys
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(HERE))
sys.path.insert(1, str(ROOT / "tools" / "blender"))

import character_kit  # noqa: E402
import item_geometry  # noqa: E402
import validate_glb  # noqa: E402

STANDARD = HERE / "hand_standard.json"
RACES = ROOT / "data" / "common" / "game" / "races.json"
STANDARD_SCHEMA = "luminumbra.hand_standard.v1"
SHEET_SCHEMA = "luminumbra.item_grip.v1"
SIDES = {"r": "right", "l": "left"}


class Unreadable(Exception):
    pass


def load_standard(path: Path = STANDARD) -> dict:
    std = json.loads(Path(path).read_text(encoding="utf-8"))
    if std.get("schema") != STANDARD_SCHEMA:
        raise Unreadable(f"{path}: not a {STANDARD_SCHEMA} file")
    return std


class Findings:
    """What breaks the standard (faults) and what only needs saying (notes)."""

    def __init__(self):
        self.faults: list[str] = []
        self.notes: list[str] = []

    def fault(self, text: str) -> None:
        self.faults.append(text)

    def note(self, text: str) -> None:
        self.notes.append(text)


# ---------------------------------------------------------------- skeleton

class Skeleton:
    """Bind-pose joints of a glTF file: world matrices by node name."""

    def __init__(self, document: dict):
        nodes = document.get("nodes", [])
        parent = {}
        for index, node in enumerate(nodes):
            for child in node.get("children", []):
                parent[child] = index
        self.world: dict[str, np.ndarray] = {}
        cache: dict[int, np.ndarray] = {}

        def matrix(index: int, depth: int = 0) -> np.ndarray:
            if index in cache:
                return cache[index]
            if depth > len(nodes):
                raise Unreadable("the node hierarchy loops")
            node = nodes[index]
            if "matrix" in node:
                local = np.array(node["matrix"], dtype=float).reshape(4, 4).T
            else:
                local = np.eye(4)
                rot = np.array(node.get("rotation", [0, 0, 0, 1]), dtype=float)
                local[:3, :3] = (item_geometry.rotation(rot / np.linalg.norm(rot))
                                 * np.array(node.get("scale", [1, 1, 1]), dtype=float))
                local[:3, 3] = node.get("translation", [0, 0, 0])
            above = matrix(parent[index], depth + 1) if index in parent else np.eye(4)
            cache[index] = above @ local
            return cache[index]

        for index, node in enumerate(nodes):
            name = node.get("name")
            if name and name not in self.world:  # detail levels repeat names: the first wins
                self.world[name] = matrix(index)

    @classmethod
    def from_glb(cls, path: Path) -> "Skeleton":
        try:
            document, _ = validate_glb.parse_glb(Path(path))
        except (OSError, validate_glb.GlbError) as error:
            raise Unreadable(f"{path}: {error}") from error
        return cls(document)

    def has(self, name: str) -> bool:
        return name in self.world

    def point(self, name: str) -> np.ndarray:
        return self.world[name][:3, 3] * 1000.0  # millimetres

    def frame(self, name: str) -> np.ndarray:
        rot = self.world[name][:3, :3]
        return rot / np.linalg.norm(rot, axis=0)


def mirror_x(vector) -> np.ndarray:
    return np.array([-vector[0], vector[1], vector[2]], dtype=float)


def mirror_rotation(rot: np.ndarray) -> np.ndarray:
    flip = np.diag([-1.0, 1.0, 1.0])
    return flip @ rot @ flip


def angle_between(a: np.ndarray, b: np.ndarray) -> float:
    """Smallest turn in degrees from rotation matrix a to rotation matrix b."""
    cosine = (np.trace(a.T @ b) - 1.0) / 2.0
    return math.degrees(math.acos(max(-1.0, min(1.0, float(cosine)))))


def _triple(vector) -> str:
    return "(" + ", ".join(f"{v:.1f}" for v in vector) + ")"


# ---------------------------------------------------------------- bone names

def group_bones(std: dict, side: str, legacy: bool) -> dict[str, list[str]]:
    """Bone names of each working group's own chain for one side."""
    main = std["legacy_names"]["main"] if legacy else {}
    return {group: [f"{main.get(group, group)}_{n}_{side}" for n in (1, 2, 3)]
            for group in std["groups"]}


def follower_chains(skeleton: Skeleton, std: dict, side: str, legacy: bool) -> dict[str, list[list[str]]]:
    """Extra digits that follow a group: hold_f1_1_r ... (legacy names: the ring digit)."""
    found: dict[str, list[list[str]]] = {group: [] for group in std["groups"]}
    pattern = re.compile(rf"^({'|'.join(std['groups'])})_f(\d+)_([123])_{side}$")
    chains: dict[tuple[str, str], dict[int, str]] = {}
    for name in skeleton.world:
        match = pattern.match(name)
        if match:
            chains.setdefault((match[1], match[2]), {})[int(match[3])] = name
    for (group, _), segments in sorted(chains.items()):
        if sorted(segments) == [1, 2, 3]:
            found[group].append([segments[n] for n in (1, 2, 3)])
    if legacy:
        for group, bases in std["legacy_names"]["followers"].items():
            for base in bases:
                chain = [f"{base}_{n}_{side}" for n in (1, 2, 3)]
                if all(skeleton.has(bone) for bone in chain):
                    found[group].append(chain)
    return found


def chain_length_mm(skeleton: Skeleton, chain: list[str]) -> float:
    points = [skeleton.point(bone) for bone in chain if skeleton.has(bone)]
    return float(sum(np.linalg.norm(b - a) for a, b in zip(points, points[1:])))


# ---------------------------------------------------------------- hands

def measure_hand(skeleton: Skeleton, std: dict, side: str, legacy: bool) -> dict:
    """The numbers the standard talks about, for one hand; absent ones are left out."""
    joints = {key: pattern.format(side=side) for key, pattern in std["joints"].items()}
    out: dict = {}
    grip = None
    if all(skeleton.has(joints[k]) for k in ("forearm", "wrist", "grip")):
        forearm = skeleton.frame(joints["forearm"])
        grip = skeleton.point(joints["grip"])
        out["grip_offset_mm"] = forearm.T @ (grip - skeleton.point(joints["wrist"]))
        out["grip_rotation"] = forearm.T @ skeleton.frame(joints["grip"])
    bones = group_bones(std, side, legacy)
    followers = follower_chains(skeleton, std, side, legacy)
    roots = [chain[0] for group in ("pointer", "hold")
             for chain in [bones[group]] + followers[group] if skeleton.has(chain[0])]
    if len(roots) >= 2:
        points = [skeleton.point(root) for root in roots]
        out["palm_width_mm"] = max(float(np.linalg.norm(a - b))
                                   for i, a in enumerate(points) for b in points[i + 1:])
    for group in ("pointer", "thumb"):
        if grip is not None and all(skeleton.has(b) for b in bones[group]):
            root = skeleton.point(bones[group][0])
            out[f"{group}_reach_mm"] = (float(np.linalg.norm(root - grip))
                                        + chain_length_mm(skeleton, bones[group]))
    lengths = [chain_length_mm(skeleton, chain) for chain in [bones["hold"]] + followers["hold"]
               if all(skeleton.has(bone) for bone in chain)]
    if lengths:
        out["hold_chain_mm"] = min(lengths)
    return out


def check_hand(skeleton: Skeleton, std: dict, who: str, side: str, legacy: bool,
               findings: Findings) -> dict:
    where = f"{who}, {SIDES[side]} hand"
    joints = {key: pattern.format(side=side) for key, pattern in std["joints"].items()}
    for key, bone in joints.items():
        if not skeleton.has(bone):
            findings.fault(f"{where}: {bone} is missing. {std['joint_roles'][key]}")
    bones = group_bones(std, side, legacy)
    for group, chain in bones.items():
        absent = [bone for bone in chain if not skeleton.has(bone)]
        if absent:
            findings.fault(f"{where}: the {group} group is incomplete, {', '.join(absent)} "
                           f"missing. {std['groups'][group]['role']}")
    if legacy and not skeleton.has(f"pointer_1_{side}") and skeleton.has(bones["pointer"][0]):
        findings.note(f"{where}: uses the old digit names index/middle/ring; the standard names "
                      "are pointer_1..3 and hold_1..3, extra digits hold_f1_1..3.")
    numbers = measure_hand(skeleton, std, side, legacy)

    grip = std["grip_point"]
    if "grip_offset_mm" in numbers:
        want = np.array(grip["offset_from_wrist_mm"], dtype=float)
        want = want if side == "r" else mirror_x(want)
        got = numbers["grip_offset_mm"]
        gap = float(np.linalg.norm(got - want))
        if gap > grip["position_tolerance_mm"]:
            findings.fault(
                f"{where}: {joints['grip']} sits {gap:.1f} mm from the standard place "
                f"(measured {_triple(got)} mm from the wrist in forearm axes, the standard has "
                f"{_triple(want)}; at most {grip['position_tolerance_mm']:g} mm allowed). "
                "A tool would sit differently in this hand.")
        want_rot = np.array(grip["rotation_in_forearm"], dtype=float).reshape(3, 3)
        want_rot = want_rot if side == "r" else mirror_rotation(want_rot)
        turn = angle_between(want_rot, numbers["grip_rotation"])
        if turn > grip["direction_tolerance_deg"]:
            findings.fault(
                f"{where}: {joints['grip']} points {turn:.1f} degrees away from the standard "
                f"direction relative to the forearm (at most {grip['direction_tolerance_deg']:g}).")
    palm = std["palm"]
    if "palm_width_mm" in numbers:
        width = numbers["palm_width_mm"]
        off = (width - palm["width_mm"]) / palm["width_mm"]
        if abs(off) > palm["tolerance"]:
            findings.fault(
                f"{where}: the palm is {width:.1f} mm wide across the digit roots, "
                f"{abs(off) * 100:.0f} % {'wider' if off > 0 else 'narrower'} than the standard "
                f"{palm['width_mm']:g} mm (at most {palm['tolerance'] * 100:.0f} % either way).")
    high = std["control_reach_mm"][1]
    reach = numbers.get("pointer_reach_mm")
    if reach is not None and reach < high:
        findings.fault(f"{where}: the pointer stretches only {reach:.0f} mm from the grip point; "
                       f"a control {high:g} mm away is out of its reach.")
    wrap = std["round_grip_mm"][1] * math.pi * std["hold_wrap_fraction"]
    chain = numbers.get("hold_chain_mm")
    if chain is not None and chain < wrap:
        findings.fault(f"{where}: the shortest hold digit is {chain:.0f} mm long; it cannot close "
                       f"around a {std['round_grip_mm'][1]:g} mm round grip (needs {wrap:.0f} mm).")
    return numbers


def check_skeleton(skeleton: Skeleton, std: dict, who: str,
                   legacy: bool = False) -> tuple[Findings, dict]:
    findings = Findings()
    numbers = {side: check_hand(skeleton, std, who, side, legacy, findings) for side in SIDES}
    return findings, numbers


# ---------------------------------------------------------------- items

def read_sheet(path: Path, model: Path | None = None) -> dict:
    """An item's grip data from a grip sheet or from an item contract."""
    try:
        document = item_geometry.decode(Path(path).read_bytes())
    except (OSError, ValueError) as error:
        raise Unreadable(f"{path}: {error}") from error
    if document.get("schema") == SHEET_SCHEMA:
        sheet = dict(document)
        if model is None and "model" in sheet:
            model = Path(path).parent / sheet["model"]
    elif isinstance(document.get("actions"), dict) and isinstance(document.get("parts"), dict):
        sheet = sheet_from_contract(document)
    else:
        raise Unreadable(f"{path}: neither a {SHEET_SCHEMA} sheet nor an item contract")
    if model is None:
        raise Unreadable(f"{path}: no model named; pass --item-model")
    sheet["model_path"] = Path(model)
    sheet.setdefault("id", Path(path).stem)
    return sheet


def sheet_from_contract(contract: dict) -> dict:
    """Grips and controls of an item contract: what each action holds, and its controls."""
    parts = contract["parts"]
    grips: dict[str, dict] = {}
    for action in contract["actions"].values():
        for hold in action.get("holds", []):
            grips.setdefault(hold["socket"], {"socket": hold["socket"], "kind": "auto",
                                              "parts": [parts[hold["part"]]["surface"]]})
    first = next(iter(grips), "grip_r")
    controls = [{"id": key, "node": parts[control["part"]]["surface"], "socket": first,
                 "digit": "thumb" if control["probe"].startswith("thumb") else "pointer"}
                for key, control in sorted(contract.get("controls", {}).items())]
    return {"schema": SHEET_SCHEMA, "id": contract.get("id", "item"),
            "grips": list(grips.values()), "controls": controls}


class ItemModel:
    """World triangles of the meshes of an item model, by node, in millimetres."""

    def __init__(self, path: Path):
        try:
            self.scene = item_geometry.Scene(Path(path).read_bytes())
        except (OSError, item_geometry.Invalid, KeyError, ValueError) as error:
            raise Unreadable(f"{path}: {error}") from error
        self.cache: dict[str, np.ndarray] = {}

    def socket(self, name: str):
        if name not in self.scene.nodes:
            return None
        return self.scene.bind_world[name][:3, 3] * 1000.0

    def mesh_nodes(self, ignore: tuple[str, ...]) -> list[str]:
        return [n for n, node in self.scene.nodes.items()
                if "mesh" in node and not n.startswith(ignore)]

    def triangles(self, name: str) -> np.ndarray:
        if name not in self.cache:
            local = self.scene.triangles(name)
            world = self.scene.bind_world[name]
            self.cache[name] = (local.reshape(-1, 3) @ world[:3, :3].T
                                + world[:3, 3]).reshape(-1, 3, 3) * 1000.0
        return self.cache[name]


def cut(triangles: np.ndarray, origin: np.ndarray, axis: np.ndarray) -> np.ndarray:
    """Points where triangle edges pass through the plane at origin with normal axis."""
    dist = (triangles - origin) @ axis
    points = []
    for a, b in ((0, 1), (1, 2), (2, 0)):
        da, db = dist[:, a], dist[:, b]
        crossing = (da * db) < 0
        t = da[crossing] / (da[crossing] - db[crossing])
        points.append(triangles[crossing, a]
                      + t[:, None] * (triangles[crossing, b] - triangles[crossing, a]))
    return np.concatenate(points)


def handle_axis(points: np.ndarray, origin: np.ndarray, radius: float) -> np.ndarray:
    near = points[np.linalg.norm(points - origin, axis=1) <= radius]
    if len(near) < 3:
        near = points
    _, _, rows = np.linalg.svd(near - near.mean(axis=0), full_matrices=False)
    return rows[0]


def section_of(model: ItemModel, nodes: list[str], origin: np.ndarray, axis,
               std: dict) -> dict | None:
    """Outer envelope of the parts across the handle at the grip point: major and minor in mm.

    Only what lies within section_radius_mm of the grip point counts: a bow or frame bar further
    out is not part of what the hand closes around."""
    if not nodes:
        return None
    every = np.concatenate([model.triangles(n) for n in nodes])
    if axis is not None:
        direction = np.array(axis, dtype=float) / np.linalg.norm(axis)
    else:
        direction = handle_axis(every.reshape(-1, 3), origin, std["item"]["axis_radius_mm"])
    points = cut(every, origin, direction)
    if len(points) < 3:
        return None
    flat = points - origin
    flat = flat - np.outer(flat @ direction, direction)
    flat = flat[np.linalg.norm(flat, axis=1) <= std["item"]["section_radius_mm"]]
    if len(flat) < 3:
        return None
    # The thinnest width over all directions, and the extent across it. A principal-axis box
    # would report a square section along its diagonal, 1.4 times too wide.
    _, _, rows = np.linalg.svd(flat - flat.mean(axis=0), full_matrices=False)
    plane = np.stack([flat @ rows[0], flat @ rows[1]], axis=1)
    best = None
    for degrees in np.arange(0.0, 180.0, 0.5):
        angle = math.radians(degrees)
        thin = np.array([math.cos(angle), math.sin(angle)])
        wide = np.array([-thin[1], thin[0]])
        low, high = plane @ thin, plane @ wide
        width = float(low.max() - low.min())
        if best is None or width < best[0]:
            best = (width, float(high.max() - high.min()),
                    float(np.hypot((low.max() + low.min()) / 2, (high.max() + high.min()) / 2)))
    return {"major_mm": max(best[:2]), "minor_mm": min(best[:2]), "centre_off_mm": best[2]}


def grip_kind(section: dict, std: dict, kind: str) -> str:
    if kind in ("round", "flat"):
        return kind
    wide = section["major_mm"] >= std["item"]["flat_ratio"] * section["minor_mm"]
    return "flat" if section["minor_mm"] <= std["flat_part_mm"][1] and wide else "round"


def check_item(sheet: dict, std: dict, hands: dict | None = None) -> tuple[Findings, dict]:
    """hands: optional measured numbers per side, to test the controls against that hand."""
    findings = Findings()
    numbers: dict = {"grips": {}, "controls": {}}
    model = ItemModel(sheet["model_path"])
    who = f"item {sheet['id']}"
    ignore = tuple(sheet.get("ignore", std["item"]["ignore_prefixes"]))
    grips = sheet.get("grips", [])
    if not any(g["socket"] in ("grip_r", "grip_l") for g in grips):
        findings.fault(f"{who}: names no grip_r or grip_l, so no hand can hold it.")
    for grip in grips:
        socket = grip["socket"]
        if socket not in ("grip_r", "grip_l"):
            findings.fault(f"{who}: the grip socket {socket!r} is not grip_r or grip_l.")
            continue
        origin = model.socket(socket)
        if origin is None:
            findings.fault(f"{who}: the model has no {socket} node; the hand has nothing to meet.")
            continue
        listed = grip.get("parts")
        nodes = model.mesh_nodes(ignore) if listed is None else [
            n for n in listed if n in model.scene.nodes]
        for node in sorted(set(listed or []) - set(nodes)):
            findings.fault(f"{who}: the part {node!r} held at {socket} is not in the model.")
        section = section_of(model, nodes, origin, grip.get("axis"), std)
        if section is None:
            findings.fault(f"{who}: nothing of the item lies across the handle at {socket}; "
                           "the grip point is not on the handle.")
            continue
        kind = grip_kind(section, std, grip.get("kind", "auto"))
        numbers["grips"][socket] = dict(section, kind=kind)
        if section["centre_off_mm"] > section["major_mm"] / 2:
            findings.fault(
                f"{who}: {socket} is {section['centre_off_mm']:.0f} mm beside the middle of the "
                f"handle, which is {section['major_mm']:.0f} mm across; the grip point must lie in it.")
            continue
        if kind == "round":
            low, high = std["round_grip_mm"]
            for label, value in (("thinnest", section["minor_mm"]), ("widest", section["major_mm"])):
                if not low <= value <= high:
                    findings.fault(
                        f"{who}: the grip at {socket} is {section['major_mm']:.1f} x "
                        f"{section['minor_mm']:.1f} mm; its {label} side is outside the round-grip "
                        f"range {low:g}-{high:g} mm. "
                        + ("Hands cannot close fully around it." if value < low
                           else "Hands cannot close around it."))
                    break
        else:
            low, high = std["flat_part_mm"]
            if not low <= section["minor_mm"] <= high:
                findings.fault(
                    f"{who}: the flat part at {socket} is {section['minor_mm']:.1f} mm thick, "
                    f"outside {low:g}-{high:g} mm that thumb side and pointer can pinch.")
    for control in sheet.get("controls", []):
        node = control["node"]
        label = control.get("id", node)
        socket = control.get("socket", "grip_r")
        origin = model.socket(socket)
        if node not in model.scene.nodes or "mesh" not in model.scene.nodes[node] or origin is None:
            findings.fault(f"{who}: control {label!r} cannot be located "
                           f"(node {node!r} or socket {socket!r} missing).")
            continue
        points = model.triangles(node).reshape(-1, 3)
        distance = float(np.linalg.norm((points.max(axis=0) + points.min(axis=0)) / 2 - origin))
        numbers["controls"][label] = distance
        digit = control.get("digit", "pointer")
        if digit not in ("pointer", "thumb"):
            findings.fault(f"{who}: control {label!r} names the digit {digit!r}; "
                           "controls are worked by the pointer or the thumb.")
            continue
        if digit == "pointer":
            low, high = std["control_reach_mm"]
            if not low <= distance <= high:
                findings.fault(
                    f"{who}: control {label!r} is {distance:.1f} mm from {socket}; the pointer "
                    f"reaches {low:g}-{high:g} mm without the holders opening. "
                    + ("Too close: the pointer lands on the holders." if distance < low
                       else "Too far: the holders would have to open."))
        reach = (hands or {}).get(socket[-1], {}).get(f"{digit}_reach_mm")
        if reach is not None and distance > reach:
            findings.fault(f"{who}: control {label!r} is {distance:.0f} mm from {socket}, further "
                           f"than the {digit} of this hand stretches ({reach:.0f} mm).")
    return findings, numbers


# ---------------------------------------------------------------- command line

def people_models(entries: list[str]) -> list[tuple[str, Path]]:
    """RACE=FOLDER entries: the model of a people is the file its recipe names, inside FOLDER."""
    races = json.loads(RACES.read_text(encoding="utf-8"))["races"]
    models = []
    for entry in entries:
        race, _, folder = entry.partition("=")
        if race not in races or not folder:
            raise Unreadable(f"{entry!r}: use RACE=FOLDER with a race of {RACES.name}")
        models.append((race, Path(folder) / character_kit.load_recipe(race)["glb"]))
    return models


def unchecked_playable(checked: set[str]) -> list[str]:
    races = json.loads(RACES.read_text(encoding="utf-8"))["races"]
    return sorted(race for race, row in races.items() if row.get("selectable") and race not in checked)


def report(label: str, findings: Findings, out) -> None:
    for text in findings.notes:
        print(f"note: {text}", file=out)
    for text in findings.faults:
        print(f"FAIL: {text}", file=out)
    if not findings.faults:
        print(f"ok: {label} keeps the hand standard.", file=out)


def main(argv: list[str] | None = None, out=None) -> int:
    out = out or sys.stdout
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("models", nargs="*", type=Path, help="character model or skeleton (.glb)")
    parser.add_argument("--people", action="append", default=[], metavar="RACE=FOLDER",
                        help="a people of races.json and the folder holding its delivered model")
    parser.add_argument("--item", type=Path, help="grip sheet or item contract (.json)")
    parser.add_argument("--item-model", type=Path, help="the item model (.glb)")
    parser.add_argument("--legacy-names", action="store_true",
                        help="read index/middle/ring as pointer/hold")
    parser.add_argument("--standard", type=Path, default=STANDARD)
    parser.add_argument("--measure", action="store_true", help="also print the measured numbers")
    args = parser.parse_args(argv)
    if not (args.models or args.people or args.item):
        parser.error("give a model, --people or --item")
    failed = False
    try:
        std = load_standard(args.standard)
        subjects = [(m.stem, m) for m in args.models] + people_models(args.people)
        hands: dict = {}
        for label, path in subjects:
            findings, hands = check_skeleton(Skeleton.from_glb(path), std, label, args.legacy_names)
            report(label, findings, out)
            failed |= bool(findings.faults)
            if args.measure:
                for side, row in hands.items():
                    print(f"  {label} {SIDES[side]}: " + ", ".join(
                        f"{k}={_triple(v) if k == 'grip_offset_mm' else f'{v:.1f}'}"
                        for k, v in row.items() if k != "grip_rotation"), file=out)
        for race in unchecked_playable({label for label, _ in subjects}) if args.people else []:
            print(f"note: the playable people {race} was not checked.", file=out)
        if args.item:
            sheet = read_sheet(args.item, args.item_model)
            findings, numbers = check_item(sheet, std, hands if len(subjects) == 1 else None)
            report(f"item {sheet['id']}", findings, out)
            failed |= bool(findings.faults)
            if args.measure:
                for socket, row in numbers["grips"].items():
                    print(f"  {sheet['id']} {socket}: {row['major_mm']:.1f} x "
                          f"{row['minor_mm']:.1f} mm ({row['kind']})", file=out)
                for label, distance in numbers["controls"].items():
                    print(f"  {sheet['id']} control {label}: {distance:.1f} mm from the grip point",
                          file=out)
    except Unreadable as error:
        print(f"cannot read: {error}", file=sys.stderr)
        return 2
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
