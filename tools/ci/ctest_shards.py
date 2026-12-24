#!/usr/bin/env python3
"""Plan deterministic CTest shards and validate their exact executed union."""

import argparse
import hashlib
import json
import math
import os
import re
from pathlib import Path, PurePosixPath, PureWindowsPath
import shutil
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET


PROFILES = {"asan": ("debug-asan", 2, 300), "gcc": ("release", 4, 180),
            "msvc": ("release", 4, 180), "ucrt64": ("release", 4, 360)}
SHARD_COUNTS = {"asan": 8, "gcc": 3, "msvc": 2, "ucrt64": 2}
ASAN_SUITES = ("SimBudgetWorldParity.", "AmbientDeterminismReceipt.")
FLOORS = {"gcc": 2340, "msvc": 2320, "ucrt64": 2320, "asan": 2320}
HEAVY_NAMES = frozenset(
    "ActiveRegions/SimBudgetWorldParity.Populated3600TicksPreserveWorldHashAndReplayWork/" + variant
    for variant in ("Disabled", "Enabled")
)
# Warn-only timings drift thresholds (seconds, ratio). Never gates a job.
DRIFT_DELTA = 30.0
DRIFT_RATIO = 3.0
DRIFT_UNLISTED = 30.0
DRIFT_ROWS = 40
RELATIONS = {"FIXTURES_SETUP", "FIXTURES_CLEANUP", "FIXTURES_REQUIRED", "DEPENDS", "RESOURCE_LOCK"}


def require(condition, message):
    if not condition:
        raise ValueError(message)


def unique_object(pairs):
    result = {}
    for key, value in pairs:
        require(key not in result, "duplicate JSON key")
        result[key] = value
    return result


def read_json(path):
    return json.loads(path.read_text(encoding="utf-8-sig"), object_pairs_hook=unique_object)


def inventory(document):
    require(isinstance(document, dict) and isinstance(document.get("tests"), list), "malformed CTest inventory")
    tests = document["tests"]
    require(tests, "empty CTest inventory")
    names = []
    for test in tests:
        require(isinstance(test, dict) and isinstance(test.get("name"), str) and test["name"],
                "malformed CTest test name")
        name = test["name"]
        require("_NOT_BUILT" not in name, "CTest contains _NOT_BUILT placeholder")
        names.append(name)
        command = test.get("command")
        require(isinstance(command, list) and command and command[0] and all(isinstance(item, str) for item in command)
                and not any("_NOT_BUILT" in item for item in command), "malformed or unbuilt CTest command")
        props = test.get("properties", [])
        require(isinstance(props, list), "malformed CTest properties")
        seen = set()
        for prop in props:
            require(isinstance(prop, dict) and isinstance(prop.get("name"), str)
                    and "value" in prop and prop["name"] not in seen, "malformed or duplicate CTest property")
            seen.add(prop["name"])
            if prop["name"] in RELATIONS | {"LABELS"}:
                require(isinstance(prop["value"], list) and
                        all(isinstance(value, str) and value for value in prop["value"]),
                        "malformed CTest relationship")
    require(len(names) == len(set(names)), "duplicate CTest names")
    return tests


def roster(directory):
    return inventory(read_json(directory / "ctest.inventory.json"))


def planned_roster(directory):
    return [test["name"] for test in roster(directory)]


def filtered_tests(tests):
    return [test for test in tests if not any(prop["name"] == "LABELS" and
            any("manual" in label for label in prop["value"]) for prop in test.get("properties", []))]


def select_tests(tests, profile, selection):
    names = [test["name"] for test in tests]
    # None preserves the unselected library API used by the legacy ASan wrapper.
    # Every CLI plan and merge supplies an explicit, validated policy selection.
    if selection is None:
        return names
    require(selection in ("full", "light", "heavy"), "unknown correctness selection")
    require(len(names) >= FLOORS[profile], "full discovered inventory below floor")
    labelled = {test["name"] for test in tests if any(
        prop["name"] == "LABELS" and "heavy" in prop["value"] for prop in test.get("properties", []))}
    require(HEAVY_NAMES <= set(names) and labelled == HEAVY_NAMES,
            "reviewed heavy roster or labels differ from discovered inventory")
    heavy = [name for name in names if name in HEAVY_NAMES]
    light = [name for name in names if name not in HEAVY_NAMES]
    require(not set(light).intersection(heavy) and set(light) | set(heavy) == set(names),
            "light/heavy union differs from full inventory")
    return names if selection == "full" else light if selection == "light" else heavy


def selection_policy(needs_heavy, explicit=None):
    return explicit if explicit is not None else "light" if needs_heavy == "false" else "full"


def validate_union(names, parts):
    require(isinstance(parts, list) and all(isinstance(part, list) and
            all(isinstance(name, str) and name for name in part) for part in parts), "malformed shard partitions")
    require(all(parts), "empty CTest shard")
    flattened = [name for part in parts for name in part]
    require(len(flattened) == len(set(flattened)), "overlapping or duplicate shard tests")
    require(set(flattened) == set(names), "partition union differs from eligible inventory")


