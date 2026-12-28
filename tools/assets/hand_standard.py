#!/usr/bin/env python3
"""Checks hands and held items against the shared hand standard (#3053).

Every playable people keeps its own hands, but one tool and one movement must fit all of them.
The numbers and joint names are in tools/assets/hand_standard.json. This tool measures and says,
in plain words, what breaks the standard.

    python3 -I -B tools/assets/hand_standard.py MODEL.glb [MODEL.glb ...]
    python3 -I -B tools/assets/hand_standard.py --people lowhead=DIR --people dipsnout=DIR
    python3 -I -B tools/assets/hand_standard.py MODEL.glb --item ITEM.json [--item-model ITEM.glb]
    python3 -I -B tools/assets/hand_standard.py --item ITEM.json --item-model ITEM.glb

MODEL.glb is a character model with its skinned mesh (a file with joints only fails). --people RACE=DIR checks the model that the
recipe tools/assets/character_kits/RACE.json names inside DIR, and says which playable people of
data/common/game/races.json was left out.

ITEM.json is either a grip sheet or an item contract:

* a grip sheet (schema luminumbra.item_grip.v1) names the model, the grip sockets and the
  controls (a trigger, a switch) of one item,
* an item contract (tools/assets/item_contract.schema.json) already names the grip socket of each
  action, the part held there and its controls; the grips and controls are taken from it.

Either way the item model is read with item_geometry.Scene, the reader the contract checks use.
A character model is read with the GLB reader of tools/blender/validate_glb.py: its joints in the
node pose, its skin and all its full-detail skinned mesh nodes (not the *_lod1 and up) in that same
rest pose.

--legacy-names accepts the digit names index/middle/ring of the first delivered hands as the
pointer, the hold and its follower. That is reported as a note: the standard names are the ones
the tool model data will use. --measure prints the measured numbers as well.

Exit status 0 when the standard is kept, 1 when anything breaks it, 2 for a file or an item
description that cannot be read.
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


def within(std: dict, value: float, low: float = -math.inf, high: float = math.inf) -> bool:
    """Whether value lies in [low, high]. Every limit of the standard is compared here, with the
    slack std["compare_slack"] (mm or degrees) that float32 files need: 45 mm is stored as
    45.000002, and a part of exactly 12 mm must still be a flat part."""
    slack = std["compare_slack"]
    return low - slack <= value <= high + slack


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
    """Bind-pose joints of a glTF file: world matrices by node name.

    A node with a rotation that is not a unit quaternion (zero, NaN), a zero scale or a number
    that is not finite is refused: a file like that has no pose to measure."""

    def __init__(self, document: dict):
        nodes = document.get("nodes", [])
        parent = {}
        for index, node in enumerate(nodes):
            for child in node.get("children", []):
                parent[child] = index
        self.nodes = nodes
        self.skin_joints = {j for skin in document.get("skins", []) for j in skin.get("joints", [])}
        self.by_index: dict[int, np.ndarray] = {}

        def local(index: int) -> np.ndarray:
            node = nodes[index]
            where = f"node {node.get('name', index)!r}"
            matrix = np.eye(4)
            if "matrix" in node:
                values = self._numbers(node["matrix"], 16, f"{where}: matrix")
                matrix = values.reshape(4, 4).T
                if abs(np.linalg.det(matrix[:3, :3])) < 1e-12:
                    raise Unreadable(f"{where}: the matrix has a zero scale")
                return matrix
            rot = self._numbers(node.get("rotation", [0, 0, 0, 1]), 4, f"{where}: rotation")
            length = float(np.linalg.norm(rot))
            if abs(length - 1.0) > 1e-3:
                raise Unreadable(f"{where}: the rotation {rot.tolist()} is not a unit quaternion "
                                 f"(length {length:g})")
            scale = self._numbers(node.get("scale", [1, 1, 1]), 3, f"{where}: scale")
            if (np.abs(scale) < 1e-9).any():
                raise Unreadable(f"{where}: the scale {scale.tolist()} has a zero")
            matrix[:3, :3] = item_geometry.rotation(rot / length) * scale
            matrix[:3, 3] = self._numbers(node.get("translation", [0, 0, 0]), 3,
                                          f"{where}: translation")
            return matrix

        def world(index: int, depth: int = 0) -> np.ndarray:
            if index in self.by_index:
                return self.by_index[index]
            if depth > len(nodes):
                raise Unreadable("the node hierarchy loops")
            above = world(parent[index], depth + 1) if index in parent else np.eye(4)
            self.by_index[index] = above @ local(index)
            return self.by_index[index]

        candidates: dict[str, list[int]] = {}
        for index, node in enumerate(nodes):
            world(index)
            if node.get("name"):
                candidates.setdefault(node["name"], []).append(index)
        # A name used by several nodes means the skin's own joint, when exactly one of them is.
        self.index: dict[str, int] = {}
        self.ambiguous: dict[str, int] = {}
        for name, found in candidates.items():
            joints = [i for i in found if i in self.skin_joints]
            self.index[name] = joints[0] if len(joints) == 1 else found[0]
            if len(found) > 1 and len(joints) != 1:
                self.ambiguous[name] = len(found)
        self.world: dict[str, np.ndarray] = {n: self.by_index[i] for n, i in self.index.items()}

    @staticmethod
    def _numbers(values, count: int, what: str) -> np.ndarray:
        try:
            array = np.array(values, dtype=float)
        except (TypeError, ValueError):
            array = np.array([math.nan])
        if array.shape != (count,) or not np.isfinite(array).all():
            raise Unreadable(f"{what} is not {count} finite numbers")
        return array

    @classmethod
    def from_glb(cls, path: Path) -> "Skeleton":
        return Model.from_glb(path).skeleton

    def has(self, name: str) -> bool:
        return name in self.world

    def point(self, name: str) -> np.ndarray:
        return self.world[name][:3, 3] * 1000.0  # millimetres

    def frame(self, name: str) -> np.ndarray:
        rot = self.world[name][:3, :3]
        return rot / np.linalg.norm(rot, axis=0)


class Model:
    """A character model: the glTF document, its binary part and the skeleton read from it."""

    def __init__(self, document: dict, blob: bytes | None = None):
        self.document = document
        self.blob = blob
        self.skeleton = Skeleton(document)

    @classmethod
    def from_glb(cls, path: Path) -> "Model":
        try:
            document, blob = validate_glb.parse_glb(Path(path))
        except (OSError, validate_glb.GlbError) as error:
            raise Unreadable(f"{path}: {error}") from error
        return cls(document, blob)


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


def anatomical_frame(skeleton: Skeleton, std: dict, side: str) -> np.ndarray | None:
    """The hand's own axes (columns x, y, z), the same for any roll of the forearm bone.

    y runs up the forearm: the axis of the forearm bone that lies along forearm to wrist, so a bone
    rolled about its length gives the same y. z is the body's forward direction (the model root's
    axis named in the standard) taken across y, and x completes the right-handed set. The left
    hand is built the same way; its x then runs the other way, so a left hand that is the mirror
    of the right measures the same numbers with x negated."""
    joints = {key: pattern.format(side=side) for key, pattern in std["joints"].items()}
    along = skeleton.point(joints["forearm"]) - skeleton.point(joints["wrist"])
    if float(np.linalg.norm(along)) < 1e-6:
        return None
    bone = skeleton.frame(joints["forearm"])
    along = along / np.linalg.norm(along)
    column = int(np.argmax(np.abs(bone.T @ along)))
    y = bone[:, column] * (1.0 if bone[:, column] @ along >= 0 else -1.0)
    spec = std["anatomical_frame"]
    body = skeleton.frame(spec["root"]) if skeleton.has(spec["root"]) else np.eye(3)
    forward = body @ np.array(spec["forward"], dtype=float)
    z = forward - (forward @ y) * y
    if float(np.linalg.norm(z)) < 0.1:
        return None
    z = z / np.linalg.norm(z)
    return np.stack([np.cross(y, z), y, z], axis=1)


# ---------------------------------------------------------------- bone names

def group_bones(skeleton: Skeleton, std: dict, side: str, legacy: bool) -> dict[str, list[str]]:
    """Bone names of each working group's own chain for one side.

    The standard names always count; with legacy the delivered names (index/middle) count too, and
    a hand that already has the standard names keeps them."""
    main = std["legacy_names"]["main"] if legacy else {}
    out = {}
    for group in std["groups"]:
        bases = [group] + ([main[group]] if group in main else [])
        base = next((b for b in bases if skeleton.has(f"{b}_1_{side}")), group)
        out[group] = [f"{base}_{n}_{side}" for n in (1, 2, 3)]
    return out


def follower_chains(skeleton: Skeleton, std: dict, side: str, legacy: bool
                    ) -> tuple[dict[str, list[list[str]]], list[list[str]]]:
    """Extra digits that follow a group (hold_f1_1_r ..., legacy: the ring digit), and the ones
    that lack a segment, as lists of the missing bones."""
    found: dict[str, list[list[str]]] = {group: [] for group in std["groups"]}
    broken: list[list[str]] = []
    pattern = re.compile(rf"^({'|'.join(std['groups'])})_f(\d+)_([123])_{side}$")
    chains: dict[tuple[str, str], list[str]] = {}
    for name in skeleton.world:
        match = pattern.match(name)
        if match:
            chains.setdefault((match[1], match[2]), []).append(name)
    candidates = [(group, [f"{group}_f{number}_{n}_{side}" for n in (1, 2, 3)])
                  for (group, number) in sorted(chains)]
    if legacy:
        candidates += [(group, [f"{base}_{n}_{side}" for n in (1, 2, 3)])
                       for group, bases in std["legacy_names"]["followers"].items()
                       for base in bases if skeleton.has(f"{base}_1_{side}")]
    for group, chain in candidates:
        missing = [bone for bone in chain if not skeleton.has(bone)]
        if missing:
            broken.append(missing)
        else:
            found[group].append(chain)
    return found, broken


def chain_length_mm(skeleton: Skeleton, chain: list[str]) -> float:
    points = [skeleton.point(bone) for bone in chain if skeleton.has(bone)]
    return float(sum(np.linalg.norm(b - a) for a, b in zip(points, points[1:])))


# ---------------------------------------------------------------- hands

def measure_hand(skeleton: Skeleton, std: dict, side: str, legacy: bool) -> dict:
    """The numbers the standard talks about, for one hand; absent ones are left out."""
    joints = {key: pattern.format(side=side) for key, pattern in std["joints"].items()}
    out: dict = {}
    frame = (anatomical_frame(skeleton, std, side)
             if all(skeleton.has(joints[k]) for k in ("forearm", "wrist")) else None)
    grip = None
    if frame is not None and skeleton.has(joints["grip"]):
        grip = skeleton.point(joints["grip"])
        out["grip_offset_mm"] = frame.T @ (grip - skeleton.point(joints["wrist"]))
        out["grip_rotation"] = frame.T @ skeleton.frame(joints["grip"])
    bones = group_bones(skeleton, std, side, legacy)
    followers, _ = follower_chains(skeleton, std, side, legacy)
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
        out["hold_chain_mm"] = max(lengths)
    return out


def palm_frame_point(skeleton: Skeleton, std: dict, side: str, frame: np.ndarray, bone: str
                     ) -> np.ndarray:
    """A bone's place in the palm frame, mm: origin at the standard grip point, forearm axes, the
    left hand mirrored in x so that it reads like a right hand."""
    wrist = skeleton.point(std["joints"]["wrist"].format(side=side))
    place = frame.T @ (skeleton.point(bone) - wrist)
    return (place if side == "r" else mirror_x(place)) - np.array(
        std["grip_point"]["offset_from_wrist_mm"], dtype=float)


def check_digits(skeleton: Skeleton, std: dict, where: str, side: str, bones: dict,
                 followers: dict, frame: np.ndarray, findings: Findings) -> None:
    """What a graspable hand is, in the palm frame (std["digits"]): every digit root lies in the
    window of its kind (fingers, thumb) and its chord, root to third joint, points within the
    limit of the reference direction; the roots are ordered pointer, holders, extra holders from
    the thumb side; the thumb is on the pointer's side. Number, length and shape are free."""
    def local(bone: str) -> np.ndarray:
        return palm_frame_point(skeleton, std, side, frame, bone)

    for group in std["groups"]:
        kind = "thumb" if group == "thumb" else "fingers"
        rule = std["digits"][kind]
        for chain in [bones[group]] + followers[group]:
            if not all(skeleton.has(bone) for bone in chain):
                continue
            root, middle, tip = (local(bone) for bone in chain)
            outside = [f"{axis} {root[i]:.0f} mm (window {rule['root_mm'][axis][0]:g} to "
                       f"{rule['root_mm'][axis][1]:g})" for i, axis in enumerate("xyz")
                       if not within(std, root[i], *rule["root_mm"][axis])]
            if outside:
                findings.fault(
                    f"{where}: {chain[0]} ({group}) lies outside the place of its digit kind in "
                    f"the palm frame: {', '.join(outside)}. The hand looks mirrored or turned "
                    "about the forearm, has this digit in another place, or its arm is bound in "
                    "another pose than the body rig's (the palm frame takes its forward "
                    f"direction from {std['anatomical_frame']['root']}).")
            chord = tip - root
            length = float(np.linalg.norm(chord))
            turn = min((math.degrees(math.acos(max(-1.0, min(1.0, float(
                chord @ np.array(ref) / np.linalg.norm(ref) / length))))) if length > 1e-9 else 180.0)
                for ref in rule["directions"])
            if not within(std, turn, high=rule["direction_limit_deg"]):
                findings.fault(
                    f"{where}: the {group} digit {chain[0]} to {chain[2]} points {turn:.0f} degrees "
                    f"away from the standard directions of its kind (at most "
                    f"{rule['direction_limit_deg']:g}); it does not close toward the grip.")
            path = float(np.linalg.norm(middle - root) + np.linalg.norm(tip - middle))
            if path > 1e-9 and not within(std, length / path, low=std["digits"]["min_chord_share"]):
                findings.fault(
                    f"{where}: the {group} digit {chain[0]} to {chain[2]} is folded: its end lies "
                    f"{length:.0f} mm from its root but its bones are {path:.0f} mm long (at least "
                    f"{std['digits']['min_chord_share'] * 100:.0f} % needed); a folded digit "
                    "cannot reach a control or close around a grip.")
    order = [("pointer", bones["pointer"][0])] + [("hold", bones["hold"][0])] + [
        ("hold follower", chain[0]) for chain in followers["hold"]]
    placed = [(label, bone, float(local(bone)[2])) for label, bone in order if skeleton.has(bone)]
    for (label_a, bone_a, a), (label_b, bone_b, b) in zip(placed, placed[1:]):
        if not a > b:
            findings.fault(
                f"{where}: the digit roots are in the wrong order along the hand: {bone_a} "
                f"({label_a}) must lie nearer the thumb side than {bone_b} ({label_b}) but is "
                f"{b - a:.0f} mm further from it. The order from the thumb side is pointer, "
                "holders, extra holders.")
    thumb, hold = bones["thumb"][0], bones["hold"][0]
    if skeleton.has(thumb) and skeleton.has(hold) and not local(thumb)[2] > local(hold)[2]:
        findings.fault(f"{where}: {thumb} lies on the far side of {hold}; the thumb belongs on the "
                       "pointer's side of the holders, across from the grip.")


