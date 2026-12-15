#!/usr/bin/env python3
"""Validate a retained deterministic persistent-region tour without running the engine."""
from __future__ import annotations

import argparse
import hashlib
import os
from pathlib import Path
import stat
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_active_regions as check

MAX_FILES = 4096
MAX_FILE = 256 * 1024 * 1024
MAX_TOTAL = 1024 * 1024 * 1024
MAX_ENTRIES = 200000
MAX_TICKS = 562
LEDGER = "chunks/region/active-regions.arl"
SNAPSHOT = "chunks/region/snapshot.json"
INFO = "world_info.json"
ROLES = ("visited", "pinned", "edited", "visited", "edited", "pinned")
RANK = {"pinned": 0, "edited": 1, "visited": 2}
require = check.require


def shape(value, keys, label):
    require(type(value) is dict and set(value) == set(keys.split()), "invalid " + label + " keys")


def integer(value, maximum=2**64 - 1):
    require(check.uint(value, maximum), "expected integer")
    return value


def vector(value, count=2):
    require(type(value) is list and len(value) == count
            and all(type(item) is int and -2**31 <= item < 2**31 for item in value),
            "invalid coordinate integers")
    return tuple(value)


def digest(value, width=16):
    require(check.hex_string(value, width), "invalid digest")


def sequence(value, maximum, label):
    require(type(value) is list and 0 < len(value) <= maximum, "invalid " + label + " count")
    return value


def stable_checksum(raw):
    # Production StableChecksum: FNV-1a 64 over the exact encoded ledger bytes.
    value = 14695981039346656037
    for byte in raw:
        value = ((value ^ byte) * 1099511628211) & (2**64 - 1)
    return f"{value:016x}"


def member_name(key):
    return f"chunks/region/r.{key[0]}.{key[1]}.lmr"


def receipt_files(receipt):
    shape(receipt, "schema file_count total_bytes tree_digest files", "save receipt")
    sequence(receipt["files"], MAX_FILES, "save file")
    return check.save_receipt(receipt)


def validate_scenario(scenario):
    shape(scenario, "name seed preset workers scheduler stops phases regions", "scenario")
    require(scenario["name"] == "luminumbra.persistent_region_tour.v1"
            and scenario["seed"] == "1337" and scenario["preset"] == "default", "invalid scenario")
    integer(scenario["workers"], 4)
    require(scenario["workers"] in (1, 2, 4), "invalid worker count")
    config = scenario["scheduler"]
    shape(config, "work_limit hold_ticks reduced_shift", "scheduler")
    for value in config.values():
        integer(value)
    require(config == {"work_limit": 10, "hold_ticks": 2, "reduced_shift": 1}, "invalid scheduler")
    declared = {}
    for region in sequence(scenario["regions"], 6, "toured region"):
        shape(region, "key role rank chunk saved_member", "region")
        key = vector(region["key"])
        require(key not in declared, "duplicate toured region")
        require(type(region["role"]) is str and region["role"] in RANK, "invalid region role")
        require(integer(region["rank"], 2) == RANK[region["role"]], "role rank mismatch")
        require(vector(region["chunk"], 3) == (key[0] * 32, 0, key[1] * 32), "region chunk mismatch")
        require(region["saved_member"] == member_name(key), "region member mismatch")
        declared[key] = region
    require(len(declared) == 6 and {r["role"] for r in declared.values()} == set(RANK),
            "missing six distinct toured regions or roles")
    arrivals = {}
    stops = sequence(scenario["stops"], 6, "stop")
    require(len(stops) == 6, "missing stops")
    for index, stop in enumerate(stops):
        shape(stop, "index name anchor role region arrival_tick dwell_ticks", "stop")
        require(integer(stop["index"], 5) == index and stop["name"] == f"stop-{index}", "invalid stop")
        key = vector(stop["region"])
        require(key in declared, "stop region not declared")
        require(key == (8 * index, 0) and stop["role"] == ROLES[index]
                and declared[key]["role"] == stop["role"], "invalid route roles")
        require(vector(stop["anchor"], 3) == (8 * index * 512 + 256, 0, 256), "invalid stop anchor")
        require(integer(stop["arrival_tick"]) == 8 * index + 1
                and integer(stop["dwell_ticks"]) == 8, "invalid stop ticks")
        arrivals[key] = stop["arrival_tick"]
    return declared, arrivals


