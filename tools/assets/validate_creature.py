#!/usr/bin/env python3
"""Admit a delivered creature model before it can enter the game (#2257).

A delivery is one folder, data/models/creatures/<id>/, holding
  <id>.glb or <id>.gltf        skeleton, LODs, material and the idle and walk clips
  <id>.gait.json               per-species size, cited gait bounds, stance windows, contact events
  <id>.motion_review.json      the producer's approval of exactly those two files
docs/character-assets.md gives the fields. When data/common/creatures/presentation.json
exists, each species is measured with its scale, joint proportions and gait_speed.
"""

from __future__ import annotations

import argparse
import base64
import bisect
import hashlib
import json
import math
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "blender"))
import validate_glb  # noqa: E402

GAIT_SCHEMA = "luminumbra.creature_visual.v1"
REVIEW_SCHEMA = "luminumbra.creature_motion_review.v1"
POSE_SCHEMA = "luminumbra.creature_pose_reference.v1"
ROOT = Path(__file__).resolve().parents[2]
TABLE = "data/common/creatures/presentation.json"
MODELS = "data/models/creatures"
# Triangle limits per LOD are the importer's (validate_glb, mirrored by the runtime's SkinLod.h).
MATERIALS = "data/common/physical_materials.json"
BANKS = "data/audio"
SAMPLE_RATE = 120.0
STRIDES = 2
STANCE_TOLERANCE_M = 0.02
LOOP_TOLERANCE_M = 0.01
SOLE_DEPTH_M = 0.01
DUTY_AGREEMENT = 0.1
# Stand-ins that predate this gate, pinned by content: any change to one must pass the gate.
PLACEHOLDERS = {
    "grovestrider": "25817d82f5dad3700cf64504b712b3971b815091e2c84fd36d8442164737d054",
}


class Errors(list):
    def add(self, rule: str, message: str) -> None:
        self.append(f"{rule}: {message}")


def digest(path: Path) -> str:
    """Digest text files the same way on every checkout; hash binary files as they are."""
    data = path.read_bytes()
    if path.suffix != ".glb":
        data = data.replace(b"\r\n", b"\n")
    return hashlib.sha256(data).hexdigest()


# --- small column-major matrix and pose maths --------------------------------

def compose(t, r, s):
    x, y, z, w = r
    return [
        (1 - 2 * (y * y + z * z)) * s[0], 2 * (x * y + z * w) * s[0], 2 * (x * z - y * w) * s[0], 0,
        2 * (x * y - z * w) * s[1], (1 - 2 * (x * x + z * z)) * s[1], 2 * (y * z + x * w) * s[1], 0,
        2 * (x * z + y * w) * s[2], 2 * (y * z - x * w) * s[2], (1 - 2 * (x * x + y * y)) * s[2], 0,
        t[0], t[1], t[2], 1,
    ]


def multiply(a, b):
    return [sum(a[k * 4 + row] * b[col * 4 + k] for k in range(4))
            for col in range(4) for row in range(4)]


def transform(m, p):
    return [m[i] * p[0] + m[4 + i] * p[1] + m[8 + i] * p[2] + m[12 + i] for i in range(3)]


def unit(q):
    length = math.sqrt(sum(x * x for x in q)) or 1.0
    return [x / length for x in q]


def slerp(a, b, u):
    """Shortest-arc spherical interpolation, as the runtime plays LINEAR rotation keys."""
    a, b = unit(a), unit(b)
    dot = sum(x * y for x, y in zip(a, b))
    if dot < 0:
        b, dot = [-x for x in b], -dot
    if dot > 0.9995:
        return unit([x + (y - x) * u for x, y in zip(a, b)])
    theta = math.acos(dot)
    left, right = math.sin((1 - u) * theta), math.sin(u * theta)
    return unit([(left * x + right * y) / math.sin(theta) for x, y in zip(a, b)])