def relationship_groups(all_tests, eligible, profile):
    inventory({"tests": all_tests})
    names = [test["name"] for test in all_tests]
    require(eligible and len(eligible) == len(set(eligible)) and set(eligible) <= set(names),
            "empty, duplicate or unknown eligible tests")
    selected = set(eligible)
    excluded_manual = set(names) - {test["name"] for test in filtered_tests(all_tests)} - selected
    groups = {name: {name} for name in names}

    def join(left, right):
        combined = groups[left] | groups[right]
        for member in combined:
            groups[member] = combined

    related = {}
    isolated_gl = set()
    for test in all_tests:
        name = test["name"]
        for prop in test.get("properties", []):
            kind = prop["name"]
            if kind not in RELATIONS:
                continue
            # Excluded manual tests never execute, so their locks need no shard
            # placement. Keep all fixture/dependency edges, even through them,
            # and every lock edge of selected manual or nonmanual tests.
            if kind == "RESOURCE_LOCK" and name in excluded_manual:
                continue
            for value in prop["value"]:
                # Each ASan and Windows shard runs in its own job with an isolated
                # software-GL context. Keep the CTest lock in the inventory so tests
                # stay serialized inside each shard, without forcing all GL tests
                # onto one shard.
                if profile in ("asan", "msvc", "ucrt64") and kind == "RESOURCE_LOCK" and value == "luminumbra_gl_context":
                    isolated_gl.add(name)
                    continue
                if kind == "DEPENDS":
                    require(value in groups, "unknown CTest dependency")
                    join(name, value)
                else:
                    key = ("fixture" if kind.startswith("FIXTURES_") else "lock", value)
                    if key in related:
                        join(name, related[key])
                    related[key] = name
    require(not (isolated_gl & selected) or isolated_gl <= selected,
            "eligible selection breaks fixture, dependency or resource lock closure")
    # The installed-runtime qualification consumes all prefab cases together.
    if profile == "gcc":
        prefab = [name for name in eligible if name.startswith(("PrefabDigest.", "PrefabRuntimeTest."))]
        for name in prefab[1:]:
            join(prefab[0], name)
    if profile == "asan":
        for suite in ASAN_SUITES:
            members = [name for name in eligible if suite in name]
            for name in members[1:]:
                join(members[0], name)
    for name in eligible:
        require(groups[name] <= selected, "eligible selection breaks fixture, dependency or resource lock closure")
    return groups


def shard_ids(profile):
    return range(1, SHARD_COUNTS[profile] + 1)


def _asan_weights(all_tests, timings):
    """Prefer observed seconds, then CTest COST, then the test kind's default."""
    require(isinstance(timings, dict) and all(isinstance(key, str) and
            isinstance(value, (int, float)) and not isinstance(value, bool) and
            0 < value <= sys.float_info.max for key, value in timings.items()), "invalid timings")
    weights = {}
    for test in all_tests:
        cost = next((prop["value"] for prop in test.get("properties", []) if prop["name"] == "COST"), 0)
        require(isinstance(cost, (int, float)) and not isinstance(cost, bool) and
                0 <= cost <= sys.float_info.max, "invalid CTest COST")
        # The timing file starts at four seconds. In the December 2026 ASan
        # reports, unlisted GoogleTest cases below that cut averaged 0.25 s.
        # Charging a second for each of thousands of them buries the lock cost.
        gtest = any(arg.startswith("--gtest_filter=") for arg in test.get("command", ()))
        weights[test["name"]] = timings.get(test["name"], cost or (0.25 if gtest else 1))
    return weights


def _asan_locks(all_tests):
    """RESOURCE_LOCK names held by each test, read from the CTest inventory."""
    locks = {}
    for test in all_tests:
        held = sorted({value for prop in test.get("properties", []) if prop["name"] == "RESOURCE_LOCK"
                       for value in prop["value"]})
        if held:
            locks[test["name"]] = held
    return locks


def _wall_estimate(total, longest, peak_chain, parallel):
    """Estimated shard wall time: CTest runs `parallel` tests at once, but tests
    holding one RESOURCE_LOCK run one after another, and no shard can finish
    before its longest single test."""
    return max(total / parallel, longest, peak_chain)


def _asan_shape(names, weights, locks):
    """Summed seconds, longest test and per-lock serial chains for one shard."""
    chains = {}
    for name in names:
        for lock in locks.get(name, ()):
            chains[lock] = chains.get(lock, 0.0) + weights[name]
    return (sum(weights[name] for name in names), max((weights[name] for name in names), default=0.0), chains)


def asan_forecast(all_tests, parts, timings=None):
    """Per-shard rows (names, summed s, longest lock chain s, lock, wall s) for ASan parts."""
    weights = _asan_weights(all_tests, {} if timings is None else timings)
    locks = _asan_locks(all_tests)
    parallel = PROFILES["asan"][1]
    rows = []
    for part in parts:
        total, longest, chains = _asan_shape(part, weights, locks)
        lock, chain = max(chains.items(), key=lambda item: (item[1], item[0]), default=("", 0.0))
        rows.append((len(part), total, chain, lock, _wall_estimate(total, longest, chain, parallel)))
    return rows


def asan_forecast_text(all_tests, parts, timings=None, shard=None):
    lines = ["ASan predicted shard wall time (max of summed/parallel, longest test, longest lock chain):"]
    for index, (count, total, chain, lock, wall) in enumerate(asan_forecast(all_tests, parts, timings), 1):
        held = f", longest lock chain {chain:.0f} s" + (f" on {lock}" if lock else "")
        lines.append(f"  shard {index}/{len(parts)}{' (this job)' if index == shard else ''}: "
                     f"predicted wall {wall:.0f} s ({wall / 60:.1f} min), {count} tests, summed {total:.0f} s{held}")
    return "\n".join(lines)


