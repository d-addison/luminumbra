#!/usr/bin/env python3
"""Check data/audio/sound_events.json without a build.

The client's loader (src/luminumbra_client/audio/SoundEvents.cpp) refuses the whole file for
one bad field, and then no world sound plays. This repeats its rules. The field, role and
bus names and the number ranges are read from the loader's source, so they cannot drift.
"""

import argparse
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
EVENTS = "data/audio/sound_events.json"
LOADER = "src/luminumbra_client/audio/SoundEvents.cpp"
HEADER = "src/luminumbra_client/audio/SoundEvents.h"
NAME = re.compile(r"[a-z][a-z0-9_]{0,63}")


class Refused(ValueError):
    pass


def fail(where, why):
    raise Refused(f"{where}: {why}")


def number(value, where, low, high):
    # bool is an int in Python but not a number in JSON.
    if isinstance(value, bool) or not isinstance(value, (int, float)) or not low <= value <= high:
        fail(where, f"must be a number from {low:g} to {high:g}")
    return value


class Rules:
    """The names and limits the loader's source states."""

    def __init__(self, root):
        self.source = (root / LOADER).read_text(encoding="utf-8")
        header = (root / HEADER).read_text(encoding="utf-8")
        constants = dict(re.findall(r"constexpr [\w:]+ (k\w+) = ([\d.']+)f?;", header))
        self.limit = {k: float(v.replace("'", "")) for k, v in constants.items()}
        self.schema = re.search(r'kSoundEventsSchema = "([^"]+)"', header).group(1)
        self.roles = re.findall(r'^    \{"(\w+)", MixBus::', self.source, re.M)
        self.buses = self.strings(r"kBusNames\{([^}]*)\}")
        self.parameters = self.strings(r"kParameterNames\{([^}]*)\}")
        self.parts = {}
        for part in ("ParseSynth", "ParseLayer", "ParseEvent"):
            body = re.search(rf"^\w+ {part}\(.*?^\}}", self.source, re.M | re.S).group(0)
            fields = re.search(r"const Reader reader\(json,.*?\{(.*?)\}\);", body, re.S).group(1)
            self.parts[part] = (re.findall(r'"(\w+)"', fields), self.ranges(body, "reader"))
        synth = re.search(r"^SynthSpec ParseSynth\(.*?^\}", self.source, re.M | re.S).group(0)
        self.mode = self.ranges(synth, "fields")
        if not (self.roles and self.buses and self.parameters and len(self.mode) == 3):
            raise RuntimeError(f"cannot read the rules in {LOADER}")

    def strings(self, pattern):
        return re.findall(r'"(\w+)"', re.search(pattern, self.source).group(1))

    @staticmethod
    def ranges(body, reader):
        number_ = r"(-?[\d'.]+)f"
        found = re.findall(
            rf'{reader}\.Number\(\s*"(\w+)",[^;]*?,\s*{number_},\s*{number_}\)', body
        )
        return {k: (float(a.replace("'", "")), float(b.replace("'", ""))) for k, a, b in found}

    def fields(self, value, part, where):
        names, ranges = self.parts[part]
        known(value, names, where)
        for key, (low, high) in ranges.items():
            if key in value:
                number(value[key], f"{where}.{key}", low, high)


def known(value, names, where):
    if not isinstance(value, dict):
        fail(where, "must be an object")
    for key in value:
        if key not in names:
            fail(where, f"unknown field '{key}'")


def flag(value, key, where):
    if not isinstance(value.get(key, False), bool):
        fail(f"{where}.{key}", "must be true or false")


def curve(points, where, low, high, most):
    if not isinstance(points, list) or not 1 <= len(points) <= most:
        fail(where, "must list 1 to 8 [position, value] pairs")
    last = None
    for point in points:
        if not isinstance(point, list) or len(point) != 2:
            fail(where, "must list 1 to 8 [position, value] pairs")
        position = number(point[0], where, 0, 1)
        if last is not None and position <= last:
            fail(where, "positions must rise")
        number(point[1], where, low, high)
        last = position