def sample_channel(times, values, mode, path, t):
    cubic = mode == "CUBICSPLINE"
    value = (lambda i: values[3 * i + 1]) if cubic else (lambda i: values[i])
    i = bisect.bisect_right(times, t) - 1
    if i < 0:
        result = list(value(0))
    elif i >= len(times) - 1 or mode == "STEP":
        result = list(value(min(max(i, 0), len(times) - 1)))
    else:
        span = times[i + 1] - times[i]
        u = (t - times[i]) / span
        a, b = value(i), value(i + 1)
        if cubic:
            out_tangent, in_tangent = values[3 * i + 2], values[3 * (i + 1)]
            u2, u3 = u * u, u * u * u
            result = [(2 * u3 - 3 * u2 + 1) * a[k] + (u3 - 2 * u2 + u) * span * out_tangent[k]
                      + (-2 * u3 + 3 * u2) * b[k] + (u3 - u2) * span * in_tangent[k]
                      for k in range(len(a))]
        else:
            result = (slerp(a, b, u) if path == "rotation"
                      else [a[k] + (b[k] - a[k]) * u for k in range(len(a))])
    if path == "rotation":
        length = math.sqrt(sum(x * x for x in result)) or 1.0
        result = [x / length for x in result]
    return result


class Model:
    """The parts of a validated delivery that the gait and size checks pose."""

    def __init__(self, checker: validate_glb.Validator):
        self.read = checker.read_accessor
        document = checker.document
        self.nodes = document["nodes"]
        skin = document["skins"][0]
        self.joints = skin["joints"]
        matrices = (self.read(skin["inverseBindMatrices"])
                    if "inverseBindMatrices" in skin else None)
        identity = compose((0, 0, 0), (0, 0, 0, 1), (1, 1, 1))
        self.inverse_bind = [list(matrices[i]) if matrices else identity
                             for i in range(len(self.joints))]
        self.parent = {child: index for index, node in enumerate(self.nodes)
                       for child in node.get("children", [])}
        self.node_named = {self.nodes[n].get("name"): n for n in self.joints}
        self.clips = {}
        for animation in document.get("animations", []):
            channels, duration = {}, 0.0
            for channel in animation["channels"]:
                target = channel["target"]
                if target.get("path") == "weights" or "node" not in target:
                    continue
                sampler = animation["samplers"][channel["sampler"]]
                times = [row[0] for row in self.read(sampler["input"])]
                channels[target["node"], target["path"]] = (
                    times, self.read(sampler["output"]), sampler.get("interpolation", "LINEAR"))
                duration = max(duration, times[-1])
            self.clips[animation.get("name")] = (channels, duration)
        self.vertices = []  # LOD0: (position, [(joint, weight)])
        for mesh_index, mesh in enumerate(document["meshes"]):
            if checker.body_levels.get(mesh_index, 0) != 0:
                continue
            for primitive in mesh["primitives"]:
                attributes = primitive["attributes"]
                weights = self.read(attributes["WEIGHTS_0"])
                accessor = document["accessors"][attributes["WEIGHTS_0"]]
                scale = {5121: 255.0, 5123: 65535.0}.get(accessor["componentType"], 1.0)
                for position, joints, row in zip(self.read(attributes["POSITION"]),
                                                 self.read(attributes["JOINTS_0"]), weights):
                    self.vertices.append(
                        (position, [(j, w / scale) for j, w in zip(joints, row) if w > 0]))

    def palette(self, clip, time, proportions):
        """Skinning matrices for a clip (None is the bind pose) with species proportions."""
        channels = self.clips[clip][0] if clip else {}
        cache = {}

        def world(index):
            if index not in cache:
                node = self.nodes[index]
                pose = []
                for path, default in (("translation", (0, 0, 0)), ("rotation", (0, 0, 0, 1)),
                                      ("scale", (1, 1, 1))):
                    channel = channels.get((index, path))
                    pose.append(sample_channel(*channel, path, time) if channel
                                else list(node.get(path, default)))
                part = proportions.get(node.get("name")) if index in self.joints else None
                if part:
                    pose[0] = [a + b for a, b in zip(pose[0], part.get("offset", (0, 0, 0)))]
                    pose[2] = [a * b for a, b in zip(pose[2], part.get("scale", (1, 1, 1)))]
                local = compose(*pose)
                cache[index] = (multiply(world(self.parent[index]), local)
                                if index in self.parent else local)
            return cache[index]

        return [multiply(world(node), inverse)
                for node, inverse in zip(self.joints, self.inverse_bind)]

    def skin(self, palette, vertex, scale):
        position, influences = self.vertices[vertex]
        total = sum(w for _, w in influences) or 1.0
        out = [0.0, 0.0, 0.0]
        for joint, weight in influences:
            posed = transform(palette[joint], position)
            out = [o + p * weight / total for o, p in zip(out, posed)]
        return [o * s for o, s in zip(out, scale)]

    def sole(self, joint_name, palette, scale):
        """Bind-pose vertices on the underside of the foot carried by this joint."""
        foot = self.node_named[joint_name]

        def under(node):
            while node is not None and node != foot:
                node = self.parent.get(node)
            return node == foot

        carried = {i for i, node in enumerate(self.joints) if under(node)}
        owned = [v for v, (_, influences) in enumerate(self.vertices)
                 if influences and max(influences, key=lambda item: item[1])[0] in carried]
        if not owned:
            return []
        heights = {v: self.skin(palette, v, scale)[1] for v in owned}
        low = min(heights.values())
        return [v for v in owned if heights[v] <= low + SOLE_DEPTH_M]

    def point(self, palette, sole, scale):
        points = [self.skin(palette, v, scale) for v in sole]
        return [sum(axis) / len(points) for axis in zip(*points)]


