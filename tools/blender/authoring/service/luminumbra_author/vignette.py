"""Compile Blender slot empties from the selected glTF scene in prefab space."""
import math
import re

from .contracts import digest, parse_json, require

SCHEMA = "luminumbra.vignette.v1"
POOL = re.compile(r"slot:([a-z][a-z0-9_]{0,63})(?:\.[0-9]{3,})?\Z")
STORY = {"age", "neglect", "burn", "flood_line", "damage"}
STORYLINE_KEYS = {"story_seed", "order", "previous", "next", "trace_stamps", "story", "story_jitter"}
TOP_LEVEL_KEYS = {"schema", "kit_id", "id", "row_step", "storyline", "slots"}
REQUIRED_TOP_LEVEL_KEYS = {"schema", "kit_id", "id", "slots"}
REQUIRED_SLOT_KEYS = {"id", "pool", "class", "position", "support"}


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
    return type(value) in (float, int) and math.isfinite(value) and 0 <= value <= maximum


def signed_bounded(value, limit):
    return type(value) in (float, int) and math.isfinite(value) and -limit <= value <= limit


def validate_story(story, message):
    check(isinstance(story, dict) and story.keys() <= STORY
          and all(bounded(v, 1) for v in story.values()), message)


def validate_storyline(storyline, vignette_id):
    check(isinstance(storyline, dict)
          and {"story_seed", "order"} <= storyline.keys() <= STORYLINE_KEYS,
          "Invalid storyline fields.")
    identifier(storyline["story_seed"])
    order = storyline["order"]
    check(type(order) is int and 0 <= order <= 63,
          "Expected storyline order between 0 and 63.")
    previous = storyline.get("previous")
    if "previous" in storyline:
        identifier(previous)
        check(order > 0, "First storyline vignette cannot declare a previous link.")
        check(previous != vignette_id, "Storyline previous link cannot reference itself.")
    if "next" in storyline:
        next_id = identifier(storyline["next"])
        check(next_id != vignette_id, "Storyline next link cannot reference itself.")
        if "previous" in storyline:
            check(next_id != previous, "Storyline previous and next links must differ.")
    if "trace_stamps" in storyline:
        names(storyline["trace_stamps"])
    for field in ("story", "story_jitter"):
        if field in storyline:
            validate_story(storyline[field], "Invalid storyline story fields or range.")


def validate(slot):
    check(slot.keys() <= {"id", "pool", "class", "support", "count", "probability", "position",
                          "yaw", "position_jitter", "yaw_jitter", "story", "story_jitter",
                          "trace_stamps", "loot_hook", "part_cultures", "cycle_stride"},
          "Unknown slot option.")
    identifier(slot["id"])
    identifier(slot["pool"])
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
    position = slot.get("position")
    check(isinstance(position, list) and len(position) == 3
          and all(signed_bounded(v, 100) for v in position), "Invalid slot position.")
    check(signed_bounded(slot.get("yaw", 0), 180), "Invalid slot yaw.")
    jitter = slot.get("position_jitter", [0, 0, 0])
    check(isinstance(jitter, list) and len(jitter) == 3 and all(bounded(v, 100) for v in jitter)
          and bounded(slot.get("yaw_jitter", 0), 180), "Invalid position or yaw jitter.")
    for field in ("story", "story_jitter"):
        validate_story(slot.get(field, {}), "Invalid story fields or range.")
    names(slot.get("trace_stamps", []))
    cultures = slot.get("part_cultures", {})
    check(isinstance(cultures, dict), "Expected per-part culture tags.")
    for part, tags in cultures.items():
        identifier(part)
        names(tags)


