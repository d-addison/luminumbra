#!/usr/bin/env python3
"""Deterministic checks for process and simulated power-loss recovery images.

This verdict is independent of recovery_durability_evidence.py. All input trees
are bounded regular-file trees; callers must keep writers stopped while reading.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import math
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import powerloss_model as model
import save_receipt

INDEX = "chunks/region/snapshot.json"
SCHEMAS = {f"luminumbra.journal.v{version}" for version in (4, 5, 6)}
RECORDS = {"entry", "cleanup", "receipt", "receipt-reset"}


def fnv64(data):
    value = 14695981039346656037
    for byte in data:
        value = ((value ^ byte) * 1099511628211) & ((1 << 64) - 1)
    return f"{value:016x}"


def receipt(image):
    files = [{"path": path, "size": len(data), "sha256": hashlib.sha256(data).hexdigest()}
             for path, data in sorted(image.items())]
    return {"schema": save_receipt.SCHEMA, "files": files, "file_count": len(files),
            "total_bytes": sum(item["size"] for item in files),
            "tree_digest": save_receipt._tree_digest(files)}


def _json(data):
    def unique(pairs):
        result = {}
        for key, value in pairs:
            if key in result:
                raise ValueError("duplicate JSON key")
            result[key] = value
        return result
    return json.loads(data, object_pairs_hook=unique,
                      parse_constant=lambda value: (_ for _ in ()).throw(ValueError(value)))


def worker_result(data):
    """Reject incomplete or ambiguous phase records before interpreting a fault."""
    record = _json(data)
    if (not isinstance(record, dict)
            or record.get("mode") not in ("inspect", "seed", "mutate", "recover")
            or record.get("recovery_identity") not in ("path", "native-device-inode")
            or record.get("RecoveryOutcome") not in (
                "NothingToDo", "DiscardedStale", "RolledBack", "Failed", "RetainedIncomplete")
            or any(type(record.get(key)) is not bool
                   for key in ("success", "fault_armed", "journal_present"))
            or any(not isinstance(record.get(key), list)
                   or not all(isinstance(value, str) for value in record[key])
                   for key in ("errors", "steps"))):
        raise ValueError("malformed worker result")
    return record


def index_check(image):
    if INDEX not in image:
        return
    index = _json(image[INDEX])
    if not isinstance(index, dict) or index.get("schema") != "luminumbra.snapshot.v1":
        raise ValueError("invalid snapshot schema")
    for key in ("generation", "tick", "txn_id"):
        value = index.get(key)
        if type(value) is not int or not 0 <= value <= (1 << 64) - 1 or (key == "generation" and value == 0):
            raise ValueError(f"invalid snapshot header: {key}")
    anchors = index.get("anchors")
    if not isinstance(anchors, list) or len(anchors) > 4096:
        raise ValueError("invalid snapshot anchors")
    for anchor in anchors:
        if not isinstance(anchor, list) or len(anchor) != 3 or any(
                type(value) not in (int, float) or not math.isfinite(value) or abs(value) > 3.4028234663852886e38 for value in anchor):
            raise ValueError("invalid snapshot anchor")
    members = index.get("members")
    if not isinstance(members, list) or len(members) > 4096:
        raise ValueError("invalid snapshot members")
    previous = ""
    for item in members:
        if not isinstance(item, dict):
            raise ValueError("snapshot member is not an object")
        path = model.safe_path(item.get("path"))
        if path <= previous or path == INDEX:
            raise ValueError("unsorted, duplicate or recursive snapshot member")
        previous = path
        allowed = {"world_info.json", "aether_state.efs", "chunks/region/world-manifest.json",
                   "chunks/region/plant-entities.json", "chunks/region/plant-identities.json",
                   "chunks/region/ground-objects.json", "chunks/region/field-pages.fpg",
                   "chunks/region/active-regions.arl", "chunks/region/explored-areas.exa",
                   "chunks/region/discovered-places.dpl"}
        if path not in allowed and not re.fullmatch(r"chunks/region/r\.-?[0-9]+\.-?[0-9]+\.lmr", path):
            raise ValueError(f"snapshot member path not allowed: {path}")
        generation = item.get("generation")
        if item.get("class") not in ("authoritative", "derived") or type(generation) is not int or not 0 <= generation <= (1 << 64) - 1:
            raise ValueError(f"invalid member class or generation: {path}")
        if item.get("state") not in ("present", "absent"):
            raise ValueError(f"invalid member state: {path}")
        size = item.get("bytes")
        digest = item.get("fnv64")
        if (type(size) is not int or not 0 <= size <= (1 << 64) - 1 or not isinstance(digest, str)
                or len(digest) != 16 or any(c not in "0123456789abcdefABCDEF" for c in digest)):
            raise ValueError(f"invalid member digest: {path}")
        if item["state"] == "present":
            data = image.get(path)
            if data is None or len(data) != size or fnv64(data) != digest.lower():
                raise ValueError(f"LOST INDEX-BEFORE-PAYLOAD ORDERING: {path}: missing or mismatched payload")


def ledger_check(image):
    for path, data in image.items():
        if path not in ("journal/txn.json", "journal/undo/cleanup.txn.json") and not path.startswith("journal.receipts."):
            continue
        if not data or not data.endswith(b"\n"):
            raise ValueError(f"{path}: empty or incomplete final ledger record")
        records = data.splitlines()
        if len(records) > 100000:
            raise ValueError(f"{path}: ledger record limit")
        for number, line in enumerate(records):
            try:
                record = _json(line)
            except (ValueError, UnicodeError) as error:
                raise ValueError(f"{path}: invalid JSON record {number}: {error}") from error
            if not isinstance(record, dict):
                raise ValueError(f"{path}: record {number} is not an object")
            if number == 0 and record.get("schema") not in SCHEMAS:
                raise ValueError(f"{path}: unknown initial journal schema")
            if "schema" in record and record["schema"] not in SCHEMAS:
                raise ValueError(f"{path}: unknown journal schema")
            if record.get("schema") not in SCHEMAS and record.get("record") not in RECORDS:
                raise ValueError(f"{path}: unknown record kind")


def ordering_check(events, phases):
    applicable = 0
    for phase in phases:
        start, end = phase["start"], phase["end"]
        before = model.durable_image(events[:start])
        tail = events[:end]
        after = model.durable_image(tail)
        restore = phase["kind"] in ("restore", "abort")
        matching = before.get(INDEX) == after.get(INDEX)
        if not restore and (matching or INDEX not in after):
            continue
        paths = before.keys() | after.keys() if restore else after.keys()
        changed = sorted(path for path in paths if path != INDEX and not path.startswith("journal")
                         and before.get(path) != after.get(path))
        if not changed:
            continue
        if matching:
            index_sequence = model.first_parent_sync(tail, INDEX, after.get(INDEX), after=start)
        else:
            index_sequence = model.first_durable_sequence(tail, INDEX, after.get(INDEX), after=start)
        for path in changed:
            data = after.get(path)
            payload_sequence = model.first_durable_sequence(tail, path, data, after=start)
            if index_sequence is None or payload_sequence is None:
                raise ValueError(f"{phase['kind']}: missing index parent or payload barrier for {path}")
            applicable += 1
            # A cut after unlink can leave a live absence and a durable name.
            # Syncing their shared parent then confirms both at once. A new
            # removal during this retry still needs a strictly earlier barrier.
            already_unlinked = (phase["kind"] == "restore" and data is None
                                and path not in phase.get("live_paths", before))
            if ((restore and (index_sequence > payload_sequence
                              or (index_sequence == payload_sequence and not already_unlinked)))
                    or (not restore and payload_sequence >= index_sequence)):
                raise ValueError(f"{phase['kind']}: {path} durable at {payload_sequence}, index parent at {index_sequence}")
    return applicable


def validate(directory, expected=None, events=None, phases=(), completed=True,
             interrupted=None, require_retained=False):
    checks = []

    def check(name, action):
        try:
            detail = action()
            checks.append({"name": name, "status": "passed", "reason": detail or "quiet"})
        except (OSError, ValueError, TypeError, KeyError, UnicodeError, OverflowError, RecursionError) as error:
            checks.append({"name": name, "status": "failed", "reason": str(error)})
    try:
        image = model.read_tree(directory)
    except (OSError, ValueError) as error:
        return {"checks": [{"name": "input", "status": "failed", "reason": str(error)}], "passed": False}
    check("index_payload_consistency", lambda: index_check(image))

    def ledgers():
        ledger_check(image)
        if interrupted is not None:
            ledger_check(interrupted)
    check("ledger_integrity", ledgers)
    if events is None:
        checks.append({"name": "restoration_order", "status": "not_applicable", "reason": "no durability log", "count": 1})
    else:
        def order():
            count = ordering_check(events, phases)
            return f"{count} changed member ordering comparisons"
        check("restoration_order", order)
        if checks[-1]["status"] == "passed" and checks[-1]["reason"].startswith("0 "):
            checks[-1].update(status="not_applicable", reason="one side never changes in the phase", count=1)

    def durable():
        identities = {}
        if model.durable_image(events, identities=identities) != image:
            raise ValueError("completion left live bytes or namespace entries that were not durable")
        if expected is not None and "journal" in identities:
            raise ValueError("completed tree retains a durable journal directory")
    if events is not None and completed:
        check("durable_at_completion", durable)
    else:
        checks.append({"name": "durable_at_completion", "status": "not_applicable", "reason": "no completion log", "count": 1})

    def outcome():
        if expected is not None and (Path(directory) / "journal").exists():
            raise ValueError("completed tree retains the journal directory")
        if expected is not None and receipt(image) != expected:
            raise ValueError("completed tree differs from expected receipt (members or recovery debris)")
        if require_retained and (interrupted is None or not any(
                path.startswith("journal/") or path.startswith("journal.receipts.") for path in interrupted)):
            raise ValueError("interrupted image lacks retained recovery evidence")
    check("outcome", outcome)
    return {"checks": checks, "passed": not any(item["status"] == "failed" for item in checks),
            "not_applicable_count": sum(item.get("count", 0) for item in checks)}


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory")
    parser.add_argument("--expected")
    args = parser.parse_args(argv)
    try:
        expected = _json(model.read_regular(args.expected)) if args.expected else None
        result = validate(args.directory, expected)
    except (OSError, ValueError, save_receipt.ReceiptError) as error:
        parser.exit(2, f"{error}\n")
    print(json.dumps(result, sort_keys=True, indent=2))
    return 0 if result["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