# --- document checks ----------------------------------------------------------

def load_source(path: Path, errors: Errors):
    try:
        if path.suffix == ".glb":
            return validate_glb.parse_glb(path)
        document = json.loads(path.read_text(encoding="utf-8"))
        uri = document["buffers"][0]["uri"]
        if len(document["buffers"]) != 1 or not uri.startswith("data:"):
            raise ValueError("a .gltf delivery embeds its one buffer as a data URI")
        return document, base64.b64decode(uri.split(",", 1)[1], validate=True)
    except (OSError, ValueError, KeyError, IndexError, TypeError) as error:
        errors.add("source.read", f"cannot read {path.name}: {error}")
        return None


def check_structure(path: Path, errors: Errors):
    """The importer's own profile (joints, influences, weights, LOD chain) plus delivery rules."""
    loaded = load_source(path, errors)
    if loaded is None:
        return None
    checker = validate_glb.Validator(path, *loaded)
    checker.validate()
    for finding in checker.findings:
        errors.add(finding["rule_id"], finding["message"])
    document = checker.document
    if not document.get("skins"):
        errors.add("skeleton.missing", "the model has no skin")
    if checker.body_role not in ("creature", "mob"):
        errors.add("lod.role", "asset.extras.body_role must be 'creature' or 'mob'")
    materials = document.get("materials", [])
    used = {primitive.get("material") for mesh in document.get("meshes", [])
            for primitive in mesh.get("primitives", [])}
    if None in used or not used:
        errors.add("material.missing", "every primitive needs a material")
    elif len(used) != 1:
        errors.add("material.count", f"the game draws one material per creature; found {len(used)}")
    else:
        index = used.pop()
        material = materials[index] if 0 <= index < len(materials) else {}
        if "baseColorTexture" not in material.get("pbrMetallicRoughness", {}):
            errors.add("material.albedo", "the material needs a base colour texture")
        if "normalTexture" not in material:
            errors.add("material.normal", "the material needs a normal texture")
        if material.get("alphaMode", "OPAQUE") == "BLEND":
            errors.add("material.alpha", "creatures are opaque or alpha-masked, not blended")
    names = [animation.get("name") for animation in document.get("animations", [])]
    for clip in ("idle", "walk"):
        if names.count(clip) != 1:
            errors.add("clip.missing", f"exactly one animation named '{clip}' is required")
    if any("matrix" in node for node in document.get("nodes", [])):
        errors.add("skeleton.matrix", "export node transforms as translation, rotation and scale")
    if errors:
        return None
    return Model(checker)