def validate_vignette(document):
    check(isinstance(document, dict)
          and REQUIRED_TOP_LEVEL_KEYS <= document.keys() <= TOP_LEVEL_KEYS,
          "Unexpected or missing vignette top-level fields.")
    check(document["schema"] == SCHEMA, "Unsupported vignette schema.")
    identifier(document["kit_id"])
    vignette_id = identifier(document["id"])
    if "row_step" in document:
        step = document["row_step"]
        check(type(step) is int and 1 <= step <= 65535, "Invalid vignette row step.")
    if "storyline" in document:
        validate_storyline(document["storyline"], vignette_id)
    slots = document["slots"]
    check(isinstance(slots, list) and 1 <= len(slots) <= 64,
          "Vignette needs between 1 and 64 slots.")
    seen = set()
    capacity = 0
    for raw_slot in slots:
        check(isinstance(raw_slot, dict) and REQUIRED_SLOT_KEYS <= raw_slot.keys(),
              "Missing required slot fields.")
        check(("count" in raw_slot) != ("probability" in raw_slot),
              "Specify exactly one of count and probability.")
        slot = dict(raw_slot)
        validate(slot)
        check(slot["id"] not in seen, "Duplicate slot ID.")
        seen.add(slot["id"])
        capacity += slot["count"][1] if "count" in slot else 1
    check(capacity <= 64, "Vignette exceeds 64 pieces.")
    return document


def link_storyline(vignettes):
    check(isinstance(vignettes, list) and 2 <= len(vignettes) <= 64,
          "Storyline requires between 2 and 64 linked vignettes.")
    known_ids = set()
    seen_orders = set()
    kit_id = None
    story_seed = None
    for vignette in vignettes:
        validate_vignette(vignette)
        check("storyline" in vignette, "Storyline contains an unlinked vignette.")
        link = vignette["storyline"]
        if kit_id is None:
            kit_id = vignette["kit_id"]
            story_seed = link["story_seed"]
        else:
            check(vignette["kit_id"] == kit_id, "Storyline kit_id mismatch.")
            check(link["story_seed"] == story_seed, "Storyline story_seed mismatch.")
        check(vignette["id"] not in known_ids, "Duplicate vignette ID in storyline.")
        known_ids.add(vignette["id"])
        check(link["order"] not in seen_orders, "Duplicate storyline order.")
        seen_orders.add(link["order"])

    ordered = sorted(vignettes, key=lambda v: v["storyline"]["order"])
    shared_story = {}
    shared_jitter = {}
    for index, vignette in enumerate(ordered):
        link = vignette["storyline"]
        check(link["order"] == index, "Storyline order must be contiguous starting at zero.")
        if "previous" in link:
            check(index > 0, "First storyline vignette cannot declare a previous link.")
            check(link["previous"] in known_ids, "Unknown storyline previous link.")
            check(link["previous"] == ordered[index - 1]["id"], "Broken storyline previous link.")
        if "next" in link:
            check(index + 1 < len(ordered), "Last storyline vignette cannot declare a next link.")
            check(link["next"] in known_ids, "Unknown storyline next link.")
            check(link["next"] == ordered[index + 1]["id"], "Broken storyline next link.")
        if index + 1 == len(ordered):
            check(not link.get("trace_stamps", []),
                  "Last storyline vignette cannot declare outgoing trace stamps.")
        for channel, value in link.get("story", {}).items():
            if channel in shared_story:
                check(shared_story[channel] == value, "Conflicting storyline story state.")
            else:
                shared_story[channel] = value
        for channel, value in link.get("story_jitter", {}).items():
            if channel in shared_jitter:
                check(shared_jitter[channel] == value, "Conflicting storyline story jitter.")
            else:
                shared_jitter[channel] = value
    return ordered


def compile_vignette(asset_id, markers):
    if not markers:
        return None
    slots, metadata = {}, {}
    for node, key, world in markers:
        match = POOL.fullmatch(node["name"])
        check(match and "mesh" not in node, "Use slot:<pool> on an empty.")
        extras = node["extras"]
        for field in ("vignette_kit", "vignette_id", "vignette_row_step", "vignette_storyline"):
            if field in extras:
                value = extras[field]
                if field == "vignette_storyline" and isinstance(value, str):
                    try:
                        value = parse_json(value)
                    except ValueError:
                        check(False, "Expected JSON storyline metadata.")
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
    if "vignette_storyline" in metadata:
        validate_storyline(metadata["vignette_storyline"], result["id"])
        result["storyline"] = metadata["vignette_storyline"]
    return result
