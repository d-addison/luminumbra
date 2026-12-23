#!/usr/bin/env python3
"""Red and quiet fixtures for every deterministic per-cell check."""
import json
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import powerloss_model as model
import recovery_cell_validator as validator
from test_powerloss_model import root, file_event, directory_event
from test_recovery_qualification_runner import fake_command
import recovery_qualification_runner as runner

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "ci"))
from hang_guard import HANG_GUARD_SECONDS  # noqa: E402


def index_bytes(data=b"payload"):
    return (json.dumps({"schema": "luminumbra.snapshot.v1", "generation": 1, "tick": 1, "txn_id": 1, "anchors": [], "members": [
        {"path": "world_info.json", "state": "present", "class": "authoritative",
         "bytes": len(data), "fnv64": validator.fnv64(data), "generation": 1}]}, sort_keys=True) + "\n").encode()


def flat_events(index, payload, payload_first=False):
    # A flattened fixture uses the real nested path structure in directory listings.
    events = [root(), {"seq": 2, "event": "fsync_dir", "dev": 1, "ino": 1,
                      "entries": [{"name": "chunks", "ino": 3, "type": "dir"},
                                  {"name": "world_info.json", "ino": 2, "type": "file"}]},
              {"seq": 3, "event": "fsync_dir", "dev": 1, "ino": 3,
               "entries": [{"name": "region", "ino": 4, "type": "dir"}]},
              {"seq": 4, "event": "fsync_dir", "dev": 1, "ino": 4,
               "entries": [{"name": "snapshot.json", "ino": 5, "type": "file"}]}]
    pairs = [(2, payload), (5, index)] if payload_first else [(5, index), (2, payload)]
    for inode, data in pairs:
        events.append(file_event(len(events) + 1, data, inode))
    return events


