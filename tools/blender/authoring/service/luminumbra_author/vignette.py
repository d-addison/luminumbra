"""Compile Blender slot empties from the selected glTF scene in prefab space."""
import math
import re

from .contracts import digest, parse_json, require

SCHEMA = "luminumbra.vignette.v1"
POOL = re.compile(r"slot:([a-z][a-z0-9_]{0,63})(?:\.[0-9]{3,})?\Z")
STORY = {"age", "neglect", "burn", "flood_line", "damage"}


def check(condition, message):
    require(condition, "vignette.slot", message)


def identifier(value):
    check(isinstance(value, str) and re.fullmatch(r"[a-z][a-z0-9_]{0,63}", value),
          "Expected a lowercase kit identifier.")
    return value


def names(values):
    check(isinstance(values, list) and len(values) <= 64
          and len({identifier(value) for value in values}) == len(values),
          "Expected up to 64 distinct names.")


def bounded(value, maximum):
    return type(value) in (float, int) and 0 <= value <= maximum


def validate(slot):
    check(slot.keys() <= {"id", "pool", "class", "support", "count", "probability", "position",
                          "yaw", "position_jitter", "yaw_jitter", "story", "story_jitter",
                          "trace_stamps", "loot_hook", "part_cultures", "cycle_stride"},
          "Unknown slot option.")
    identifier(slot["id"])
    check(slot["class"] in ("cosmetic", "authority"), "Unknown slot class.")
    check(slot["support"] in ("ground", "socket", "surface"), "Unknown support rule.")
    if "loot_hook" in slot:
        check(slot["class"] == "authority", "Loot needs an authority slot.")
        identifier(slot["loot_hook"])
    if "cycle_stride" in slot:
        check(type(slot["cycle_stride"]) is int and 1 <= slot["cycle_stride"] <= 65535,
              "Expected a positive cycle stride up to 65535.")
    if "probability" in slot:
        check("count" not in slot and bounded(slot["probability"], 1),
              "Use a probability between zero and one or a count range.")
    else:
        count = slot.setdefault("count", [1, 1])
        check(isinstance(count, list) and len(count) == 2 and all(type(n) is int for n in count)
              and 0 <= count[0] <= count[1] <= 64 and count[1] > 0, "Invalid count range.")
    jitter = slot.get("position_jitter", [0, 0, 0])
    check(isinstance(jitter, list) and len(jitter) == 3 and all(bounded(v, 100) for v in jitter)
          and bounded(slot.get("yaw_jitter", 0), 180), "Invalid position or yaw jitter.")
    for field in ("story", "story_jitter"):
        story = slot.get(field, {})
        check(isinstance(story, dict) and story.keys() <= STORY
              and all(bounded(v, 1) for v in story.values()), "Invalid story fields or range.")
    names(slot.get("trace_stamps", []))
    cultures = slot.get("part_cultures", {})
    check(isinstance(cultures, dict), "Expected per-part culture tags.")
    for part, tags in cultures.items():
        identifier(part)
        names(tags)


def compile_vignette(asset_id, markers):
    if not markers:
        return None
    slots, metadata = {}, {}
    for node, key, world in markers:
        match = POOL.fullmatch(node["name"])
        check(match and "mesh" not in node, "Use slot:<pool> on an empty.")
        extras = node["extras"]
        for field in ("vignette_kit", "vignette_id", "vignette_row_step"):
            if field in extras:
                value = extras[field]
                check(metadata.setdefault(field, value) == value, "Conflicting vignette metadata.")
        check(all(abs(world[i]) <= 100 for i in (12, 13, 14)), "Slot exceeds 100 metres.")
        # Only upright, unscaled anchors can be represented by position and yaw.
        c, s = world[0], world[8]
        expected = [c, 0, -s, 0, 0, 1, 0, 0, s, 0, c, 0]
        check(abs(c*c + s*s - 1) <= 1e-5
              and all(abs(a-b) <= 1e-5 for a, b in zip(world, expected)),
              "Apply slot scale and use only yaw in prefab space.")
        options = extras.get("slot_options", {})
        if isinstance(options, str):
            try:
                options = parse_json(options)
            except ValueError:
                check(False, "Expected JSON slot options.")
        check(isinstance(options, dict) and not options.keys() & {"position", "yaw", "pool"},
              "Set the pool and transform on the empty.")
        slot = {"id": "slot_" + digest(key.encode("utf-8"))[:32], "pool": match.group(1),
                "class": "cosmetic", "support": "ground", "position": world[12:15],
                "yaw": math.degrees(math.atan2(s, c)), **options}
        validate(slot)
        check(slot["id"] not in slots, "Duplicate slot ID.")
        slots[slot["id"]] = slot
    check(sum(slot.get("count", [1, 1])[1] for slot in slots.values()) <= 64,
          "Vignette exceeds 64 pieces.")
    default_id = "asset_" + digest(asset_id.encode("utf-8"))[:32]
    result = {"schema": SCHEMA, "id": identifier(metadata.get("vignette_id", default_id)),
              "kit_id": identifier(metadata.get("vignette_kit")),
              "slots": [slots[key] for key in sorted(slots)]}
    if "vignette_row_step" in metadata:
        step = metadata["vignette_row_step"]
        check(type(step) is int and 1 <= step <= 65535, "Invalid vignette row step.")
        result["row_step"] = step
    return result
