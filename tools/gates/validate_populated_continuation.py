"""Validate the populated gate independently of the server's comparison and counters."""
import json
from pathlib import Path
import sys

GATE_TICKS = 30 * 60 * 30

# Independent inventory of this producer's fixed roster. Both branches could
# otherwise lose the same field while still agreeing with their own checksums.
FIELDS = {
    "Transform": "position_x_bits position_y_bits position_z_bits rotation_w_bits "
                 "rotation_x_bits rotation_y_bits rotation_z_bits scale_x_bits scale_y_bits scale_z_bits",
    "Creature": "species_id is_predator hunger_bits stamina_bits energy_bits move_speed_bits "
                "last_action wish_x_bits wish_z_bits eaten",
    "Region": "persistent_id owner_x owner_z region_stamp",
    "Coarse": "tier transition x_mm y_mm z_mm hunger_ppm thirst_ppm needs age_cadences "
              "reproduce_cadences reproduce_cooldown_cadences courting_cadences travel_pending "
              "destination_x destination_z",
    "Genome": "move_speed_bits vigilance_bits hunger_threshold_bits size_scale_bits "
              "vision_cos_half_fov_bits vision_range_bits hearing_range_bits age_ticks "
              "reproduce_cooldown generation female courting_ticks",
    "Senses": "nearest_food_source nearest_threat nearest_water_source threat_distance_bits",
    "Controller": "physics_controlled",
}


def checksum(projection):
    # Match the compact, sorted, integer-bit creature codec, including its trailing LF.
    text = json.dumps(projection, sort_keys=True, ensure_ascii=False, separators=(",", ":"))
    value = 14695981039346656037
    for byte in ("ecology:v3:" + text + "\n").encode("utf-8"):
        value = ((value ^ byte) * 1099511628211) & ((1 << 64) - 1)
    return f"{value:016x}"


def require(condition, message):
    if not condition:
        raise ValueError(message)


def locations(state, tick):
    require(state["tick"] == tick, "wrong checkpoint tick")
    projection = state["projection"]
    require(projection["schema"] == "luminumbra.creature_entities.v1", "wrong creature schema")
    records = projection["entities"]
    require(isinstance(records, list) and len(records) == 2, "missing populated roster")
    ids = [record["id"] for record in records]
    require(all(type(i) is int and 0 < i < state["next_id"] <= 2**63 for i in ids)
            and ids[0] < ids[1], "invalid persistent identity")
    result = {}
    for record, target in zip(records, reversed(ids)):
        components = record["components"]
        require(components.keys() == FIELDS.keys(), "missing component projection")
        for name, fields in FIELDS.items():
            component = components[name]
            require(component["version"] == 1 and component["data"].keys() == set(fields.split()),
                    f"incomplete {name} projection")
        owner = components["Region"]["data"]
        require(owner["persistent_id"] == record["id"], "owner identity mismatch")
        require(0 <= owner["region_stamp"] <= tick, "invalid owner stamp")
        reference = components["Senses"]["data"]["nearest_food_source"]
        require(reference == {"kind": "creature", "id": target}, "lost creature reference")
        result[record["id"]] = ([owner["owner_x"], owner["owner_z"]],
                                components["Coarse"]["data"]["tier"])
    require(state["ecology"] == checksum(projection), "incorrect ecology projection checksum")
    return result


def validate(evidence, ticks=GATE_TICKS):
    require(evidence["schema"] == "luminumbra.populated_continuation.v1", "wrong evidence schema")
    require(evidence["ticks"] == ticks and evidence["tick_rate_hz"] == 30, "wrong duration")
    a, b = evidence["uninterrupted"], evidence["continued"]
    split = ticks // 2
    initial = locations(a["initial"], 0)
    checkpoint = locations(a["checkpoint"], split)
    final = locations(a["final"], ticks)
    locations(b["restored"], split)
    traveler = next(iter(initial))
    journey = a["checkpoint"]["projection"]["entities"][0]["components"]["Coarse"]["data"]
    require(journey["travel_pending"] is True and journey["tier"] == 1
            and journey["age_cadences"] == split, "missing in-flight coarse travel")
    destination = [journey["destination_x"], journey["destination_z"]]
    require(not a["final"]["projection"]["entities"][0]["components"]["Coarse"]["data"]["travel_pending"],
            "travel request still pending")
    require(b["checkpoint"] == b["restored"], "reload differs from checkpoint")
    for name in ("initial", "checkpoint", "final", "events"):
        require(a[name] == b[name], f"continuation differs at {name}")
    require(initial.keys() == checkpoint.keys() == final.keys(), "changed persistent identity")
    require(a["initial"]["next_id"] == a["checkpoint"]["next_id"] == a["final"]["next_id"],
            "allocator changed in fixed roster")
    require(a["checkpoint"]["ecology"] != a["final"]["ecology"], "frozen continuation")

    # Replay the observed ownership and tier changes, including the prefix before saving.
    current = initial.copy()
    arrived = promoted = False
    previous = (0, 0)
    crossed = False
    for event in a["events"]:
        tick, actor = event["tick"], event["id"]
        require(type(tick) is int and type(actor) is int and 0 < tick <= ticks and (tick, actor) > previous
                and actor in current, "invalid events sequence")
        previous = tick, actor
        if tick > split and not crossed:
            require(current == checkpoint, "events disagree with checkpoint")
            crossed = True
        before = (event["from"], event["tier_before"])
        after = (event["to"], event["tier_after"])
        # The traveler can roam outside the anchor again after promotion.
        # Verify the two events in order, then keep replaying to the final state.
        if actor == traveler and tick > split:
            if before[0] != destination and before[1] == 1 and after == (destination, 1):
                arrived = True
            if arrived and before == (destination, 1) and after == (destination, 0):
                promoted = True
        if current[actor] != before:
            raise ValueError("missing travel or promotion events")
        require(before != after and after[1] in (0, 1), "invalid transition")
        current[actor] = after
    require(arrived, "missing travel")
    require(promoted, "missing promotion of traveler")
    require(current == final, "events disagree with final state")


if __name__ == "__main__":
    try:
        validate(json.loads(Path(sys.argv[1]).read_text(encoding="utf-8")))
    except (OSError, IndexError, TypeError, KeyError, ValueError, AttributeError) as error:
        sys.exit(f"Populated continuation refused: {error}")
    print("Populated continuation passed at 54,000 ticks")