def _asan_place(items, count, parallel, cap=math.inf, *, priority="load"):
    """Place whole groups by load, extended lock chain or projected wall time.

    Score by worst wall time, then longest lock chain, then largest total.
    Return None when no shard can take some group under the cap.
    """
    loads = [0.0] * count
    held = [{} for _ in range(count)]
    owners = []
    for total, longest, chains, _ in items:
        if chains:
            candidates = []
            for index, current in enumerate(held):
                chain = max(current.get(lock, 0.0) + seconds for lock, seconds in chains.items())
                if chain <= cap:
                    cost = chain if priority == "chain" else 0
                    if priority == "wall":
                        # Only the new load and extended chains can raise the
                        # worst wall time. All other bounds are common to every choice.
                        cost = _wall_estimate(loads[index] + total, longest, chain, parallel)
                    candidates.append((cost, loads[index], index))
            if not candidates:
                return None
            owner = min(candidates)[2]
        else:
            owner = min(range(count), key=loads.__getitem__)
        loads[owner] += total
        for lock, chain in chains.items():
            held[owner][lock] = held[owner].get(lock, 0.0) + chain
        owners.append(owner)
    peak = max((seconds for current in held for seconds in current.values()), default=0.0)
    worst = _wall_estimate(max(loads), max(item[1] for item in items), peak, parallel)
    return owners, (worst, peak, max(loads))


def _partition_asan(all_tests, eligible, groups, timings):
    timings = {} if timings is None else timings
    weights = _asan_weights(all_tests, timings)
    locks = _asan_locks(all_tests)
    parallel = PROFILES["asan"][1]
    # Canonicalize each fixture/suite component once for all placement passes.
    components = {id(groups[name]): groups[name] for name in eligible}
    items = []
    for group in components.values():
        group = tuple(sorted(group))
        total, longest, chains = _asan_shape(group, weights, locks)
        items.append((total, longest, chains, group))
    require(all(math.isfinite(item[0]) for item in items), "invalid group cost")
    items.sort(key=lambda item: (-item[0], item[3]))
    count = SHARD_COUNTS["asan"]
    shape = {}
    for _, _, chains, _ in items:
        for lock, chain in chains.items():
            shape[lock] = shape.get(lock, 0.0) + chain
    # Spread each lock's expensive groups before the many short tests can
    # hide an uneven distribution behind equal totals. Prefer this placement
    # on exact ties. Unlocked work always goes to the least loaded shard.
    best, score = _asan_place(items, count, parallel, priority="chain")
    if shape:
        high = max(shape.values())
        low = max(max(chains.values(), default=0.0) for _, _, chains, _ in items)
        low = max(low, high / count)
        # Load-first placement with progressively tighter caps can improve
        # the wall time if one shard already has a large unlocked suite.
        average = sum(item[0] for item in items) / count
        steps = 24
        for step in range(steps + 1):
            # The longest individual test is fixed. Reaching both other
            # lower bounds proves no further placement can improve the score.
            _, peak, load = score
            if peak <= low and load <= average:
                break
            cap = high * (low / high) ** (step / steps) if high > low else high
            attempt = _asan_place(items, count, parallel, cap)
            if attempt is not None and attempt[1] < score:
                best, score = attempt

        # A large fixture can contain very little serial work. If there is
        # room to improve, try the longest predicted groups first, retaining
        # the total and name ordering on ties.
        def group_wall(item):
            total, longest, chains, _ = item
            return _wall_estimate(total, longest, max(chains.values(), default=0.0), parallel)

        if score[0] > _wall_estimate(average, max(item[1] for item in items), low, parallel):
            ordered = sorted(items, key=group_wall, reverse=True)
            placement, projected = _asan_place(ordered, count, parallel, priority="wall")
            if projected[0] < score[0]:
                items, best = ordered, placement
    owners = {}
    for owner, (_, _, _, group) in zip(best, items):
        owners.update((name, owner) for name in group)
    assignments = [[name for name in eligible if owners[name] == owner] for owner in range(SHARD_COUNTS["asan"])]
    validate_union(eligible, assignments)
    return assignments


def partition(all_tests, eligible, profile="gcc", timings=None):
    groups = relationship_groups(all_tests, eligible, profile)
    names = [test["name"] for test in all_tests]
    selected = set(eligible)
    assignments = [[] for _ in range(SHARD_COUNTS[profile])]
    if profile == "asan":
        return _partition_asan(all_tests, eligible, groups, timings)
    else:
        timings = {} if timings is None else timings
        require(isinstance(timings, dict) and all(isinstance(key, str) and
                isinstance(value, (int, float)) and not isinstance(value, bool) and
                math.isfinite(value) and value > 0 for key, value in timings.items()), "invalid timings")
        # Unknown tests get at least a minute, or the largest known observation.
        unknown_weight = max([60.0, *timings.values()])
        unique = sorted({tuple(sorted(groups[name])) for name in eligible})
        loads = [0.0] * SHARD_COUNTS[profile]
        if timings:
            unique.sort(key=lambda group: (-sum(timings.get(name, unknown_weight) for name in group), group))
        for group in unique:
            owner = (min(range(SHARD_COUNTS[profile]), key=lambda index: (loads[index], index)) if timings
                     else int(digest(group), 16) % SHARD_COUNTS[profile])
            assignments[owner].extend(group)
            loads[owner] += sum(timings.get(name, unknown_weight) for name in group)
        # Preserve registration order for index selection; COST controls scheduling.
        owners = {name: owner for owner, part in enumerate(assignments) for name in part}
        assignments = [[name for name in eligible if owners[name] == owner] for owner in range(SHARD_COUNTS[profile])]
    validate_union(eligible, assignments)
    return assignments


