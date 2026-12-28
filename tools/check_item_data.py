#!/usr/bin/env python3
"""Check the item data files without building the engine.

Reads data/common/items/items.json, cooking.json and making.json and applies the rules
of the C++ readers: ItemCatalogue::parse (src/luminumbra_common/game/ItemCatalogue.cpp),
CookingTable::parse (CookingTable.cpp) and MakingTable::parse (MakingTable.cpp). A file
that one of them refuses stops the game from loading, so it must not reach a commit.

It also checks that every item a recipe needs can be had: chest loot, a harvest, or made by
a recipe whose inputs can be had (see check_sources).

Usage: python3 tools/check_item_data.py [--root DIR]
Exit 0 when every file is accepted, 1 with one line per refusal otherwise. Python 3.10.
Not checked here: the container trait limits of ItemContainers (containers.json) and the
fuel bed limits beyond a log's fuel.
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
ITEMS_PATH = "data/common/items/items.json"
COOKING_PATH = "data/common/items/cooking.json"
MAKING_PATH = "data/common/items/making.json"
CONTAINERS_PATH = "data/common/items/containers.json"

ITEMS_SCHEMA = "luminumbra.game.items.v1"
COOKING_SCHEMA = "luminumbra.game.cooking.v1"
MAKING_SCHEMA = "luminumbra.game.making.v1"

MAX_BYTES = 1_048_576
MAX_ITEMS = 4096
MAX_STACK = 1_000_000
U32_MAX = 2**32 - 1
FOOD_MILLI_MAX = 1000
FOOD_STATES = ("raw", "cooked", "dried", "burnt", "spoiled")

COOK_PLACES = 3
COOK_INPUTS = 4
COOK_MAX_SECONDS = 3600
COOK_MAX_FUELS = 16
COOK_MAX_RECIPES = 64
HEAT_UNITS_PER_SECOND = 30_000
LOG_FUEL = 10_800_000

MAKE_MAX_RECIPES = 64
MAKE_MAX_INPUTS = 6
MAKE_MAX_COUNT = 99
MAKE_MAX_TICKS = 1800

# What plants give when harvested. The names are fixed in game/HarvestItems.cpp (a test reads
# that file, so the two cannot differ).
HARVEST_ITEMS = ("berries", "garden-greens")
# Items that a recipe needs although nothing in the data or the harvest gives them yet. Each
# entry needs a reason, and an entry that is no longer needed is an error.
NO_SOURCE_YET = {
    "raw-fish": "fishing is not in the engine yet; no rule gives raw fish",
}

OPTIONAL_ITEM_KEYS = ("render", "sound", "fallback", "food_milli", "stack", "kind", "tool_action",
                      "wear_per_use", "repair_material", "food_state", "keep_ticks",
                      "spoils_into", "cell", "socket")
REQUIRED_ITEM_KEYS = ("id", "despawn_after", "payload", "mass_g", "volume_ml")


class Refused(Exception):
    pass


def require(condition: bool, text: str) -> None:
    if not condition:
        raise Refused(text)


def unique_keys(pairs):
    keys = [key for key, _ in pairs]
    if len(set(keys)) != len(keys):
        raise Refused("a key is used twice in one object")
    return dict(pairs)


def refuse_number(text: str):
    # "-0" is a whole number to Python and a refused one to the C++ reader's JSON library.
    if text == "-0":
        raise Refused("bad number: -0")
    return int(text)


def refuse_lone_surrogates(value) -> None:
    """A string escape such as "\\ud800" loads in Python; the C++ reader refuses it."""
    if isinstance(value, str):
        require(not any("\ud800" <= c <= "\udfff" for c in value),
                "a string holds half of a surrogate pair")
    elif isinstance(value, list):
        for entry in value:
            refuse_lone_surrogates(entry)
    elif isinstance(value, dict):
        for key, entry in value.items():
            refuse_lone_surrogates(key)
            refuse_lone_surrogates(entry)


def parse_json(data: bytes):
    require(0 < len(data) <= MAX_BYTES, "empty or oversized")
    try:
        document = json.loads(data.decode("utf-8"), object_pairs_hook=unique_keys,
                              parse_int=refuse_number,
                              parse_constant=lambda c: (_ for _ in ()).throw(Refused("bad number")))
    except (UnicodeDecodeError, json.JSONDecodeError) as error:
        raise Refused(f"not valid JSON: {error}") from error
    refuse_lone_surrogates(document)
    return document


def is_uint(value, least=0, most=U32_MAX) -> bool:
    return isinstance(value, int) and not isinstance(value, bool) and least <= value <= most


def number(value, least: int, most: int, what: str) -> int:
    require(is_uint(value, least, most), f"{what} must be a whole number in {least}..{most}")
    return value


def name_valid(name) -> bool:
    """[a-z0-9-], no leading, trailing or doubled hyphen, at most 64."""
    if not isinstance(name, str) or not name or len(name) > 64:
        return False
    if name[0] == "-" or name[-1] == "-" or "--" in name:
        return False
    return all("a" <= c <= "z" or "0" <= c <= "9" or c == "-" for c in name)


def id_valid(value) -> bool:
    """The id grammar of the cooking and making rows (hyphens may double)."""
    return (isinstance(value, str) and 0 < len(value) <= 64
            and all("a" <= c <= "z" or "0" <= c <= "9" or c == "-" for c in value))


def part_valid(part) -> bool:
    """[a-z][a-z0-9_]{0,63}"""
    if not isinstance(part, str) or not part or len(part) > 64 or not "a" <= part[0] <= "z":
        return False
    return all("a" <= c <= "z" or "0" <= c <= "9" or c == "_" for c in part)


def kit_key_valid(key: str) -> bool:
    split = key.rfind("-v")
    if len(key) > 64 or split <= 0 or not "a" <= key[0] <= "z":
        return False
    if not all("a" <= c <= "z" or "0" <= c <= "9" or c in "_-" for c in key[:split]):
        return False
    digit = False
    for c in key[split + 2:]:
        if c == "." and digit:
            digit = False
        elif "0" <= c <= "9":
            digit = True
        else:
            return False
    return digit


def item_type_id(name: str) -> int:
    value = 2166136261
    for byte in name.encode("utf-8"):
        value = ((value ^ byte) * 16777619) & U32_MAX
    return value


def item_name(entry: dict, key: str) -> str:
    require(key in entry and name_valid(entry[key]), f"{key} requires a valid name")
    return entry[key]


def positive(entry: dict, key: str, limit: int) -> int:
    require(key in entry and is_uint(entry[key], 1, limit),
            f"{key} must be an integer in 1..{limit}")
    return entry[key]


def check_cell_rules(rules) -> dict:
    require(isinstance(rules, dict) and set(rules) == {
        "capacity", "progress_per_unit", "crank_cooldown_ticks", "crank_units"},
            "cell rules need exactly capacity, progress_per_unit, crank_cooldown_ticks and crank_units")
    cap = positive(rules, "capacity", 65535)
    positive(rules, "progress_per_unit", 65535)
    positive(rules, "crank_cooldown_ticks", 1 << 30)
    crank = positive(rules, "crank_units", 65535)
    require(crank <= cap, "crank_units exceeds the capacity")
    return {"capacity": cap}


def check_socket_rules(rules) -> dict:
    require(isinstance(rules, dict) and set(rules) == {
        "hand_speed_milli", "powered_speed_milli", "charge_per_use"},
            "socket needs exactly hand_speed_milli, powered_speed_milli and charge_per_use")
    return {
        "hand_speed_milli": positive(rules, "hand_speed_milli", 1_000_000),
        "powered_speed_milli": positive(rules, "powered_speed_milli", 1_000_000),
        "charge_per_use": positive(rules, "charge_per_use", 65535),
    }


def work_ticks(speed_milli: int, condition: int) -> int:
    divisor = speed_milli * (500 + 5 * min(condition, 100))
    numerator = 6 * 1000 * 1000
    return max(1, (numerator + divisor - 1) // divisor)


def check_item_kind(entry: dict, item: dict) -> None:
    kind = item_name(entry, "kind") if "kind" in entry else "plain"
    item["kind"] = kind
    if kind != "tool":
        require(not any(k in entry for k in ("tool_action", "wear_per_use", "socket"))
                and (kind == "cell" or "repair_material" not in entry),
                "tool fields require kind tool")
    if kind != "cell":
        require("cell" not in entry, "cell rules require kind cell")
    if kind != "food":
        require(not any(k in entry for k in ("food_state", "keep_ticks", "spoils_into")),
                "food fields require kind food")
    if kind == "plain":
        return
    require(item["payload"] == 0, "tools and food require zero payload for storage")
    if kind == "cell":
        require(entry.get("stack", 1) == 1 and "food_milli" not in entry
                and entry["despawn_after"] == 0 and "cell" in entry,
                "cells require stack 1, zero despawn_after, rules and no food_milli")
        item["cell"] = check_cell_rules(entry["cell"])
        item["repair_material"] = item_name(entry, "repair_material") \
            if "repair_material" in entry else ""
        return
    if kind == "tool":
        require(entry.get("stack", 1) == 1 and "food_milli" not in entry,
                "tools require stack 1 and cannot have food_milli")
        item["tool_action"] = item_name(entry, "tool_action")
        positive(entry, "wear_per_use", 100)
        item["repair_material"] = item_name(entry, "repair_material") \
            if "repair_material" in entry else ""
        if "socket" in entry:
            require(entry["despawn_after"] == 0, "socketed tools require zero despawn_after")
            item["socket"] = check_socket_rules(entry["socket"])
        return
    require(kind == "food", "kind must be plain, tool, food or cell")
    state = item_name(entry, "food_state")
    require(state in FOOD_STATES, "food_state must be raw, cooked, dried, burnt or spoiled")
    item["food_state"] = state
    item["spoils_into"] = ""
    if state in ("spoiled", "burnt"):
        require("keep_ticks" not in entry and "spoils_into" not in entry,
                "burnt and spoiled food cannot spoil again")
        require(state != "spoiled" or "food_milli" not in entry,
                "spoiled food cannot have food_milli")
    else:
        positive(entry, "keep_ticks", U32_MAX)
        if "spoils_into" in entry:
            item["spoils_into"] = item_name(entry, "spoils_into")


def check_items(data: bytes) -> dict:
    """Returns the items by id, each as a small dict (kind, payload, tool_action, ...)."""
    require(data.endswith(b"\n") and b"\r" not in data and not data.startswith(b"\xef\xbb\xbf"),
            "expected bounded UTF-8, LF, no BOM and final LF")
    document = parse_json(data)
    require(isinstance(document, dict) and set(document) == {"schema", "items"}
            and document["schema"] == ITEMS_SCHEMA and isinstance(document["items"], list)
            and len(document["items"]) <= MAX_ITEMS, "invalid catalogue root/schema/limit")
    items: dict = {}
    types: dict = {}
    previous = ""
    for entry in document["items"]:
        require(isinstance(entry, dict), "invalid item keys")
        require(all(key in entry for key in REQUIRED_ITEM_KEYS)
                and set(entry) <= set(REQUIRED_ITEM_KEYS) | set(OPTIONAL_ITEM_KEYS),
                f"invalid item keys in {entry.get('id', '?')}")
        identity = entry["id"]
        require(name_valid(identity) and (not previous or identity > previous),
                f"invalid, duplicate or unsorted item id {identity!r}")
        previous = identity
        item = {"id": identity}
        kind_type = item_type_id(identity)
        require(kind_type != 0 and kind_type not in types, f"zero or colliding item type {identity}")
        types[kind_type] = identity
        for key in ("despawn_after", "payload", "mass_g", "volume_ml"):
            require(is_uint(entry[key]), f"{identity}: {key} expected strict u32")
        item["payload"] = entry["payload"]
        if "render" in entry:
            render = entry["render"]
            require(isinstance(render, dict) and set(render) == {"model_id", "material_id"}
                    and isinstance(render["model_id"], str) and is_uint(render["material_id"]),
                    f"{identity}: invalid render keys")
            kit, colon, part = render["model_id"].partition(":")
            require(colon == ":" and kit_key_valid(kit) and part_valid(part),
                    f"{identity}: malformed render model_id, expected <kit key>:<part id>")
        for key in ("sound", "fallback"):
            if key in entry:
                require(part_valid(entry[key]), f"{identity}: invalid item {key}")
        if "food_milli" in entry:
            require(is_uint(entry["food_milli"], 1, FOOD_MILLI_MAX),
                    f"{identity}: food_milli is outside 1..1000")
        if "stack" in entry:
            require(is_uint(entry["stack"], 1, MAX_STACK), f"{identity}: stack is outside 1..1000000")
        try:
            check_item_kind(entry, item)
        except Refused as error:
            raise Refused(f"{identity}: {error}") from error
        items[identity] = item
    cells = [item for item in items.values() if item["kind"] == "cell"]
    require(len(cells) <= 1, "at most one cell definition is allowed")
    for identity, item in items.items():
        material = item.get("repair_material", "")
        require(not material or (material != identity and material in items),
                f"invalid repair_material for {identity}")
        target = item.get("spoils_into", "")
        require(not target or (target in items and items[target]["kind"] == "food"
                               and items[target]["food_state"] == "spoiled"),
                f"spoils_into must name spoiled food for {identity}")
        if "socket" in item:
            require(len(cells) == 1, f"socket of {identity} requires a cell definition")
            sock = item["socket"]
            require(sock["charge_per_use"] <= cells[0]["cell"]["capacity"],
                    f"socket of {identity} exceeds cell capacity")
            for cond in range(101):
                require(work_ticks(sock["powered_speed_milli"], cond)
                        < work_ticks(sock["hand_speed_milli"], cond),
                        f"socket of {identity} does not shorten the work")
    return items


def food_in(items: dict, name, state: str, what: str) -> dict:
    require(isinstance(name, str) and name in items, f"{what} names an unknown item")
    item = items[name]
    require(item["kind"] == "food" and item["food_state"] == state and item["payload"] == 0,
            f"{what} {name} is not food in the state that the recipe needs")
    return item


def check_cooking(data: bytes, items: dict) -> None:
    document = parse_json(data)
    require(isinstance(document, dict) and len(document) == 4
            and document.get("schema") == COOKING_SCHEMA, "invalid root or schema")
    fuels = document.get("fuels")
    require(isinstance(fuels, list) and len(fuels) <= COOK_MAX_FUELS, "invalid fuels")
    seen_fuel = set()
    for row in fuels:
        require(isinstance(row, dict) and set(row) == {"item", "burn_seconds"}, "invalid fuel keys")
        name = row["item"]
        require(isinstance(name, str) and name in items, "fuel names an unknown item")
        require(items[name]["kind"] == "plain" and items[name]["payload"] == 0,
                f"fuel {name} must be a plain item")
        seconds = number(row["burn_seconds"], 1, COOK_MAX_SECONDS, "burn_seconds")
        require(seconds * HEAT_UNITS_PER_SECOND <= LOG_FUEL, f"a log of the fuel bed cannot hold {name}")
        require(name not in seen_fuel, f"fuel named twice: {name}")
        seen_fuel.add(name)
    holders = document.get("holders")
    require(isinstance(holders, list) and 0 < len(holders) <= COOK_PLACES, "invalid holders")
    slots = {}
    for row in holders:
        require(isinstance(row, dict) and set(row) == {"id", "slots", "heat"}
                and id_valid(row["id"]), "invalid holder keys")
        require(row["id"] not in slots, f"holder named twice: {row['id']}")
        slots[row["id"]] = number(row["slots"], 1, COOK_INPUTS, "slots")
        require(row["heat"] in ("flames", "any"), "heat must be flames or any")
    recipes = document.get("recipes")
    require(isinstance(recipes, list) and 0 < len(recipes) <= COOK_MAX_RECIPES, "invalid recipes")
    ids = set()
    combinations = set()
    keys = {"id", "holder", "inputs", "output", "burnt", "cook_seconds", "burn_seconds"}
    for row in recipes:
        require(isinstance(row, dict) and set(row) == keys and id_valid(row["id"]),
                "invalid recipe keys")
        require(row["id"] not in ids, f"recipe named twice: {row['id']}")
        ids.add(row["id"])
        recipe = row["id"]
        require(row["holder"] in slots, f"recipe {recipe} names no holder")
        inputs = row["inputs"]
        require(isinstance(inputs, list) and 0 < len(inputs) <= slots[row["holder"]],
                f"recipe {recipe} has more inputs than {row['holder']} holds")
        for name in inputs:
            food_in(items, name, "raw", "input")
        output = row["output"]
        require(isinstance(output, str) and output in items, "output names an unknown item")
        food_in(items, output, "dried" if items[output].get("food_state") == "dried" else "cooked",
                "output")
        food_in(items, row["burnt"], "burnt", "burnt")
        number(row["cook_seconds"], 1, COOK_MAX_SECONDS, "cook_seconds")
        number(row["burn_seconds"], 1, COOK_MAX_SECONDS, "burn_seconds")
        combination = (row["holder"], tuple(sorted(item_type_id(n) for n in inputs)))
        require(combination not in combinations,
                f"two recipes make something of the same things on {row['holder']}")
        combinations.add(combination)


def check_making(data: bytes, items: dict) -> None:
    document = parse_json(data)
    require(isinstance(document, dict) and len(document) == 3
            and document.get("schema") == MAKING_SCHEMA, "invalid root or schema")
    repair = document.get("repair")
    require(isinstance(repair, dict) and set(repair) == {"gain", "ticks"}, "invalid repair keys")
    number(repair["gain"], 1, 100, "gain")
    number(repair["ticks"], 1, MAKE_MAX_TICKS, "ticks")
    recipes = document.get("recipes")
    require(isinstance(recipes, list) and 0 < len(recipes) <= MAKE_MAX_RECIPES, "invalid recipes")
    tool_actions = {item["tool_action"] for item in items.values() if item["kind"] == "tool"}
    base = {"id", "place", "level", "inputs", "output", "ticks"}
    ids = set()

    def amount(row, what):
        require(isinstance(row, dict) and set(row) == {"item", "count"}, f"invalid {what}")
        require(isinstance(row["item"], str) and row["item"] in items
                and items[row["item"]]["payload"] == 0, f"{what} names an unknown item")
        number(row["count"], 1, MAKE_MAX_COUNT, "count")
        return row["item"]

    for row in recipes:
        require(isinstance(row, dict) and set(row) in (base, base | {"tool"})
                and id_valid(row["id"]), "invalid recipe keys")
        recipe = row["id"]
        require(recipe not in ids, f"recipe named twice: {recipe}")
        ids.add(recipe)
        require(row["place"] in ("hand", "fire"), "place must be hand or fire")
        number(row["level"], 1, 3, "level")
        number(row["ticks"], 1, MAKE_MAX_TICKS, "ticks")
        inputs = row["inputs"]
        require(isinstance(inputs, list) and 0 < len(inputs) <= MAKE_MAX_INPUTS,
                f"recipe {recipe} has no inputs or too many")
        used = set()
        for entry in inputs:
            name = amount(entry, "input")
            require(items[name]["kind"] == "plain",
                    f"recipe {recipe} uses up something that is not a plain item: {name}")
            require(name not in used, f"recipe {recipe} names an input twice")
            used.add(name)
        amount(row["output"], "output")
        if "tool" in row:
            require(isinstance(row["tool"], str) and row["tool"] in tool_actions,
                    f"recipe {recipe} needs a tool that no item is")


def check_sources(root: Path, items: dict) -> None:
    """Every item that a recipe, a fuel, a repair or a recipe's tool needs can be had: it is
    chest loot, a harvest, or made by a recipe whose own inputs can be had (another recipe,
    and so on) and whose tool, if it needs one, can be had without it, or it is listed with a reason in NO_SOURCE_YET."""
    making = parse_json((root / MAKING_PATH).read_bytes())
    cooking = parse_json((root / COOKING_PATH).read_bytes())
    containers = parse_json((root / CONTAINERS_PATH).read_bytes())
    loot = set()
    for place in containers["places"]:
        for entry in place["loot"]:
            require(entry["item"] in items, f"loot of an unknown item {entry['item']}")
            loot.add(entry["item"])
    def tools_for(action):
        return {name for name, item in items.items() if item.get("tool_action") == action}

    # (who, what it uses, the tools of which it needs one, what it gives)
    rules = [(f"recipe {row['id']}", [e["item"] for e in row["inputs"]],
              tools_for(row["tool"]) if "tool" in row else None, [row["output"]["item"]])
             for row in making["recipes"]]
    rules += [(f"recipe {row['id']}", list(row["inputs"]), None, [row["output"], row["burnt"]])
              for row in cooking["recipes"]]
    needs = []  # (what, item)
    for name, inputs, _, _ in rules:
        needs += [(name, item) for item in inputs]
    needs += [(f"the fire (fuel {row['item']})", row["item"]) for row in cooking["fuels"]]
    needs += [(f"the repair of {name}", item["repair_material"])
              for name, item in items.items() if item.get("repair_material")]
    for name in NO_SOURCE_YET:
        require(name in items, f"NO_SOURCE_YET names an unknown item {name}")
    can_be_had = set(loot) | set(HARVEST_ITEMS) | set(NO_SOURCE_YET)
    changed = True
    while changed:
        changed = False
        for _, inputs, tools, outputs in rules:
            if (all(item in can_be_had for item in inputs)
                    and (tools is None or tools & can_be_had)
                    and not set(outputs) <= can_be_had):
                can_be_had |= set(outputs)
                changed = True
    for who, item in needs:
        require(item in can_be_had, f"{who} needs {item}, which nothing in the data gives")
    for row in making["recipes"]:
        tool = row.get("tool")
        if tool:
            require(tools_for(tool) & can_be_had,
                    f"recipe {row['id']} needs a {tool} tool, which nothing in the data gives")
    needed = {item for _, item in needs}
    for name in NO_SOURCE_YET:
        require(name in needed and name not in loot and name not in HARVEST_ITEMS,
                f"NO_SOURCE_YET lists {name}, which is not needed or already has a source")


def check_root(root: Path) -> list:
    """One line per refusal; empty when all three files are accepted."""
    errors = []
    try:
        items = check_items((root / ITEMS_PATH).read_bytes())
    except (Refused, OSError, TypeError, KeyError, AttributeError) as error:
        return [f"{ITEMS_PATH}: {error}"]
    for path, check in ((COOKING_PATH, check_cooking), (MAKING_PATH, check_making)):
        try:
            check((root / path).read_bytes(), items)
        except (Refused, OSError, TypeError, KeyError, AttributeError) as error:
            errors.append(f"{path}: {error}")
    if not errors:
        try:
            check_sources(root, items)
        except (Refused, OSError, TypeError, KeyError, AttributeError) as error:
            errors.append(f"item sources: {error}")
    return errors


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--root", type=Path, default=ROOT)
    args = parser.parse_args()
    errors = check_root(args.root.resolve())
    for line in errors:
        print(f"item data: FAIL - {line}", file=sys.stderr)
    if not errors:
        print("item data: PASS - items.json, cooking.json and making.json are accepted")
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
