"""Evidence must fail closed even when the process itself returned success."""

import copy
import json
import os
import subprocess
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
                    checkpoints=[dict(tick=1, chunks=1, captured_bytes=30, transfer_bytes=12, error="")],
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
        self.assertEqual(result["checkpoint"]["transfer_bytes"], 12)
        with self.assertRaises(ValueError):
            guest_restore.measure(self.root, "wrong")
        # A checkpoint the host reported before its encoder finished, or one that failed, is no proof.
        good = host["checkpoints"][0]
        for broken in (dict(transfer_bytes=0), dict(chunks=0), dict(captured_bytes=0),
                       dict(transfer_bytes=None), dict(chunks=1.0), dict(tick="1"),
                       dict(error="encode failed"), dict(transfer_bytes=(128 << 20) + 1)):
            host["checkpoints"] = [dict(good, **broken)]
            path.write_text(json.dumps(document), encoding="utf-8")
            with self.subTest(checkpoint=broken), self.assertRaises(ValueError):
                guest_restore.measure(self.root, "binary")
        for key in ("chunks", "transfer_bytes", "error"):
            host["checkpoints"] = [{k: v for k, v in good.items() if k != key}]
            path.write_text(json.dumps(document), encoding="utf-8")
            with self.subTest(missing=key), self.assertRaises(ValueError):
                guest_restore.measure(self.root, "binary")
        host["checkpoints"] = [good]
        for data, key, wrong in ((guest, "restores", 2), (guest, "hashes", rows[:-1]),
                                 (sampled, "samples", 2), (host, "avatars", 2),
                                 (workload, "params", {})):
            previous = data[key]
            data[key] = wrong
            path.write_text(json.dumps(document), encoding="utf-8")
            with self.subTest(key=key), self.assertRaises(ValueError):
                guest_restore.measure(self.root, "binary")
            data[key] = previous

    def runs(self, **changes):
        def item(restore_ms, **sizes):
            return dict(restore_ms=restore_ms, machine={}, binary=dict(compiler="gcc", build_type="Release"),
                        checkpoint=dict(chunks=20, captured_bytes=1_000_000, transfer_bytes=400_000) | sizes)
        # Eight paired runs with the restore clearly faster after, then a table of sizes that moved.
        before = [item(100 + n) for n in range(8)]
        after = [item(60 + n, **changes) for n in range(8)]
        return dict(before=before, after=after)

    def test_faster_restore_of_less_state_is_not_a_reduction(self):
        same = guest_restore.compare_runs(self.runs(), 8)
        self.assertTrue(same["workload"]["comparable"])
        self.assertTrue(same["clearly_reduced"])
        for field, value in (("chunks", 10), ("captured_bytes", 500_000), ("transfer_bytes", 200_000),
                             ("transfer_bytes", 440_000)):
            report = guest_restore.compare_runs(self.runs(**{field: value}), 8)
            with self.subTest(field=field, value=value):
                self.assertFalse(report["clearly_reduced"])
                self.assertFalse(report["workload"]["comparable"])
                self.assertTrue(any(field in reason for reason in report["workload"]["reasons"]))
        # Noise below the tolerance does not hide a real reduction.
        self.assertTrue(guest_restore.compare_runs(self.runs(transfer_bytes=402_000), 8)["clearly_reduced"])

    def test_unpaired_or_slower_runs_are_not_a_reduction(self):
        incomplete = self.runs()
        incomplete["after"].pop()
        with self.assertRaises(ValueError):
            guest_restore.compare_runs(incomplete, 8)
        slower = self.runs()
        slower["before"], slower["after"] = slower["after"], slower["before"]
        self.assertFalse(guest_restore.compare_runs(slower, 8)["clearly_reduced"])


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

    @staticmethod
    def session(drops=0, pause_ms=0):
        """Reports of a session case whose guest joined, walked and recovered in each epoch."""
        row = {"model": "session", "probe": "overflow", "faults": {"loss_every": 2}}
        if drops:
            row["drops"] = drops
        epochs = drops + 1
        ticks = [10 * n for n in range(1, 4 * epochs + 1)]
        hashes = [[tick, str(40 + tick)] for tick in ticks]
        # The host computed tick n at n/30 s. The guest saw it 50 ms later.
        host_ns = [[tick, tick * 33_000_000] for tick in ticks]
        intervals = [[[tick, value, tick * 33_000_000 + 50_000_000]
                      for tick, value in hashes[4 * number:4 * number + 4]]
                     for number in range(epochs)]
        if pause_ms:
            # The first hash came after the pause, the rest after the guest had caught up.
            intervals[0][0][2] += pause_ms * 1_000_000
        host = dict(items=7, history_bytes=20, history_limit=40, guests=1, bots=1,
                    history_ticks=40, joining=1, connections=1, ignored_inputs=2,
                    other_epoch_inputs=drops,
                    transfer_bytes=1024, hashes=hashes, hash_ns=host_ns, full=True,
                    malformed=False, players=[dict(id=9, sequence=40, travel_mm=800.0)],
                    bot_travel_mm=[500.0], departure=dict(carried=0, left=7))
        guest = dict(items=7, epochs=list(range(1, epochs + 1)), restores=1, active_ticks=40,
                     player=66, pause_ms=pause_ms, peak_ticks_per_poll=2, hashes=hashes,
                     hash_epochs=intervals, body_id=9, stale_sent=2, other_epoch_sent=drops,
                     stall_ms=30_000)
        if pause_ms:
            guest["peak_ticks_per_poll"] = 8
            row["pause_ms"] = pause_ms
        stats = dict(to_host=2, to_guest=2, sent_bytes=3, peak_packets=1,
                     peak_bytes=1, loss_every=1)
        return row, host, guest, {"refusal": "full"}, [stats] * (1 + drops + 1)

    def refused(self, row, host, guest, probe, relays, label):
        with self.subTest(report=label), self.assertRaises((ValueError, KeyError, TypeError)):
            gns.verify(row, host, [guest], probe, relays)

    def test_clean_exit_alone_does_not_prove_capacity_or_recovery(self):
        row, host, guest, probe, relays = self.session()
        gns.verify(row, host, [guest], probe, relays)
        for change in ({"history_bytes": 41}, {"items": 8}, {"full": False}):
            with self.assertRaises(ValueError):
                gns.verify(row, {**host, **change}, [guest], probe, relays)
        with self.assertRaises(ValueError):
            gns.verify(row, host, [guest], {"refusal": "busy"}, relays)
        with self.assertRaises(ValueError):
            gns.verify(row, host, [guest], probe, [{**relays[0], "loss_every": 0}] * 2)

    def test_session_reports_of_a_broken_run_are_refused(self):
        def broken(change, **options):
            row, host, guest, probe, relays = self.session(**options)
            change(row, host, guest)
            return row, host, guest, probe, relays

        def host_set(**fields):
            return lambda row, host, guest: host.update(fields)

        def guest_set(**fields):
            return lambda row, host, guest: guest.update(fields)

        def late(row, host, guest):
            guest["hash_epochs"][0][-1][2] += 2_000_000_000

        def early(row, host, guest):
            guest["hash_epochs"][0][-1][2] -= 400_000_000

        def drop(owner, key):
            return lambda row, host, guest: {"host": host, "guest": guest}[owner].pop(key)

        def blank(row, host, guest):
            guest["hash_epochs"][0][1][1] = ""

        def reused(row, host, guest):
            second = guest["hash_epochs"][1]
            guest["hash_epochs"][1] = [list(entry) for entry in guest["hash_epochs"][0]]
            second.clear()

        tables = {
            # Peers whose state parted.
            "diverged hash in an interval": lambda r, h, g: g["hash_epochs"][0][2].__setitem__(1, "7"),
            "blank hash in an interval": blank,
            "hash the host never computed": lambda r, h, g: g["hash_epochs"][0][2].__setitem__(0, 35),
            "diverged cadence hashes": lambda r, h, g: g["hashes"][-1].__setitem__(1, "1"),
            # Less work than reported.
            "no commands applied": lambda r, h, g: h["players"][0].update(sequence=0),
            "too few commands": lambda r, h, g: h["players"][0].update(sequence=3),
            "guest stood still": lambda r, h, g: h["players"][0].update(travel_mm=0.0),
            "guest unknown to the host": lambda r, h, g: g.update(body_id=1),
            "no players published": host_set(players=[]),
            "bot stood still": host_set(bot_travel_mm=[0.0]),
            "bots missing": host_set(bot_travel_mm=[]),
            # Ignored input.
            "stale input not counted": host_set(ignored_inputs=1),
            "no stale input sent": guest_set(stale_sent=0),
            "earlier-epoch input accepted or lost": host_set(other_epoch_inputs=1),
            "earlier-epoch input not sent": guest_set(other_epoch_sent=1),
            "no earlier-epoch count": drop("host", "other_epoch_inputs"),
            "negative counter": host_set(ignored_inputs=-1),
            # No recovery.
            "no interval hashes": guest_set(hash_epochs=[]),
            "interval too short": lambda r, h, g: g["hash_epochs"][0].pop(),
            "guest behind the host": late,
            "hash before the host computed it": early,
            "restored again": guest_set(restores=2),
            "never restored": guest_set(restores=0),
            "gave up in 1.8 s": guest_set(stall_ms=1800),
            # A pack nobody can reach.
            "pack still assigned to the departed guest": host_set(departure=dict(carried=7, left=0)),
            "pack lost": host_set(departure=dict(carried=0, left=0)),
            "pack split": host_set(departure=dict(carried=1, left=6)),
            "no departure": drop("host", "departure"),
            # Missing fields.
            "no stale count": drop("guest", "stale_sent"),
            "no body id": drop("guest", "body_id"),
            "no intervals": drop("guest", "hash_epochs"),
            "no host times": drop("host", "hash_ns"),
        }
        for label, change in tables.items():
            self.refused(*broken(change), label)
        # The same checks against a guest that came back twice.
        row, host, guest, probe, relays = self.session(drops=1)
        gns.verify(row, host, [guest], probe, relays)
        self.refused(*broken(reused, drops=1), "second interval reuses the first")
        self.refused(*broken(guest_set(epochs=[1]), drops=1), "one epoch for two links")
        # A guest that really fell behind and recovered is fine, one that never fell is not.
        row, host, guest, probe, relays = self.session(pause_ms=1200)
        gns.verify(row, host, [guest], probe, relays)
        guest["hash_epochs"][0][0][2] -= 1_200_000_000
        self.refused(row, host, guest, probe, relays, "the pause left no backlog")

    @staticmethod
    def lockstep(probe=None):
        row = {"model": "lockstep", "faults": {}}
        stats = dict(to_host=2, to_guest=2, sent_bytes=3, peak_packets=1, peak_bytes=1)
        if probe:
            row["probe"] = probe
            peer = dict(desync=True, section="entities", tick=60, agreed=62)
            return row, dict(peer), dict(peer), [stats]
        points = [[tick, f"{tick:016x}", "t", "w", "5" * 16] for tick in (0, 30, 60, 90, 120)]
        peer = dict(ticks=120, confirmed=120, epochs=1, retained_bytes=10, retained_limit=100,
                    world_hash="5" * 16, items=7, travel_mm=[300.0, 450.0],
                    checkpoints=points)
        return row, copy.deepcopy(peer), copy.deepcopy(peer), [stats]

    def test_lockstep_reports_of_diverged_or_idle_peers_are_refused(self):
        def verify(row, host, guest, relays):
            gns.verify(row, host, [guest], {}, relays)

        row, host, guest, relays = self.lockstep()
        verify(row, host, guest, relays)
        broken = {
            "avatar state differs at one checkpoint": lambda h, g: g["checkpoints"][2].__setitem__(1, "f" * 16),
            "composite hides it": lambda h, g: g["checkpoints"][2].__setitem__(1, "e" * 16),
            "blank entity hash": lambda h, g: [c.__setitem__(1, "") for c in g["checkpoints"]],
            "entities never changed": lambda h, g: [c.__setitem__(1, "a" * 16)
                                                    for p in (h, g) for c in p["checkpoints"]],
            # The boot capture and then two places that come back, as a walk that repeats would.
            "avatars come back to the same places": lambda h, g: [
                p["checkpoints"][i].__setitem__(1, f"{i % 2 + 1:016x}")
                for p in (h, g) for i in range(1, 5)],
            "no checkpoints": lambda h, g: g.update(checkpoints=[]),
            "last checkpoint missing": lambda h, g: g["checkpoints"].pop(),
            "avatar did not move": lambda h, g: [p.update(travel_mm=[0.0, 450.0]) for p in (h, g)],
            "avatars went different ways": lambda h, g: g.update(travel_mm=[300.0, 451.0]),
            "no travel published": lambda h, g: g.pop("travel_mm"),
            "different composite": lambda h, g: g.update(world_hash="6" * 16),
            "unfinished": lambda h, g: g.update(confirmed=90),
        }
        for label, change in broken.items():
            row, host, guest, relays = self.lockstep()
            change(host, guest)
            with self.subTest(report=label), self.assertRaises((ValueError, KeyError, TypeError)):
                verify(row, host, guest, relays)

    def test_a_drifted_lockstep_peer_has_to_be_noticed_by_both(self):
        row, host, guest, relays = self.lockstep("diverge")
        gns.verify(row, host, [guest], {}, relays)
        broken = {
            "peer carried on": lambda h, g: g.pop("desync"),
            "no desync": lambda h, g: g.update(desync=False),
            "wrong section": lambda h, g: g.update(section="world_hash"),
            "terrain section": lambda h, g: h.update(section="terrain"),
            "noticed before the drift": lambda h, g: [p.update(tick=30) for p in (h, g)],
            "noticed a cadence late": lambda h, g: [p.update(tick=90) for p in (h, g)],
            "peers disagree": lambda h, g: g.update(tick=75),
        }
        for label, change in broken.items():
            row, host, guest, relays = self.lockstep("diverge")
            change(host, guest)
            with self.subTest(report=label), self.assertRaises((ValueError, KeyError, TypeError)):
                gns.verify(row, host, [guest], {}, relays)

    def test_only_an_uninterrupted_lockstep_case_can_drift(self):
        table = read_json(gns.TABLE)
        drift = next(r for r in table["cases"] if r.get("probe") == "diverge")
        self.assertEqual(drift["model"], "lockstep")
        wire = table["cases"][0]
        for change in ({"drops": 1}, {"guests": 2}, {"probe": "overflow", "expect": ["x"]}):
            with self.subTest(change=change), self.assertRaises(ValueError):
                gns.cases({**table, "cases": [{**drift, **change}]}, "full")
        with self.assertRaises(ValueError):
            gns.cases({**table, "cases": [{**wire, "probe": "diverge",
                                           "expect": ["bounded_queues", "divergence_detected"]}]},
                      "full")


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
            entry.update(artifact=proof.name, artifact_sha256=digest(proof), outcome="pass",
                         observation=f"completed {flow}")
            if flow in preview.ROLES:
                self.document["launch"][flow] = f"preview --{flow}"
                self.files[f"{flow}.json"].update(**build, endpoint=target, log_sha256=digest(proof))
        self.document["evidence"]["recent"].update(servers=[target], selected=target,
                                                  reopened=True, connected=True)
        self.files["host.json"].update(hashes=[[10, "12"], [20, "34"]])
        self.files["join.json"].update(player=2, epoch=1, hashes=[[10, "12"]])
        self.files["rejoin.json"].update(player=2, epoch=2, hashes=[[20, "34"]])

    def write(self):
        for name, data in self.files.items():
            (self.root / name).write_text(json.dumps(data), encoding="utf-8")

    def collect(self, repositories=None):
        self.write()
        return preview.collect(self.root, repositories)

    def test_sealing_writes_the_digests_of_the_real_files(self):
        entries = self.document["evidence"]
        # Digests that nobody computed: a typed value, a blank one and the one of another file.
        entries["host"]["artifact_sha256"] = "0" * 64
        entries["lan"]["artifact_sha256"] = ""
        entries["public"]["artifact_sha256"] = digest(self.root / "lan.log")
        self.document["package_sha256"] = "f" * 40 + "0" * 24
        self.write()
        with self.assertRaises(ValueError):
            preview.collect(self.root)
        preview.seal(self.root)
        record = preview.collect(self.root)
        self.assertTrue(record["accepted"])
        self.assertEqual(record["preview"]["evidence"]["lan"]["artifact_sha256"],
                         digest(self.root / "lan.log"))
        self.assertEqual(record["processes"]["join"]["log_sha256"], digest(self.root / "join.log"))
        self.assertEqual(record["preview"]["package_sha256"], digest(self.root / "release.bin"))
        self.assertFalse(record["binding"]["revisions_are_commits"])
        self.assertIn("each observation is true", record["stated_by_a_person"])

    def test_sealing_refuses_a_missing_or_empty_file(self):
        for label, damage in (("missing", lambda path: path.unlink()),
                              ("empty", lambda path: path.write_bytes(b""))):
            with self.subTest(file=label):
                self.write()
                damage(self.root / "lan.log")
                with self.assertRaises((ValueError, OSError)):
                    preview.seal(self.root)
                (self.root / "lan.log").write_text("observed lan", encoding="utf-8")

    def repositories(self):
        """Two repositories with one commit each, made at the same time; their revisions."""
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        made = {}
        for name in ("engine", "game"):
            path = Path(directory.name) / name
            path.mkdir()
            env = {**os.environ, "GIT_AUTHOR_NAME": "t", "GIT_AUTHOR_EMAIL": "t@example.invalid",
                   "GIT_COMMITTER_NAME": "t", "GIT_COMMITTER_EMAIL": "t@example.invalid",
                   "GIT_AUTHOR_DATE": "2026-01-01T00:00:00+0000",
                   "GIT_COMMITTER_DATE": "2026-01-01T00:00:00+0000"}
            for command in (["init", "-q"], ["commit", "-q", "--allow-empty", "-m", "x"]):
                subprocess.run(["git", "-C", str(path), *command], env=env, check=True,
                               capture_output=True)
            revision = subprocess.run(["git", "-C", str(path), "rev-parse", "HEAD"], env=env,
                                      check=True, capture_output=True, text=True).stdout.strip()
            made[name] = (path, revision)
        for name, key in (("engine", "engine_revision"), ("game", "game_revision")):
            for record in (self.document, *(self.files[f"{role}.json"] for role in preview.ROLES)):
                record[key] = made[name][1]
        return {name: path for name, (path, _) in made.items()}

    def test_files_older_than_the_commits_cannot_show_them(self):
        repositories = self.repositories()
        commit_time = 1767225600
        names = [self.document["package"],
                 *(entry["artifact"] for entry in self.document["evidence"].values())]
        for name in names:
            os.utime(self.root / name, (commit_time + 10, commit_time + 10))
        record = self.collect(repositories)
        self.assertTrue(record["binding"]["revisions_are_commits"])
        self.assertTrue(record["binding"]["files_not_older_than_commits"])
        for name in (names[0], names[1], names[-1]):
            with self.subTest(older=name):
                os.utime(self.root / name, (commit_time - 10, commit_time - 10))
                with self.assertRaises(ValueError):
                    self.collect(repositories)
                os.utime(self.root / name, (commit_time + 10, commit_time + 10))
        with self.subTest(revision="not in the repository"):
            self.document["engine_revision"] = "3" * 40
            for role in preview.ROLES:
                self.files[f"{role}.json"]["engine_revision"] = "3" * 40
            with self.assertRaises(ValueError):
                self.collect(repositories)
        with self.subTest(repositories="only one"):
            with self.assertRaises(ValueError):
                self.collect({"engine": repositories["engine"]})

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

    def test_every_flow_needs_its_own_unchanged_nonblank_capture(self):
        self.assertTrue(self.collect()["accepted"])
        for flow, entry in self.document["evidence"].items():
            proof = self.root / entry["artifact"]
            original = proof.read_bytes()
            recorded = entry["artifact_sha256"]
            other = next(e for f, e in self.document["evidence"].items() if f != flow)
            tampered = {
                "replaced after recording": lambda: proof.write_bytes(b"unrelated capture"),
                "emptied": lambda: proof.write_bytes(b""),
                "no recorded digest": lambda: entry.pop("artifact_sha256"),
                "malformed digest": lambda: entry.update(artifact_sha256="abc"),
                "digest of another file": lambda: entry.update(
                    artifact_sha256=digest(self.root / other["artifact"])),
                "shared with another flow": lambda: entry.update(
                    artifact=other["artifact"], artifact_sha256=other["artifact_sha256"]),
                "blank content": lambda: (proof.write_bytes(b" \n\t"), entry.update(
                    artifact_sha256=digest(proof))),
                "the release package": lambda: entry.update(
                    artifact="release.bin", artifact_sha256=digest(self.root / "release.bin")),
            }
            for name, damage in tampered.items():
                with self.subTest(flow=flow, damage=name), self.assertRaises(ValueError):
                    damage()
                    self.collect()
                proof.write_bytes(original)
                entry.update(artifact=proof.name, artifact_sha256=recorded)
        self.assertTrue(self.collect()["accepted"])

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
