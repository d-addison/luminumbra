"""Evidence must fail closed even when the process itself returned success."""

import json
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import gns_matrix as gns
import guest_restore
import preview_acceptance as preview
from multiplayer_evidence import digest, match_worlds, read_json, write_json


class EvidenceTest(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)

    def test_hash_checks_cover_every_guest_tick(self):
        host = {"hashes": [[10, "42"], [20, "45"]]}
        self.assertEqual(match_worlds(host, host, 2), 2)
        for invalid in ([], [[10, "42"]], [[10, "42"], [20, "46"]],
                        [[10, "42"], [10, "42"]], [[10, "42"], [30, "45"]]):
            with self.subTest(invalid=invalid), self.assertRaises(ValueError):
                match_worlds(host, {"hashes": invalid}, 2)

    def test_rejects_duplicate_fields_and_stale_outputs(self):
        path = self.root / "record.json"
        path.write_text('{"run": 1, "run": 2}', encoding="utf-8")
        with self.assertRaises(ValueError):
            read_json(path)
        with self.assertRaises(FileExistsError):
            write_json(path, {})

    def test_restore_counts_nested_frames_once(self):
        parsed = guest_restore.perfscript.parse([
            "app 1/2 1.000: 5000000",
            "  a nlohmann::parse() (app)",
            "  b Luminumbra::world::RuntimeCheckpoint::Restore() (app)",
            "  c Luminumbra::Server::ServerWorldRunner::RestoreSession() (app)",
            "app 1/2 2.000: 9000000",
            "  d nlohmann::parse() (app)",
        ])
        result = guest_restore.costs(parsed)
        self.assertEqual(result["restore_ms"], 5)
        self.assertEqual(result["json_in_restore_ms"], 5)
        self.assertEqual(result["guest_ms"], 14)
        parsed.samples.pop(0)
        with self.assertRaises(ValueError):
            guest_restore.costs(parsed)

    def test_aborted_pair_cannot_publish(self):
        before = self.root / "before"
        after = self.root / "after"
        before.write_bytes(b"a")
        after.write_bytes(b"b")
        out = self.root / "profiles"
        with mock.patch.object(guest_restore.subprocess, "run") as record, \
                mock.patch.object(guest_restore, "measure", side_effect=[{}, FileNotFoundError()]):
            with self.assertRaises(FileNotFoundError):
                guest_restore.run(before, after, out, guest_restore.compare.MIN_PAIRS)
        self.assertEqual(record.call_count, 2)
        self.assertIn("session-host-join", record.call_args.args[0])
        self.assertFalse((out / "comparison.json").exists())

    def test_profile_has_to_match_workload_samples_and_verified_world(self):
        workload = guest_restore.scenarios.expand(
            guest_restore.scenarios.load(), guest_restore.SCENARIO, {}, {"port": "12345"})
        ticks = int(workload["params"]["guest_ticks"])
        rows = [[tick, "12"] for tick in range(10, ticks + 1, 10)]
        host = dict(role="host", ticks=ticks, most_avatars=2, avatars=1, waiting_players=0,
                    checkpoints=[dict(tick=1, captured_bytes=30, transfer_bytes=0, error="")],
                    hashes=rows)
        guest = dict(role="join", epochs=[1], restores=1, finished=True, completed_tick=ticks,
                     hashes=rows)
        clean = dict(returncode=0, timed_out=False, reasons=[])
        sampled = dict(samples=1, lost_samples=0, sampled_cpu_ms=2.0)
        peers = [dict(**clean, name="host", artifact=host),
                 dict(**clean, name="guest", artifact=guest, profile=sampled)]
        sampler = dict(event="cpu-clock:u", frequency_hz=workload["frequency_hz"])
        stamp = dict(binary={"sha256": "binary"}, machine={}, load={}, scenario=workload,
                     profiler=sampler)
        document = dict(schema=guest_restore.DOCUMENT_SCHEMA, kind="profile", status="evaluated",
                        reasons=[], stamp=stamp, processes=peers)
        (self.root / "guest.script.txt").write_text(
            "app 1/2 1.000: 2000000\n  a Luminumbra::world::RuntimeCheckpoint::Restore() (app)\n",
            encoding="utf-8")
        path = self.root / "profile.json"
        write_json(path, document)
        result = guest_restore.measure(self.root, "binary")
        self.assertEqual(result["restore_ms"], 2)
        self.assertIsNone(result["checkpoint"]["transfer_bytes"])
        with self.assertRaises(ValueError):
            guest_restore.measure(self.root, "wrong")
        for data, key, wrong in ((guest, "restores", 2), (guest, "hashes", rows[:-1]),
                                 (sampled, "samples", 2), (host, "avatars", 2),
                                 (workload, "params", {})):
            previous = data[key]
            data[key] = wrong
            path.write_text(json.dumps(document), encoding="utf-8")
            with self.subTest(key=key), self.assertRaises(ValueError):
                guest_restore.measure(self.root, "binary")
            data[key] = previous


