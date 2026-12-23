#!/usr/bin/env python3
"""Synthetic tour fixtures: no engine or subprocess is needed."""
from __future__ import annotations

import copy
import functools
import hashlib
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_active_region_tour as tour
import check_active_regions as check


def quiet_packet(worker=1, violation=None):
    """Independent bounded scheduler model with the native route and packet structure."""
    regions, stops = [], []
    for index, role in enumerate(tour.ROLES):
        x = index * 8
        regions.append({"key": [x, 0], "role": role, "rank": tour.RANK[role],
                        "chunk": [x * 32, 0, 0], "saved_member": tour.member_name((x, 0))})
        stops.append({"index": index, "name": f"stop-{index}", "anchor": [x * 512 + 256, 0, 256],
                      "role": role, "region": [x, 0], "arrival_tick": index * 8 + 1, "dwell_ticks": 8})
    def fresh(key):
        return {"key": list(key), "rank": 2, "state": 0, "cadence_shift": 0, "cadence_phase": 0,
                "last_ticked": 0, "last_proximity": 0, "last_edit": 0, "frozen_at": 0,
                "frozen_digest": "0" * 16, "over_hold": 0, "under_hold": 0}
    records = {tuple(r["key"]): fresh(r["key"]) for r in regions}
    frames = []
    def step(work):
        tick = len(frames) + 1
        index = min((tick - 1) // 8, 5)
        centre = index * 8
        arrival = tick <= 48 and tick % 8 == 1
        if arrival:
            for dx in (-1, 0, 1):
                for dz in (-1, 0, 1):
                    key = (centre + dx, dz)
                    records.setdefault(key, fresh(key))
            row = records[centre, 0]
            row["rank"] = tour.RANK[tour.ROLES[index]]
            if tour.ROLES[index] == "edited":
                row["last_edit"] = tick - 1
        nearby = {(centre + dx, dz) for dx in (-1, 0, 1) for dz in (-1, 0, 1)}
        forced = set(records) if tick == 1 else ({(centre, 0)} if arrival else set())
        counter = "over_hold" if work > 10 else "under_hold"
        order = sorted(records, key=lambda key: (records[key]["rank"],
                        -(tick if key in nearby else records[key]["last_proximity"]), key))
        eligible = [key for key in order if key not in nearby | forced
                    and records[key]["state"] != (2 if work > 10 else 0) and records[key][counter] >= 1]
        selected = (eligible[-1] if work > 10 else eligible[0]) if eligible else None
        if eligible and violation == ("degrade" if work > 10 else "recovery"):
            ranks = [records[key]["rank"] for key in eligible]
            if min(ranks) < max(ranks):
                selected = min(eligible, key=lambda key: records[key]["rank"]) if work > 10 else max(eligible, key=lambda key: records[key]["rank"])
        transitions, due = [], []
        for key in order:
            row = records[key]
            before = row["state"]
            if key in nearby:
                row["last_proximity"] = tick
            if key in nearby | forced:
                row["over_hold"] = row["under_hold"] = 0
                row["state"] = 0
            else:
                row[counter] = min(row[counter], 1) + 1
                row["under_hold" if work > 10 else "over_hold"] = 0
                if key == selected:
                    row["state"] += 1 if work > 10 else -1
            if before != row["state"]:
                transitions.append({"key": list(key), "from": before, "to": row["state"]})
                row["over_hold"] = row["under_hold"] = 0
                if row["state"] == 2:
                    row["frozen_at"] = tick
                    row["frozen_digest"] = "0000000000000001"
            row["cadence_shift"] = 0 if row["state"] == 0 else 1
            if row["state"] != 2 and tick % (1 << row["cadence_shift"]) == 0:
                row["last_ticked"] = tick
                due.append(list(key))
        frames.append({"tick": tick, "anchor": [centre * 512 + 256, 0, 256],
                       "schedule_digest": f"{tick:016x}", "ledger_digest": f"{tick + 1000:016x}",
                       "schedule_work": work, "due": due, "transitions": transitions,
                       "records": copy.deepcopy([records[key] for key in sorted(records)])})
    for _ in range(48):
        step(11)
    for _ in range(256):
        step(11)
        if all(r["last_proximity"] == len(frames) or r["state"] == 2 for r in records.values()):
            break
    save_tick = len(frames)
    saved = copy.deepcopy(records)
    for _ in range(2):
        step(11)
    for _ in range(256):
        step(0)
        if records[8, 0]["state"] < 2:
            break
    dump_records = []
    for key, row in sorted(saved.items()):
        index = key[0] // 8
        role = tour.ROLES[index] if key in {(i * 8, 0) for i in range(6)} else "visited"
        dump_records.append({"x": key[0], "z": key[1], "visited": row["last_proximity"] > 0,
                             "edited": role == "edited", "pinned": role == "pinned", "populated": False,
                             "wake_pending": False, "first_active": 0, "last_save": save_tick,
                             "last_decision": save_tick, "pressure": 0, "water_cursor": 0,
                             "energy_age": None, "water_debt": None, "completed_work": None,
                             **{k: v for k, v in row.items() if k not in ("key", "rank", "frozen_digest")},
                             "frozen_digest": int(row["frozen_digest"], 16)})
    return {"schema": "luminumbra.active_region_tour_packet.v1",
            "scenario": {"name": "luminumbra.persistent_region_tour.v1", "seed": "1337", "preset": "default",
                         "workers": worker, "scheduler": {"work_limit": 10, "hold_ticks": 2, "reduced_shift": 1},
                         "regions": regions, "stops": stops,
                         "phases": [{"name": "tour", "first_tick": 1, "last_tick": 48},
                                    {"name": "settle", "first_tick": 49, "last_tick": save_tick},
                                    {"name": "continuation", "first_tick": save_tick + 1, "last_tick": save_tick + 2},
                                    {"name": "relief", "first_tick": save_tick + 3, "last_tick": len(frames)}]},
            "frames": frames,
            "save": {"tick": save_tick, "ledger_bytes": 6, "ledger_digest": tour.stable_checksum(b"ledger"), "world_hash": "b" * 16,
                     "members": {f"{r['key'][0]},0": r["saved_member"] for r in regions}},
            "reopen": {"exact_equal": True, "ledger_digest": tour.stable_checksum(b"ledger"), "world_hash": "b" * 16,
                       "continuation_ticks": 2},
            "continuation": [{"tick": tick, "source_digest": f"{tick:016x}", "loaded_digest": f"{tick:016x}",
                              "ledger_equal": True} for tick in range(save_tick + 1, save_tick + 3)],
            "ledger_dump": {"schema": "luminumbra.active_regions_dump.v1", "source_version": 3, "source_bytes": 6,
                            "tick": save_tick, "header_tick": save_tick, "config": {"work_limit": 10, "hold_ticks": 2, "reduced_shift": 1},
                            "local_anchor": [20736.0, 0.0, 256.0], "next_persistent_id": 1,
                            "extension_envelope_hex": "", "records": dump_records}}


def snapshot_bytes(worker, tick=101):
    # The real index records world_info.json's digest, so it differs with the timestamp.
    rows = [{"path": tour.INFO, "bytes": 1, "fnv64": f"{worker:016x}"},
            {"path": tour.LEDGER, "bytes": 6, "fnv64": "0" * 16}]
    return check.canonical({"schema": "luminumbra.snapshot.v1", "tick": tick, "members": rows}).encode()


def tree_bytes(packet, worker, tick=101):
    # Timestamp-bearing world metadata is deliberately different across worker runs.
    return {tour.LEDGER: b"ledger", "world_info.json": str(worker).encode(),
            tour.SNAPSHOT: snapshot_bytes(worker, tick),
            **{r["saved_member"]: ("region" + str(r["key"])).encode() for r in packet["scenario"]["regions"]}}


def receipt_for(members):
    files = [{"path": name, "size": len(raw), "sha256": hashlib.sha256(raw).hexdigest()}
             for name, raw in sorted(members.items())]
    checksum = hashlib.sha256(''.join(f"{f['path']}\0{f['size']}\0{f['sha256']}\n" for f in files).encode()).hexdigest()
    return {"schema": "luminumbra.save_receipt.v1", "file_count": len(files),
            "total_bytes": sum(f["size"] for f in files), "tree_digest": checksum, "files": files}


@functools.lru_cache(maxsize=1)
def _bundle_template():
    manifest = {"schema": "luminumbra.active_region_tour_bundle.v1",
                "identity": {"revision": "a" * 40, "source_dirty": True, "binary_sha256": "b" * 64},
                "workers": [1, 2, 4], "runs": [], "files": {}}
    blobs = {}
    for worker in (1, 2, 4):
        packet = quiet_packet(worker)
        prefix = f"w{worker}/"
        members = tree_bytes(packet, worker)
        artifacts = {prefix + "packet.json": check.canonical(packet).encode(),
                     prefix + "save-receipt.json": check.canonical(receipt_for(members)).encode(),
                     prefix + "stdout.log": b"ok\n",
                     **{prefix + "save/" + name: raw for name, raw in members.items()}}
        for name, raw in artifacts.items():
            blobs[name] = raw
            manifest["files"][name] = {"size": len(raw), "sha256": hashlib.sha256(raw).hexdigest()}
        manifest["runs"].append({"workers": worker, "packet": prefix + "packet.json",
                                 "save_receipt": prefix + "save-receipt.json", "save_root": prefix + "save",
                                 "ledger_sha256": hashlib.sha256(members[tour.LEDGER]).hexdigest(),
                                 "commands": [["active_region_tour", "--workers", str(worker)]], "returncode": 0})
    return manifest, blobs, check.canonical(manifest)


def make_bundle(root):
    template_manifest, blobs, manifest_text = _bundle_template()
    for name, raw in blobs.items():
        path = root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(raw)
    (root / "tour-bundle.json").write_text(manifest_text, encoding="utf-8")
    return copy.deepcopy(template_manifest)


def structure(value, path="", result=None):
    result = {} if result is None else result
    if type(value) is dict:
        result[path] = sorted(value)
        for key, child in value.items():
            structure(child, path + '/' + key, result)
    elif type(value) is list:
        for child in value:
            structure(child, path + "[]", result)
    return result


class PacketTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.packet = quiet_packet()
        cls.receipt = receipt_for(tree_bytes(cls.packet, 1))

    def refusal(self, reason, mutate, receipt_mutate=None):
        packet, receipt = copy.deepcopy(self.packet), copy.deepcopy(self.receipt)
        mutate(packet)
        if receipt_mutate is not None:
            receipt_mutate(receipt)
        with self.assertRaisesRegex(ValueError, reason):
            tour.validate_packet(packet, receipt)

    def test_quiet_and_structure_shared_with_native_gtest(self):
        self.assertEqual(tour.validate_packet(self.packet, self.receipt)["regions"], [[i * 8, 0] for i in range(6)])
        golden = check.parse((Path(__file__).parent / "fixtures/active-region-tour-structure.json").read_bytes())
        self.assertEqual(structure(self.packet), golden)

    def test_missing_regions(self):
        self.refusal("missing region in frame", lambda p: p["frames"][0].update(records=[r for r in p["frames"][0]["records"] if r["key"] != [0, 0]]))
        self.refusal("missing region in save.members", lambda p: p["save"]["members"].pop("0,0"))
        self.refusal("missing six distinct", lambda p: p["scenario"]["regions"].pop())
        self.refusal("missing region in ledger dump", lambda p: p["ledger_dump"].update(
            records=[r for r in p["ledger_dump"]["records"] if (r["x"], r["z"]) != (0, 0)]))
        members = tree_bytes(self.packet, 1)
        members.pop(tour.member_name((0, 0)))
        with self.assertRaisesRegex(ValueError, "missing region file in receipt"):
            tour.validate_packet(self.packet, receipt_for(members))

    def test_due_order_frozen_phase_and_step(self):
        def swap(p):
            frame = next(f for f in p["frames"] if any(r["rank"] == 0 and r["key"] in f["due"] for r in f["records"]))
            frame["due"][0], frame["due"][-1] = frame["due"][-1], frame["due"][0]
        self.refusal("unranked due order", swap)
        def frozen_due(p):
            frame = next(f for f in p["frames"] if any(r["state"] == 2 for r in f["records"]))
            frame["due"].append(next(r["key"] for r in frame["records"] if r["state"] == 2))
            frame["due"].sort(key=lambda k: next(r["rank"] for r in frame["records"] if r["key"] == k))
        self.refusal("frozen region is due", frozen_due)
        self.refusal("invalid cadence phase", lambda p: p["frames"][0]["records"][0].update(cadence_phase=1))
        def skipped(p):
            frame = next(f for f in p["frames"] if any(r["state"] == 1 and r["key"] in f["due"] for r in f["records"]))
            key = next(r["key"] for r in frame["records"] if r["state"] == 1 and r["key"] in frame["due"])
            frame["due"].remove(key)
        self.refusal("cadence due mismatch", skipped)

    def test_freeze_history_and_transition(self):
        def freeze_row(p):
            return next((f, r) for f in p["frames"] for r in f["records"] if r["key"] == [0, 0] and r["state"] == 2)
        self.refusal("fails to freeze", lambda p: freeze_row(p)[1].update(frozen_digest="0" * 16))
        def missing(p):
            frame, row = freeze_row(p)
            frame["transitions"] = [t for t in frame["transitions"] if t["key"] != row["key"]]
        self.refusal("missing state transition", missing)
        def changed(p):
            frame, row = freeze_row(p)
            next(r for r in p["frames"][frame["tick"]]["records"] if r["key"] == [0, 0])["frozen_at"] = 1
        self.refusal("frozen history changed|invalid frozen stamps", changed)

    def test_save_and_reopen_refusals(self):
        self.refusal("stale last_save", lambda p: next(r for r in p["ledger_dump"]["records"] if r["x"] == 0 and r["z"] == 0).update(last_save=0))
        self.refusal("reopen not exact", lambda p: p["reopen"].update(exact_equal=False))
        self.refusal("continuation mismatch", lambda p: p["continuation"][0].update(loaded_digest="0" * 16))
        self.refusal("expected integer", lambda p: p["frames"][0].update(tick=True))
        self.refusal("invalid packet keys", lambda p: p.update(extra=0))

    def test_reduced_step_and_changed_phase(self):
        def corrupt(p):
            for frame in p["frames"][1:]:
                prior = {tuple(r["key"]): r for r in p["frames"][frame["tick"] - 2]["records"]}
                for row in frame["records"]:
                    old = prior.get(tuple(row["key"]))
                    if old and old["state"] == row["state"] == 1 and old["last_ticked"] == frame["tick"] - 1:
                        row["cadence_phase"] = frame["tick"] % 2
                        row["last_ticked"] = frame["tick"]
                        if row["key"] not in frame["due"]:
                            frame["due"].append(row["key"])
                            frame["due"].sort(key=lambda key: next(r["rank"] for r in frame["records"] if r["key"] == key))
                        return
            self.fail("fixture lacks consecutive reduced ticks")
        self.refusal("reduced region skipped due step", corrupt)

    def test_nested_unknown_keys_and_bool_integers(self):
        paths = [("scenario",), ("scenario", "scheduler"), ("scenario", "stops", 0),
                 ("scenario", "regions", 0), ("scenario", "phases", 0), ("frames", 0),
                 ("frames", 0, "records", 0), ("save",), ("reopen",), ("continuation", 0),
                 ("ledger_dump",), ("ledger_dump", "records", 0)]
        for path in paths:
            def corrupt(p):
                node = p
                for part in path:
                    node = node[part]
                node["unexpected"] = 0
            with self.subTest(path=path):
                self.refusal("invalid .* keys", corrupt)
        self.refusal("expected integer", lambda p: p["scenario"]["regions"][0].update(rank=True))
        self.refusal("expected integer", lambda p: p["reopen"].update(continuation_ticks=True))
        self.refusal("expected integer", lambda p: p["ledger_dump"]["records"][0].update(last_ticked=True))
        self.refusal("role rank mismatch", lambda p: p["scenario"]["regions"][0].update(rank=0))
        self.refusal("stop region not declared", lambda p: p["scenario"]["stops"][0].update(region=[99, 99]))

    def test_rank_violating_degrade_and_recovery(self):
        for mode in ("degrade", "recovery"):
            with self.subTest(mode=mode), self.assertRaisesRegex(ValueError, "rank-violating " + mode):
                tour.validate_packet(quiet_packet(violation=mode), self.receipt)


class BundleTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.manifest = make_bundle(self.root)

    def test_quiet_cross_worker_metadata_exclusion(self):
        self.assertTrue(tour.validate_bundle(self.root, self.manifest)["passed"])
        self.assertNotEqual((self.root / "w1/save/world_info.json").read_bytes(), (self.root / "w4/save/world_info.json").read_bytes())

    def test_snapshot_world_info_row_excluded_but_other_fields_compared(self):
        # Real saves differ across worker runs in the snapshot's world_info.json row only.
        self.assertNotEqual((self.root / "w1" / "save" / tour.SNAPSHOT).read_bytes(),
                            (self.root / "w2" / "save" / tour.SNAPSHOT).read_bytes())
        self.assertTrue(tour.validate_bundle(self.root, self.manifest)["passed"])
        path = self.root / "w4" / "save" / tour.SNAPSHOT
        raw = snapshot_bytes(4, tick=102)
        path.write_bytes(raw)
        self.manifest["files"]["w4/save/" + tour.SNAPSHOT] = {"size": len(raw), "sha256": hashlib.sha256(raw).hexdigest()}
        # Keep the packet receipt consistent so only the cross-worker comparison can refuse.
        packet = check.parse((self.root / "w4/packet.json").read_bytes())
        members = tree_bytes(packet, 4, tick=102)
        receipt = check.canonical(receipt_for(members)).encode()
        (self.root / "w4/save-receipt.json").write_bytes(receipt)
        self.manifest["files"]["w4/save-receipt.json"] = {"size": len(receipt), "sha256": hashlib.sha256(receipt).hexdigest()}
        with self.assertRaisesRegex(ValueError, "cross-worker digest mismatch"):
            tour.validate_bundle(self.root, self.manifest)

    def test_wrong_ledger_sha(self):
        self.manifest["runs"][0]["ledger_sha256"] = "0" * 64
        with self.assertRaisesRegex(ValueError, "ledger sha256 mismatch"):
            tour.validate_bundle(self.root, self.manifest)

    def test_encoded_ledger_digest(self):
        path = self.root / "w1/packet.json"
        packet = check.parse(path.read_bytes())
        packet["save"]["ledger_digest"] = "0" * 16
        packet["reopen"]["ledger_digest"] = "0" * 16
        path.write_text(check.canonical(packet), encoding="utf-8")
        self.manifest["files"]["w1/packet.json"] = check.digest_file(path)
        with self.assertRaisesRegex(ValueError, "encoded ledger digest mismatch"):
            tour.validate_bundle(self.root, self.manifest)

    def test_cross_worker_digest(self):
        path = self.root / "w4/packet.json"
        packet = check.parse(path.read_bytes())
        packet["frames"][0]["schedule_digest"] = "e" * 16
        path.write_text(check.canonical(packet), encoding="utf-8")
        self.manifest["files"]["w4/packet.json"] = check.digest_file(path)
        with self.assertRaisesRegex(ValueError, "cross-worker digest mismatch"):
            tour.validate_bundle(self.root, self.manifest)

    def test_tamper_duplicate_nan_and_unconsumed(self):
        path = self.root / "w1/packet.json"
        original = path.read_bytes()
        path.write_bytes(b"tampered")
        with self.assertRaisesRegex(ValueError, "file receipt mismatch"):
            tour.validate_bundle(self.root, self.manifest)
        for raw, reason in ((b'{"schema":0,"schema":1}', "duplicate"), (b'{"schema":NaN}', "non-finite")):
            path.write_bytes(raw)
            self.manifest["files"]["w1/packet.json"] = check.digest_file(path)
            with self.assertRaisesRegex(ValueError, reason):
                tour.validate_bundle(self.root, self.manifest)
        path.write_bytes(original)
        self.manifest["files"]["w1/packet.json"] = check.digest_file(path)
        (self.root / "extra").write_bytes(b"x")
        self.manifest["files"]["extra"] = check.digest_file(self.root / "extra")
        with self.assertRaisesRegex(ValueError, "unconsumed inventory files"):
            tour.validate_bundle(self.root, self.manifest)

    def test_inventory_missing_extra_markers_and_nonregular(self):
        root = self.root
        (root / "unlisted").write_bytes(b"x")
        with self.assertRaisesRegex(ValueError, "unlisted inventory file"):
            tour.validate_bundle(root, self.manifest)
        (root / "unlisted").unlink()
        (root / "tour-bundle.pending").write_bytes(b"x")
        with self.assertRaisesRegex(ValueError, "ambiguous bundle"):
            tour.validate_bundle(root, self.manifest)
        (root / "tour-bundle.pending").unlink()
        row = self.manifest["files"]["w1/stdout.log"]
        row["size"] = True
        with self.assertRaisesRegex(ValueError, "expected integer"):
            tour.validate_bundle(root, self.manifest)

    def test_inventory_bounds_and_partial_read(self):
        from unittest.mock import patch
        with patch.object(tour, "MAX_FILES", 2):
            with self.assertRaisesRegex(ValueError, "file inventory"):
                tour.validate_bundle(self.root, self.manifest)
        with patch.object(tour, "MAX_TOTAL", 1):
            with self.assertRaisesRegex(ValueError, "byte bound"):
                tour.validate_bundle(self.root, self.manifest)
        path = self.root / "w1/stdout.log"
        path.unlink()
        with self.assertRaisesRegex(ValueError, "unlisted inventory file"):
            tour.validate_bundle(self.root, self.manifest)
        path.write_bytes(b"o")
        with self.assertRaisesRegex(ValueError, "file receipt mismatch"):
            tour.validate_bundle(self.root, self.manifest)

    def test_workers_identity_and_paths(self):
        for value in ([True, 2, 4], [1, 2], [4, 2, 1]):
            manifest = copy.deepcopy(self.manifest)
            manifest["workers"] = value
            with self.assertRaisesRegex(ValueError, "worker set"):
                tour.validate_bundle(self.root, manifest)
        self.manifest["identity"]["binary_sha256"] = "invalid"
        with self.assertRaisesRegex(ValueError, "identity digest"):
            tour.validate_bundle(self.root, self.manifest)
        for value in ("../escape", "/absolute", "C:/drive", "w1/../packet.json", "w1\\packet.json"):
            with self.assertRaises(ValueError):
                check.relative(self.root, value)


if __name__ == "__main__":
    unittest.main()