def _partition_validated(all_tests, eligible, profile="gcc", timings=None, *, _projected=False):
    # Opt-in selects an implementation, never ownership or input provenance.
    if _projected and type(profile) is str and profile != "asan":
        return _partition_projected(all_tests, eligible, profile, timings)
    groups = relationship_groups(all_tests, eligible, profile)
    names = [test["name"] for test in all_tests]
    selected = set(eligible)
    assignments = [[] for _ in range(SHARD_COUNTS[profile])]
    if profile == "asan":
        return _partition_asan(all_tests, eligible, groups, timings)
    else:
        timings = {} if timings is None else timings
        require(isinstance(timings, dict) and all(isinstance(key, str) and
                isinstance(value, (int, float)) and not isinstance(value, bool) and
                math.isfinite(value) and value > 0 for key, value in timings.items()), "invalid timings")
        # Unknown tests get at least a minute, or the largest known observation.
        unknown_weight = max([60.0, *timings.values()])
        unique = sorted({tuple(sorted(groups[name])) for name in eligible})
        loads = [0.0] * SHARD_COUNTS[profile]
        if timings:
            unique.sort(key=lambda group: (-sum(timings.get(name, unknown_weight) for name in group), group))
        for group in unique:
            owner = (min(range(SHARD_COUNTS[profile]), key=lambda index: (loads[index], index)) if timings
                     else int(digest(group), 16) % SHARD_COUNTS[profile])
            assignments[owner].extend(group)
            loads[owner] += sum(timings.get(name, unknown_weight) for name in group)
        # Preserve registration order for index selection; COST controls scheduling.
        owners = {name: owner for owner, part in enumerate(assignments) for name in part}
        assignments = [[name for name in eligible if owners[name] == owner] for owner in range(SHARD_COUNTS[profile])]
    validate_union(eligible, assignments)
    return assignments


def _grouping_shape(all_tests, eligible, profile, timings):
    """Guard observations of relationship_groups without input callbacks."""
    if type(profile) is not str or profile == "asan" or type(all_tests) is not list or type(eligible) is not list:
        return False
    for name in eligible:
        if type(name) is not str:
            return False
    for test in all_tests:
        if type(test) is not dict:
            return False
        # Check every key before lookup: even an unrelated custom key can
        # collide with a queried string and run its hash/equality hooks.
        for key in test:
            if type(key) is not str:
                return False
        if type(test.get("name")) is not str:
            return False
        command = test.get("command")
        if type(command) is not list:
            return False
        for argument in command:
            if type(argument) is not str:
                return False
        properties = test.get("properties", [])
        if type(properties) is not list:
            return False
        for prop in properties:
            if type(prop) is not dict:
                return False
            for key in prop:
                if type(key) is not str:
                    return False
            kind = prop.get("name")
            if type(kind) is not str:
                return False
            if kind in RELATIONS or kind == "LABELS":
                values = prop.get("value")
                if type(values) is not list:
                    return False
                for value in values:
                    if type(value) is not str:
                        return False
    if timings is not None:
        if type(timings) is not dict:
            return False
        for key, value in timings.items():
            if type(key) is not str or (type(value) is not int and type(value) is not float):
                return False
    # Ignored values are never inspected. Aliases need no ownership assumption:
    # the local grouping state never writes into either input graph.
    return True


def _partition_projected(all_tests, eligible, profile="gcc", timings=None):
    # Every observed value is checked anew, including independently read names.
    # Unsupported shapes use the unchanged generic path without prior callbacks.
    if not _grouping_shape(all_tests, eligible, profile, timings):
        return _partition_validated(all_tests, eligible, profile, timings)
    groups = relationship_groups(all_tests, eligible, profile)
    # Shared grouping validates closure. Canonicalize each selected component
    # once, by its local set identity, rather than once per eligible member.
    components = {id(groups[name]): groups[name] for name in eligible}
    assignments = [[] for _ in range(SHARD_COUNTS[profile])]
    timings = {} if timings is None else timings
    require(isinstance(timings, dict) and all(isinstance(key, str) and
            isinstance(value, (int, float)) and not isinstance(value, bool) and
            math.isfinite(value) and value > 0 for key, value in timings.items()), "invalid timings")
    # Unknown tests get at least a minute, or the largest known observation.
    unknown_weight = max([60.0, *timings.values()])
    # Each local component is canonicalized once, including overlapping edges.
    unique = sorted(tuple(group) if len(group) == 1 else tuple(sorted(group))
                    for group in components.values())
    loads = [0.0] * SHARD_COUNTS[profile]
    if timings:
        unique.sort(key=lambda group: (-sum(timings.get(name, unknown_weight) for name in group), group))
    for group in unique:
        owner = (min(range(SHARD_COUNTS[profile]), key=lambda index: (loads[index], index)) if timings
                     else int(digest(group), 16) % SHARD_COUNTS[profile])
        assignments[owner].extend(group)
        loads[owner] += sum(timings.get(name, unknown_weight) for name in group)
    # Preserve registration order for index selection; COST controls scheduling.
    owners = {name: owner for owner, part in enumerate(assignments) for name in part}
    assignments = [[name for name in eligible if owners[name] == owner] for owner in range(SHARD_COUNTS[profile])]
    validate_union(eligible, assignments)
    return assignments