def validate_dump(document, declared, save, saved_records, ledger_size):
    shape(document, "schema source_version source_bytes tick header_tick config local_anchor "
          "next_persistent_id extension_envelope_hex records", "ledger dump")
    require(document["schema"] == "luminumbra.active_regions_dump.v1", "invalid ledger dump schema")
    for name in ("source_version", "source_bytes", "tick", "header_tick", "next_persistent_id"):
        integer(document[name])
    require(document["source_bytes"] == ledger_size and document["tick"] == save["tick"]
            and document["header_tick"] >= document["tick"], "ledger dump boundary mismatch")
    shape(document["config"], "work_limit hold_ticks reduced_shift", "dump config")
    for value in document["config"].values():
        integer(value)
    require(document["config"] == {"work_limit": 10, "hold_ticks": 2, "reduced_shift": 1},
            "dump config mismatch")
    # The production exporter preserves the walking anchor as JSON floating point.
    anchor = document["local_anchor"]
    require(type(anchor) is list and len(anchor) == 3
            and all(type(v) in (int, float) for v in anchor)
            and anchor == [20736, 0, 256], "dump anchor mismatch")
    envelope = document["extension_envelope_hex"]
    require(type(envelope) is str and len(envelope) % 2 == 0
            and len(envelope) <= 2 * MAX_FILE
            and all(c in "0123456789abcdef" for c in envelope), "invalid dump envelope")
    rows = {}
    for row in sequence(document["records"], MAX_ENTRIES, "dump record"):
        shape(row, "x z visited edited pinned populated wake_pending state cadence_shift cadence_phase "
              "first_active last_proximity last_edit last_ticked frozen_at last_save last_decision "
              "pressure over_hold under_hold water_cursor frozen_digest energy_age water_debt completed_work",
              "dump record")
        key = vector([row["x"], row["z"]])
        require(key not in rows, "duplicate dump region")
        for name in ("visited", "edited", "pinned", "populated", "wake_pending"):
            require(type(row[name]) is bool, "invalid dump flag")
        for name, value in row.items():
            if name in ("x", "z", "visited", "edited", "pinned", "populated", "wake_pending"):
                continue
            if name in ("energy_age", "water_debt", "completed_work") and value is None:
                continue
            integer(value)
        require(key in saved_records, "unexpected dump region")
        frame = saved_records[key]
        for name in ("state", "cadence_shift", "cadence_phase", "last_ticked", "last_proximity",
                     "last_edit", "frozen_at", "over_hold", "under_hold"):
            require(row[name] == frame[name], "dump record/frame mismatch: " + name)
        require(row["frozen_digest"] == int(frame["frozen_digest"], 16), "dump frozen digest mismatch")
        rows[key] = row
    for key, region in declared.items():
        require(key in rows, "missing region in ledger dump")
        row = rows[key]
        require(row["visited"] and row["pinned"] == (region["role"] == "pinned")
                and row["edited"] == (region["role"] == "edited"), "dump role flags mismatch")
        require(row["last_save"] == save["tick"], "stale last_save in ledger dump")
    require(set(rows) == set(saved_records), "missing ambient dump record")