def pair(value, where: str, errors: Errors):
    if (isinstance(value, list) and len(value) == 2 and
            all(type(v) in (int, float) and math.isfinite(v) for v in value) and
            0 <= value[0] <= value[1]):
        return value
    errors.add("gait.field", f"{where} must be [low, high]")
    return None


def windows_of(foot: dict, where: str, errors: Errors):
    """Stance windows as (start, length) in clip phase; a window may wrap past 1."""
    out = []
    for window in foot.get("stance") or []:
        if (isinstance(window, list) and len(window) == 2 and
                all(type(v) in (int, float) and 0 <= v < 1 for v in window) and
                window[0] != window[1]):
            out.append((window[0], (window[1] - window[0]) % 1.0))
        else:
            errors.add("gait.stance", f"{where}: a stance window is [start, end] of clip phases within 0..1")
    if not out:
        errors.add("gait.stance", f"{where}: declare at least one stance window")
    return out


def check_contacts(name, foot, windows, duration, errors: Errors):
    """One contact event at the start of each stance window."""
    events = foot.get("events")
    events = events if isinstance(events, list) else []
    slack = 1.0 / (SAMPLE_RATE * duration)
    starts = [start for start, _ in windows]
    matched = []
    for event in events:
        if type(event) not in (int, float):
            continue
        matched += [i for i, start in enumerate(starts)
                    if min((event - start) % 1.0, (start - event) % 1.0) <= slack]
    if len(events) != len(windows) or sorted(matched) != list(range(len(windows))):
        errors.add("gait.events", f"{name}: needs exactly one contact event per step, "
                                  f"at the start of each stance window")


def check_loop(model: Model, clip: str, proportions, scale, errors: Errors, who: str):
    channels, duration = model.clips[clip]
    if duration <= 0:
        errors.add("clip.duration", f"{who}: clip '{clip}' has no duration")
        return False
    first = model.palette(clip, 0.0, proportions)
    last = model.palette(clip, duration, proportions)
    worst = max(math.dist(model.skin(first, v, scale), model.skin(last, v, scale))
                for v in range(len(model.vertices)))
    if worst > LOOP_TOLERANCE_M:
        errors.add("clip.loop", f"{who}: clip '{clip}' jumps {worst * 100:.1f} cm where it loops")
    return True


def check_feet(model, clip, speed, feet, bind, scale, proportions, errors: Errors, who: str):
    """Sample two strides at 120 Hz while the root travels forward (+Z) at `speed` m/s."""
    duration = model.clips[clip][1]
    ground = min(model.skin(bind, v, scale)[1] for v in range(len(model.vertices)))
    count = round(STRIDES * duration * SAMPLE_RATE)
    palettes = [model.palette(clip, (i / SAMPLE_RATE) % duration, proportions)
                for i in range(count + 1)]
    for name, sole, windows in feet:
        planted, drift, lift, sink = 0, 0.0, 0.0, 0.0
        anchors = {}
        for i, palette in enumerate(palettes):
            time = i / SAMPLE_RATE
            phase = (time / duration) % 1.0
            point = model.point(palette, sole, scale)
            height = point[1] - ground
            sink = max(sink, -height)
            planted += height <= STANCE_TOLERANCE_M
            if windows is None:  # idle: planted all the time
                key, inside = 0, True
            else:
                inside = False
                for w, (start, length) in enumerate(windows):
                    if (phase - start) % 1.0 <= length:
                        # One key per step: the stride in which this window began.
                        key = (w, math.floor(time / duration - start + 1e-9))
                        inside = True
                        break
            if not inside:
                continue
            world = (point[0], point[2] + speed * time)
            drift = max(drift, math.dist(world, anchors.setdefault(key, world)))
            lift = max(lift, abs(height))
        label = f"{who}: foot '{name}' in '{clip}'"
        if drift > STANCE_TOLERANCE_M:
            errors.add("gait.sliding",
                       f"{label} slides {drift * 100:.1f} cm during stance (limit 2 cm)")
        if lift > STANCE_TOLERANCE_M:
            errors.add("gait.height",
                       f"{label} is {lift * 100:.1f} cm off the ground in stance (limit 2 cm)")
        if sink > STANCE_TOLERANCE_M:
            errors.add("gait.penetration", f"{label} goes {sink * 100:.1f} cm below the ground")
        if windows is not None:
            declared = sum(length for _, length in windows)
            measured = planted / len(palettes)
            if abs(measured - declared) > DUTY_AGREEMENT:
                errors.add("gait.duty", f"{label} is on the ground {measured:.2f} of the cycle "
                                        f"but declares a duty factor of {declared:.2f}")