def check_hand(skeleton: Skeleton, std: dict, who: str, side: str, legacy: bool,
               findings: Findings) -> dict:
    where = f"{who}, {SIDES[side]} hand"
    joints = {key: pattern.format(side=side) for key, pattern in std["joints"].items()}
    for key, bone in joints.items():
        if not skeleton.has(bone):
            findings.fault(f"{where}: {bone} is missing. {std['joint_roles'][key]}")
    bones = group_bones(skeleton, std, side, legacy)
    followers, broken = follower_chains(skeleton, std, side, legacy)
    for group, chain in bones.items():
        absent = [bone for bone in chain if not skeleton.has(bone)]
        if absent:
            findings.fault(f"{where}: the {group} group is incomplete, {', '.join(absent)} "
                           f"missing. {std['groups'][group]['role']}")
    for missing in broken:
        findings.fault(f"{where}: an extra digit is incomplete, {', '.join(missing)} missing.")
    needed = list(joints.values()) + [b for chain in bones.values() for b in chain] + [
        b for chains in followers.values() for chain in chains for b in chain]
    for name in sorted(set(needed) & set(skeleton.ambiguous)):
        findings.fault(f"{where}: {skeleton.ambiguous[name]} nodes are named {name}, and none of "
                       "them alone is a joint of the skin; the checker cannot tell which is the bone.")
    old = any(not chain[0].startswith(tuple(std["groups"])) for chain in bones.values())
    if legacy and old:
        findings.note(f"{where}: uses the old digit names index/middle/ring; the standard names "
                      "are pointer_1..3 and hold_1..3, extra digits hold_f1_1..3.")
    numbers = measure_hand(skeleton, std, side, legacy)
    have_frame = all(skeleton.has(joints[k]) for k in ("forearm", "wrist"))
    frame = anatomical_frame(skeleton, std, side) if have_frame else None
    if have_frame and frame is None:
        findings.fault(f"{where}: {joints['forearm']} and {joints['wrist']} sit in one place or "
                       "the forearm points along the body's forward direction, so the roll of the "
                       "hand cannot be told.")
    if frame is not None and skeleton.has(joints["wrist"]):
        check_digits(skeleton, std, where, side, bones, followers, frame, findings)

    grip = std["grip_point"]
    if "grip_offset_mm" in numbers:
        want = np.array(grip["offset_from_wrist_mm"], dtype=float)
        want = want if side == "r" else mirror_x(want)
        got = numbers["grip_offset_mm"]
        gap = float(np.linalg.norm(got - want))
        if not within(std, gap, high=grip["position_tolerance_mm"]):
            findings.fault(
                f"{where}: {joints['grip']} sits {gap:.1f} mm from the standard place "
                f"(measured {_triple(got)} mm from the wrist in forearm axes, the standard has "
                f"{_triple(want)}; at most {grip['position_tolerance_mm']:g} mm allowed). "
                "A tool would sit differently in this hand.")
        want_rot = np.array(grip["rotation_in_forearm"], dtype=float).reshape(3, 3)
        want_rot = want_rot if side == "r" else mirror_rotation(want_rot)
        turn = angle_between(want_rot, numbers["grip_rotation"])
        if not within(std, turn, high=grip["direction_tolerance_deg"]):
            findings.fault(
                f"{where}: {joints['grip']} points {turn:.1f} degrees away from the standard "
                f"direction relative to the forearm (at most {grip['direction_tolerance_deg']:g}).")
    palm = std["palm"]
    if "palm_width_mm" in numbers:
        width = numbers["palm_width_mm"]
        off = (width - palm["width_mm"]) / palm["width_mm"]
        if not within(std, width, palm["width_mm"] * (1 - palm["tolerance"]),
                      palm["width_mm"] * (1 + palm["tolerance"])):
            findings.fault(
                f"{where}: the palm is {width:.1f} mm wide across the digit roots, "
                f"{abs(off) * 100:.0f} % {'wider' if off > 0 else 'narrower'} than the standard "
                f"{palm['width_mm']:g} mm (at most {palm['tolerance'] * 100:.0f} % either way).")
    high = std["control_reach_mm"][1]
    reach = numbers.get("pointer_reach_mm")
    if reach is not None and not within(std, reach, low=high):
        findings.fault(f"{where}: the pointer stretches only {reach:.0f} mm from the grip point; "
                       f"a control {high:g} mm away is out of its reach.")
    wrap = std["round_grip_mm"][1] * math.pi * std["hold_wrap_fraction"]
    chain = numbers.get("hold_chain_mm")
    if chain is not None and not within(std, chain, low=wrap):
        findings.fault(f"{where}: the longest hold digit is {chain:.0f} mm long; it cannot close "
                       f"around a {std['round_grip_mm'][1]:g} mm round grip (needs {wrap:.0f} mm). "
                       "Extra holders may be short, but one holder must be long enough.")
    return numbers