def validate_packet(packet, receipt):
    shape(packet, "schema scenario frames save reopen continuation ledger_dump", "packet")
    require(packet["schema"] == "luminumbra.active_region_tour_packet.v1", "invalid packet schema")
    declared, arrivals = validate_scenario(packet["scenario"])
    files = receipt_files(receipt)
    save = packet["save"]
    shape(save, "tick ledger_bytes ledger_digest world_hash members", "save")
    integer(save["tick"], MAX_TICKS)
    integer(save["ledger_bytes"], MAX_FILE)
    digest(save["ledger_digest"])
    digest(save["world_hash"])
    require(type(save["members"]) is dict and set(save["members"]) ==
            {f"{x},{z}" for x, z in declared}, "missing region in save.members")
    for key, region in declared.items():
        require(save["members"][f"{key[0]},{key[1]}"] == region["saved_member"], "save member mismatch")
        require(region["saved_member"] in files, "missing region file in receipt")
    require(LEDGER in files and files[LEDGER]["size"] == save["ledger_bytes"], "saved ledger size mismatch")
    frames = sequence(packet["frames"], MAX_TICKS, "frame")
    require(sum(len(f.get("records", [])) if type(f) is dict and type(f.get("records")) is list
                else MAX_ENTRIES + 1 for f in frames) <= MAX_ENTRIES, "frame record capacity exceeded")
    phases = sequence(packet["scenario"]["phases"], 4, "phase")
    require(len(phases) == 4, "missing phases")
    next_tick = 1
    for phase, name in zip(phases, ("tour", "settle", "continuation", "relief")):
        shape(phase, "name first_tick last_tick", "phase")
        require(phase["name"] == name and integer(phase["first_tick"], MAX_TICKS) == next_tick
                and next_tick <= integer(phase["last_tick"], MAX_TICKS), "invalid phase boundaries")
        next_tick = phase["last_tick"] + 1
    require(phases[0]["last_tick"] == 48 and phases[1]["last_tick"] == save["tick"]
            and phases[2]["last_tick"] == save["tick"] + 2
            and phases[1]["last_tick"] - phases[1]["first_tick"] < 256
            and phases[3]["last_tick"] - phases[3]["first_tick"] < 256
            and next_tick == len(frames) + 1, "phase/save boundary mismatch")
    previous, saved_records = {}, None
    frozen, recovered, visited = {}, set(), set()
    reduced_seen = degraded_seen = recovery_seen = False
    reduced_due = {}
    for tick, frame in enumerate(frames, 1):
        shape(frame, "tick anchor schedule_digest schedule_work ledger_digest due transitions records", "frame")
        require(integer(frame["tick"]) == tick, "nonconsecutive frame tick")
        stop_index = min((tick - 1) // 8, 5)
        require(vector(frame["anchor"], 3) == (stop_index * 4096 + 256, 0, 256), "frame anchor mismatch")
        digest(frame["schedule_digest"])
        digest(frame["ledger_digest"])
        expected_work = 0 if tick >= phases[3]["first_tick"] else 11
        require(integer(frame["schedule_work"]) == expected_work, "scripted work mismatch")
        records = {}
        prior_key = None
        for record in sequence(frame["records"], MAX_ENTRIES, "record"):
            shape(record, "key rank state cadence_shift cadence_phase last_ticked last_proximity last_edit "
                  "frozen_at frozen_digest over_hold under_hold", "record")
            key = vector(record["key"])
            require(prior_key is None or prior_key < key, "unsorted or duplicate records")
            prior_key = key
            for name, value in record.items():
                if name not in ("key", "frozen_digest"):
                    integer(value)
            digest(record["frozen_digest"])
            rank = declared[key]["rank"] if key in declared and tick >= arrivals[key] else 2
            require(record["rank"] == rank, "record rank mismatch")
            state = record["state"]
            require(state in (0, 1, 2), "invalid region state")
            shift = 0 if state == 0 else 1
            require(record["cadence_shift"] == shift and record["cadence_phase"] < 1 << shift,
                    "invalid cadence phase/shift")
            require(record["last_ticked"] <= tick and record["last_proximity"] <= tick
                    and record["last_edit"] <= tick and record["frozen_at"] <= tick,
                    "future record stamp")
            require(record["over_hold"] <= 2 and record["under_hold"] <= 2, "invalid hold counter")
            if key in declared and record["last_proximity"] >= arrivals[key]:
                visited.add(key)
            reduced_seen |= state == 1
            records[key] = record
        require(set(declared) <= set(records), "missing region in frame records")
        require(set(previous) <= set(records), "ledger record disappeared")
        due = frame["due"]
        require(type(due) is list and len(due) <= len(records), "invalid due count")
        due_keys = [vector(key) for key in due]
        require(len(due_keys) == len(set(due_keys)) and set(due_keys) <= set(records), "duplicate/unknown due region")
        ranks = [records[key]["rank"] for key in due_keys]
        require(ranks == sorted(ranks), "unranked due order")
        due_set = set(due_keys)
        for key, record in records.items():
            old = previous.get(key)
            state = record["state"]
            if state == 2:
                require(key not in due_set, "frozen region is due")
                require(record["last_ticked"] < record["frozen_at"], "invalid frozen stamps")
                if old and old["state"] == 2:
                    require((record["frozen_at"], record["frozen_digest"], record["last_ticked"]) ==
                            (old["frozen_at"], old["frozen_digest"], old["last_ticked"]), "frozen history changed")
            expected_due = state != 2 and (tick & ((1 << record["cadence_shift"]) - 1)) == record["cadence_phase"]
            require((key in due_set) == expected_due, "cadence due mismatch")
            require(key not in due_set or record["last_ticked"] == tick, "due stamp mismatch")
            if state == 1 and old and old["state"] == 1 and key in due_set and key in reduced_due:
                require(tick - reduced_due[key] == 2 and record["last_ticked"] - old["last_ticked"] == 2,
                        "reduced region skipped due step")
            if state != 1:
                reduced_due.pop(key, None)
            elif key in due_set:
                reduced_due[key] = tick
            if old and key not in due_set:
                require(record["last_ticked"] == old["last_ticked"], "unexpected tick stamp advance")
        transitions = frame["transitions"]
        require(type(transitions) is list and len(transitions) <= len(records), "invalid transition count")
        changed, budget = set(), 0
        for transition in transitions:
            shape(transition, "key from to", "transition")
            key = vector(transition["key"])
            require(key in records and key not in changed, "invalid transition region")
            changed.add(key)
            before, after = integer(transition["from"], 2), integer(transition["to"], 2)
            require(before != after and after == records[key]["state"]
                    and (key not in previous or before == previous[key]["state"]), "transition state mismatch")
            forced = records[key]["last_proximity"] == tick or (key in arrivals and arrivals[key] == tick)
            if not forced:
                budget += 1
                require(abs(after - before) == 1, "invalid budget transition")
                degrade = after > before
                require(degrade == (frame["schedule_work"] > 10), "budget pressure mismatch")
                counter = "over_hold" if degrade else "under_hold"
                require(key in previous and previous[key][counter] >= 1, "transition hold missing")
                for other, old in previous.items():
                    current = records[other]
                    eligible = (old["state"] != (2 if degrade else 0) and old[counter] >= 1
                                and current["last_proximity"] != tick and current["last_edit"] != tick
                                and not (other in arrivals and arrivals[other] == tick))
                    violates = current["rank"] > records[key]["rank"] if degrade else current["rank"] < records[key]["rank"]
                    require(not (eligible and violates), "rank-violating degrade" if degrade else "rank-violating recovery")
                degraded_seen |= degrade
                recovery_seen |= not degrade
            if after == 2 and key in declared:
                require(before == 1 and records[key]["frozen_at"] == tick
                        and int(records[key]["frozen_digest"], 16) != 0, "region fails to freeze with durable digest")
                frozen[key] = tick
            if after < 2 and before == 2 and tick >= phases[3]["first_tick"]:
                recovered.add(key)
        require(budget <= 1, "multiple budget transitions")
        for key, old in previous.items():
            require((old["state"] != records[key]["state"]) == (key in changed), "missing state transition")
        if tick == save["tick"]:
            saved_records = records
        previous = records
    require(visited == set(declared), "declared region never visited")
    final_key = vector(packet["scenario"]["stops"][-1]["region"])
    require(set(declared) - {final_key} <= set(frozen), "region never freezes")
    require(reduced_seen and degraded_seen and recovery_seen, "missing reduced/degrade/recovery observations")
    require(saved_records is not None and all(saved_records[key]["state"] == (0 if key == final_key else 2)
                                               for key in declared), "save does not freeze departed regions")
    require(all(row["last_proximity"] == save["tick"] or row["state"] == 2
                for row in saved_records.values()), "save has unsettled ambient record")
    for key, region in declared.items():
        if region["role"] == "pinned":
            require(previous[key]["state"] < 2 and (key == final_key or key in recovered), "pinned region did not recover after relief")
    reopen = packet["reopen"]
    shape(reopen, "exact_equal ledger_digest world_hash continuation_ticks", "reopen")
    require(reopen["exact_equal"] is True, "reopen not exact")
    require(reopen["ledger_digest"] == save["ledger_digest"] and reopen["world_hash"] == save["world_hash"], "reopen digest mismatch")
    require(integer(reopen["continuation_ticks"], MAX_TICKS) == 2, "invalid continuation ticks")
    continuation = sequence(packet["continuation"], 2, "continuation")
    require(len(continuation) == 2, "missing continuation")
    for offset, row in enumerate(continuation, 1):
        shape(row, "tick source_digest loaded_digest ledger_equal", "continuation")
        require(integer(row["tick"]) == save["tick"] + offset, "continuation tick mismatch")
        digest(row["source_digest"])
        require(row["source_digest"] == row["loaded_digest"] == frames[row["tick"] - 1]["schedule_digest"]
                and row["ledger_equal"] is True, "continuation mismatch")
    validate_dump(packet["ledger_dump"], declared, save, saved_records, save["ledger_bytes"])
    return {"regions": [list(key) for key in sorted(declared)],
            "freezes": [{"key": list(key), "tick": frozen[key]} for key in sorted(frozen)],
            "ticks": len(frames), "phases": phases}


def inventory(root):
    """Bound traversal itself, including directories, to 8192 entries/depth 16."""
    status = os.lstat(root)
    require(stat.S_ISDIR(status.st_mode) and not (getattr(status, "st_file_attributes", 0) & 0x400),
            "inventory root must be a regular directory")
    pending, result, count = [(root, 0)], set(), 0
    while pending:
        directory, depth = pending.pop()
        require(depth <= 16, "inventory depth exceeded")
        with os.scandir(directory) as scanner:
            for entry in scanner:
                count += 1
                require(count <= 8192, "inventory entry bound exceeded")
                status = os.lstat(entry.path)
                require(not stat.S_ISLNK(status.st_mode) and not (getattr(status, "st_file_attributes", 0) & 0x400),
                        "inventory link refused")
                path = Path(entry.path)
                if stat.S_ISDIR(status.st_mode):
                    pending.append((path, depth + 1))
                else:
                    require(stat.S_ISREG(status.st_mode), "inventory requires regular files")
                    name = path.relative_to(root).as_posix()
                    check.relative(root, name)
                    result.add(name)
                    require(len(result) <= MAX_FILES + 1, "inventory file bound exceeded")
    return result


def validate_bundle(root, manifest):
    root = Path(root)
    shape(manifest, "schema identity workers runs files", "bundle")
    require(manifest["schema"] == "luminumbra.active_region_tour_bundle.v1", "invalid bundle schema")
    identity = manifest["identity"]
    shape(identity, "revision source_dirty binary_sha256", "identity")
    require(check.hex_string(identity["revision"], 40) and check.hex_string(identity["binary_sha256"]), "invalid identity digest")
    require(type(identity["source_dirty"]) is bool, "invalid dirty flag")
    workers = manifest["workers"]
    require(type(workers) is list and all(type(w) is int for w in workers) and workers == [1, 2, 4], "worker set must be [1,2,4]")
    files = manifest["files"]
    require(type(files) is dict and 0 < len(files) <= MAX_FILES, "invalid file inventory")
    for name in files:
        check.relative(root, name)
    total = 0
    # Hash and parse each consumed JSON from the same verified read below.
    def consume(name, parse=False, ledger_digest=None):
        nonlocal total
        require(name in files and name not in consumed, "missing/duplicate artifact reference")
        item = files[name]
        shape(item, "size sha256", "file receipt")
        integer(item["size"], MAX_FILE)
        digest(item["sha256"], 64)
        require(item["size"] <= MAX_TOTAL - total, "inventory byte bound exceeded")
        raw = check.read(root, name, limit=min(MAX_FILE, MAX_TOTAL - total))
        total += len(raw)
        require(len(raw) == item["size"] and hashlib.sha256(raw).hexdigest() == item["sha256"], "file receipt mismatch")
        if ledger_digest is not None:
            require(stable_checksum(raw) == ledger_digest, "encoded ledger digest mismatch")
        consumed.add(name)
        return check.parse(raw) if parse else item
    consumed = set()
    present = inventory(root)
    markers = present & {"tour-bundle.json", "tour-bundle.pending"}
    require(len(markers) == 1, "missing or ambiguous bundle publication marker")
    require(present - markers == set(files), "unlisted inventory file")
    runs = sequence(manifest["runs"], 3, "run")
    require(len(runs) == 3, "missing worker runs")
    baseline, verdict = None, None
    for worker, run in zip(workers, runs):
        shape(run, "workers packet save_receipt save_root ledger_sha256 commands returncode", "run")
        require(integer(run["workers"]) == worker, "run worker mismatch")
        require(type(run["returncode"]) is int and run["returncode"] == 0, "unsuccessful process")
        digest(run["ledger_sha256"], 64)
        commands = sequence(run["commands"], 2, "command")
        for command in commands:
            require(type(command) is list and 0 < len(command) <= 16
                    and all(type(arg) is str and 0 < len(arg) <= 32768 and "\0" not in arg for arg in command), "invalid command")
        prefix = f"w{worker}/"
        require(run["packet"] == prefix + "packet.json" and run["save_receipt"] == prefix + "save-receipt.json"
                and run["save_root"] == prefix + "save", "invalid run references")
        packet = consume(run["packet"], True)
        receipt = consume(run["save_receipt"], True)
        verdict = validate_packet(packet, receipt)
        require(packet["scenario"]["workers"] == worker, "packet worker mismatch")
        save_files = receipt_files(receipt)
        for name, item in save_files.items():
            actual = consume(run["save_root"] + '/' + name,
                             ledger_digest=packet["save"]["ledger_digest"] if name == LEDGER else None)
            require(actual == {"size": item["size"], "sha256": item["sha256"]}, "retained save receipt mismatch")
        require(save_files[LEDGER]["sha256"] == run["ledger_sha256"], "ledger sha256 mismatch")
        consume(prefix + "stdout.log")
        independent = prefix + "ledger-dump-independent.json"
        require((independent in files) == (len(commands) == 2), "independent dump command mismatch")
        if independent in files:
            require(consume(independent, True) == packet["ledger_dump"], "independent dump mismatch")
        # world_info.json contains creationTime from std::time; receipt that member
        # in each run but exclude it from cross-worker bytes. All other saved files
        # (including fields and ground objects) must match, as must region payloads.
        # snapshot.json indexes world_info.json by digest, so it inherits the timestamp.
        # Compare it parsed without that member row; its other fields must still match.
        snapshot = None
        if SNAPSHOT in save_files:
            snapshot = check.parse(check.read(root, run["save_root"] + '/' + SNAPSHOT, limit=MAX_FILE))
            require(type(snapshot) is dict and type(snapshot.get("members")) is list, "invalid snapshot index")
            snapshot = {**snapshot, "members": [row for row in snapshot["members"]
                                                if not (type(row) is dict and row.get("path") == INFO)]}
        comparison = {"frames": [(f["tick"], f["schedule_digest"], f["ledger_digest"]) for f in packet["frames"]],
                      "ledger": run["ledger_sha256"], "save": packet["save"], "snapshot": snapshot,
                      "members": {name: item for name, item in save_files.items() if name not in (INFO, SNAPSHOT)}}
        require(baseline is None or comparison == baseline, "cross-worker digest mismatch")
        baseline = comparison
    require(consumed == set(files), "unconsumed inventory files")
    return {"schema": "luminumbra.active_region_tour_verdict.v1", "passed": True, "workers": workers, **verdict}


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bundle", type=Path)
    args = parser.parse_args(argv)
    try:
        verdict = validate_bundle(args.bundle, check.parse(check.read(args.bundle, "tour-bundle.json")))
        print(check.canonical(verdict))
        return 0
    except (OSError, ValueError, TypeError, KeyError) as error:
        print(f"Active-region tour refused: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