class MatrixTest(unittest.TestCase):
    def test_case_coverage_and_ci_deadline(self):
        table = read_json(gns.TABLE)
        smoke = gns.cases(table, "ci")
        full = gns.cases(table, "full")
        self.assertLess(len(smoke), len(full))
        self.assertLess(sum(row["seconds"] for row in smoke), 450)
        self.assertEqual({r["model"] for r in smoke}, {"lockstep", "session"})
        self.assertEqual({r["probe"] for r in full if "probe" in r}, set(gns.PROBES))
        self.assertTrue(any(r.get("pause_ms") and r["guests"] > 1 for r in full))
        self.assertTrue(any(r.get("probe") == "overflow" and r["bots"] + r["guests"] == 8
                            for r in full))
        for model in ("lockstep", "session"):
            rows = [r for r in full if r["model"] == model]
            self.assertTrue(any(r.get("drops", 0) >= 2 for r in rows))
            self.assertEqual(set().union(*(r["faults"] for r in rows)), gns.FAULTS)

    def test_refuses_unknown_settings_and_missing_invariants(self):
        table = read_json(gns.TABLE)
        wire = table["cases"][0]
        for change in ({"guests": False}, {"seconds": 0}, {"faults": {"drop": 10}},
                       {"expect": ["same_hash"]}, {"model": "unknown"}):
            with self.subTest(change=change), self.assertRaises(ValueError):
                gns.cases({**table, "cases": [{**wire, **change}]}, "full")
        with self.assertRaises(ValueError):
            gns.cases({**table, "cases": []}, "ci")

    def test_datagram_schedule_and_queue_limit(self):
        stream = mock.Mock()
        stream.sendto.return_value = 1
        guest, host = (gns.LOOPBACK, 1), (gns.LOOPBACK, 2)
        faults = dict(loss_every=4, reorder_every=2, duplicate_every=3, delay_ms=1, jitter_ms=3)
        relay = gns.Relay(stream, host, faults)
        for index, data in enumerate((b"a", b"b", b"c", b"d")):
            relay.accept(data, guest, index / 100)
        relay.flush(0)
        stream.sendto.assert_not_called()
        relay.flush(1)
        self.assertEqual(stream.sendto.call_args_list,
                         [mock.call(data, host) for data in (b"a", b"c", b"c", b"b")])
        self.assertEqual(relay.queued, 0)
        for key in faults:
            self.assertGreater(relay.stats[key], 0, key)
        relay.accept(b"e", host, 2)
        relay.flush(3)
        stream.sendto.assert_called_with(b"e", guest)
        with mock.patch.object(gns, "MAX_PENDING", 1), self.assertRaises(ValueError):
            for _ in range(2):
                relay.accept(b"f", guest, 4)

    def test_clean_exit_alone_does_not_prove_capacity_or_recovery(self):
        row = {"model": "session", "probe": "overflow", "faults": {"loss_every": 2}}
        hashes = [[tick, "42"] for tick in (10, 20, 30, 40)]
        host = dict(items=7, history_bytes=20, history_limit=40, guests=1, bots=1,
                    history_ticks=40, joining=1, connections=1, ignored_inputs=0,
                    transfer_bytes=1024, hashes=hashes, full=True, malformed=False)
        guest = dict(items=7, epochs=[1], restores=1, active_ticks=40, player=66,
                     pause_ms=0, peak_ticks_per_poll=2, hashes=hashes)
        stats = dict(to_host=2, to_guest=2, sent_bytes=3, peak_packets=1,
                     peak_bytes=1, loss_every=1)
        probe = {"refusal": "full"}
        gns.verify(row, host, [guest], probe, [stats, stats])
        for change in ({"history_bytes": 41}, {"items": 8}, {"full": False}):
            with self.assertRaises(ValueError):
                gns.verify(row, {**host, **change}, [guest], probe, [stats, stats])
        with self.assertRaises(ValueError):
            gns.verify(row, host, [guest], {"refusal": "busy"}, [stats, stats])
        with self.assertRaises(ValueError):
            gns.verify(row, host, [guest], probe, [{**stats, "loss_every": 0}] * 2)