def check_skeleton(skeleton: Skeleton, std: dict, who: str,
                   legacy: bool = False) -> tuple[Findings, dict]:
    findings = Findings()
    numbers = {side: check_hand(skeleton, std, who, side, legacy, findings) for side in SIDES}
    return findings, numbers


# ---------------------------------------------------------------- skin and mesh

COMPONENTS = {5120: "i1", 5121: "u1", 5122: "<i2", 5123: "<u2", 5125: "<u4", 5126: "<f4"}
WIDTHS = {"SCALAR": 1, "VEC2": 2, "VEC3": 3, "VEC4": 4, "MAT4": 16}


def read_accessor(document: dict, blob: bytes | None, index: int) -> np.ndarray:
    """One accessor as a float (or integer) array with a row per element."""
    try:
        accessor = document["accessors"][index]
        view = document["bufferViews"][accessor["bufferView"]]
        dtype = np.dtype(COMPONENTS[accessor["componentType"]])
        columns = WIDTHS[accessor["type"]]
        stride = view.get("byteStride", dtype.itemsize * columns)
        start = view.get("byteOffset", 0) + accessor.get("byteOffset", 0)
        rows = np.ndarray((accessor["count"], columns), dtype, blob, start, (stride, dtype.itemsize))
    except (KeyError, IndexError, TypeError, ValueError) as error:
        raise Unreadable(f"accessor {index} cannot be read ({error!r})") from error
    if accessor.get("normalized"):
        return rows.astype(float) / np.iinfo(dtype).max
    return rows.astype(float if dtype.kind == "f" else np.int64)