class ValidatorTests(unittest.TestCase):
    def evaluate(self, image, **arguments):
        with tempfile.TemporaryDirectory() as temporary:
            model.materialize(image, temporary)
            return validator.validate(temporary, **arguments)

    def assert_red(self, result, name):
        self.assertFalse(result["passed"])
        self.assertTrue(any(item["name"] == name and item["status"] == "failed" for item in result["checks"]), result)

    def test_durable_tree_is_quiet(self):
        image = {validator.INDEX: index_bytes(), "world_info.json": b"payload"}
        result = self.evaluate(image, expected=validator.receipt(image),
                               events=flat_events(image[validator.INDEX], b"payload", payload_first=True),
                               phases=[{"kind": "commit", "start": 0, "end": 6}])
        self.assertTrue(result["passed"], result)

    def test_lost_payload_variants(self):
        for payload in (None, b"", b"pay", b"stale!!"):
            with self.subTest(payload=payload):
                image = {validator.INDEX: index_bytes()}
                if payload is not None:
                    image["world_info.json"] = payload
                result = self.evaluate(image)
                self.assert_red(result, "index_payload_consistency")
                self.assertIn("LOST INDEX-BEFORE-PAYLOAD", result["checks"][0]["reason"])

    def test_truncated_or_invalid_index(self):
        for data in (index_bytes()[:20], b"{}", b'{"schema":"luminumbra.snapshot.v1","members":null}',
                     b'{"schema":"luminumbra.snapshot.v1","members":[{"path":"../escape"}]}',
                     b'{"schema":"x","schema":"y"}'):
            with self.subTest(data=data):
                self.assert_red(self.evaluate({validator.INDEX: data}), "index_payload_consistency")

    def test_index_header_and_member_failure_inputs(self):
        valid = json.loads(index_bytes())
        alterations = [("tick", -1), ("generation", 0), ("txn_id", True),
                       ("anchors", [[1e300, 0, 0]]), ("members", None)]
        for key, value in alterations:
            document = dict(valid, **{key: value})
            with self.subTest(key=key):
                self.assert_red(self.evaluate({validator.INDEX: json.dumps(document).encode(),
                                               "world_info.json": b"payload"}), "index_payload_consistency")
        for key, value in (("class", "unknown"), ("generation", None), ("path", "unexpected.file"),
                           ("state", "unknown"), ("bytes", True), ("fnv64", "garbage")):
            document = json.loads(index_bytes())
            document["members"][0][key] = value
            with self.subTest(key=key):
                self.assert_red(self.evaluate({validator.INDEX: json.dumps(document).encode(),
                                               "world_info.json": b"payload"}), "index_payload_consistency")
        document = json.loads(index_bytes())
        document["members"][0]["fnv64"] = document["members"][0]["fnv64"].upper()
        self.assertTrue(self.evaluate({validator.INDEX: json.dumps(document).encode(),
                                       "world_info.json": b"payload"})["passed"])

    def test_ledgers_are_complete_objects_with_known_schema(self):
        good = b'{"schema":"luminumbra.journal.v6"}\n'
        invalid = (b"", good[:-1], good + b'{"record":', good + b'garbage\n',
                   b'{"schema":"unknown"}\n', good + b'[]\n', good + b'{"record":"unknown"}\n')
        for name in ("journal/txn.json", "journal/undo/cleanup.txn.json", "journal.receipts.test"):
            self.assertTrue(self.evaluate({name: good})["passed"])
            for data in invalid:
                with self.subTest(name=name, data=data):
                    self.assert_red(self.evaluate({name: data}), "ledger_integrity")

    def test_payload_before_index_in_restoration_is_red(self):
        image = {validator.INDEX: index_bytes(), "world_info.json": b"payload"}
        events = flat_events(image[validator.INDEX], b"payload", payload_first=True)
        result = self.evaluate(image, events=events, phases=[{"kind": "restore", "start": 0, "end": len(events)}])
        self.assert_red(result, "restoration_order")

    def test_restoration_index_first_is_quiet_and_forward_index_first_is_red(self):
        image = {validator.INDEX: index_bytes(), "world_info.json": b"payload"}
        events = flat_events(image[validator.INDEX], b"payload")
        self.assertTrue(self.evaluate(image, events=events,
                                      phases=[{"kind": "restore", "start": 0, "end": len(events)}])["passed"])
        self.assert_red(self.evaluate(image, events=events,
                                      phases=[{"kind": "commit", "start": 0, "end": len(events)}]), "restoration_order")

    def test_matching_retry_without_reflush_is_red(self):
        image = {validator.INDEX: index_bytes(), "world_info.json": b"payload"}
        events = flat_events(image[validator.INDEX], b"stale!!")
        result = self.evaluate(image, events=events)
        self.assert_red(result, "durable_at_completion")

    def test_matching_index_requires_fresh_parent_sync_before_payload(self):
        initial = flat_events(index_bytes(), b"old")
        sync = dict(initial[3], seq=7)
        payload = file_event(8, b"payload")
        for label, retry in (("missing", [dict(payload, seq=7)]),
                             ("wrong-parent", [dict(sync, ino=42), payload]),
                             ("late", [dict(payload, seq=7), dict(sync, seq=8)]),
                             ("ordered", [sync, payload])):
            with self.subTest(label=label):
                events = initial + retry
                phases = [{"kind": "restore", "start": len(initial), "end": len(events)}]
                if label == "ordered":
                    self.assertEqual(validator.ordering_check(events, phases), 1)
                else:
                    with self.assertRaisesRegex(ValueError, "index parent"):
                        validator.ordering_check(events, phases)

    def test_absent_index_must_be_durable_before_removing_created_payload(self):
        initial = [root(), file_event(2, b"new"), directory_event(3, [("world_info.json", 2)])]
        for ordered in (False, True):
            events = initial + ([dict(initial[-1], seq=4)] if ordered else [])
            events.append(directory_event(len(events) + 1, []))
            phases = [{"kind": "restore", "start": len(initial), "end": len(events)}]
            if ordered:
                self.assertEqual(validator.ordering_check(events, phases), 1)
            else:
                with self.assertRaisesRegex(ValueError, "index parent"):
                    validator.ordering_check(events, phases)

    def test_shared_parent_barrier_only_covers_an_unlink_from_a_previous_attempt(self):
        events = flat_events(index_bytes(), b"payload")
        region = events[3]
        entries = [*region["entries"], {"name": "plant-entities.json", "ino": 6, "type": "file"}]
        events.extend([file_event(7, b"new", 6), dict(region, seq=8, entries=entries), dict(region, seq=9)])
        live = {validator.INDEX, "world_info.json"}
        phase = {"kind": "restore", "start": 8, "end": 9, "live_paths": live}
        self.assertEqual(validator.ordering_check(events, [phase]), 1)
        live.add("chunks/region/plant-entities.json")
        with self.assertRaisesRegex(ValueError, "index parent"):
            validator.ordering_check(events, [phase])

    def test_empty_journal_directory_must_be_durably_retired(self):
        listing = directory_event(2, [])
        listing["entries"].append({"name": "journal", "ino": 22, "type": "dir"})
        events = [root(), listing]
        self.assert_red(self.evaluate({}, expected=validator.receipt({}), events=events),
                        "durable_at_completion")
        events.append(directory_event(3, []))
        self.assertTrue(self.evaluate({}, expected=validator.receipt({}), events=events)["passed"])

    def test_unchanged_side_is_counted_not_applicable(self):
        image = {validator.INDEX: index_bytes(), "world_info.json": b"payload"}
        events = flat_events(image[validator.INDEX], b"payload")
        result = self.evaluate(image, events=events,
                               phases=[{"kind": "restore", "start": len(events), "end": len(events)}])
        self.assertTrue(result["passed"], result)
        check = next(item for item in result["checks"] if item["name"] == "restoration_order")
        self.assertEqual(check["status"], "not_applicable")
        self.assertEqual(check["count"], 1)

    def test_outcome_and_retained_evidence(self):
        self.assert_red(self.evaluate({"leftover.stage": b"bytes"}, expected=validator.receipt({})), "outcome")
        self.assert_red(self.evaluate({}, interrupted={}, require_retained=True), "outcome")
        self.assert_red(self.evaluate({}, interrupted={"journal/txn.json": b""}), "ledger_integrity")
        with tempfile.TemporaryDirectory() as temporary:
            (Path(temporary) / "journal").mkdir()
            self.assert_red(validator.validate(temporary, validator.receipt({})), "outcome")

    def test_real_shim_pipeline_pair(self):
        for buggy in (False, True):
            with self.subTest(buggy=buggy), tempfile.TemporaryDirectory() as temporary:
                base = Path(temporary)
                library, reason = runner.build_shim(base, HANG_GUARD_SECONDS)
                if library is None:
                    self.assertTrue("Linux" in reason or "missing cc" in reason)
                    self.assertTrue(self.evaluate({})["passed"])
                    continue
                command, error, _ = runner.worker_command(fake_command(*(["--buggy"] if buggy else [])))
                self.assertFalse(error)
                result, _ = runner.run_cell(
                    base / "cell", runner.DEFINITIONS["cleanup_committed_journal"],
                    "process_termination", command, library, "process", [], HANG_GUARD_SECONDS)
                self.assertEqual(result["passed"], not buggy, result)
                if buggy:
                    self.assert_red(result, "durable_at_completion")


if __name__ == "__main__":
    unittest.main()