class PreviewTest(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.files = preview.template()
        self.document = self.files["preview.json"]
        package = self.root / "release.bin"
        package.write_bytes(b"private preview fixture")
        build = dict(release="preview", engine_revision="1" * 40, game_revision="2" * 40,
                     package_sha256=digest(package))
        self.document.update(**build, package=package.name, platform="Linux", transport="GNS",
                             slices={"composed": list(preview.FLOWS)},
                             unsupported_configurations=["WAN"], failed_scenarios={})
        target = "127.0.0.1:22345"
        for flow, entry in self.document["evidence"].items():
            proof = self.root / f"{flow}.log"
            proof.write_text(f"observed {flow}", encoding="utf-8")
            entry.update(artifact=proof.name, outcome="pass", observation=f"completed {flow}")
            if flow in preview.ROLES:
                self.document["launch"][flow] = f"preview --{flow}"
                self.files[f"{flow}.json"].update(**build, endpoint=target, log_sha256=digest(proof))
        self.document["evidence"]["recent"].update(servers=[target], selected=target,
                                                  reopened=True, connected=True)
        self.files["host.json"].update(hashes=[[10, "12"], [20, "34"]])
        self.files["join.json"].update(player=2, epoch=1, hashes=[[10, "12"]])
        self.files["rejoin.json"].update(player=2, epoch=2, hashes=[[20, "34"]])

    def collect(self):
        for name, data in self.files.items():
            (self.root / name).write_text(json.dumps(data), encoding="utf-8")
        return preview.collect(self.root)

    def test_acceptance_links_processes_and_retains_negative_results(self):
        record = self.collect()
        self.assertTrue(record["accepted"])
        self.assertEqual(record["sha256"]["join.log"], self.files["join.json"]["log_sha256"])
        self.document["evidence"]["recent"]["outcome"] = "fail"
        with self.assertRaises(ValueError):
            self.collect()
        self.document["failed_scenarios"] = {"recent": "could not reconnect from browser"}
        self.document["evidence"]["recent"]["connected"] = False
        self.assertFalse(self.collect()["accepted"])

    def test_missing_scenario_or_launch_cannot_pass(self):
        for key in ("evidence", "launch", "slices"):
            group = self.document[key]
            for name in list(group):
                entry = group.pop(name)
                with self.subTest(name=name), self.assertRaises(ValueError):
                    self.collect()
                group[name] = entry
        self.document["unsupported_configurations"] = None
        with self.assertRaises(ValueError):
            self.collect()

    def test_stale_or_missing_evidence_cannot_pass(self):
        for path in ("release.bin", "host.log", "join.log", "rejoin.log", "recent.log"):
            artifact = self.root / path
            contents = artifact.read_bytes()
            artifact.write_bytes(b"" if path == "recent.log" else b"another capture")
            with self.subTest(path=path), self.assertRaises(ValueError):
                self.collect()
            artifact.write_bytes(contents)
        self.document["evidence"]["lan"]["artifact"] = "../outside"
        with self.assertRaises(ValueError):
            self.collect()

    def test_mismatch_or_unproven_rejoin_cannot_pass(self):
        peer = self.files["rejoin.json"]
        for key, invalid in (("game_revision", "3" * 40), ("engine_revision", "abc"),
                             ("player", 3), ("epoch", 1), ("hashes", [[20, "99"]]),
                             ("hashes", [[10, "12"]]), ("hashes", [])):
            previous = peer[key]
            peer[key] = invalid
            with self.subTest(key=key), self.assertRaises(ValueError):
                self.collect()
            peer[key] = previous
        recent = self.document["evidence"]["recent"]
        for key, invalid in (("servers", []), ("reopened", False), ("selected", ""),
                             ("connected", False), ("servers", ["127.0.0.1:99999"])):
            previous = recent[key]
            recent[key] = invalid
            with self.subTest(key=key), self.assertRaises(ValueError):
                self.collect()
            recent[key] = previous


if __name__ == "__main__":
    unittest.main()