def digest(value):
    return hashlib.sha256(json.dumps(value, sort_keys=True, separators=(",", ":"), ensure_ascii=True).encode()).hexdigest()


def inventory_roots(directory):
    # Producers use the same checkout/build paths. Merge validates these recorded
    # roots against each other, independently of its artifact download directory.
    return {"build": str(directory.resolve()), "source": str(Path(__file__).resolve().parents[2])}


def validate_inventory_roots(roots):
    require(isinstance(roots, dict) and set(roots) == {"build", "source"}, "invalid inventory roots")
    for root in roots.values():
        require(isinstance(root, str) and
                (PurePosixPath(root).is_absolute() or PureWindowsPath(root).is_absolute()),
                "inventory root must be absolute")


def execution_inventory(tests):
    # Backtrace IDs locate declarations in a separate diagnostic graph. All
    # execution values remain literal, including paths, regexes and environment.
    # Only property registration order is immaterial; value/argument order is not.
    # Empty builtin lists need only a fresh list; custom sequences still sort.
    result = [{**{key: value for key, value in test.items() if key != "backtrace"},
               "properties": ([] if type(props := test.get("properties", [])) is list and not props else
                              sorted(props, key=lambda prop: prop["name"]))} for test in tests]
    try:
        json.dumps(result, allow_nan=False)
    except (TypeError, ValueError) as error:
        raise ValueError("non-finite or invalid inventory value") from error
    return result


def evidence_for(tests, parts, profile, timings=None, roots=None, selection=None):
    validate_inventory_roots(roots)
    contract = {"roots": roots, "tests": execution_inventory(tests)}
    return {"version": 4, "selection": selection, "profile": profile, "roots": roots, "timings": timings or {}, "inventory_digest": digest(contract),
            "partition_digest": digest({"selection": selection, "partitions": parts}), "partitions": parts}


def plan(directory, shard, profile="gcc", timings=None, selection=None):
    require(shard in shard_ids(profile) or (shard == 0 and profile != "asan"), "invalid shard")
    all_tests = inventory(read_json(directory / "ctest.all.json"))
    tests = roster(directory)
    roots = inventory_roots(directory)
    eligible = [test["name"] for test in tests]
    require(eligible == [test["name"] for test in filtered_tests(all_tests)],
            "filtered CTest roster or ordering differs from inventory")
    validated = evidence_for(tests, [eligible], profile, roots=roots, selection=selection)
    require(validated ==
            evidence_for(filtered_tests(all_tests), [eligible], profile, roots=roots, selection=selection),
            "discovery CTest execution inventory differs between inventories")
    selected = select_tests(tests, profile, selection)
    require(shard != 0 or selection in (None, "full"), "qualification requires full selection")
    if shard == 0:
        relationship_groups(all_tests, eligible, profile)
        parts = [selected]
    else:
        parts = _partition_validated(all_tests, selected, profile, timings, _projected=True)
    # Reuse identity only within this call: tests and roots must remain unchanged
    # after independent discovery validation, including during selection/partition.
    manifest = {**validated, "selection": selection, "timings": timings or {},
                "partition_digest": digest({"selection": selection, "partitions": parts}),
                "partitions": parts, "shard": shard}
    names = parts[0 if shard == 0 else shard - 1]
    positions = {name: index for index, name in enumerate(eligible, 1)}
    indices = [positions[name] for name in names]
    index_selection = [indices[0], indices[0], 1, *indices[1:]]
    (directory / "ctest.shard-index.txt").write_text(",".join(map(str, index_selection)) + "\n", encoding="utf-8")
    (directory / "ctest.partition.json").write_text(json.dumps(manifest, sort_keys=True) + "\n", encoding="utf-8")
    # Library callers can plan synthetic inventories inside a running CTest step.
    # Only the CLI publishes the real producer's workflow output.
    return any(name.startswith("PrefabRuntimeTest.") for name in names)


def run(directory, profile="gcc"):
    directory = directory.resolve()
    planned = planned_roster(directory)
    preset, parallel, timeout = PROFILES[profile]
    command = ["ctest", "--preset", preset, "--test-dir", str(directory), "-LE", "manual"]
    discovery = subprocess.run([*command, "--show-only=json-v1"], check=True, capture_output=True, text=True, encoding="utf-8")
    current_tests = inventory(json.loads(discovery.stdout, object_pairs_hook=unique_object))
    current = [test["name"] for test in current_tests]
    require(current == planned, "execution CTest roster or ordering differs from planned inventory")
    manifest = read_json(directory / "ctest.partition.json")
    require(manifest["profile"] == profile, "execution profile differs from plan")
    parts = manifest["partitions"]
    selected_names = select_tests(roster(directory), profile, manifest["selection"])
    validate_union(selected_names, parts)
    shard = manifest["shard"]
    require((shard in shard_ids(profile) or (shard == 0 and profile != "asan"))
            and len(parts) == (1 if shard == 0 else SHARD_COUNTS[profile]), "invalid execution partition")
    require(shard != 0 or manifest["selection"] in (None, "full"), "qualification requires full selection")
    roots = inventory_roots(directory)
    require(manifest["roots"] == roots, "execution source or build roots differ from plan")
    require(manifest == {**evidence_for(roster(directory), parts, profile, manifest["timings"], roots, manifest["selection"]), "shard": shard},
            "execution partition digest differs from plan")
    require(evidence_for(current_tests, parts, profile, manifest["timings"], roots, manifest["selection"]) ==
            evidence_for(roster(directory), parts, profile, manifest["timings"], roots, manifest["selection"]),
            "CTest execution inventory differs from plan")
    selected = parts[0 if shard == 0 else shard - 1]
    positions = {name: index for index, name in enumerate(planned, 1)}
    indices = [positions[name] for name in selected]
    expected_index = ",".join(map(str, [indices[0], indices[0], 1, *indices[1:]]))
    require((directory / "ctest.shard-index.txt").read_text(encoding="utf-8").strip() == expected_index,
            "execution index differs from plan")
    selection = [] if manifest["shard"] == 0 else ["-I", str(directory / "ctest.shard-index.txt")]
    return subprocess.run([*command, "--no-tests=error", *selection, "--parallel", str(parallel),
                           "--timeout", str(timeout), "--output-junit", "ctest.junit.xml"]).returncode