def check_clips(clips, where, most):
    if not isinstance(clips, list) or not 1 <= len(clips) <= most:
        fail(where, "must list 1 to 64 files")
    for clip in clips:
        safe = isinstance(clip, str) and len(clip) <= 240 and not set(clip) & set("\\:")
        if not safe or any(part in ("", ".", "..") for part in clip.split("/")):
            fail(where, "must be relative paths inside the data folder")
    if len(set(clips)) != len(clips):
        fail(where, "lists a file twice")


def check_synth(synth, where, rules):
    rules.fields(synth, "ParseSynth", where)
    if synth.get("low_hz", 100) >= synth.get("high_hz", 4000):
        fail(where, "low_hz must be below high_hz")
    modes = synth.get("modes", [])
    if not isinstance(modes, list) or len(modes) > rules.limit["kMaxModes"]:
        fail(f"{where}.modes", "must list at most 12 modes")
    for mode in modes:
        known(mode, rules.mode, f"{where}.modes")
        if "hz" not in mode:
            fail(f"{where}.modes", "every mode needs hz")
        for key, value in mode.items():
            number(value, f"{where}.modes.{key}", *rules.mode[key])
    kind = synth.get("kind")
    if kind not in ("noise", "impact", "drops"):
        fail(f"{where}.kind", "must be noise, impact or drops")
    if kind == "impact" and not modes and not synth.get("noise"):
        fail(where, "an impact needs modes or noise")
    if kind == "drops" and not synth.get("rate_hz"):
        fail(where, "drops need rate_hz")
    return kind


def check_layer(layer, where, rules):
    rules.fields(layer, "ParseLayer", where)
    if ("clips" in layer) == ("synth" in layer):
        fail(where, "needs either clips or synth")
    flag(layer, "loop", where)
    if "clips" in layer:
        check_clips(layer["clips"], f"{where}.clips", rules.limit["kMaxLayerClips"])
    elif check_synth(layer["synth"], f"{where}.synth", rules) == "impact" and layer.get("loop"):
        fail(where, "an impact cannot loop")
    if "delay_s" in layer:
        delay = layer["delay_s"]
        if not isinstance(delay, list) or len(delay) != 2:
            fail(f"{where}.delay_s", "must be [shortest, longest]")
        number(delay[1], f"{where}.delay_s", number(delay[0], f"{where}.delay_s", 0, 10), 10)
    limits = {"gain_db": (-90, 24), "pitch": (0.25, 4), "lowpass_hz": (20, 20000)}
    for parameter in rules.parameters:
        if parameter in layer:
            place = f"{where}.{parameter}"
            known(layer[parameter], limits, place)
            for key, points in layer[parameter].items():
                curve(points, f"{place}.{key}", *limits[key], rules.limit["kMaxPoints"])


def check_event(name, event, rules):
    if not NAME.fullmatch(name):
        fail(name, "event names use a-z, 0-9 and _")
    rules.fields(event, "ParseEvent", name)
    if event.get("role") not in rules.roles:
        fail(f"{name}.role", f"unknown role '{event.get('role')}'")
    if "bus" in event and event["bus"] not in rules.buses:
        fail(f"{name}.bus", f"unknown bus '{event['bus']}'")
    flag(event, "spatial", name)
    flag(event, "no_recording", name)
    if event.get("max_distance_m", 60) <= event.get("min_distance_m", 1):
        fail(name, "max_distance_m must be above min_distance_m")
    if event.get("stop_below", 0) > event.get("start_above", 0):
        fail(name, "stop_below must not be above start_above")
    layers = event.get("layers")
    if event.get("no_recording"):
        if "layers" in event:
            fail(name, "has layers, so no_recording must go")
        return
    if not isinstance(layers, list) or not 1 <= len(layers) <= rules.limit["kMaxSoundLayers"]:
        fail(f"{name}.layers", "must list 1 to 4 layers, or the event must say no_recording")
    for index, layer in enumerate(layers):
        check_layer(layer, f"{name}.layers[{index}]", rules)