def handled_sounds(root: Path) -> set[str]:
    """Events that a shipped sound bank can play."""
    names = set()
    for bank in sorted((root / BANKS).glob("*.bank.json")):
        events = json.loads(bank.read_text(encoding="utf-8-sig")).get("events", {})
        names.update(name for name, event in events.items() if event.get("files"))
    return names


def silent_surfaces(root: Path, sounds: set[str]) -> list[str]:
    """Physical materials whose footstep response no bank can play."""
    path = root / MATERIALS
    if not path.is_file():
        return ["<no material registry>"]
    return [material["id"] for material in
            json.loads(path.read_text(encoding="utf-8"))["materials"]
            if material["audio"]["footstep"]["fallback"]["event"] not in sounds]


def check_bindings(gait: dict, root: Path, errors: Errors, who: str):
    """Every contact event needs a bank sound or the surfaces' footstep response."""
    sounds = handled_sounds(root)
    for name, foot in gait["feet"].items():
        if not foot.get("events"):
            continue
        sound = foot.get("sound", gait.get("contact_sound"))
        if not isinstance(sound, str) or not sound:
            errors.add("contact.unhandled", f"{who} {name}: no 'contact_sound' handles its events")
        elif sound == "surface":
            silent = silent_surfaces(root, sounds)
            if silent:
                errors.add("contact.unhandled", f"{who} {name}: no footstep sound for "
                                                f"surfaces {', '.join(silent)}")
        elif sound not in sounds:
            errors.add("contact.unhandled", f"{who} {name}: no sound bank plays '{sound}'")


