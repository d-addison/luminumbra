"""Exercise the trusted cleanup workflow's policy without calling GitHub."""

import ast
import contextlib
from datetime import datetime, timedelta, timezone
from functools import partial
import io
import json
import os
from pathlib import Path
import re
import subprocess
import unittest
from unittest.mock import patch


ROOT = Path(__file__).resolve().parents[2]
NOW = datetime(2026, 10, 14, 12, tzinfo=timezone.utc)
# One empty response per active-run status query.
IDLE_RUNS = [json.dumps([{"workflow_runs": []}])] * 5


class FrozenDatetime(datetime):
    @classmethod
    def now(cls, tz=None):
        return NOW.astimezone(tz)


class CacheRetentionTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        workflow = (ROOT / ".github/workflows/cache-cleanup.yml").read_text(encoding="utf-8")
        body = workflow.split("python3 - <<'PY'\n", 1)[1].split("          PY\n", 1)[0]
        cls.body = "\n".join(line[10:] for line in body.splitlines())
        tree = ast.parse(cls.body)
        # Execute only the pure policy; API commands cannot run in these tests.
        policy = ast.Module(body=[node for node in tree.body
                                  if isinstance(node, (ast.Assign, ast.FunctionDef, ast.ImportFrom))
                                  and (isinstance(node, (ast.FunctionDef, ast.ImportFrom))
                                       or node.targets[0].id in {"PREFIXES", "BUDGET", "RECENCY_GRACE", "ACTIVE_STATUSES"})], type_ignores=[])
        namespace = {}
        exec(compile(policy, str(ROOT / ".github/workflows/cache-cleanup.yml"), "exec"), namespace)
        cls.obsolete = staticmethod(partial(namespace["obsolete_caches"], now=NOW))
        cls.prefixes = namespace["PREFIXES"]
        cls.budget = namespace["BUDGET"]
        cls.grace = namespace["RECENCY_GRACE"]

    def setUp(self):
        # Freeze the inline workflow clock too; every API and delete is mocked.
        clock = patch("datetime.datetime", FrozenDatetime)
        clock.start()
        self.addCleanup(clock.stop)
        environment = patch.dict(os.environ, {"TRIGGER_SHA": "trigger"})
        environment.start()
        self.addCleanup(environment.stop)

    def cache(self, identity, key, ref="refs/heads/devel", size=250_000_000):
        return dict(id=identity, key=key, ref=ref, size_in_bytes=size,
                    created_at=f"2026-10-13T00:00:{identity:02d}Z")

    def test_keeps_newest_generation_across_shas_and_configurations_per_branch(self):
        caches = [self.cache(1, "linux-x64-gcc-ccache-oldconfig-oldsha"),
                  self.cache(3, "linux-x64-gcc-ccache-newconfig-newsha"),
                  self.cache(2, "linux-x64-gcc-ccache-oldconfig-main", "refs/heads/main"),
                  self.cache(4, "perf-linux-x64-gcc-ccache-preview")]
        self.assertEqual(self.obsolete(caches), [1])

    def test_reclaims_legacy_constant_preview_key_after_rolling_save(self):
        self.assertEqual(self.obsolete([
            self.cache(1, "perf-linux-x64-gcc-ccache-config"),
            self.cache(2, "perf-linux-x64-gcc-ccache-config-sha"),
        ]), [1])

    def test_fast_dependency_sources_retain_one_exact_key_generation_per_branch(self):
        caches = [self.cache(1, "sources-v1-Linux-core-old", size=500_000_000),
                  self.cache(2, "sources-v1-Linux-core-new", size=500_000_000),
                  self.cache(3, "sources-v1-Linux-core-main", "refs/heads/main", size=500_000_000)]
        self.assertEqual(self.obsolete(caches), [1])
        self.assertEqual(self.budget, 9_500_000_000)

    def test_each_tidy_shard_keeps_its_newest_generation_after_grace(self):
        caches = [
            self.cache(shard, f"tidy-cache-Linux-shard{shard}of3-old")
            for shard in range(1, 4)
        ] + [
            self.cache(shard + 3, f"tidy-cache-Linux-shard{shard}of3-new")
            for shard in range(1, 4)
        ]
        self.assertTrue(all(datetime.fromisoformat(c["created_at"].replace("Z", "+00:00"))
                            < NOW - self.grace for c in caches))
        removed = self.obsolete(caches)
        self.assertEqual(removed, [3, 2, 1])
        self.assertEqual([c["id"] for c in caches if c["id"] not in removed], [4, 5, 6])

    def test_older_head_protected_cache_keeps_newer_expired_generation_in_same_shard(self):
        caches = [self.cache(1, "tidy-cache-Linux-shard1of3-head"),
                  self.cache(2, "tidy-cache-Linux-shard1of3-new")]
        self.assertTrue(all(not self.is_within_grace(c["created_at"]) for c in caches))
        self.assertEqual(self.obsolete(caches, {"refs/heads/devel": "head"}), [])

    def test_recent_access_alone_does_not_protect_an_older_generation(self):
        # Pull-request restores refresh access time; only creation counts.
        caches = [self.cache(1, "tidy-cache-Linux-shard1of3-old"),
                  self.cache(2, "tidy-cache-Linux-shard1of3-new")]
        caches[0]["last_accessed_at"] = (NOW - timedelta(minutes=5)).isoformat()
        self.assertFalse(self.is_within_grace(caches[0]["created_at"]))
        self.assertEqual(self.obsolete(caches), [1])
        # A recent save is protected by creation; three generations then keep
        # the newest and the recent save, retiring only the expired middle one.
        caches.append(self.cache(3, "tidy-cache-Linux-shard1of3-newest"))
        self.assertEqual(self.obsolete(caches), [2, 1])
        caches[2]["created_at"] = (NOW - timedelta(minutes=1)).isoformat()
        caches[0]["created_at"] = (NOW - timedelta(minutes=5)).isoformat()
        self.assertEqual(self.obsolete(caches), [2])

    def test_budget_pressure_keeps_single_generation_groups(self):
        for size, unmanaged_size in ((1_000_000_000, self.budget - 2_000_000_000),
                                     (self.budget // 3 + 1, 0)):
            with self.subTest(size=size, unmanaged_size=unmanaged_size):
                caches = [self.cache(shard, f"tidy-cache-Linux-shard{shard}of3-only", size=size)
                          for shard in range(1, 4)]
                if unmanaged_size:
                    caches.append(self.cache(4, "package-cache", size=unmanaged_size))
                with contextlib.redirect_stdout(io.StringIO()):
                    removed = self.obsolete(caches)
                self.assertEqual(removed, [4] if unmanaged_size else [])

    def is_within_grace(self, timestamp):
        return datetime.fromisoformat(timestamp.replace("Z", "+00:00")) >= NOW - self.grace

    def test_protected_tidy_shard_does_not_replace_other_shards(self):
        caches = [self.cache(1, "tidy-cache-Linux-shard1of3-head"),
                  self.cache(2, "tidy-cache-Linux-shard2of3-old"),
                  self.cache(3, "tidy-cache-Linux-shard3of3-old"),
                  self.cache(4, "tidy-cache-Linux-shard1of3-older")]
        caches[3]["created_at"] = "2026-10-12T00:00:00Z"
        self.assertEqual(self.obsolete(caches, {"refs/heads/devel": "head"}), [4])

    def test_unsharded_tidy_keys_keep_separate_groups(self):
        caches = [self.cache(1, "tidy-cache-Linux-a"),
                  self.cache(2, "tidy-cache-Linux-b"),
                  self.cache(3, "tidy-cache-Linux-a"),
                  self.cache(4, "tidy-cache-Linux-shard1of3-new")]
        self.assertEqual(self.obsolete(caches), [1])

    def test_total_budget_includes_unmanaged_and_package_caches(self):
        caches = [self.cache(1, "package-old", size=self.budget // 2 + 1),
                  self.cache(2, "package-new", size=self.budget // 2 + 1),
                  self.cache(3, "perf-linux-x64-gcc-ccache-sha")]
        removed = self.obsolete(caches)
        self.assertEqual(removed, [1])
        self.assertLessEqual(sum(c["size_in_bytes"] for c in caches if c["id"] not in removed), self.budget)

    def test_oversized_cache_and_equal_timestamp_ties(self):
        caches = [self.cache(1, "tidy-cache-Linux-shard1of3-a"), self.cache(2, "tidy-cache-Linux-shard1of3-b"),
                  self.cache(3, "oversized", size=self.budget + 1)]
        caches[0]["created_at"] = caches[1]["created_at"]
        self.assertEqual(self.obsolete(caches), [3, 1])

    def test_empty_listing(self):
        self.assertEqual(self.obsolete([]), [])

    def test_creation_time_wins_for_versions_outside_grace_window(self):
        caches = [self.cache(1, "linux-x64-gcc-ccache-config-sha"),
                  self.cache(2, "linux-x64-gcc-ccache-config-sha")]
        caches[0]["created_at"] = "2026-10-13T01:00:00Z"
        caches[1]["last_accessed_at"] = "2026-10-14T00:00:00Z"
        self.assertEqual(self.obsolete(caches), [2])

    def test_one_hour_grace_uses_creation_time_only_and_includes_boundary(self):
        self.assertEqual(self.grace, timedelta(hours=1))
        caches = [self.cache(i, "tidy-cache-Linux-shard1of3-old") for i in range(1, 7)]
        cutoff = NOW - self.grace
        caches[0]["created_at"] = cutoff.isoformat()
        caches[1]["last_accessed_at"] = (cutoff + timedelta(seconds=1)).isoformat()
        caches[2]["created_at"] = (NOW - timedelta(minutes=30)).isoformat()
        caches[2]["last_accessed_at"] = (cutoff - timedelta(days=1)).isoformat()
        caches[3]["created_at"] = (cutoff - timedelta(seconds=1)).isoformat()
        caches[3]["last_accessed_at"] = caches[3]["created_at"]
        caches[4]["last_accessed_at"] = None
        caches[5]["created_at"] = (NOW + timedelta(seconds=1)).isoformat()
        removed = self.obsolete(caches)
        # Cache 2 was only accessed inside the window, so it is retired too.
        self.assertEqual(removed, [4, 5, 2])
        retained = [c for c in caches if c["id"] not in removed]
        self.assertEqual(self.obsolete(retained), [])

    def test_recent_unmanaged_and_newest_managed_caches_survive_excess_budget(self):
        caches = [self.cache(1, "package-cache", size=5_000_000_000),
                  self.cache(2, "tidy-cache-Linux-shard1of3-old", size=self.budget - 4_000_000_000)]
        caches[0]["created_at"] = NOW.isoformat()
        with contextlib.redirect_stdout(io.StringIO()) as log:
            self.assertEqual(self.obsolete(caches), [])
        self.assertIn("10500000000 bytes", log.getvalue())
        self.assertIn("9500000000 byte (9.5 GB) budget by 1000000000 bytes", log.getvalue())
        self.assertIn("skipping cleanup", log.getvalue())

    def test_live_heads_survive_later_saves_from_older_builds(self):
        heads = {"refs/heads/devel": "develhead", "refs/heads/main": "mainhead"}
        caches = [self.cache(1, "linux-x64-gcc-ccache-config-develhead"),
                  self.cache(2, "linux-x64-gcc-ccache-config-olddevel"),
                  self.cache(3, "linux-x64-gcc-ccache-config-mainhead", "refs/heads/main"),
                  self.cache(4, "linux-x64-gcc-ccache-config-oldmain", "refs/heads/main")]
        self.assertEqual(self.obsolete(caches, heads), [])
        retained = [c for c in caches if c["id"] not in self.obsolete(caches, heads)]
        self.assertEqual(self.obsolete(retained, heads), [])

    def test_head_protection_is_ref_scoped_and_requires_exact_sha_suffix(self):
        heads = {"refs/heads/devel": "head"}
        caches = [self.cache(1, "tidy-cache-Linux-shard1of3-head", "refs/heads/main"),
                  self.cache(2, "tidy-cache-Linux-shard1of3-old", "refs/heads/main"),
                  self.cache(3, "tidy-cache-Linux-shard1of3-head-extra"),
                  self.cache(4, "tidy-cache-Linux-shard1of3-old")]
        self.assertEqual(self.obsolete(caches, heads), [3, 1])

    def test_budget_reserves_current_heads_before_newer_unmanaged_caches(self):
        caches = [self.cache(1, "linux-x64-gcc-ccache-config-head", size=2_000_000_000),
                  self.cache(2, "package-cache", size=self.budget - 1_000_000_000)]
        removed = self.obsolete(caches, {"refs/heads/devel": "head"})
        self.assertEqual(removed, [2])
        self.assertLessEqual(sum(c["size_in_bytes"] for c in caches if c["id"] not in removed), self.budget)

    def test_all_current_head_versions_survive_and_excess_budget_warns(self):
        caches = [self.cache(1, "tidy-cache-Linux-shard1of3-head"),
                  self.cache(2, "tidy-cache-Linux-shard1of3-head")]
        heads = {"refs/heads/devel": "head"}
        self.assertEqual(self.obsolete(caches, heads), [])
        caches[0]["size_in_bytes"] = self.budget
        caches.append(self.cache(3, "package-cache"))
        with contextlib.redirect_stdout(io.StringIO()) as log:
            self.assertEqual(self.obsolete(caches, heads), [])
        self.assertIn("::warning::Newest, protected and grace-window caches use 9750000000 bytes", log.getvalue())
        self.assertIn("9500000000 byte (9.5 GB) budget by 250000000 bytes", log.getvalue())

    def test_oversized_newest_generation_survives_and_excess_budget_warns(self):
        caches = [self.cache(1, "tidy-cache-Linux-shard1of3-old"),
                  self.cache(2, "tidy-cache-Linux-shard1of3-new", size=self.budget + 1)]
        with contextlib.redirect_stdout(io.StringIO()) as log:
            self.assertEqual(self.obsolete(caches), [])
        self.assertIn("budget by 1 bytes", log.getvalue())
        self.assertIn("skipping cleanup", log.getvalue())

    def test_delayed_cleanup_for_push_a_preserves_a_after_live_head_b(self):
        # workflow_run must protect the completed run's A SHA, even if the
        # workflow itself executes on the default branch at a different SHA.
        workflow = (ROOT / ".github/workflows/cache-cleanup.yml").read_text(encoding="utf-8")
        self.assertIn("TRIGGER_SHA: ${{ github.event.workflow_run.head_sha }}", workflow)
        caches = [self.cache(1, "tidy-cache-Linux-shard1of3-A"),
                  self.cache(2, "tidy-cache-Linux-shard1of3-B"),
                  self.cache(3, "tidy-cache-Linux-shard1of3-A"),
                  self.cache(4, "tidy-cache-Linux-shard1of3-older")]
        caches[3]["created_at"] = "2026-10-12T00:00:00Z"
        refs = json.dumps([{"ref": "refs/heads/devel", "object": {"sha": "B"}}])
        for event in ("push", "workflow_run"):
            with self.subTest(event=event):
                with patch.dict(os.environ, {"GH_REPO": "owner/repo", "TRIGGER_SHA": "A"}), \
                        patch("subprocess.check_output", side_effect=[
                            json.dumps([{"actions_caches": caches}]), *IDLE_RUNS, refs, refs,
                        ]), patch("subprocess.run") as delete:
                    exec(compile(self.body, "cache-cleanup", "exec"), {})
                delete.assert_called_once_with(
                    ["gh", "cache", "delete", "4", "--repo", "owner/repo"], check=True)
                retained = caches[:3]
                self.assertEqual(self.obsolete(retained, {"refs/heads/devel": "B"}, "A"), [])

    def test_head_b_cleanup_preserves_recent_a_for_queued_rerun_or_concurrent_save(self):
        refs = json.dumps([{"ref": "refs/heads/devel", "object": {"sha": "B"}}])
        accessed = [self.cache(1, "tidy-cache-Linux-shard1of3-A"),
                    self.cache(2, "tidy-cache-Linux-shard1of3-B"),
                    self.cache(3, "tidy-cache-Linux-shard1of3-older")]
        accessed[2]["created_at"] = "2026-10-12T00:00:00Z"
        accessed[0]["last_accessed_at"] = (NOW - timedelta(minutes=30)).isoformat()
        # A recent restore of A alone does not protect it.
        self.assertEqual(self.obsolete(accessed, {"refs/heads/devel": "B"}, "B"), [1, 3])
        for timestamp in ("created_at",):
            with self.subTest(timestamp=timestamp):
                caches = [self.cache(1, "tidy-cache-Linux-shard1of3-A"),
                          self.cache(2, "tidy-cache-Linux-shard1of3-B"),
                          self.cache(3, "tidy-cache-Linux-shard1of3-older")]
                caches[2]["created_at"] = "2026-10-12T00:00:00Z"
                # A is no longer a live/triggering head. Its recent creation
                # still protects it, including an A save newer than B's.
                caches[0][timestamp] = (NOW - timedelta(minutes=30)).isoformat()
                with patch.dict(os.environ, {"GH_REPO": "owner/repo", "TRIGGER_SHA": "B"}), \
                        patch("subprocess.check_output", side_effect=[
                            json.dumps([{"actions_caches": caches}]), *IDLE_RUNS, refs, refs,
                        ]), patch("subprocess.run") as delete:
                    exec(compile(self.body, "cache-cleanup", "exec"), {})
                delete.assert_called_once_with(
                    ["gh", "cache", "delete", "3", "--repo", "owner/repo"], check=True)

    def test_queued_or_running_rerun_sha_keeps_its_older_generation(self):
        caches = [self.cache(1, "tidy-cache-Linux-shard1of3-A"),
                  self.cache(2, "tidy-cache-Linux-shard1of3-B")]
        heads = {"refs/heads/devel": "B"}
        # A is outside the grace window and not a head: only an active run keeps it.
        self.assertEqual(self.obsolete(caches, heads, "B"), [1])
        self.assertEqual(self.obsolete(caches, heads, "B", active_shas={"A"}), [])
        self.assertEqual(self.obsolete(caches, heads, "B", active_shas={"", "Z"}), [1])

    def test_pull_request_caches_live_only_while_recent_or_rerunning(self):
        pull = "refs/pull/first/merge"
        caches = [self.cache(1, "linux-x64-gcc-ccache-config-devel"),
                  self.cache(2, "linux-x64-gcc-ccache-config-P", pull, size=400_000_000),
                  self.cache(3, "linux-x64-gcc-ccache-config-Q", "refs/pull/second/merge", size=400_000_000)]
        heads = {"refs/heads/devel": "devel"}
        # Alone in their groups, pull request caches are still not reserved as newest.
        self.assertEqual(self.obsolete(caches, heads, "devel"), [3, 2])
        # A queued or running rerun of the pull request keeps its exact SHA's cache.
        self.assertEqual(self.obsolete(caches, heads, "devel", active_shas={"P"}), [3])
        # Saves from the last hour survive for an immediate rerun.
        caches[2]["created_at"] = (NOW - timedelta(minutes=10)).isoformat()
        self.assertEqual(self.obsolete(caches, heads, "devel"), [2])
        # A cleanup triggered by the pull request's own run keeps its cache.
        self.assertEqual(self.obsolete(caches, heads, "P"), [])
        # Branch caches keep their newest generation regardless.
        self.assertNotIn(1, self.obsolete(caches, {}, ""))

    def test_cleanup_queries_every_active_status_and_protects_rerun_caches(self):
        self.assertEqual(len(IDLE_RUNS), 5)
        refs = json.dumps([{"ref": "refs/heads/devel", "object": {"sha": "B"}}])
        caches = [self.cache(1, "tidy-cache-Linux-shard1of3-A"),
                  self.cache(2, "tidy-cache-Linux-shard1of3-B"),
                  self.cache(3, "tidy-cache-Linux-shard1of3-older")]
        caches[2]["created_at"] = "2026-10-12T00:00:00Z"
        for position in range(len(IDLE_RUNS)):
            with self.subTest(position=position):
                runs = list(IDLE_RUNS)
                runs[position] = json.dumps([{"workflow_runs": [{"head_sha": "A"}]}])
                with patch.dict(os.environ, {"GH_REPO": "owner/repo", "TRIGGER_SHA": "B"}), \
                        patch("subprocess.check_output", side_effect=[
                            json.dumps([{"actions_caches": caches}]), *runs, refs, refs,
                        ]) as api, patch("subprocess.run") as delete:
                    exec(compile(self.body, "cache-cleanup", "exec"), {})
                delete.assert_called_once_with(
                    ["gh", "cache", "delete", "3", "--repo", "owner/repo"], check=True)
                run_calls = [call.args[0] for call in api.call_args_list[1:1 + len(IDLE_RUNS)]]
                for argv in run_calls:
                    self.assertEqual(argv[:4], ["gh", "api", "--paginate", "--slurp"])
                statuses = [argv[4].split("status=")[1].split("&")[0] for argv in run_calls]
                self.assertEqual(statuses, ["requested", "pending", "waiting", "queued", "in_progress"])

    def test_active_run_sha_on_a_later_page_keeps_its_cache(self):
        refs = json.dumps([{"ref": "refs/heads/devel", "object": {"sha": "B"}}])
        caches = [self.cache(1, "tidy-cache-Linux-shard1of3-A"),
                  self.cache(2, "tidy-cache-Linux-shard1of3-B"),
                  self.cache(3, "tidy-cache-Linux-shard1of3-older")]
        caches[2]["created_at"] = "2026-10-12T00:00:00Z"
        first_page = {"workflow_runs": [{"head_sha": f"busy{i}"} for i in range(100)]}
        runs = list(IDLE_RUNS)
        runs[3] = json.dumps([first_page, {"workflow_runs": [{"head_sha": "A"}]}])
        with patch.dict(os.environ, {"GH_REPO": "owner/repo", "TRIGGER_SHA": "B"}), \
                patch("subprocess.check_output", side_effect=[
                    json.dumps([{"actions_caches": caches}]), *runs, refs, refs,
                ]), patch("subprocess.run") as delete:
            exec(compile(self.body, "cache-cleanup", "exec"), {})
        delete.assert_called_once_with(
            ["gh", "cache", "delete", "3", "--repo", "owner/repo"], check=True)

    def test_active_run_api_error_skips_all_deletion(self):
        caches = [self.cache(1, "tidy-cache-Linux-shard1of3-A"),
                  self.cache(2, "tidy-cache-Linux-shard1of3-B")]
        with patch.dict(os.environ, {"GH_REPO": "owner/repo", "TRIGGER_SHA": "B"}), \
                patch("subprocess.check_output", side_effect=[
                    json.dumps([{"actions_caches": caches}]), IDLE_RUNS[0],
                    subprocess.CalledProcessError(1, ["gh", "api"]),
                ]), patch("subprocess.run") as delete, contextlib.redirect_stdout(io.StringIO()) as log:
            exec(compile(self.body, "cache-cleanup", "exec"), {})
        delete.assert_not_called()
        self.assertIn("::warning::Cache cleanup API/auth error", log.getvalue())

    def test_combined_head_trigger_and_recent_caches_exceed_budget_without_deletion(self):
        caches = [self.cache(1, "tidy-cache-Linux-shard1of3-B", size=2_000_000_000),
                  self.cache(2, "tidy-cache-Linux-shard1of3-A", size=2_000_000_000),
                  self.cache(3, "package-cache", size=self.budget - 4_000_000_000),
                  self.cache(4, "tidy-cache-Linux-shard1of3-older")]
        caches[0]["created_at"] = NOW.isoformat()  # Count overlapping protection once.
        caches[2]["created_at"] = NOW.isoformat()
        heads = {"refs/heads/devel": "B"}
        self.assertEqual(self.obsolete(caches, heads, "A"), [4])
        caches[2]["size_in_bytes"] += 1
        refs = json.dumps([{"ref": "refs/heads/devel", "object": {"sha": "B"}}])
        with patch.dict(os.environ, {"GH_REPO": "owner/repo", "TRIGGER_SHA": "A"}), \
                patch("subprocess.check_output", side_effect=[
                    json.dumps([{"actions_caches": caches}]), *IDLE_RUNS, refs,
                ]), patch("subprocess.run") as delete, \
                contextlib.redirect_stdout(io.StringIO()) as log:
            exec(compile(self.body, "cache-cleanup", "exec"), {})
        delete.assert_not_called()
        self.assertIn("9500000001 bytes", log.getvalue())
        self.assertIn("skipping cleanup", log.getvalue())

    def test_head_advance_between_listing_and_deletion_is_rechecked(self):
        caches = [self.cache(1, "tidy-cache-Linux-shard1of3-nexthead"),
                  self.cache(2, "tidy-cache-Linux-shard1of3-oldhead")]
        def refs(sha):
            return json.dumps([{"ref": "refs/heads/devel", "object": {"sha": sha}}])
        with patch.dict(os.environ, {"GH_REPO": "owner/repo"}), \
                patch("subprocess.check_output", side_effect=[
                    json.dumps([{"actions_caches": caches}]), *IDLE_RUNS, refs("oldhead"), refs("nexthead"),
                ]) as api, patch("subprocess.run") as delete:
            exec(compile(self.body, "cache-cleanup", "exec"), {})
        delete.assert_not_called()
        self.assertEqual(api.call_count, 3 + len(IDLE_RUNS))

    def test_deletes_obsolete_cache_by_id_so_same_key_replacements_survive(self):
        caches = [self.cache(1, "tidy-cache-Linux-shard1of3-old"), self.cache(2, "tidy-cache-Linux-shard1of3-head")]
        refs = json.dumps([{"ref": "refs/heads/devel", "object": {"sha": "head"}}])
        with patch.dict(os.environ, {"GH_REPO": "owner/repo"}), \
                patch("subprocess.check_output", side_effect=[
                    json.dumps([{"actions_caches": caches}]), *IDLE_RUNS, refs, refs,
                ]), patch("subprocess.run") as delete:
            exec(compile(self.body, "cache-cleanup", "exec"), {})
        delete.assert_called_once_with(["gh", "cache", "delete", "1", "--repo", "owner/repo"], check=True)

    def test_over_budget_cleanup_skips_deletion_and_succeeds(self):
        caches = [self.cache(1, "tidy-cache-Linux-shard1of3-head", size=self.budget + 1),
                  self.cache(2, "tidy-cache-Linux-shard1of3-old"), self.cache(3, "package-cache")]
        caches[1]["created_at"] = "2026-10-12T00:00:00Z"
        refs = json.dumps([{"ref": "refs/heads/devel", "object": {"sha": "head"}}])
        with patch.dict(os.environ, {"GH_REPO": "owner/repo"}), \
                patch("subprocess.check_output", side_effect=[
                    json.dumps([{"actions_caches": caches}]), *IDLE_RUNS, refs,
                ]), patch("subprocess.run") as delete, \
                contextlib.redirect_stdout(io.StringIO()) as log:
            exec(compile(self.body, "cache-cleanup", "exec"), {})
        delete.assert_not_called()
        self.assertIn("::warning::Newest, protected and grace-window caches use 9500000001 bytes", log.getvalue())
        self.assertIn("budget by 1 bytes", log.getvalue())

    def test_deletion_api_and_auth_errors_warn_and_continue_successfully(self):
        for status in (1, 4):
            with self.subTest(status=status):
                caches = [self.cache(1, "tidy-cache-Linux-shard1of3-old"),
                          self.cache(2, "tidy-cache-Linux-shard1of3-older"),
                          self.cache(3, "tidy-cache-Linux-shard1of3-head")]
                refs = json.dumps([{"ref": "refs/heads/devel", "object": {"sha": "head"}}])
                with patch.dict(os.environ, {"GH_REPO": "owner/repo"}), \
                        patch("subprocess.check_output", side_effect=[
                            json.dumps([{"actions_caches": caches}]), *IDLE_RUNS, refs, refs, refs,
                        ]), patch("subprocess.run", side_effect=[
                            subprocess.CalledProcessError(status, ["gh", "cache", "delete", "2"]),
                            None,
                        ]) as delete, contextlib.redirect_stdout(io.StringIO()) as log:
                    exec(compile(self.body, "cache-cleanup", "exec"), {})
                self.assertEqual([call.args[0][3] for call in delete.call_args_list], ["2", "1"])
                self.assertIn("::warning::Could not delete cache 2", log.getvalue())
                self.assertIn(f"exit status {status}", log.getvalue())

    def test_head_recheck_api_error_warns_and_skips_unsafe_deletion(self):
        caches = [self.cache(1, "tidy-cache-Linux-shard1of3-old"), self.cache(2, "tidy-cache-Linux-shard1of3-head")]
        refs = json.dumps([{"ref": "refs/heads/devel", "object": {"sha": "head"}}])
        with patch.dict(os.environ, {"GH_REPO": "owner/repo"}), \
                patch("subprocess.check_output", side_effect=[
                    json.dumps([{"actions_caches": caches}]), *IDLE_RUNS, refs,
                    subprocess.CalledProcessError(1, ["gh", "api"]),
                ]), patch("subprocess.run") as delete, \
                contextlib.redirect_stdout(io.StringIO()) as log:
            exec(compile(self.body, "cache-cleanup", "exec"), {})
        delete.assert_not_called()
        self.assertIn("::warning::Cache cleanup API/auth error", log.getvalue())

    def test_listing_api_error_warns_and_succeeds(self):
        with patch.dict(os.environ, {"GH_REPO": "owner/repo"}), \
                patch("subprocess.check_output", side_effect=subprocess.CalledProcessError(4, ["gh", "api"])), \
                patch("subprocess.run") as delete, contextlib.redirect_stdout(io.StringIO()) as log:
            exec(compile(self.body, "cache-cleanup", "exec"), {})
        delete.assert_not_called()
        self.assertIn("::warning::Cache cleanup API/auth error", log.getvalue())

    def test_malformed_input_is_logged_and_skips_cleanup(self):
        refs = json.dumps([{"ref": "refs/heads/devel", "object": {"sha": "head"}}])
        malformed_timestamp = self.cache(1, "tidy-cache-Linux-shard1of3-old")
        malformed_timestamp["created_at"] = "invalid date"
        for listing, error in (("not JSON", "JSONDecodeError"),
                               (json.dumps([{}]), "KeyError"),
                               (json.dumps([{"actions_caches": None}]), "TypeError"),
                               (json.dumps([{"actions_caches": [{"id": 1}]}]), "KeyError"),
                               (json.dumps([{"actions_caches": [malformed_timestamp]}]), "ValueError")):
            with self.subTest(error=error, listing=listing):
                with patch.dict(os.environ, {"GH_REPO": "owner/repo"}), \
                        patch("subprocess.check_output", side_effect=[listing, *IDLE_RUNS, refs]), \
                        patch("subprocess.run") as delete, contextlib.redirect_stdout(io.StringIO()) as log:
                    exec(compile(self.body, "cache-cleanup", "exec"), {})
                delete.assert_not_called()
                self.assertIn(f"::warning::Malformed cache cleanup input ({error})", log.getvalue())

    def test_cleanup_only_uses_trusted_triggers_and_serialized_deletion_permissions(self):
        cleanup = (ROOT / ".github/workflows/cache-cleanup.yml").read_text(encoding="utf-8")
        triggers = cleanup.split("on:\n", 1)[1].split("\npermissions:", 1)[0]
        self.assertNotIn("  push:", triggers)
        self.assertNotIn("pull_request", triggers)
        self.assertIn("  workflow_run:", triggers)
        self.assertIn("  group: cache-cleanup\n  cancel-in-progress: false", cleanup)
        self.assertIn("permissions:\n  contents: read\n", cleanup)
        self.assertEqual(cleanup.count("actions: write"), 1)
        self.assertIn("    permissions:\n      contents: read\n      actions: write", cleanup)

    def test_cleanup_tracks_actual_workflow_names_and_never_checks_out_code(self):
        cleanup = (ROOT / ".github/workflows/cache-cleanup.yml").read_text(encoding="utf-8")
        self.assertNotIn("actions/checkout", cleanup)
        triggers = cleanup.split("    workflows: [", 1)[1].split("]", 1)[0].split(", ")
        for name in ("ci", "asan", "performance"):
            workflow = (ROOT / f".github/workflows/{name}.yml").read_text(encoding="utf-8")
            self.assertIn(workflow.splitlines()[0].removeprefix("name: "), triggers)

    def test_compiler_cache_caps_match_each_lane(self):
        for workflow, job, build_cap, save_cap in (
            ("ci", "linux", "500M", "400M"),
            ("asan", "asan-shard", "3G", "1500M"),
            ("ci", "diligent-rhi", "500M", "350M"),
            ("windows-build", "windows-msvc", "20G", None),
            ("windows-build", "windows-ucrt64", "4G", None),
        ):
            with self.subTest(workflow=workflow, job=job):
                text = (ROOT / f".github/workflows/{workflow}.yml").read_text(encoding="utf-8")
                self.assertEqual(job_cache_cap(text, job), ccache_size_bytes(build_cap))
                if save_cap:
                    self.assertEqual(job_cache_cap(text, job, "Clean compiler cache before saving"),
                                     ccache_size_bytes(save_cap))

    def test_jobs_sharing_the_runner_msvc_cache_use_one_cap(self):
        """ccache trims a shared directory to the cap of whichever job runs."""
        caps = {}
        for path in sorted((ROOT / ".github/workflows").glob("*.yml")):
            text = path.read_text(encoding="utf-8")
            if "\njobs:\n" not in text:
                continue
            for job in re.findall(r"(?m)^  ([\w-]+):$", text.split("\njobs:\n", 1)[1]):
                body = job_text(text, job)
                if body and "Luminumbra/ccache-msvc" in body:
                    caps[path.stem, job] = job_cache_cap(text, job)
        self.assertGreaterEqual(len(caps), 2, caps)
        self.assertEqual(set(caps.values()), {ccache_size_bytes("20G")}, caps)

    def test_compiler_caps_retire_old_generations_only_when_reserved_caches_fit_budget(self):
        # The five hosted lanes; daily Windows keeps its caches on the runner's disk.
        sizes = {
            "linux-x64-gcc-ccache-": 400_000_000,
            "linux-x64-gcc-asan-ccache-": 1_500_000_000,
            "diligent-rhi-linux-x64-gcc-ccache-": 350_000_000,
            "perf-linux-x64-gcc-ccache-": 250_000_000,
            "perf-paired-linux-x64-gcc-": 250_000_000,
        }
        # Each hosted save cap holds one full build of its lane.
        for (workflow, job), full_build in FULL_BUILD_BYTES.items():
            text = (ROOT / f".github/workflows/{workflow}.yml").read_text(encoding="utf-8")
            self.assertIn(job_cache_cap(text, job, SAVE_STEP), sizes.values())
            self.assertGreaterEqual(job_cache_cap(text, job, SAVE_STEP), full_build)
        self.assertEqual(self.budget, 9_500_000_000)
        generation_size = sum(sizes.values())
        self.assertEqual(generation_size, 2_750_000_000)
        self.assertEqual(2 * generation_size, 5_500_000_000)
        self.assertEqual(self.budget - 2 * generation_size, 4_000_000_000)
        for refs in (("refs/heads/devel",), ("refs/heads/main", "refs/heads/devel")):
            with self.subTest(refs=refs):
                # Five lanes, at most two branches and two generations each.
                caches = []
                old_ids = []
                for ref in refs:
                    for prefix, size in sizes.items():
                        identity = len(caches) + 1
                        old_ids.append(identity)
                        caches.extend([self.cache(identity, prefix + "old", ref, size),
                                       self.cache(identity + 1, prefix + "new", ref, size)])
                newest = [c for c in caches if c["id"] not in old_ids]
                for listing in (caches, newest):
                    with self.subTest(generations=2 if listing is caches else 1):
                        with contextlib.redirect_stdout(io.StringIO()) as log:
                            removed = self.obsolete(listing)
                        self.assertEqual(removed, sorted(old_ids, reverse=True) if listing is caches else [])
                        self.assertEqual(log.getvalue(), "")
                        retained_size = sum(c["size_in_bytes"] for c in listing if c["id"] not in removed)
                        self.assertEqual(retained_size, len(refs) * generation_size)
                        if len(refs) == 2:
                            self.assertEqual(retained_size, 2 * generation_size)
                            self.assertLess(retained_size, self.budget)
                            # A recent package cache fills the rest of the budget
                            # exactly; one extra protected or recent cache then
                            # exceeds it, even by a single byte. No deletes.
                            filler = self.cache(28, "package-filler", size=self.budget - retained_size)
                            filler["created_at"] = NOW.isoformat()
                            for protection in ("head", "grace"):
                                for extra_size in (1, 250_000_000):
                                    with self.subTest(protection=protection, extra_size=extra_size):
                                        extra = self.cache(29, "package-head", size=extra_size)
                                        heads = {}
                                        if protection == "head":
                                            heads[extra["ref"]] = "head"
                                        else:
                                            extra["created_at"] = NOW.isoformat()
                                        with contextlib.redirect_stdout(io.StringIO()) as warning_log:
                                            self.assertEqual(self.obsolete(listing + [filler, extra], heads), [])
                                        self.assertEqual(
                                            warning_log.getvalue(),
                                            "::warning::Newest, protected and grace-window caches use "
                                            f"{self.budget + extra_size} bytes, exceeding the "
                                            f"9500000000 byte (9.5 GB) budget by {extra_size} bytes; "
                                            "skipping cleanup\n")

    def test_preview_key_refreshes_with_candidate_and_retains_restore_prefix(self):
        workflow = (ROOT / ".github/workflows/performance.yml").read_text(encoding="utf-8")
        preview = workflow.split("  preview-frame:\n", 1)[1].split("  server-smoke-comparison:\n", 1)[0]
        keys = [line.strip().removeprefix("key: ") for line in preview.splitlines()
                if line.strip().startswith("key: ")]
        self.assertEqual(len(keys), 2)
        self.assertEqual(keys[0], keys[1])
        self.assertIn("${{ github.sha }}", keys[0])
        self.assertIn("restore-keys: |", preview)
        self.assertIn("            perf-linux-x64-gcc-ccache-\n", preview)
        self.assertEqual(workflow.split("CCACHE_MAXSIZE: ", 1)[1].splitlines()[0], "250M")
        self.assertIn("run: ccache --cleanup", preview)

    def test_asan_shards_share_the_existing_cache_with_one_writer(self):
        workflow = (ROOT / ".github/workflows/asan.yml").read_text(encoding="utf-8")
        shard = workflow.split("  asan-shard:\n", 1)[1].split("  asan:\n", 1)[0]
        aggregate = workflow.split("  asan:\n", 1)[1]
        keys = [line.strip().removeprefix("key: ") for line in shard.splitlines()
                if line.strip().startswith("key: ")]
        self.assertEqual(len(keys), 2)
        expected = "linux-x64-gcc-asan-ccache-${{ hashFiles('CMakeLists.txt', 'CMakePresets.json', 'cmake/**/*.cmake', 'src/**/*.cmake', 'test/CMakeLists.txt', 'tools/CMakeLists.txt', 'vendor/CMakeLists.txt') }}-${{ github.sha }}"
        self.assertEqual(keys, [expected, expected])
        self.assertEqual(workflow.count("actions/cache/save@"), 1)
        self.assertNotIn("actions/cache", aggregate)
        restore = shard.split("      - name: Restore compiler cache\n", 1)[1].split("      - name:", 1)[0]
        self.assertNotIn("matrix.shard", restore)
        self.assertIn("            linux-x64-gcc-asan-ccache-\n", restore)
        self.assertEqual(job_cache_cap(workflow, "asan-shard"), ccache_size_bytes("3G"))
        for name in ("Clean compiler cache before saving", "Save compiler cache"):
            step = shard.split(f"      - name: {name}\n", 1)[1].split("      - name:", 1)[0]
            condition = step.splitlines()[0].strip()
            self.assertTrue(condition.startswith("if: ${{ matrix.shard == 1 && always() && "))
            self.assertIn("github.event_name == 'push'", condition)
            self.assertIn("(github.ref == 'refs/heads/main' || github.ref == 'refs/heads/devel')", condition)
            self.assertIn("steps.compiler-cache.outputs.cache-hit != 'true'", condition)
            self.assertIn("continue-on-error: true", step)
        prefix = expected.split("${{", 1)[0]
        self.assertEqual(self.prefixes.count(prefix), 1)
        self.assertEqual(shard.count("path: ~/.cache/ccache"), 2)
        # All shards restore one generation, distinct from the release cache.
        self.assertEqual(self.budget, 9_500_000_000)
        self.assertEqual(self.obsolete([
            self.cache(1, prefix + "oldconfig-oldsha"),
            self.cache(2, prefix + "newconfig-newsha"),
            self.cache(3, "linux-x64-gcc-ccache-config-newsha"),
            self.cache(4, prefix + "config-main", "refs/heads/main"),
        ]), [1])

    def test_nightly_strict_sweep_reuses_dependencies_without_a_rolling_cache(self):
        source = (ROOT / ".github/workflows/strict-sweep.yml").read_text(encoding="utf-8")
        self.assertNotIn("actions/cache", source)
        self.assertNotIn("CCACHE_", source)
        for name in ("plan", "sweep"):
            job = job_text(source, name)
            self.assertIn("uses: ./tools/ci/packages", job)
            self.assertIn("uses: ./tools/ci/sources", job)
            self.assertIn("profile: core", job)
        cleanup = (ROOT / ".github/workflows/cache-cleanup.yml").read_text(encoding="utf-8")
        self.assertNotIn(source.splitlines()[0].removeprefix("name: "), cleanup)


# Compiler cache budget policy. A Linux lane must hold the generation it
# restored plus the misses of one complete cold build without any ccache
# cleanup: a cleanup during the build evicts restored entries that later
# translation units still need, the hit rate collapses and the job can run
# into its 60-minute limit (devel run 49911303286: 85 cleanups, 59% hits,
# shard 1/3 and Diligent cancelled).
#
# Release cache budget with ccache 4.9.1, GCC 13.3 and compiler_check=content.
# The original estimates (2c2db18d67) allowed 141 MB for Linux and another
# 16.2 MB for DiligentCore. They excluded 324 Jolt and RmlUi PCH calls.
# These calls used 62,724 KiB after eviction on 18e2328468 with Jolt LTO off.
# Round up to 70 MB for both PCHs and the 322 objects that consume them.
PCH_BUILD_BYTES = 70_000_000
# Debug ASan tree, a measured lower bound. Each shard of devel run 50288743536
# (1587 cacheable calls, 1138 MB restored) ended at "Cache size (GB): 1.3 / 1.2
# (109.6%)" after 701 cleanups, with 17.8-19.5% hits and 46-54 minute builds.
# The cache never held the whole tree, so its full size is at least 1.3 GB.
# If the cleanups report warns again, measure a cold ASan build and raise this.
ASAN_BUILD_BYTES = 1_300_000_000
FULL_BUILD_BYTES = {
    ("ci", "linux"): 141_000_000 + PCH_BUILD_BYTES,
    ("ci", "diligent-rhi"): 157_200_000 + PCH_BUILD_BYTES,
    ("asan", "asan-shard"): ASAN_BUILD_BYTES,
}
SAVE_STEP = "Clean compiler cache before saving"
# Restored generation + one full build of misses.
NO_CLEANUP_FACTOR = 2
_SIZE_UNITS = {"": 1, "k": 1000, "K": 1000, "M": 1000**2, "G": 1000**3, "T": 1000**4,
               "Ki": 1024, "Mi": 1024**2, "Gi": 1024**3, "Ti": 1024**4}
# Conjuncts that keep a cache save off pull request events.
_PUSH_ONLY = "github.event_name == 'push'"
_NOT_PULL_REQUEST = {
    _PUSH_ONLY,
    "github.event_name != 'pull_request'",
    "(github.event_name == 'push' || github.event_name == 'schedule')",
}


def ccache_size_bytes(text):
    """Return bytes for a ccache size such as ``400M`` (decimal) or ``1Gi`` (binary)."""
    text = text.strip()
    number = text.rstrip("kKMGTi")
    return int(float(number) * _SIZE_UNITS[text[len(number):]])


def _split_top(expression, operator):
    parts, depth, start, index = [], 0, 0, 0
    while index < len(expression):
        char = expression[index]
        if char == "(":
            depth += 1
        elif char == ")":
            depth -= 1
        elif depth == 0 and expression.startswith(operator, index):
            parts.append(expression[start:index].strip())
            index += len(operator)
            start = index
            continue
        index += 1
    parts.append(expression[start:].strip())
    return parts


def _wrapped(expression):
    if not (expression.startswith("(") and expression.endswith(")")):
        return False
    depth = 0
    for index, char in enumerate(expression):
        depth += char == "("
        depth -= char == ")"
        if depth == 0 and index < len(expression) - 1:
            return False
    return True


def condition_conjuncts(condition):
    """Flatten an Actions ``if:`` into the terms that must all hold."""
    expression = condition.strip()
    if expression.startswith("${{") and expression.endswith("}}"):
        expression = expression[3:-2].strip()
    parts = _split_top(expression, " && ")
    if len(parts) > 1:
        return [term for part in parts for term in condition_conjuncts(part)]
    if _wrapped(expression) and len(_split_top(expression[1:-1], " || ")) == 1:
        return condition_conjuncts(expression[1:-1])
    return [expression]


def workflow_steps(text):
    """Split a workflow or composite action into step texts (6- or 4-space steps)."""
    return re.split(r"(?m)^(?:      |    )- ", text)[1:]


def job_text(text, job):
    body = text.split(f"\n  {job}:\n", 1)[1]
    return re.split(r"(?m)^  [A-Za-z0-9_-]+:\n", body, maxsplit=1)[0]


def step_named(job, name):
    for step in workflow_steps(job):
        if step.startswith(f"name: {name}\n"):
            return step
    return None


def _step_condition(step):
    match = re.search(r"(?m)^\s*(?:- )?if: (.+)$", step)
    return match.group(1) if match else None


def job_cache_cap(text, job=None, step=None):
    """Return CCACHE_MAXSIZE in bytes, giving a step's override precedence."""
    scope = text.split("\njobs:\n", 1)[0]
    if job:
        body = job_text(text, job)
        scope = body.split("    steps:\n", 1)[0]
        if step:
            block = step_named(body, step) or ""
            scope = block.split("        run:", 1)[0] + "\n" + scope
    match = re.search(r"(?m)^\s*CCACHE_MAXSIZE: (\S+)$", scope)
    return ccache_size_bytes(match.group(1)) if match else None


def compiler_cache_budget_violations(sources):
    """Return every way the workflows break the compiler cache budget policy.

    ``sources`` maps a repository path to its text: all workflows plus the
    composite actions under tools/ci.
    """
    problems = []
    for path, text in sorted(sources.items()):
        for step in workflow_steps(text):
            if "actions/cache/save@" not in step:
                continue
            name = step.split("\n", 1)[0]
            condition = _step_condition(step)
            if condition is None:
                problems.append(f"{path}: {name}: cache save has no condition")
                continue
            terms = set(condition_conjuncts(condition))
            if path == ".github/workflows/windows-daily.yml" and "ccache" in step:
                trusted_daily = (
                    "(github.event_name == 'schedule' || github.event_name == 'workflow_dispatch')"
                )
                trusted_branch = "(github.ref == 'refs/heads/devel' || github.ref == 'refs/heads/main')"
                if trusted_daily not in terms or trusted_branch not in terms:
                    problems.append(
                        f"{path}: {name}: daily cache save is not gated to trusted schedule/dispatch on devel/main"
                    )
                continue
            required = {_PUSH_ONLY} if "ccache" in step else _NOT_PULL_REQUEST
            if not terms & required:
                problems.append(f"{path}: {name}: cache save is not gated to "
                                f"{' or '.join(sorted(required))}")
    def lane_text(workflow):
        return sources[f".github/workflows/{workflow}.yml"]

    for (workflow, job), full_build in sorted(FULL_BUILD_BYTES.items()):
        cap = job_cache_cap(lane_text(workflow), job)
        if cap is None or cap < NO_CLEANUP_FACTOR * full_build:
            problems.append(f"{workflow}/{job}: CCACHE_MAXSIZE {cap} is below {NO_CLEANUP_FACTOR} x "
                            f"the {full_build}-byte full build budget")
    devel_cap = job_cache_cap(lane_text("devel-compile"), "compile")
    linux_cap = job_cache_cap(lane_text("ci"), "linux", SAVE_STEP)
    if devel_cap is None or linux_cap is None or devel_cap < linux_cap:
        problems.append(f"devel-compile/compile: CCACHE_MAXSIZE {devel_cap} is below the "
                        f"{linux_cap}-byte Linux cache it restores")
    for (workflow, job), full_build in FULL_BUILD_BYTES.items():
        body = job_text(lane_text(workflow), job)
        reset = step_named(body, "Reset compiler cache statistics") or ""
        clean = step_named(body, SAVE_STEP) or ""
        report = step_named(body, "Report compiler cache statistics") or ""
        lane = f"{workflow}/{job}"
        if 'date +%s > "$RUNNER_TEMP/ccache-build-start"' not in reset:
            problems.append(f"{lane}: the build start is not recorded before the build")
        if ("BUILD_OUTCOME: ${{ steps.build.outcome }}" not in clean
                or '[ "$BUILD_OUTCOME" = success ]' not in clean
                or "ccache --evict-older-than" not in clean
                or clean.find("ccache --evict-older-than") > clean.find("ccache --cleanup")):
            problems.append(f"{lane}: entries a successful build did not use are not evicted before saving")
        if "tools/ci/ccache_report.py cleanups --label" not in report:
            problems.append(f"{lane}: ccache cleanups during the build are not reported")
        save_cap = job_cache_cap(lane_text(workflow), job, SAVE_STEP)
        if save_cap is None or save_cap < full_build:
            problems.append(f"{lane}: saved CCACHE_MAXSIZE {save_cap} cannot hold the "
                            f"{full_build}-byte full build")
    return problems


def repository_cache_sources(root=ROOT):
    paths = sorted((root / ".github/workflows").glob("*.yml")) + sorted((root / "tools/ci").glob("*/action.yml"))
    return {path.relative_to(root).as_posix(): path.read_text(encoding="utf-8") for path in paths}


class CompilerCacheBudgetPolicyTests(unittest.TestCase):
    def setUp(self):
        self.sources = repository_cache_sources()

    def test_repository_meets_the_compiler_cache_budget_policy(self):
        self.assertEqual(compiler_cache_budget_violations(self.sources), [])

    def test_pull_request_save_of_a_compiler_cache_is_rejected(self):
        ci = self.sources[".github/workflows/ci.yml"]
        gate = ("github.event_name == 'push' && (github.ref == 'refs/heads/main' || github.ref == 'refs/heads/devel')")
        self.assertIn(gate, ci)
        for widened in (f"({gate} || github.event_name == 'pull_request')",
                        "github.event_name != 'pull_request' && (github.ref == 'refs/heads/main' || github.ref == 'refs/heads/devel')",
                        "(github.ref == 'refs/heads/main' || github.ref == 'refs/heads/devel')"):
            with self.subTest(widened=widened):
                sources = dict(self.sources, **{".github/workflows/ci.yml": ci.replace(gate, widened)})
                problems = compiler_cache_budget_violations(sources)
                self.assertTrue(any("Save compiler cache: cache save is not gated to "
                                    "github.event_name == 'push'" in problem for problem in problems), problems)

    def test_pull_request_save_of_any_other_cache_is_rejected(self):
        action = self.sources["tools/ci/packages/action.yml"]
        gate = "github.event_name != 'pull_request' && "
        self.assertIn(gate, action)
        sources = dict(self.sources, **{"tools/ci/packages/action.yml": action.replace(gate, "")})
        self.assertEqual(compiler_cache_budget_violations(sources),
                         ["tools/ci/packages/action.yml: uses: actions/cache/save@55cc8345863c7cc4c66a329aec7e433d2d1c52a9 "
                          "# v6.1.0: cache save is not gated to (github.event_name == 'push' || github.event_name == 'schedule')"
                          " or github.event_name != 'pull_request' or github.event_name == 'push'"])

    def test_caps_below_two_full_builds_are_rejected(self):
        self.assertEqual({workflow for workflow, _ in FULL_BUILD_BYTES}, {"ci", "asan"})
        for (workflow, job), full_build in FULL_BUILD_BYTES.items():
            path = f".github/workflows/{workflow}.yml"
            text = self.sources[path]
            cap = job_cache_cap(text, job)
            self.assertGreaterEqual(cap, NO_CLEANUP_FACTOR * full_build)
            body = job_text(text, job)
            line = re.search(r"(?m)^      CCACHE_MAXSIZE: \S+$", body).group(0)
            too_small = f"      CCACHE_MAXSIZE: {(NO_CLEANUP_FACTOR * full_build - 1) // 1000}k"
            with self.subTest(workflow=workflow, job=job):
                sources = dict(self.sources, **{path: text.replace(body, body.replace(line, too_small))})
                self.assertEqual([p.split(":", 1)[0] for p in compiler_cache_budget_violations(sources)],
                                 [f"{workflow}/{job}"])

    def test_save_caps_below_one_full_build_are_rejected(self):
        for (workflow, job), full_build in FULL_BUILD_BYTES.items():
            path = f".github/workflows/{workflow}.yml"
            text = self.sources[path]
            self.assertGreaterEqual(job_cache_cap(text, job, SAVE_STEP), full_build)
            body = job_text(text, job)
            clean = step_named(body, SAVE_STEP)
            line = re.search(r"(?m)^          CCACHE_MAXSIZE: \S+$", clean).group(0)
            too_small = f"          CCACHE_MAXSIZE: {(full_build - 1) // 1000}k"
            with self.subTest(workflow=workflow, job=job):
                sources = dict(self.sources, **{path: text.replace(body, body.replace(clean, clean.replace(line, too_small)))})
                self.assertEqual(compiler_cache_budget_violations(sources), [f"{workflow}/{job}: saved CCACHE_MAXSIZE {(full_build - 1) // 1000 * 1000} "
                                            f"cannot hold the {full_build}-byte full build"])

    def test_devel_compile_cap_must_hold_the_linux_cache_it_restores(self):
        devel = self.sources[".github/workflows/devel-compile.yml"]
        line = re.search(r"(?m)^      CCACHE_MAXSIZE: \S+$", devel).group(0)
        sources = dict(self.sources, **{".github/workflows/devel-compile.yml": devel.replace(line, "      CCACHE_MAXSIZE: 300M")})
        self.assertEqual(compiler_cache_budget_violations(sources), [
            "devel-compile/compile: CCACHE_MAXSIZE 300000000 is below the 400000000-byte Linux cache it restores"])

    def test_saving_without_evicting_unused_entries_is_rejected(self):
        for workflow, lanes in (("ci", ["ci/linux", "ci/diligent-rhi"]), ("asan", ["asan/asan-shard"])):
            path = f".github/workflows/{workflow}.yml"
            text = self.sources[path]
            for broken in ('date +%s > "$RUNNER_TEMP/ccache-build-start"', "ccache --evict-older-than",
                           "BUILD_OUTCOME: ${{ steps.build.outcome }}", "tools/ci/ccache_report.py cleanups --label"):
                with self.subTest(workflow=workflow, broken=broken):
                    self.assertEqual(text.count(broken), len(lanes))
                    sources = dict(self.sources, **{path: text.replace(broken, "true")})
                    self.assertEqual([p.split(":", 1)[0] for p in compiler_cache_budget_violations(sources)], lanes)

    def test_condition_conjuncts_only_flatten_conjunctions(self):
        self.assertEqual(condition_conjuncts("${{ a && (b && (c || d)) && !(e && f) }}"),
                         ["a", "b", "(c || d)", "!(e && f)"])
        self.assertEqual(condition_conjuncts("(a || b) && (c)"), ["(a || b)", "c"])
        self.assertEqual(condition_conjuncts("(a) || (b)"), ["(a) || (b)"])
        self.assertEqual([ccache_size_bytes(size) for size in ("400M", "1.5G", "250k", "1Gi")],
                         [400_000_000, 1_500_000_000, 250_000, 1024**3])

    def test_old_ci_workflow_fails_the_policy(self):
        # The workflow before this policy: non-draft pull requests saved their own
        # Linux cache, saves kept entries the build never used and neither
        # lane had room for two full builds with cached PCHs.
        try:
            old = subprocess.run(["git", "-C", str(ROOT), "show", "2c2db18d67:.github/workflows/ci.yml"],
                                 capture_output=True, text=True, check=True).stdout
        except (OSError, subprocess.CalledProcessError):
            self.skipTest("devel 2c2db18d67 is not in this clone")
        problems = compiler_cache_budget_violations(dict(self.sources, **{".github/workflows/ci.yml": old}))
        self.assertEqual(problems, [
            ".github/workflows/ci.yml: name: Save compiler cache: cache save is not gated to github.event_name == 'push'",
            f"ci/diligent-rhi: CCACHE_MAXSIZE 250000000 is below 2 x the "
            f"{FULL_BUILD_BYTES[('ci', 'diligent-rhi')]}-byte full build budget",
            f"ci/linux: CCACHE_MAXSIZE 400000000 is below 2 x the "
            f"{FULL_BUILD_BYTES[('ci', 'linux')]}-byte full build budget",
            "ci/linux: the build start is not recorded before the build",
            "ci/linux: entries a successful build did not use are not evicted before saving",
            "ci/linux: ccache cleanups during the build are not reported",
            "ci/diligent-rhi: the build start is not recorded before the build",
            "ci/diligent-rhi: entries a successful build did not use are not evicted before saving",
            "ci/diligent-rhi: ccache cleanups during the build are not reported",
        ])

    def test_old_asan_workflow_fails_the_policy(self):
        # The ASan lane before it joined this policy: a 1200M cap below one debug
        # ASan tree, so every shard ran 701 cleanups at under 20% hits (devel run
        # 50288743536), and saves kept entries the build never used.
        try:
            old = subprocess.run(["git", "-C", str(ROOT), "show", "48d5c054fc:.github/workflows/asan.yml"],
                                 capture_output=True, text=True, check=True).stdout
        except (OSError, subprocess.CalledProcessError):
            self.skipTest("devel 48d5c054fc is not in this clone")
        problems = compiler_cache_budget_violations(dict(self.sources, **{".github/workflows/asan.yml": old}))
        self.assertEqual(problems, [
            f"asan/asan-shard: CCACHE_MAXSIZE 1200000000 is below 2 x the {ASAN_BUILD_BYTES}-byte full build budget",
            "asan/asan-shard: the build start is not recorded before the build",
            "asan/asan-shard: entries a successful build did not use are not evicted before saving",
            "asan/asan-shard: ccache cleanups during the build are not reported",
            f"asan/asan-shard: saved CCACHE_MAXSIZE 1200000000 cannot hold the {ASAN_BUILD_BYTES}-byte full build",
        ])


if __name__ == "__main__":
    unittest.main()