def once(pairs):
    result = dict(pairs)
    if len(result) != len(pairs):
        fail("document", "a field appears twice")
    return result


def problems(text, root=ROOT):
    """Every event the loader would refuse; it stops at the first, this lists them all."""
    rules = Rules(root)
    try:
        document = json.loads(text, object_pairs_hook=once)
        known(document, ("schema", "summary", "events"), "document")
        if document.get("schema") != rules.schema:
            fail("schema", f"must be {rules.schema}")
        if not isinstance(document.get("events"), dict):
            fail("events", "must be an object")
    except ValueError as error:
        return [str(error)]
    found = []
    for name, event in document["events"].items():
        try:
            check_event(name, event, rules)
        except Refused as error:
            found.append(str(error))
    return found


COMMON = "src/luminumbra_common/"
CLIENT = "src/luminumbra_client/"
BINDINGS = CLIENT + "audio/BodyActionSounds.cpp"
MATERIALS = "data/common/physical_materials.json"
SPECIES = "data/common/creatures/species"
STRUCTURES = "data/common/structures"
TYPES = "include/luminumbra/core/Types.h"
WORLD = CLIENT + "audio/WorldSounds.h"


def read(path):
    return (ROOT / path).read_text(encoding="utf-8")


def kinds_with_cues(body):
    """The BodySoundKind labels of BodySoundCue whose code names a cue, not an empty return."""
    match = re.search(r"BodySoundCue\([^)]*\)\s*{(.*)", body, re.S)
    if not match:
        fail("BodySoundEvents.cpp", "cannot read BodySoundCue")
    parts = re.split(r"(case BodySoundKind::\w+:)", match[1])
    kinds, labels = set(), []
    for part in parts[1:]:
        label = re.fullmatch(r"case BodySoundKind::(\w+):", part)
        if label:
            labels.append(label[1])
            continue
        if part.strip():
            if re.search(r'"[a-z]+(?:_[a-z]+)*\.[a-z_]+"', part):
                kinds.update(labels)
            labels = []
    return kinds


def material_values(source, path):
    """MaterialType names with their numbers."""
    match = re.search(r"enum class MaterialType\b[^;{]*{([^}]+)}", re.sub(r"//[^\n]*", "", source(path)))
    if not match:
        fail(path, "cannot read MaterialType")
    return {name: int(value) for name, value in re.findall(r"(\w+)\s*=\s*(\d+)", match[1])}