def check_species(model: Model, name: str, gait: dict, row: dict | None, errors: Errors):
    who = f"species '{name}'"
    row = row or {}
    scale = row.get("scale", [1.0, 1.0, 1.0])
    proportions = row.get("joints", {})
    for joint in proportions:
        if joint not in model.node_named:
            errors.add("skeleton.joint", f"{who}: the rig has no joint '{joint}' "
                                         f"that {TABLE} reshapes")
    before = len(errors)
    source = gait.get("source")
    if not isinstance(source, str) or not source.strip():
        errors.add("gait.source", f"{who}: cite the published measurements in 'source'")
    height = pair(gait.get("height_m"), f"{who} height_m", errors)
    cadence = pair(gait.get("cadence_hz"), f"{who} cadence_hz", errors)
    speeds = pair(gait.get("speed_range_mps"), f"{who} speed_range_mps", errors)
    profile = gait.get("profile")
    if profile not in ("ground", "flight"):
        errors.add("gait.profile", f"{who}: 'profile' must be 'ground' or 'flight'")
    speed = row.get("gait_speed", gait.get("speed_mps"))
    if type(speed) not in (int, float) or not speed > 0:
        errors.add("gait.speed", f"{who}: give 'speed_mps' or a table gait_speed")
    if len(errors) != before:
        return
    bind = model.palette(None, 0.0, proportions)
    heights = [model.skin(bind, v, scale)[1] for v in range(len(model.vertices))]
    size = max(heights) - min(heights)
    if not height[0] <= size <= height[1]:
        errors.add("scale.height", f"{who}: stands {size:.3f} m, expected {height[0]} "
                                   f"to {height[1]} m")
    if not speeds[0] <= speed <= speeds[1]:
        errors.add("gait.speed", f"{who}: {speed} m/s is outside the cited {speeds} m/s")
    for clip in ("idle", "walk"):
        if not check_loop(model, clip, proportions, scale, errors, who):
            return
    duration = model.clips["walk"][1]
    if profile == "flight":
        beats = gait.get("beats_per_cycle")
        if type(beats) is not int or beats < 1:
            errors.add("gait.field", f"{who}: a flight profile needs 'beats_per_cycle'")
        elif not cadence[0] <= beats / duration <= cadence[1]:
            errors.add("gait.cadence", f"{who}: {beats / duration:.2f} beats/s is outside {cadence}")
        return
    duty = pair(gait.get("duty_factor"), f"{who} duty_factor", errors)
    feet = gait.get("feet")
    if not isinstance(feet, dict) or not feet:
        errors.add("gait.feet", f"{who}: a ground profile lists its 'feet' by joint name")
        return
    stance, standing = [], []
    for joint, foot in feet.items():
        label = f"{who} foot '{joint}'"
        if joint not in model.node_named or not isinstance(foot, dict):
            errors.add("gait.feet", f"{label} is not a joint of the rig with a description")
            continue
        sole = model.sole(joint, bind, scale)
        if not sole:
            errors.add("gait.feet", f"{label} carries no vertices")
            continue
        windows = windows_of(foot, label, errors)
        if not windows:
            continue
        check_contacts(label, foot, windows, duration, errors)
        strides = len(windows) / duration
        if not cadence[0] <= strides <= cadence[1]:
            errors.add("gait.cadence",
                       f"{label}: {strides:.2f} strides/s is outside the cited {cadence}")
        factor = sum(length for _, length in windows)
        if duty and not duty[0] <= factor <= duty[1]:
            errors.add("gait.duty", f"{label}: duty factor {factor:.2f} is outside {duty}")
        stance.append((joint, sole, windows))
        standing.append((joint, sole, None))
    check_feet(model, "walk", speed, stance, bind, scale, proportions, errors, who)
    check_feet(model, "idle", 0.0, standing, bind, scale, proportions, errors, who)


def read_json(path: Path, schema: str, rule: str, errors: Errors):
    try:
        value = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError) as error:
        errors.add(f"{rule}.missing", f"cannot read {path.name}: {error}")
        return None
    if not isinstance(value, dict) or value.get("schema") != schema:
        errors.add(f"{rule}.schema", f"{path.name}: 'schema' must be {schema}")
        return None
    return value


def check_delivery(folder: Path, table: dict | None = None, root: Path = ROOT) -> list[str]:
    """Every problem with one delivery folder; an empty list admits it."""
    errors = Errors()
    name = folder.name
    sources = [p for p in (folder / f"{name}.glb", folder / f"{name}.gltf") if p.is_file()]
    if len(sources) != 1:
        errors.add("source.file", f"expected exactly one of {name}.glb or {name}.gltf")
        return errors
    model = check_structure(sources[0], errors)
    gait_path = folder / f"{name}.gait.json"
    gait = read_json(gait_path, GAIT_SCHEMA, "gait", errors)
    review = read_json(folder / f"{name}.motion_review.json", REVIEW_SCHEMA, "review", errors)
    if review is not None:
        if review.get("verdict") != "approved" or not review.get("reviewer"):
            errors.add("review.verdict", "motion review needs a reviewer and verdict 'approved'")
        if (review.get("source_sha256") != digest(sources[0]) or
                not gait_path.is_file() or review.get("gait_sha256") != digest(gait_path)):
            errors.add("review.stale", "the approval does not cover these model and gait files")
    species = gait.get("species") if gait else None
    if gait is not None and (not isinstance(species, dict) or not species):
        errors.add("gait.species", "list every species this model draws under 'species'")
        species = None
    rows = {key: row for key, row in (table or {}).get("species", {}).items()
            if row.get("model") == name}
    if species:
        for missing in sorted(rows.keys() - species.keys()):
            errors.add("gait.species", f"{TABLE} draws '{missing}' with this model; "
                                       f"it has no gait entry")
    if model is not None and species:
        for key, entry in species.items():
            if not isinstance(entry, dict):
                errors.add("gait.species", f"species '{key}' must be an object")
                continue
            check_species(model, key, entry, rows.get(key), errors)
            feet = entry.get("feet")
            if isinstance(feet, dict) and all(isinstance(foot, dict) for foot in feet.values()):
                check_bindings({**entry, "feet": feet}, root, errors, f"species '{key}'")
    return errors