def executed_names(root, label):
    """Names in a JUnit report whose every test ran and passed."""
    cases = list(root.iter("testcase"))
    executed = [case.get("name") for case in cases]
    require(executed and all(executed), f"{label} ran zero tests or unnamed tests")
    require(len(executed) == len(set(executed)), f"{label} contains duplicate tests")
    require(not any(case.find(tag) is not None for case in cases for tag in ("failure", "error", "skipped")),
            "shard has failed or unevaluated tests")
    for element in root.iter():
        if element.tag in ("testsuite", "testsuites"):
            for attribute in ("failures", "errors", "skipped", "disabled"):
                require(int(element.get(attribute, "0")) == 0, "JUnit has failed or unevaluated totals")
    require(all(case.get("status", "run") == "run" and case.get("result") in (None, "completed") for case in cases),
            "JUnit has unevaluated test status")
    return executed


def merge(directory, output, profile="gcc", evidence=True, full=False, selection=None, reason=""):
    require(not full or selection in (None, "full"), "qualification requires full selection")
    merged = ET.Element("testsuites")
    common = None
    observed = set()
    suite_owners = {suite: set() for suite in ASAN_SUITES}
    reports = []
    for shard in ((0,) if full else shard_ids(profile)):
        source = directory / f"shard-{shard}"
        tests = roster(source)
        names = [test["name"] for test in tests]
        if common is None:
            common = names
        require(names == common, "shards discovered different CTest inventories")
        if evidence:
            manifest = read_json(source / "ctest.partition.json")
            parts = manifest["partitions"]
            selected_names = select_tests(tests, profile, selection)
            require(manifest["selection"] == selection, "shard selection differs from required route")
            validate_union(selected_names, parts)
            require(len(parts) == (1 if full else SHARD_COUNTS[profile]), "unexpected partition count")
            expected = {**evidence_for(tests, parts, profile, manifest["timings"], manifest["roots"], selection), "shard": shard}
            require(manifest == expected, "shard inventory or partition digest mismatch")
            if profile != "asan" and not full:
                require(parts == partition(tests, selected_names, profile, manifest["timings"]),
                        "partition differs from deterministic placement or relationship closure")
            if reports:
                require(manifest["roots"] == reports[0][2], "shards recorded different source or build roots")
                require(manifest["inventory_digest"] == reports[0][1], "shards discovered different CTest inventories")
                require(parts == reports[0][0], "shards disagree on partitions")
            reports.append((parts, manifest["inventory_digest"], manifest["roots"]))
        root = ET.parse(source / "ctest.junit.xml").getroot()
        executed = executed_names(root, f"shard {shard}")
        require(not observed.intersection(executed), "tests ran in multiple shards")
        if evidence:
            require(set(executed) == set(parts[0 if full else shard - 1]), "report differs from assigned partition")
        observed.update(executed)
        for suite in ASAN_SUITES:
            if any(suite in name for name in executed):
                suite_owners[suite].add(shard)
        require(root.tag in ("testsuite", "testsuites"), "unexpected JUnit root")
        merged.extend([root] if root.tag == "testsuite" else root)
    require(observed == set(select_tests(roster(directory / ("shard-0" if full else "shard-1")), profile, selection)), "executed shard union differs from the planned filtered CTest inventory")
    if profile == "asan":
        require(all(len(owners) <= 1 for owners in suite_owners.values()), "required ASan suite split across shards")
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output.parent) as temporary:
        staged = Path(temporary) / "merged.xml"
        if full:
            # Preserve the full binary-bound qualification report byte for byte.
            shutil.copyfile(directory / "shard-0/ctest.junit.xml", staged)
        else:
            ET.ElementTree(merged).write(staged, encoding="utf-8", xml_declaration=True)
        if evidence:
            receipt = {key: manifest[key] for key in
                       ("version", "selection", "profile", "inventory_digest", "partition_digest")}
            receipt["executed_digest"] = digest(sorted(observed))
            receipt["executed_count"] = len(observed)
            staged_receipt = Path(temporary) / "selection.json"
            staged_receipt.write_text(json.dumps(receipt, sort_keys=True) + "\n", encoding="utf-8")
        if evidence:
            receipt_output = output.with_suffix(".selection.json")
            previous_receipt = Path(temporary) / "previous-selection.json"
            if receipt_output.exists():
                shutil.copyfile(receipt_output, previous_receipt)
            staged_receipt.replace(receipt_output)
            try:
                staged.replace(output)
            except OSError:
                if previous_receipt.exists():
                    previous_receipt.replace(receipt_output)
                else:
                    receipt_output.unlink()
                raise
        else:
            staged.replace(output)
    if selection == "light":
        summary = "heavy subset deferred: " + (reason if reason == "reviewed_presentation_or_docs"
                                               else "reviewed presentation-only or safe documentation paths")
        print(summary)
        if os.environ.get("GITHUB_STEP_SUMMARY"):
            with open(os.environ["GITHUB_STEP_SUMMARY"], "a", encoding="utf-8") as handle:
                handle.write(summary + "\n")
    print(f"Merged {len(observed)} tests")