def coverage_problems(text, source=read):
    """Compare the actual source enums, cue rows and shipped registries with the bank."""
    events = json.loads(text, object_pairs_hook=once)["events"]
    found = []

    def cpp(path):
        return re.sub(r"//[^\n]*|/\*.*?\*/", "", source(path), flags=re.S)

    def members(kind, path):
        match = re.search(rf"enum class {kind}\b[^;{{]*{{([^}}]+)}}", cpp(path))
        if not match:
            fail(path, f"cannot read {kind}")
        values = [part.split("=")[0].strip() for part in match[1].split(",") if part.strip()]
        if not values or not all(re.fullmatch(r"\w+", v) for v in values):
            fail(path, f"invalid {kind} declaration")
        return values

    def need(where, event):
        if not isinstance(event, str) or event not in events:
            found.append(f"{where}: missing sound event {event!r}")

    def covered(kind, path, mapped, reasons=None):
        for value in members(kind, path):
            if value not in mapped and not (reasons or {}).get(value):
                found.append(f"{kind}::{value}: no sound entry or reason")

    groups = {
        "SessionActionKind": COMMON + "world/SessionAction.h",
        "PropHandling": COMMON + "world/LooseProps.h",
        "Strike": COMMON + "body/MeleeClock.h",
        "Defense": COMMON + "body/MeleeClock.h",
        "AnimalMovement": WORLD,
        "AnimalDoing": WORLD,
    }
    expected = {f"{k}::{v}" for k, path in groups.items() for v in members(k, path)}
    constants = dict(re.findall(r'const char\* (k\w+) = "(\w+)";', cpp(WORLD)))
    for key, event in constants.items():
        need(key, event)
    block = re.search(r"kActions\[\]\s*\{(.*?)\};", cpp(BINDINGS), re.S)
    if not block:
        fail(BINDINGS, "cannot read kActions")
    seen = set()
    for key, fields in re.findall(r"\{(\w+::\w+),\s*((?:[^{}]|\{[^{}]*\})*)\}", block[1]):
        if key in seen or key not in expected:
            found.append(f"{key}: duplicate or unknown binding")
        seen.add(key)
        base, _, extra = fields.partition(",")
        base = base.strip()
        if base == "nullptr":
            if not re.fullmatch(r'\s*"[^"]*\S[^"]*"\s*', extra):
                found.append(f"{key}: missing reason")
        else:
            if base.startswith("VerbEvent::"):
                need(key, constants.get(base.split("::")[1]))
            else:
                need(key, base.strip('"'))
            for voice in re.findall(r'"([^"]*)"', extra):
                need(key, voice)
    # A behavior can also explicitly select the species voice in the runtime switch.
    world = cpp(CLIENT + "audio/WorldSounds.cpp")
    for key in sorted(expected - seen):
        if key.startswith("AnimalDoing::") and re.search(
            rf"case {key}:\s*event = call\(\);", world
        ):
            continue
        found.append(f"{key}: no sound entry or reason")

    containers = cpp(CLIENT + "app/ContainerUse.cpp")
    for kind, header in (("ContainerAct", "WorldContainers"), ("PackAct", "BodyPacks")):
        covered(kind, COMMON + f"world/{header}.h", re.findall(rf"case {kind}::(\w+):", containers))
    # Input requests can be refused. Only committed changes make sounds.
    covered("HandVerb", COMMON + "body/BodyHands.h", (), {
        "Release": "Custody reports the throw", "Drop": "Custody reports the set down",
        "CancelCharge": "No transfer",
    })
    covered("MeleeVerb", COMMON + "body/MeleeClock.h", (), {
        "Heavy": "Strike release", "Feint": "No release", "Morph": "Final strike release",
        "Select": "Changes aim", "Correct": "Changes aim", "Cancel": "No release",
        "Chain": "Next strike release", "Counter": "Resolved defense and strike",
    })

    body_header = COMMON + "body/BodySoundEvents.h"
    body = cpp(COMMON + "body/BodySoundEvents.cpp")
    actions = members("BodySoundAction", body_header)
    covered("GroundVerb", COMMON + "body/GroundActions.h", actions, {"Cancel": "Action end"})
    for kind, header in (("GroundAction", "animation/ActionPose"), ("Traversal", "body/TraversalAdmission")):
        mapped = re.findall(rf"case {kind}::(\w+):\s*return BodySoundAction::\1;", body)
        covered(kind, COMMON + header + ".h", mapped, {
            "None": "Idle", "Jump": "Takeoff from support", "Cancel": "Action end",
        })
    covered("BodySoundKind", body_header, kinds_with_cues(body), {"Count": "End marker"})
    counts = dict(re.findall(r"kBodySound(\w+) = (\d+);", cpp(body_header)))
    for group, kind, header in (("Postures", "Stance", "BodyPosture"),
                                ("Mediums", "SurfaceMode", "Buoyancy")):
        if len(members(kind, COMMON + f"body/{header}.h")) != int(counts[group]):
            found.append(f"{kind}: incomplete sound table")
    # Biped motion publishes idle through limp as consecutive byte values.
    limp = re.search(r"mods\.limp\s*\?\s*(\d+)\s*:", cpp(COMMON + "body/BipedMotion.cpp"))
    if not limp or int(limp[1]) + 1 != int(counts["Gaits"]):
        found.append("gait: incomplete sound table")
    for size, row in (("kBodySoundGaits", "dry"), ("kBodySoundGaits", "wet"),
                      ("kBodySoundPostures", "rows"), ("kBodySoundMediums", "rows"),
                      ("count", "start"), ("count", "end")):
        match = re.search(rf"{size}>\s+{row}\s*{{([^}}]*)}}", body)
        cues = re.findall(r'"([^"]*)"', match[1]) if match else []
        if size == "count":
            expected_cues = [""] + [f"{a.lower()}.{row}" for a in actions[1:actions.index("Unknown")]]
            if cues != expected_cues:
                found.append(f"BodySoundAction: incomplete {row} cues")
        elif len(cues) != int(counts[size.removeprefix("kBodySound")]) or not all(cues):
            found.append(f"{size} {row}: incomplete cues")
    for cue in set(re.findall(r'"([a-z_]+\.[a-z_]+)"', body)):
        need(cue, cue.replace(".", "_"))

    materials = json.loads(source(MATERIALS), object_pairs_hook=once)["materials"]
    ids = set()
    for material in materials:
        key = material["id"]
        if not key or key in ids:
            found.append(f"{key}: invalid or duplicate material")
        ids.add(key)
        for contact in ("footstep", "impact", "scrape"):
            need(f"{key}.{contact}", material.get("audio", {}).get(contact, {}).get("event"))
    covered("SurfaceContact", WORLD, {"Footstep", "Impact", "Scrape"},
            {"None": "Named event"})
    surfaces = dict(re.findall(r'case MaterialType::(\w+):\s*return "(\w+)";', world))
    covered("MaterialType", TYPES, surfaces,
            {"Air": "No support", "Water": "Wade or swim"})
    for key, material in surfaces.items():
        if material not in ids:
            found.append(f"{key}: unknown surface {material!r}")
    # A box of a structure piece has the sound of its solid; one without a surface is silent.
    solids = {v for name, v in material_values(source, TYPES).items() if name in surfaces}
    pieces = sorted(
        path for path in (ROOT / STRUCTURES).glob("*/*.json") if path.name != "placement.json"
    )
    if not pieces:
        fail(STRUCTURES, "no structure pieces found")
    for path in pieces:
        where = path.relative_to(ROOT).as_posix()
        boxes = json.loads(source(where), object_pairs_hook=once).get("boxes", [])
        for index, box in enumerate(boxes):
            material = box.get("material", 0)
            if isinstance(material, bool) or material not in solids:
                found.append(f"{where}: box {index} material {material!r} has no surface sound")

    animals = cpp(CLIENT + "game/WildlifePresentation.cpp")
    mapping = re.findall(r"case Action::(\w+):(?:(?!case ).)*?animal.doing = Doing::(\w+);",
                         animals, re.S)
    covered("CreatureAction", COMMON + "ai/CreatureBrain.h",
            {key for key, value in mapping if f"AnimalDoing::{value}" in expected},
            {"Wander": "Movement only", "Rest": "Quiet"})
    covered("CreatureFlightMode", COMMON + "components/CreatureComponents.h",
            {"TakingOff", "Flying", "Circling", "Landing"} if "CreatureIsAirborne(flight)" in animals else (),
            {"Grounded": "Feet own contact"})
    species = sorted((ROOT / SPECIES).glob("*.json"))
    if not species:
        fail(SPECIES, "no species found")
    for path in species:
        key = json.loads(source(path.relative_to(ROOT)), object_pairs_hook=once)["id"]
        need(key, f"creature_{key}_call")
    for name in ("creature_colony", "creature_unknown_call", "structure_strain"):
        need(name, name)
    return found


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("file", nargs="?", type=Path, default=ROOT / EVENTS)
    path = parser.parse_args().file
    text = path.read_text(encoding="utf-8")
    found = problems(text)
    if not found:
        try:
            found = coverage_problems(text)
        except (ValueError, KeyError, TypeError, AttributeError, OSError) as error:
            found.append(f"cannot read coverage data: {error}")
    for problem in found:
        print(f"sound events: {problem}", file=sys.stderr)
    if found:
        print(f"{path}: invalid or incomplete sound data", file=sys.stderr)
        return 1
    print("sound events: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