def pose_reference(source: Path) -> dict:
    """This gate's joint matrices at sampled times, for the runtime parity test."""
    errors = Errors()
    loaded = load_source(source, errors)
    if loaded is None:
        raise SystemExit("\n".join(errors))
    checker = validate_glb.Validator(source, *loaded)
    checker.validate()
    model = Model(checker)

    def rounded(values):
        return [round(v, 6) for v in values]

    half = math.sqrt(0.5)
    probe = {"from": [0.0, 0.0, 0.0, 1.0], "to": [0.0, 0.0, half, half], "u": 0.25}
    clips = {}
    for name, (_, duration) in sorted(model.clips.items()):
        # Thirteenths avoid key times and midpoints, where nlerp and slerp agree.
        clips[name] = [{"time": round(duration * k / 13, 6),
                        "palette": [rounded(m) for m in
                                    model.palette(name, round(duration * k / 13, 6), {})]}
                       for k in range(14)]
    return {"schema": POSE_SCHEMA,
            "joints": [model.nodes[n].get("name") for n in model.joints],
            "slerp_probe": {**probe, "rotation":
                            rounded(slerp(probe["from"], probe["to"], probe["u"]))},
            "clips": clips}


def placeholders(root: Path) -> list[str]:
    """Stand-ins still carried unchanged; the gate admits them by content without checking them."""
    base = root / MODELS
    return [name for name, pinned in sorted(PLACEHOLDERS.items())
            if (base / name / f"{name}.gltf").is_file() and
            not (base / name / f"{name}.glb").exists() and
            digest(base / name / f"{name}.gltf") == pinned]


def check_repository(root: Path) -> list[str]:
    """Admit every creature model the tree carries or the presentation table names."""
    errors = Errors()
    table = None
    if (root / TABLE).is_file():
        table = json.loads((root / TABLE).read_text(encoding="utf-8"))
    base = root / MODELS
    names = {p.name for p in base.iterdir() if p.is_dir()} if base.is_dir() else set()
    for name, row in (table or {}).get("models", {}).items():
        for key in ("mesh", "idle_clip", "walk_clip"):
            if not str(row.get(key, "")).startswith(f"{MODELS}/{name}/{name}."):
                errors.add("table.path", f"model '{name}' {key} must be a file of "
                                         f"{MODELS}/{name}/, where this gate looks")
        names.add(name)
    for name in sorted(names - set(placeholders(root))):
        errors.extend(f"{name}: {line}" for line in check_delivery(base / name, table, root))
    return errors


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument("--repository", type=Path, help="check every creature model in a tree")
    group.add_argument("--delivery", type=Path, help="check one delivery folder")
    group.add_argument("--pose-reference", type=Path, metavar="SOURCE",
                       help="print a model's sampled joint matrices for the runtime parity test")
    parser.add_argument("--table", type=Path, help="presentation table to use with --delivery")
    args = parser.parse_args(argv)
    if args.pose_reference:
        print(json.dumps(pose_reference(args.pose_reference), separators=(",", ":")))
        return 0
    if args.repository:
        for name in placeholders(args.repository):
            print(f"PLACEHOLDER: {MODELS}/{name} is a stand-in admitted by content hash only. "
                  f"It has NOT passed the creature gate and is not a finished model.")
        errors = check_repository(args.repository)
    else:
        table = json.loads(args.table.read_text(encoding="utf-8")) if args.table else None
        errors = check_delivery(args.delivery.resolve(), table)
    for line in errors:
        print(line, file=sys.stderr)
    print("creature models admitted" if not errors else f"{len(errors)} problem(s)")
    return 1 if errors else 0


if __name__ == "__main__":
    raise SystemExit(main())