def collect(directory, prefix, attempt, full=False, profile="gcc", expected=None):
    """Select each producer's latest attempt, preserving successful older shards."""
    expected = (0,) if full else tuple(shard_ids(profile) if expected is None else expected)
    entries = sorted(directory.iterdir())
    if full and entries and all(path.is_file() for path in entries):
        # download-artifact extracts a lone pattern match straight into its path, so the
        # full route's single producer arrives without its artifact directory. merge()
        # still proves shard 0 from the partition manifest.
        require((directory / "ctest.partition.json").is_file(), "missing expected shard artifacts")
        with tempfile.TemporaryDirectory(dir=directory) as temporary:
            stage = Path(temporary) / "shard-0"
            stage.mkdir()
            for path in entries:
                shutil.copy2(path, stage / path.name)
            stage.rename(directory / "shard-0")
        return
    selected = {}
    pattern = re.compile(re.escape(prefix) + r"-shard-([0-9])-attempt-([1-9][0-9]*)")
    for path in entries:
        match = pattern.fullmatch(path.name)
        require(match is not None and path.is_dir(), "unexpected shard artifact")
        shard, generation = map(int, match.groups())
        require(shard in expected and generation <= attempt, "artifact route or attempt mismatch")
        if shard not in selected or generation > selected[shard][0]:
            selected[shard] = (generation, path)
    require(set(selected) == set(expected), "missing expected shard artifacts")
    require(all(not (directory / f"shard-{shard}").exists() for shard in expected), "shard destination already exists")
    # Finish all copies before exposing any selected evidence.
    with tempfile.TemporaryDirectory(dir=directory) as temporary:
        stage = Path(temporary)
        for shard in expected:
            shutil.copytree(selected[shard][1], stage / f"shard-{shard}")
        exposed = []
        try:
            for shard in expected:
                destination = directory / f"shard-{shard}"
                (stage / f"shard-{shard}").rename(destination)
                exposed.append(destination)
        except OSError:
            for destination in exposed:
                shutil.rmtree(destination)
            raise


def measured_times(junit):
    """Return {test name: wall seconds} from a merged CTest JUnit file."""
    times = {}
    for case in ET.parse(junit).getroot().iter("testcase"):
        name = case.get("name")
        try:
            seconds = float(case.get("time", ""))
        except ValueError:
            continue
        if name and math.isfinite(seconds) and seconds >= 0:
            times[name] = seconds
    return times


def drift_findings(measured, timings, selection=None):
    """Compare measured seconds with timings entries; an unlisted test counts as 1 s.

    Returns (stale, unlisted_slow, dead_keys). Stale rows are (name, recorded,
    measured) with |recorded - measured| > DRIFT_DELTA and a ratio above
    DRIFT_RATIO. A light run legitimately omits the reviewed heavy names, so
    those keys are not dead then.
    """
    stale = []
    slow = []
    for name, seconds in measured.items():
        if name in timings:
            recorded = float(timings[name])
            low, high = sorted((recorded, seconds))
            if high - low > DRIFT_DELTA and high > DRIFT_RATIO * low:
                stale.append((name, recorded, seconds))
        elif seconds >= DRIFT_UNLISTED:
            slow.append((name, 1.0, seconds))
    absent = HEAVY_NAMES if selection == "light" else frozenset()
    dead = sorted(key for key in timings if key not in measured and key not in absent)
    stale.sort(key=lambda row: (-abs(row[1] - row[2]), row[0]))
    slow.sort(key=lambda row: (-row[2], row[0]))
    return stale, slow, dead


def drift_report(measured, timings, selection=None):
    """Return (finding count, markdown) for the step summary."""
    stale, slow, dead = drift_findings(measured, timings, selection)
    total = len(stale) + len(slow) + len(dead)
    lines = ["### ASan shard timings drift (warn-only)", ""]
    if not total:
        lines.append(f"No drift: {len(measured)} measured tests agree with the timings file.")
        return 0, "\n".join(lines) + "\n"
    lines += [f"{total} finding(s). Refresh `tools/ci/asan_timings.json` from this run; the job is not failed.", ""]

    def table(title, rows):
        if rows:
            lines.extend([f"**{title}** ({len(rows)})", "", "| test | recorded s | measured s |", "| --- | ---: | ---: |"])
            lines.extend("| `{}` | {:.0f} | {:.0f} |".format(name.replace("|", "\\|"), recorded, seconds)
                         for name, recorded, seconds in rows[:DRIFT_ROWS])
            lines.extend([f"| ... {len(rows) - DRIFT_ROWS} more | | |"] if len(rows) > DRIFT_ROWS else [])
            lines.append("")

    table(f"Stale: off by more than {DRIFT_DELTA:.0f} s and {DRIFT_RATIO:.0f}x", stale)
    table(f"Unlisted and at least {DRIFT_UNLISTED:.0f} s", slow)
    if dead:
        lines.extend([f"**Dead keys: match no test in this run** ({len(dead)})", ""])
        lines.extend(f"- `{key}`" for key in dead[:DRIFT_ROWS])
        lines.extend([f"- ... {len(dead) - DRIFT_ROWS} more"] if len(dead) > DRIFT_ROWS else [])
        lines.append("")
    return total, "\n".join(lines)