LOD_NODE = re.compile(r"_lod[1-9]\d*$")


def skinned_mesh(model: Model, anchors: list[str]):
    """The skin's joint names and indexes, its inverse bind matrices, and the skinned surface of
    the model at full detail: vertex positions, the four strongest joints and weights, triangles
    (rows of vertex indexes). All skinned mesh nodes count that share the skin holding the
    anchor joints (body, hands and clothing may be separate nodes); nodes named *_lod1 and up are
    other levels of detail and are left out. None when the file has no skinned mesh."""
    document = model.document
    nodes = [n for n in document.get("nodes", []) if "mesh" in n and "skin" in n
             and not LOD_NODE.search(str(n.get("name", "")))]
    if not nodes or model.blob is None:
        return None
    skeleton = model.skeleton
    wanted = {skeleton.index[name] for name in anchors if name in skeleton.index}
    try:
        skins = document["skins"]
        first = next((n for n in nodes if wanted & set(skins[n["skin"]]["joints"])), nodes[0])
        skin = skins[first["skin"]]
        nodes = [n for n in nodes if n["skin"] == first["skin"]]
        indexes = list(skin["joints"])
        names = [document["nodes"][i].get("name", "") for i in indexes]
        if "inverseBindMatrices" in skin:
            ibm = read_accessor(document, model.blob, skin["inverseBindMatrices"]
                                ).reshape(-1, 4, 4).transpose(0, 2, 1)
        else:
            ibm = np.broadcast_to(np.eye(4), (len(indexes), 4, 4))
        positions, joints, weights, triangles, normals = [], [], [], [], []
        count = 0
        for node in nodes:
            for primitive in document["meshes"][node["mesh"]]["primitives"]:
                attributes = primitive["attributes"]
                if "JOINTS_0" not in attributes or "WEIGHTS_0" not in attributes:
                    raise Unreadable("a primitive of the skinned mesh has no JOINTS_0 and WEIGHTS_0")
                if primitive.get("mode", 4) != 4:
                    raise Unreadable("a primitive of the skinned mesh is not made of triangles")
                here = read_accessor(document, model.blob, attributes["POSITION"])
                positions.append(here)
                joints.append(read_accessor(document, model.blob, attributes["JOINTS_0"]).astype(int))
                weights.append(read_accessor(document, model.blob, attributes["WEIGHTS_0"]))
                if "NORMAL" in attributes:
                    normals.append(read_accessor(document, model.blob, attributes["NORMAL"]))
                order = (read_accessor(document, model.blob, primitive["indices"])[:, 0]
                         if "indices" in primitive else np.arange(len(here)))
                if len(order) and (order.min() < 0 or order.max() >= len(here)):
                    raise Unreadable("an index of the skinned mesh points outside its vertices")
                triangles.append(order[:len(order) // 3 * 3].reshape(-1, 3) + count)
                count += len(here)
    except (KeyError, IndexError, TypeError) as error:
        raise Unreadable(f"the skinned mesh cannot be read ({error!r})") from error
    positions, joints, weights = np.vstack(positions), np.vstack(joints), np.vstack(weights)
    triangles = np.vstack(triangles)
    if len(ibm) != len(indexes) or not np.isfinite(ibm).all() or (
            np.abs(np.linalg.det(ibm[:, :3, :3])) < 1e-12).any():
        raise Unreadable("the skin's inverse bind matrices are not finite or have a zero scale")
    if joints.max(initial=0) >= len(indexes) or not (
            np.isfinite(positions).all() and np.isfinite(weights).all()
            and all(np.isfinite(n).all() for n in normals)):
        raise Unreadable("the skin has a joint count, an index or a number that does not fit")
    return names, indexes, ibm, positions, joints, weights, triangles


def segment_gap(points: np.ndarray, a: np.ndarray, b: np.ndarray) -> np.ndarray:
    """Distance of each point to the segment a-b."""
    along = b - a
    t = np.clip(((points - a) @ along) / max(float(along @ along), 1e-12), 0.0, 1.0)
    return np.linalg.norm(points - (a + t[:, None] * along), axis=1)


def check_skin(model: Model, std: dict, who: str, legacy: bool, findings: Findings) -> dict:
    """The hands as the skin and mesh have them in the rest pose the nodes show.

    Joints are measured in the node pose, so the skin must have been bound in the same pose; the
    palm and each digit group need triangles of real area; a digit's surface lies near its bones;
    the weights of every vertex add up to 1; and the palm surface lies where handles of the whole
    round-grip range sit against the grip point."""
    skeleton = model.skeleton
    skinned = skinned_mesh(model, [std["joints"]["wrist"].format(side=s) for s in SIDES])
    if skinned is None:
        findings.fault(f"{who}: the file has no skinned mesh; the hands are only joints, so the "
                       "palm and the digits cannot be seen or held against anything.")
        return {}
    names, indexes, ibm, positions, joints, weights, triangles = skinned
    slot = {index: i for i, index in enumerate(indexes)}
    skin_std = std["skin"]
    palette = np.stack([skeleton.by_index[index] @ ibm[i] for i, index in enumerate(indexes)])
    rest = np.zeros_like(positions)
    for lane in range(joints.shape[1]):
        matrix = palette[joints[:, lane]]
        moved = (matrix[:, :3, :3] @ positions[:, :, None])[..., 0] + matrix[:, :3, 3]
        rest += moved * weights[:, lane:lane + 1]
    rest *= 1000.0
    corners = rest[triangles]
    area = np.linalg.norm(np.cross(corners[:, 1] - corners[:, 0], corners[:, 2] - corners[:, 0]),
                          axis=1) / 2.0
    real = area >= skin_std["min_triangle_area_mm2"]
    sums = weights.sum(axis=1)
    off = np.abs(sums - 1.0) > skin_std["weight_sum_tolerance"]
    if off.any():
        worst = sums[np.argmax(np.abs(sums - 1.0))]
        findings.fault(f"{who}: the weights of {int(off.sum())} vertices do not add up to 1 "
                       f"(worst: {worst:.2f}); the skin would pull the mesh off its joints.")
    numbers: dict = {}
    window = [low / 2 for low in std["round_grip_mm"]]

    def influence(wanted):
        return (weights * np.isin(joints, wanted)).sum(axis=1)

    def surface(wanted):
        """Vertices mostly skinned to the wanted joints, and how many real triangles lie on them."""
        mine = influence(wanted) >= 0.5
        return mine, int((mine[triangles].all(axis=1) & real).sum())

    for side in SIDES:
        where = f"{who}, {SIDES[side]} hand"
        row: dict = {}
        numbers[side] = row
        bones = group_bones(skeleton, std, side, legacy)
        followers, _ = follower_chains(skeleton, std, side, legacy)
        chains = {group: [bones[group]] + followers[group] for group in std["groups"]}
        joint_names = [std["joints"][k].format(side=side) for k in ("forearm", "wrist")]
        checked = [n for n in joint_names + [b for rows in chains.values() for c in rows for b in c]
                   if skeleton.has(n)]
        outside = [n for n in checked if skeleton.index[n] not in slot]
        if outside:
            findings.fault(f"{where}: {', '.join(outside)} is not a joint of the skin, so the mesh "
                           "cannot follow it.")
        worst = max(((float(np.linalg.norm(
            np.linalg.inv(ibm[slot[skeleton.index[n]]])[:3, 3] * 1000.0 - skeleton.point(n))), n)
            for n in checked if skeleton.index[n] in slot), default=(0.0, ""))
        row["bind_gap_mm"] = worst[0]
        if not within(std, worst[0], high=skin_std["bind_tolerance_mm"]):
            findings.fault(
                f"{where}: the skin was bound with {worst[1]} {worst[0]:.1f} mm from where the "
                f"node pose puts it (at most {skin_std['bind_tolerance_mm']:g} mm). The hand is "
                "measured in the node pose but the mesh was made in another pose.")
        roots = [chain[0] for rows in chains.values() for chain in rows]
        palm_slots = [slot[skeleton.index[n]] for n in [joint_names[1]] + roots
                      if skeleton.has(n) and skeleton.index[n] in slot]
        palm, palm_triangles = surface(palm_slots)
        grip = std["joints"]["grip"].format(side=side)
        if palm_triangles < skin_std["min_triangles"]:
            findings.fault(f"{where}: no mesh is skinned to the palm ({joint_names[1]} and the "
                           f"digit roots): {palm_triangles} triangles of real area, at least "
                           f"{skin_std['min_triangles']} needed; the hand has no surface.")
        elif skeleton.has(grip):
            gap = float(np.linalg.norm(rest[palm] - skeleton.point(grip), axis=1).min())
            row["palm_surface_mm"] = gap
            if not within(std, gap, *window):
                findings.fault(
                    f"{where}: the palm surface lies {gap:.1f} mm from {grip}; handles of "
                    f"{std['round_grip_mm'][0]:g}-{std['round_grip_mm'][1]:g} mm sit against a "
                    f"palm {window[0]:g}-{window[1]:g} mm from the grip point. The mesh and the "
                    "grip point do not agree on where the hand holds.")
        for group, rows in chains.items():
            for chain in rows:
                if not all(skeleton.has(b) and skeleton.index[b] in slot for b in chain):
                    continue
                mine, count = surface([slot[skeleton.index[b]] for b in chain])
                if count < skin_std["min_triangles"]:
                    findings.fault(f"{where}: no mesh is skinned to the {group} digit "
                                   f"({chain[0]} to {chain[2]}): {count} triangles of real area, "
                                   f"at least {skin_std['min_triangles']} needed; it has no surface.")
                    continue
                points = [skeleton.point(b) for b in chain]
                distance = np.minimum(segment_gap(rest[mine], points[0], points[1]),
                                      segment_gap(rest[mine], points[1], points[2]))
                # Claws, horns and tufts are free: the nearest `reach_share` of the surface counts.
                stray = float(np.percentile(distance, skin_std["reach_share"] * 100))
                row["digit_stray_mm"] = max(row.get("digit_stray_mm", 0.0), stray)
                if not within(std, stray, high=skin_std["reach_mm"]):
                    findings.fault(f"{where}: the mesh skinned to the {group} digit "
                                   f"({chain[0]} to {chain[2]}) lies up to {stray:.0f} mm from "
                                   f"its bones for {skin_std['reach_share'] * 100:.0f} % of its "
                                   f"surface (at most {skin_std['reach_mm']:g} mm); the surface "
                                   "does not belong to the digit. Claws and tufts beyond the "
                                   "rest are free.")
    return numbers


def check_model(model: Model, std: dict, who: str, legacy: bool = False) -> tuple[Findings, dict]:
    """Joints, digits and skinned mesh of a character model."""
    findings, numbers = check_skeleton(model.skeleton, std, who, legacy)
    for side, row in check_skin(model, std, who, legacy, findings).items():
        numbers[side].update(row)
    return findings, numbers


# ---------------------------------------------------------------- items

def read_sheet(path: Path, model: Path | None = None) -> dict:
    """An item's grip data from a grip sheet or from an item contract."""
    try:
        document = item_geometry.decode(Path(path).read_bytes())
    except (OSError, ValueError) as error:
        raise Unreadable(f"{path}: {error}") from error
    if not isinstance(document, dict):
        raise Unreadable(f"{path}: not a JSON object")
    if document.get("schema") == SHEET_SCHEMA:
        sheet = dict(document)
        if "model" in sheet and not isinstance(sheet["model"], str):
            raise Unreadable(f"{path}: 'model' must be a file name")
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
    validate_sheet(sheet, path)
    return sheet


def validate_sheet(sheet: dict, path: Path) -> None:
    """A grip sheet that names its fields wrongly cannot be measured: exit 2, not a traceback."""
    def refuse(what: str):
        raise Unreadable(f"{path}: {what}")

    if not isinstance(sheet["id"], str):
        refuse("'id' must be a name")
    for key in ("grips", "controls"):
        if not isinstance(sheet.get(key, []), list) or not all(
                isinstance(row, dict) for row in sheet.get(key, [])):
            refuse(f"'{key}' must be a list of objects")
    for grip in sheet.get("grips", []):
        if not isinstance(grip.get("socket"), str):
            refuse("a grip needs a socket name")
        if grip.get("kind", "auto") not in ("auto", "round", "flat"):
            refuse(f"the grip kind {grip['kind']!r} is not auto, round or flat")
        parts = grip.get("parts")
        if parts is not None and not (isinstance(parts, list) and all(isinstance(p, str) for p in parts)):
            refuse("a grip's parts must be a list of node names")
        axis = grip.get("axis")
        if axis is not None:
            try:
                vector = np.array(axis, dtype=float)
            except (TypeError, ValueError):
                vector = np.zeros(0)
            if vector.shape != (3,) or not np.isfinite(vector).all() or np.linalg.norm(vector) < 1e-9:
                refuse("a grip's axis must be three finite numbers, not all zero")
    for control in sheet.get("controls", []):
        if not isinstance(control.get("node"), str):
            refuse("a control needs a node name")
        for key in ("socket", "id", "digit"):
            if key in control and not isinstance(control[key], str):
                refuse(f"a control's {key} must be a name")
    ignore = sheet.get("ignore")
    if ignore is not None and not (isinstance(ignore, list) and all(isinstance(p, str) for p in ignore)):
        refuse("'ignore' must be a list of name prefixes")


def sheet_from_contract(contract: dict) -> dict:
    """Grips and controls of an item contract: what each action holds, and its controls."""
    try:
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
    except (KeyError, TypeError, AttributeError) as error:
        raise Unreadable(f"the item contract lacks or misuses {error!r}") from error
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
            try:
                local = self.scene.triangles(name)
            except (item_geometry.Invalid, KeyError, ValueError) as error:
                raise Unreadable(f"the part {name!r} cannot be read as a rigid part ({error})"
                                 ) from error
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


def surface_points(triangles: np.ndarray, origin: np.ndarray, radius: float,
                   step: float) -> np.ndarray:
    """Points over the triangles within radius of origin, never further apart than about step.

    A low-poly handle is a few big faces whose corners lie far off; only points over the faces
    themselves show which way the handle runs."""
    for _ in range(8):
        low, high = triangles.min(axis=1), triangles.max(axis=1)
        reach = np.linalg.norm(np.maximum(0.0, np.maximum(low - origin, origin - high)), axis=1)
        triangles = triangles[reach <= radius]
        edges = np.linalg.norm(triangles - np.roll(triangles, 1, axis=1), axis=2).max(axis=1)
        big = edges > step
        if not big.any() or len(triangles) > 200000:
            break
        a, b, c = (triangles[big][:, i] for i in range(3))
        ab, bc, ca = (a + b) / 2, (b + c) / 2, (c + a) / 2
        halves = [np.stack(t, axis=1) for t in ((a, ab, ca), (ab, b, bc), (ca, bc, c), (ab, bc, ca))]
        triangles = np.concatenate([triangles[~big]] + halves)
    return triangles.mean(axis=1)


def handle_axis(triangles: np.ndarray, origin: np.ndarray, radius: float) -> np.ndarray:
    points = surface_points(triangles, origin, radius, 10.0)
    near = points[np.linalg.norm(points - origin, axis=1) <= radius]
    if len(near) < 3:
        near = points
    if len(near) < 3:
        near = triangles.mean(axis=1)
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
        direction = handle_axis(every, origin, std["item"]["axis_radius_mm"])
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
    # Coordinates in the plane across the handle, the grip point at (0, 0). Both basis vectors
    # must lie in that plane: the singular vectors of a 3-column cloud need not, when the section
    # is a line, and the grip point's offset would then be lost.
    side = np.cross(direction, [1.0, 0.0, 0.0] if abs(direction[0]) < 0.9 else [0.0, 1.0, 0.0])
    side /= np.linalg.norm(side)
    across = np.stack([flat @ side, flat @ np.cross(direction, side)], axis=1)
    _, _, rows = np.linalg.svd(across - across.mean(axis=0), full_matrices=False)
    plane = across @ rows.T
    best = None
    for degrees in np.arange(0.0, 180.0, 0.5):
        angle = math.radians(degrees)
        thin = np.array([math.cos(angle), math.sin(angle)])
        wide = np.array([-thin[1], thin[0]])
        low, high = plane @ thin, plane @ wide
        width = float(low.max() - low.min())
        if best is None or width < best[0]:
            extent = float(high.max() - high.min())
            # How far the grip point (the origin of the plane) lies outside the section's own
            # rectangle, measured along its thin and its wide side separately.
            miss = (max(0.0, abs(float(low.max() + low.min())) / 2 - width / 2),
                    max(0.0, abs(float(high.max() + high.min())) / 2 - extent / 2))
            best = (width, extent, float(np.hypot(*miss)))
    return {"major_mm": max(best[:2]), "minor_mm": min(best[:2]), "outside_mm": best[2]}


def grip_kind(section: dict, std: dict, kind: str) -> str:
    if kind in ("round", "flat"):
        return kind
    wide = section["major_mm"] >= std["item"]["flat_ratio"] * section["minor_mm"]
    return "flat" if within(std, section["minor_mm"], high=std["flat_part_mm"][1]) and wide else "round"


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
        tolerance = std["grip_point"]["position_tolerance_mm"]
        if not within(std, section["outside_mm"], high=tolerance):
            findings.fault(
                f"{who}: {socket} is {section['outside_mm']:.0f} mm away from the handle, which "
                f"is {section['major_mm']:.0f} x {section['minor_mm']:.0f} mm across (at most "
                f"{tolerance:g} mm allowed); the grip point must lie on it, not in the air.")
            continue
        if kind == "round":
            low, high = std["round_grip_mm"]
            for label, value in (("thinnest", section["minor_mm"]), ("widest", section["major_mm"])):
                if not within(std, value, low, high):
                    findings.fault(
                        f"{who}: the grip at {socket} is {section['major_mm']:.1f} x "
                        f"{section['minor_mm']:.1f} mm; its {label} side is outside the round-grip "
                        f"range {low:g}-{high:g} mm. "
                        + ("Hands cannot close fully around it." if value < low
                           else "Hands cannot close around it."))
                    break
        else:
            low, high = std["flat_part_mm"]
            if not within(std, section["minor_mm"], low, high):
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
            if not within(std, distance, low, high):
                findings.fault(
                    f"{who}: control {label!r} is {distance:.1f} mm from {socket}; the pointer "
                    f"reaches {low:g}-{high:g} mm without the holders opening. "
                    + ("Too close: the pointer lands on the holders." if distance < low
                       else "Too far: the holders would have to open."))
        reach = (hands or {}).get(socket[-1], {}).get(f"{digit}_reach_mm")
        if reach is not None and not within(std, distance, high=reach):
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
            findings, hands = check_model(Model.from_glb(path), std, label, args.legacy_names)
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
    except (TypeError, AttributeError, KeyError, IndexError, ValueError, OverflowError,
            RecursionError) as error:
        # A glTF or sheet with a field of the wrong kind or out of range: not a verdict on the hand.
        print(f"cannot read: a field has the wrong kind or is out of range "
              f"({type(error).__name__}: {error})", file=sys.stderr)
        return 2
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