def drift(junit, timings_path, selection=None):
    count, text = drift_report(measured_times(junit), read_json(timings_path), selection)
    print(text)
    if os.environ.get("GITHUB_STEP_SUMMARY"):
        with open(os.environ["GITHUB_STEP_SUMMARY"], "a", encoding="utf-8") as handle:
            handle.write(text)
    return count


def gate(result, cpp, cancelled, event, draft, qualification, enabled, classification):
    require(classification == "success", "path classification did not succeed")
    require(event != "pull_request" or draft == "false", "draft or missing draft metadata")
    require(cancelled == "false", "workflow cancelled or cancellation status missing")
    if enabled == "false":
        require(result == "skipped", "unexpected producer on excluded route")
        return "skipped"
    require(result == "success", "expected producers did not all succeed")
    if cpp == "false":
        require(qualification != "true", "qualification cannot use Python-only route")
        return "python-only"
    return "full" if qualification == "true" else "sharded"


def main(default_profile="gcc", legacy_evidence=False):
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="mode", required=True)
    # Gate never parses another mode; keep every parser and its implicit prog.
    gate_only = len(sys.argv) > 1 and sys.argv[1] == "gate"
    for mode in ("plan", "run", "merge"):
        sub = commands.add_parser(mode)
        if gate_only:
            continue
        sub.add_argument("--directory", type=Path, required=True)
        sub.add_argument("--profile", choices=PROFILES, default=default_profile)
        if mode in ("plan", "merge"):
            sub.add_argument("--needs-heavy", default="")
            sub.add_argument("--selection", choices=("full", "light", "heavy"))
        if mode == "plan":
            sub.add_argument("--shard", type=int, choices=range(max(SHARD_COUNTS.values()) + 1), required=True)
            sub.add_argument("--timings", type=Path)
            sub.add_argument("--require-suite", action="append", default=[])
        if mode == "merge":
            sub.add_argument("--output", type=Path, required=True)
            sub.add_argument("--full", action="store_true")
            sub.add_argument("--reason", default="")
    sub = commands.add_parser("collect")
    if not gate_only:
        sub.add_argument("--directory", type=Path, required=True)
        sub.add_argument("--prefix", required=True)
        sub.add_argument("--attempt", type=int, required=True)
        sub.add_argument("--full", action="store_true")
        sub.add_argument("--profile", choices=PROFILES, required=True)
    sub = commands.add_parser("drift")
    if not gate_only:
        sub.add_argument("--junit", type=Path, required=True)
        sub.add_argument("--timings", type=Path, required=True)
        sub.add_argument("--needs-heavy", default="")
        sub.add_argument("--selection", choices=("full", "light", "heavy"))
    sub = commands.add_parser("gate")
    for key in ("result", "cpp", "cancelled", "event", "draft", "qualification", "enabled", "classification"):
        sub.add_argument("--" + key, required=True)
    args = parser.parse_args()
    if args.mode == "drift":
        # Warn-only: a malformed input is reported but never fails the job.
        try:
            drift(args.junit, args.timings, selection_policy(args.needs_heavy, args.selection))
        except (OSError, ValueError, KeyError, TypeError, ET.ParseError) as error:
            print(f"CTest drift report skipped: {error}", file=sys.stderr)
        return 0
    try:
        if args.mode == "plan":
            names = planned_roster(args.directory)
            require(all(any(suite in name for name in names) for suite in args.require_suite), "missing expected CTest suite")
            timings = read_json(args.timings) if args.timings else None
            prefab = plan(args.directory, args.shard, args.profile, timings,
                          selection_policy(args.needs_heavy, args.selection))
            if args.profile == "asan" and args.shard != 0:
                manifest = read_json(args.directory / "ctest.partition.json")
                print(asan_forecast_text(inventory(read_json(args.directory / "ctest.all.json")),
                                         manifest["partitions"], timings, args.shard))
            if os.environ.get("GITHUB_OUTPUT"):
                with open(os.environ["GITHUB_OUTPUT"], "a", encoding="utf-8") as handle:
                    handle.write(f"prefab={'true' if prefab else 'false'}\n")
        elif args.mode == "run":
            return run(args.directory, args.profile)
        elif args.mode == "merge":
            merge(args.directory, args.output, args.profile, evidence=not legacy_evidence, full=args.full,
                  selection=selection_policy(args.needs_heavy, args.selection), reason=args.reason)
        elif args.mode == "collect":
            collect(args.directory, args.prefix, args.attempt, args.full, args.profile)
        else:
            route = gate(args.result, args.cpp, args.cancelled, args.event, args.draft, args.qualification, args.enabled, args.classification)
            print(f"route: {route}")
            if os.environ.get("GITHUB_STEP_SUMMARY"):
                with open(os.environ["GITHUB_STEP_SUMMARY"], "a", encoding="utf-8") as handle:
                    handle.write(f"route: {route}\n")
    except (OSError, ValueError, KeyError, TypeError, ET.ParseError, subprocess.CalledProcessError) as error:
        print(f"CTest {args.mode} refused: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
