"""Offline regressions for devel issue closing, REST failures and workflow trust."""

from contextlib import redirect_stderr, redirect_stdout
import copy
from datetime import datetime, timedelta, timezone
from http.client import IncompleteRead
import importlib.util
import io
import json
import os
from pathlib import Path
import re
import tempfile
import unittest
from unittest.mock import MagicMock, Mock, patch
from urllib.error import HTTPError, URLError
from urllib.parse import parse_qs, urlsplit


ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("devel_issue_sync", Path(__file__).with_name("devel_issue_sync.py"))
sync = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(sync)


SHA = "1234567890abcdef" + "0" * 24
OTHER_SHA = "a" * 40
NOW = datetime(2026, 11, 30, 12, tzinfo=timezone.utc)
LOOKUP = "/pulls?state=closed&base=devel&sort=updated&direction=desc&per_page=100&page=1"
COMMENTS = "/issues/1/comments?per_page=100&page=1"
EVENTS = "/issues/1/events?per_page=100&page=1"
MILESTONES = "/milestones?state=all&per_page=100&page=1"
ISSUE_LIST = "/issues?state=all&sort=created&direction=asc&per_page=100&page=1"
MARKER = "<!-- devel-issue-sync:pr=70 -->"
COMMENT = f"Landed on devel in #70 (1234567890).\n\n{MARKER}"
LANDED_AT = "2026-11-30T12:00:00Z"
# Milestone titles by number in the fake repository.
TITLES = {4: "v0.3.2", 8: "maintainer", 9: "later", 10: "third"}


def landing(body=COMMENT, login="github-actions[bot]", created_at=LANDED_AT):
    return {"body": body, "user": {"login": login}, "created_at": created_at}


def reopened(created_at="2026-11-30T12:30:00Z"):
    return {"event": "reopened", "created_at": created_at}


def milestone_event(kind="milestoned", title="maintainer", login="maintainer", number=None, id=None):
    milestone = {"title": title} if number is None else {"title": title, "number": number}
    event = {"event": kind, "milestone": milestone, "actor": {"login": login}}
    if id is not None:
        event["id"] = id
    return event


def setUpModule():
    environment = patch.dict(os.environ, {"GITHUB_EVENT_NAME": "push", "GITHUB_REPOSITORY": ""})
    environment.start()
    unittest.addModuleCleanup(environment.stop)


def event():
    return {"ref": "refs/heads/devel", "repository": {"full_name": "owner/repository"},
            "deleted": False, "forced": False, "commits": [], "after": SHA}


def pull(body="Closes #1", milestone=None):
    return {"number": 70, "body": body, "merged_at": "2026-11-30T12:00:00Z",
            "updated_at": "2026-11-30T12:00:00Z", "state": "closed",
            "merge_commit_sha": SHA, "milestone": milestone,
            "base": {"ref": "devel", "repo": {"full_name": "owner/repository"}}}


def issue(number=1, state="open", milestone=None):
    return {"number": number, "state": state, "milestone": milestone}


class FakeApi:
    def __init__(self, issues=None, failures=None, pulls=None, comments=None, events=None, milestones=None):
        self.issues = {1: issue()} if issues is None else issues
        self.failures = {} if failures is None else failures
        self.pulls = {LOOKUP: [pull()]} if pulls is None else pulls
        self.comments = {} if comments is None else comments
        self.events = {} if events is None else events
        self.milestones = [] if milestones is None else milestones
        self.calls = []
        self.next_event_id = 1000

    def served_events(self, path):
        """Give events without an ID the next unique, increasing ID, as GitHub does."""
        events = self.events.get(path, [])
        for item in events if isinstance(events, list) else ():
            if isinstance(item, dict) and "id" not in item:
                self.next_event_id += 1
                item["id"] = self.next_event_id
        return copy.deepcopy(events)

    def request(self, method, path, data=None):
        self.calls.append((method, path, copy.deepcopy(data)))
        if (method, path) in self.failures:
            raise self.failures[method, path]
        if method == "GET" and path.startswith("/milestones?"):
            page = int(parse_qs(urlsplit(path).query)["page"][0])
            if not isinstance(self.milestones, list):
                return copy.deepcopy(self.milestones)
            return copy.deepcopy(self.milestones[(page - 1) * 100:page * 100])
        if method == "GET" and path.startswith("/pulls?"):
            return copy.deepcopy(self.pulls.get(path, []))
        if method == "GET" and "/comments?" in path:
            return copy.deepcopy(self.comments.get(path, []))
        if method == "GET" and "/events?" in path:
            return self.served_events(path)
        if method == "GET" and path.startswith("/issues?"):
            query = parse_qs(urlsplit(path).query)
            page = int(query["page"][0])
            per_page = int(query["per_page"][0])
            listed = [{"number": number, "state": item.get("state") if isinstance(item, dict) else "open"}
                      for number, item in self.issues.items()]
            if query["state"][0] != "all":
                listed = [item for item in listed if item["state"] == query["state"][0]]
            if query.get("sort", ["created"])[0] == "created":
                listed.sort(key=lambda item: item["number"], reverse=query.get("direction", ["asc"])[0] == "desc")
            return copy.deepcopy(listed[(page - 1) * per_page:page * per_page])
        if method == "POST":
            first_page = path + "?per_page=100&page=1"
            comment = landing(data["body"])
            self.comments.setdefault(first_page, []).append(comment)
            return comment
        if method == "GET":
            return copy.deepcopy(self.issues[int(path.rsplit("/", 1)[1])])
        if method == "PATCH":
            if "milestone" in data:
                title = next(item["milestone"]["title"] for pulls in self.pulls.values()
                             for item in pulls if item.get("milestone") is not None
                             and item["milestone"]["number"] == data["milestone"])
                events_path = path + "/events?per_page=100&page=1"
                self.events.setdefault(events_path, []).append(
                    milestone_event("milestoned", title, sync.LANDING_AUTHOR))
            self.issues[int(path.rsplit("/", 1)[1])].update(data)
            return copy.deepcopy(self.issues[int(path.rsplit("/", 1)[1])])
        return {}


class MilestoneRaceApi(FakeApi):
    """Assign the maintainer milestone between the fresh GET and inherit PATCH."""

    def __init__(self, *, race=True, demilestoned=True, visible=True, after=None,
                 events_error=None, junk=(), race_event=None, close_error=None, hooks=(),
                 milestones=None, **kwargs):
        super().__init__(pulls={LOOKUP: [pull(milestone={"number": 4, "title": "v0.3.2"})]},
                         milestones=[{"number": 8, "title": "maintainer"}] if milestones is None
                         else milestones, **kwargs)
        self.race = race
        self.demilestoned = demilestoned
        self.visible = visible
        self.after = after
        # Fail event reads, or add malformed events, only once the write happened.
        self.events_error = events_error
        self.junk = list(junk)
        # The maintainer's assignment event; real events may carry the number.
        self.race_event = milestone_event() if race_event is None else race_event
        self.close_error = close_error
        # (predicate, action) pairs run just before the matching request.
        self.hooks = list(hooks)

    def maintainer_assigns(self, number=9, title="later", numbered=False):
        self.issues[1]["milestone"] = {"number": number}
        self.events.setdefault(EVENTS, []).append(
            milestone_event(title=title, number=number if numbered else None))

    def maintainer_clears(self):
        self.issues[1]["milestone"] = None
        self.events.setdefault(EVENTS, []).append(milestone_event("demilestoned", "v0.3.2"))

    def request(self, method, path, data=None):
        for matches, action in self.hooks:
            if matches(method, path, data):
                action(self)
        if method == "PATCH" and data == {"state": "closed"} and self.close_error is not None:
            error, self.close_error = self.close_error, None
            self.calls.append((method, path, copy.deepcopy(data)))
            raise error
        if (method == "GET" and path == EVENTS and self.events_error is not None
                and {"milestone": 4} in [call[2] for call in self.calls if call[0] == "PATCH"]):
            self.calls.append((method, path, None))
            raise self.events_error
        if method != "PATCH" or "milestone" not in data:
            return super().request(method, path, data)
        self.calls.append((method, path, copy.deepcopy(data)))
        if (method, path) in self.failures:
            raise self.failures[method, path]
        history = self.events.setdefault(EVENTS, [])
        if data["milestone"] == 4 and self.race:
            history.append(copy.deepcopy(self.race_event))
            self.issues[1]["milestone"] = {"number": 8}
        previous = self.issues[1]["milestone"]
        if self.visible:
            if previous is not None and self.demilestoned:
                history.append(milestone_event(
                    "demilestoned", TITLES[previous["number"]], sync.LANDING_AUTHOR))
            if data["milestone"] is not None:
                history.append(milestone_event(
                    "milestoned", TITLES[data["milestone"]], sync.LANDING_AUTHOR))
        self.issues[1]["milestone"] = (None if data["milestone"] is None
                                       else {"number": data["milestone"]})
        stored = copy.deepcopy(self.issues[1])
        if data["milestone"] == 4 and self.after is not None:
            history.append(self.after)
            if self.after["event"] == "milestoned":
                self.issues[1]["milestone"] = {"number": 9}
        if data["milestone"] == 4:
            history.extend(self.junk)
        return stored


class MilestoneReplayTests(unittest.TestCase):
    def test_pending_repair_replay(self):
        human = milestone_event(title="later", number=9, id=2)
        remove = milestone_event("demilestoned", "later", sync.LANDING_AUTHOR, id=3)
        restore = milestone_event("milestoned", "maintainer", sync.LANDING_AUTHOR, id=4)
        marker = (1, sync.title_digest("maintainer"))
        pending = sync.PendingRepair(("milestoned", {"title": "later", "number": 9}),
                                     ("milestoned", {"title": "maintainer"}))
        put_back = milestone_event("milestoned", "later", sync.LANDING_AUTHOR, id=6)
        clear = milestone_event("demilestoned", "maintainer", sync.LANDING_AUTHOR, id=6)
        clearing = milestone_event("demilestoned", "later", id=2)
        cases = [
            ([], [], None, False),
            ([human, remove, restore], [marker], pending, False),
            ([human, remove, restore], [marker, (2, marker[1])], pending, False),
            ([human, restore], [marker], pending, False),
            ([{**human, "milestone": {"title": "later"}}, restore], [marker],
             sync.PendingRepair(("milestoned", {"title": "later"}), pending.restored), False),
            ([human, restore | {"milestone": {"title": "maintainer", "number": 8}}], [marker],
             sync.PendingRepair(pending.choice, ("milestoned", {"title": "maintainer", "number": 8})),
             False),
            ([human, restore, milestone_event(title="third", id=5)], [marker], None, False),
            ([human, restore, milestone_event("demilestoned", id=5)], [marker], None, False),
            ([human, restore, put_back], [marker, (4, sync.title_digest("later"))], None, False),
            ([human, restore, clear], [marker, (4, sync.title_digest("maintainer"))], None, True),
            ([clearing, restore], [marker],
             sync.PendingRepair(("demilestoned", {"title": "later"}), pending.restored), False),
            ([human, clear], [(1, sync.title_digest("maintainer"))],
             sync.PendingRepair(pending.choice, ("demilestoned", {"title": "maintainer"})), True),
            ([restore], [marker], None, False),
            ([human, restore], [], None, False),
            ([human], [marker], None, False),
            ([human, restore], [(4, marker[1])], None, False),
            ([human, restore], [(1, sync.title_digest("other"))], None, False),
            ([human, milestone_event("milestoned", "other", sync.LANDING_AUTHOR, id=3), restore],
             [marker], None, False),
            ([human, restore, put_back], [marker], None, False),
            ([human, restore, {"event": "labeled"}], [marker], pending, False),
            ([human, restore, clear, {"event": "labeled"}],
             [marker, (4, sync.title_digest("maintainer"))], None, True),
            ([human, restore, clear, milestone_event(title="third", id=7)],
             [marker, (4, sync.title_digest("maintainer"))], None, False),
            ([human, restore, milestone_event(title="third", id=5), put_back],
             [marker, (4, sync.title_digest("later"))],
             sync.PendingRepair(("milestoned", {"title": "third"}),
                                ("milestoned", {"title": "later"})), False),
        ]
        for history, markers, expected, removal in cases:
            with self.subTest(history=history, markers=markers):
                original = copy.deepcopy((history, markers))
                replay = sync.replay_repairs(history, markers)
                self.assertEqual((replay.pending, replay.recorded_removal), (expected, removal))
                self.assertEqual((history, markers), original)

    def test_replay_tracks_maintainer_choices_after_a_restoration(self):
        restore = milestone_event("milestoned", "maintainer", sync.LANDING_AUTHOR, id=2)
        marker = [(1, sync.title_digest("maintainer"))]
        for kind in ("milestoned", "demilestoned"):
            history = [restore, milestone_event(kind, id=3)]
            self.assertTrue(sync.replay_repairs(history, marker).maintainer_changed)
            self.assertFalse(sync.replay_repairs(history, []).maintainer_changed)
            history.append(milestone_event("milestoned", "other", sync.LANDING_AUTHOR, id=4))
            self.assertFalse(sync.replay_repairs(history, marker).maintainer_changed)

    def test_pending_repair_replay_rejects_malformed_events(self):
        malformed = [None, [], {}, {"event": None}, {"event": "milestoned"},
                     milestone_event(id=0), milestone_event(id=True), milestone_event(),
                     milestone_event(number=-1, id=2),
                     {**milestone_event(id=2), "milestone": {"title": None}}]
        for value in malformed:
            with self.subTest(event=value), self.assertRaises(ValueError):
                sync.replay_repairs([milestone_event(id=1), value], [])

    def test_ordered_milestone_replay(self):
        human = milestone_event()
        ours = milestone_event("milestoned", "v0.3.2", sync.LANDING_AUTHOR)
        removed = milestone_event("demilestoned", "maintainer", sync.LANDING_AUTHOR)
        cases = [
            ([], None), ([human], None), ([ours], None),
            ([human, ours], "maintainer"), ([human, removed, ours], "maintainer"),
            ([human, removed, {"event": "labeled"}, ours], "maintainer"),
            ([human, removed], None),
            ([human, milestone_event("demilestoned"), ours], None),
            ([human, removed, milestone_event("demilestoned"), ours], None),
            ([milestone_event(title="older"), human, ours], "maintainer"),
            ([milestone_event(title="v0.3.2"), ours], None),
            ([milestone_event(title="v0.3.2"),
              milestone_event("demilestoned", "v0.3.2", sync.LANDING_AUTHOR), ours], None),
            ([human, milestone_event(title="v0.3.2", login="someone")], None),
            ([human, ours, milestone_event(title="later")], None),
            ([human, ours, milestone_event("demilestoned", "v0.3.2")], None),
            ([human, ours, milestone_event(title="v0.3.2")], None),
            ([human, ours, ours], None),
            ([human, ours, {"event": "closed"}], "maintainer"),
            ([human, {**ours, "actor": None}], None),
            ([human, {key: value for key, value in ours.items() if key != "actor"}], None),
            ([human, {**removed, "actor": []}, ours], None),
            ([human, milestone_event("demilestoned", "unrelated", sync.LANDING_AUTHOR), ours], None),
        ]
        for events, expected in cases:
            with self.subTest(events=events):
                original = copy.deepcopy(events)
                replaced = sync.replaced_milestone(events, "v0.3.2")
                self.assertEqual(None if replaced is None else replaced["title"], expected)
                self.assertEqual(events, original)
    def test_replay_ignores_writes_at_or_before_the_baseline(self):
        human = milestone_event(id=1)
        old = milestone_event("milestoned", "v0.3.2", sync.LANDING_AUTHOR, id=2)
        old_removed = milestone_event("demilestoned", "v0.3.2", sync.LANDING_AUTHOR, id=3)
        later = milestone_event(title="maintainer", id=4)
        new = milestone_event("milestoned", "v0.3.2", sync.LANDING_AUTHOR, id=6)
        self.assertIsNone(sync.replaced_milestone([old, old_removed, later], "v0.3.2", baseline=5))
        self.assertEqual(sync.replaced_milestone([human, old, old_removed, later, new],
                                                 "v0.3.2", baseline=5), {"title": "maintainer"})
        # Without a baseline an earlier retry's write still counts, as before.
        self.assertEqual(sync.replaced_milestone([human, old], "v0.3.2"), {"title": "maintainer"})
        self.assertIsNone(sync.replaced_milestone([human, old], "v0.3.2", baseline=2))
        with self.assertRaises(ValueError):
            sync.replaced_milestone([human, {**old, "id": 0}], "v0.3.2", baseline=1)

    def test_replay_keeps_the_replaced_milestone_number_when_the_event_has_one(self):
        human = milestone_event(number=8)
        ours = milestone_event("milestoned", "v0.3.2", sync.LANDING_AUTHOR)
        self.assertEqual(sync.replaced_milestone([human, ours], "v0.3.2"),
                         {"title": "maintainer", "number": 8})
        for number in (0, -1, True, "8", 8.0, None, sync.MAX_NUMBER + 1):
            with self.subTest(number=number), self.assertRaises(ValueError):
                sync.replaced_milestone([milestone_event(number=number) if number is not None else
                                         {**milestone_event(), "milestone": {"title": "maintainer",
                                                                             "number": None}}, ours],
                                        "v0.3.2")

    def test_recorded_restorations_are_not_inheritance(self):
        human = milestone_event(id=1)
        removed_human = milestone_event("demilestoned", "maintainer", sync.LANDING_AUTHOR, id=2)
        inherit = milestone_event("milestoned", "v0.3.2", sync.LANDING_AUTHOR, id=3)
        cleared = milestone_event("demilestoned", "v0.3.2", sync.LANDING_AUTHOR, id=4)
        restore = milestone_event("milestoned", "maintainer", sync.LANDING_AUTHOR, id=5)
        history = [human, removed_human, inherit, cleared, restore]
        digest = sync.title_digest("maintainer")
        # With the PR milestone edited to the restored title, the restoration alone
        # looks like an inheritance that replaced the earlier sync milestone.
        self.assertEqual(sync.replaced_milestone(history, "maintainer"), {"title": "v0.3.2"})
        # The marker names the newest event seen before the restore, event 3. The
        # restore's own removal of the held milestone does not end the claim.
        self.assertIsNone(sync.replaced_milestone(history, "maintainer", None, [(3, digest)]))
        # A marker for another title, a newer position or an older one (so that the
        # first milestone event after it is another event) does not hide the event.
        for marker in ((5, digest), (3, sync.title_digest("other")), (1, digest)):
            with self.subTest(marker=marker):
                self.assertEqual(sync.replaced_milestone(history, "maintainer", None, [marker]),
                                 {"title": "v0.3.2"})
        # Each marker explains one event only.
        again = milestone_event("milestoned", "maintainer", sync.LANDING_AUTHOR, id=9)
        self.assertEqual(sync.replaced_milestone(
            history + [milestone_event("demilestoned", "maintainer", sync.LANDING_AUTHOR, id=6),
                       inherit | {"id": 7}, cleared | {"id": 8}, again],
            "maintainer", None, [(3, digest)]), {"title": "v0.3.2"})

    def test_a_marker_without_its_restoration_is_inert(self):
        # The sync overwrote the maintainer's milestone and wrote a marker, but its
        # restore was refused after a maintainer assigned "later" (event 4). A later
        # sync assignment of "maintainer" is a new overwrite, not the restoration.
        history = [milestone_event(id=1),
                   milestone_event("demilestoned", "maintainer", sync.LANDING_AUTHOR, id=2),
                   milestone_event("milestoned", "v0.3.2", sync.LANDING_AUTHOR, id=3),
                   milestone_event(title="later", id=4),
                   milestone_event("milestoned", "maintainer", sync.LANDING_AUTHOR, id=5)]
        marker = (3, sync.title_digest("maintainer"))
        self.assertEqual(sync.replaced_milestone(history, "maintainer", None, [marker]),
                         {"title": "later"})
        # A sync assignment of another title retires it too; others replace nothing.
        for between, expected in (
                (milestone_event("milestoned", "other", sync.LANDING_AUTHOR, id=4), {"title": "other"}),
                (milestone_event("demilestoned", "v0.3.2", id=4), None),
                (milestone_event(title="maintainer", id=4), None)):
            with self.subTest(between=between):
                self.assertEqual(sync.replaced_milestone(history[:3] + [between, history[4]],
                                                         "maintainer", None, [marker]), expected)

    def test_the_current_write_is_never_a_recorded_restoration(self):
        # The baseline marks this run's own write; no earlier run's marker explains it.
        history = [milestone_event(title="later", id=1),
                   milestone_event("milestoned", "maintainer", sync.LANDING_AUTHOR, id=3)]
        marker = (1, sync.title_digest("maintainer"))
        self.assertEqual(sync.replaced_milestone(history, "maintainer", 2, [marker]),
                         {"title": "later"})
        self.assertIsNone(sync.replaced_milestone(history, "maintainer", None, [marker]))

    def test_repair_replay_excludes_the_current_inheritance(self):
        history = [milestone_event(id=1),
                   milestone_event("demilestoned", "maintainer", sync.LANDING_AUTHOR, id=2),
                   milestone_event("milestoned", "v0.3.2", sync.LANDING_AUTHOR, id=3),
                   milestone_event("demilestoned", "v0.3.2", id=4),
                   milestone_event(title="later", id=5),
                   milestone_event("demilestoned", "later", id=6),
                   milestone_event("milestoned", "maintainer", sync.LANDING_AUTHOR, id=7)]
        markers = [(3, sync.title_digest("maintainer"))]
        pending = sync.PendingRepair(("demilestoned", {"title": "later"}),
                                     ("milestoned", {"title": "maintainer"}))
        for baseline, expected in ((6, None), (0, None), (None, pending),
                                   (7, pending), (8, pending)):
            with self.subTest(baseline=baseline):
                original = copy.deepcopy((history, markers))
                replay = sync.replay_repairs(history, markers, baseline)
                self.assertEqual(replay, sync.RepairReplay(expected, False, False))
                self.assertEqual((history, markers), original)

    def test_current_removals_do_not_match_repair_markers(self):
        human = milestone_event(title="later", id=2)
        removal = milestone_event("demilestoned", "maintainer", sync.LANDING_AUTHOR, id=3)
        markers = [(1, sync.title_digest("maintainer"))]
        pending = sync.PendingRepair(("milestoned", {"title": "later"}),
                                     ("demilestoned", {"title": "maintainer"}))
        for baseline in (0, 2, None, 3, 4):
            with self.subTest(baseline=baseline):
                historical = baseline is None or baseline >= 3
                replay = sync.replay_repairs([human, removal], markers, baseline)
                self.assertEqual(replay, sync.RepairReplay(pending if historical else None,
                                                          historical, False))
                # A current removal cannot establish a restoration for a later
                # maintainer change to supersede.
                replay = sync.replay_repairs(
                    [human, removal, milestone_event(title="third", id=4)], markers, baseline)
                self.assertEqual(replay, sync.RepairReplay(None, False, historical))

    def test_current_writes_preserve_the_unmarked_repair_behavior(self):
        human = milestone_event(title="later", id=2)
        restore = milestone_event("milestoned", "maintainer", sync.LANDING_AUTHOR, id=3)
        markers = [(1, sync.title_digest("maintainer")), (3, sync.title_digest("maintainer"))]
        pending = sync.PendingRepair(("milestoned", {"title": "later"}),
                                     ("milestoned", {"title": "maintainer"}))
        for title in ("maintainer", "unmarked"):
            for kind in ("milestoned", "demilestoned"):
                with self.subTest(title=title, kind=kind):
                    current = milestone_event(kind, title, sync.LANDING_AUTHOR, id=5)
                    replay = sync.replay_repairs([human, restore, current], markers, 4)
                    self.assertEqual(replay, sync.RepairReplay(
                        pending if kind == "demilestoned" else None, False, False))
                    replay = sync.replay_repairs(
                        [human, restore, current, milestone_event(title="third", id=6)], markers, 4)
                    self.assertEqual(replay, sync.RepairReplay(
                        None, False, kind == "demilestoned"))
                    replay = sync.replay_repairs(
                        [restore, milestone_event(title="third", id=4), current], markers, 4)
                    self.assertEqual(replay, sync.RepairReplay(
                        None, False, kind == "demilestoned"))
        for baseline in (None, 0, 4):
            with self.subTest(baseline=baseline):
                self.assertEqual(sync.replay_repairs([], markers, baseline),
                                 sync.RepairReplay(None, False, False))
                self.assertEqual(sync.replay_repairs([human, restore], [], baseline),
                                 sync.RepairReplay(None, False, False))
        for malformed in (milestone_event(id=0), milestone_event(),
                          milestone_event(number=-1, id=5), {"event": "milestoned"}):
            with self.subTest(event=malformed), self.assertRaises(ValueError):
                sync.replay_repairs([human, restore, malformed], markers, 4)

    def test_a_recorded_removal_is_not_a_replacement(self):
        # The restore cleared the held "maintainer" milestone; a later sync assignment
        # onto the empty issue must not look like it replaced the cleared one.
        history = [milestone_event("milestoned", "maintainer", sync.LANDING_AUTHOR, id=1),
                   milestone_event("demilestoned", "maintainer", sync.LANDING_AUTHOR, id=2),
                   milestone_event("milestoned", "other", sync.LANDING_AUTHOR, id=3)]
        self.assertEqual(sync.replaced_milestone(history, "other"), {"title": "maintainer"})
        self.assertIsNone(sync.replaced_milestone(
            history, "other", None, [(1, sync.title_digest("maintainer"))]))

    def test_malformed_events_fail_closed_even_after_a_claim_ends(self):
        malformed = [None, [], {}, {"event": None}, {"event": 1}, {"event": []}]
        for kind in ("milestoned", "demilestoned"):
            malformed.extend({"event": kind, "milestone": value}
                             for value in (None, [], {}, {"title": None}, {"title": 8},
                                           {"title": []}, {"title": {}}))
            malformed.append({"event": kind})
        for event_value in malformed:
            with self.subTest(event=event_value), self.assertRaises(ValueError):
                sync.replaced_milestone([milestone_event(), event_value], "v0.3.2")


class MilestoneVerificationTests(unittest.TestCase):
    def run_sync(self, api):
        messages = []
        result = sync.sync_issues(event(), api, log=messages.append, now=NOW)
        return result, messages

    def patches(self, api):
        return [data for method, _, data in api.calls if method == "PATCH"]

    def assert_left_open(self, api, result, messages):
        self.assertEqual(result, 1)
        self.assertEqual(api.issues[1]["state"], "open")
        self.assertNotIn({"state": "closed"}, self.patches(api))
        self.assertTrue(any(message.startswith("ERROR issue #1:") for message in messages))

    def test_overwrite_restores_maintainer_assignment_before_closing(self):
        for demilestoned in (True, False):
            with self.subTest(demilestoned=demilestoned):
                api = MilestoneRaceApi(demilestoned=demilestoned)
                result, messages = self.run_sync(api)
                self.assertEqual(result, 0)
                self.assertEqual(api.issues[1], issue(state="closed", milestone={"number": 8}))
                self.assertEqual(self.patches(api),
                                 [{"milestone": 4}, {"milestone": 8}, {"state": "closed"}])
                self.assertIn('WARNING #1: restored maintainer milestone "maintainer" overwritten by the sync',
                              messages)

    def test_no_race_keeps_the_exact_request_sequence(self):
        api = MilestoneRaceApi(race=False)
        result, messages = self.run_sync(api)
        self.assertEqual(result, 0)
        expected = [
            ("GET", LOOKUP, None), ("GET", ISSUE_LIST, None), ("GET", "/issues/1", None),
            ("GET", COMMENTS, None), ("GET", EVENTS, None),
            ("POST", "/issues/1/comments", {"body": COMMENT}),
            ("GET", "/issues/1", None), ("PATCH", "/issues/1", {"milestone": 4}),
            ("GET", EVENTS, None), ("PATCH", "/issues/1", {"state": "closed"}),
        ]
        self.assertEqual(api.calls, expected)
        self.assertFalse(any(message.startswith("WARNING") for message in messages))
        overwrite = MilestoneRaceApi()
        self.assertEqual(self.run_sync(overwrite)[0], 0)
        self.assertEqual(overwrite.calls, expected[:-1] + [
            ("GET", COMMENTS, None), ("GET", MILESTONES, None),
            ("POST", "/issues/1/comments", {"body": overwrite.comments[COMMENTS][-1]["body"]}),
            ("GET", "/issues/1", None), ("PATCH", "/issues/1", {"milestone": 8}),
            ("GET", EVENTS, None), expected[-1]])

    def test_later_maintainer_change_ends_the_restore_claim(self):
        api = MilestoneRaceApi(after=milestone_event(title="later"))
        result, messages = self.run_sync(api)
        self.assertEqual(result, 0)
        self.assertEqual(api.issues[1], issue(state="closed", milestone={"number": 9}))
        self.assertEqual(self.patches(api), [{"milestone": 4}, {"state": "closed"}])
        self.assertFalse(any(message.startswith("WARNING") for message in messages))

    def test_reopen_still_restores_and_does_not_close(self):
        api = MilestoneRaceApi(after=reopened())
        result, messages = self.run_sync(api)
        self.assertEqual(result, 0)
        self.assertEqual(api.issues[1], issue(milestone={"number": 8}))
        self.assertEqual(self.patches(api), [{"milestone": 4}, {"milestone": 8}])
        self.assertTrue(messages[0].startswith("WARNING #1:"))
        self.assertEqual(messages[-1], "Skipping #1: reopened after merge.")

    def test_final_scan_reads_past_reopen_to_find_overwrite_on_later_page(self):
        api = MilestoneRaceApi(comments={COMMENTS: [landing()]},
                               events={EVENTS: [reopened()] + [{"event": "labeled"}] * 99})
        # The fake appends the overwrite to its first page; split it as GitHub would.
        original_request = api.request

        def request(method, path, data=None):
            result = original_request(method, path, data)
            if method == "PATCH" and "milestone" in data:
                page_two = EVENTS.replace("&page=1", "&page=2")
                flat = api.events[EVENTS] + api.events.get(page_two, [])
                api.events[EVENTS] = flat[:100]
                api.events[page_two] = flat[100:]
            return result

        api.request = request
        result, _ = self.run_sync(api)
        self.assertEqual(result, 0)
        self.assertEqual(api.issues[1], issue(milestone={"number": 8}))
        self.assertIn(("GET", EVENTS.replace("&page=1", "&page=2"), None), api.calls)

    def test_events_failure_after_write_leaves_inheritance_and_retry_heals(self):
        for race in (True, False):
            for error in (sync.ApiError("partial read"), sync.ApiError("deadline expired")):
                with self.subTest(race=race, error=error):
                    api = MilestoneRaceApi(race=race, comments={COMMENTS: [landing()]},
                                           events_error=error)
                    result, messages = self.run_sync(api)
                    self.assert_left_open(api, result, messages)
                    self.assertEqual(api.issues[1]["milestone"], {"number": 4})
                    self.assertEqual(self.patches(api), [{"milestone": 4}])
                    api.events_error = None
                    api.calls.clear()
                    self.assertEqual(self.run_sync(api)[0], 0)
                    self.assertEqual(api.issues[1], issue(
                        state="closed", milestone={"number": 8 if race else 4}))
                    self.assertEqual(self.patches(api),
                                     ([{"milestone": 8}] if race else []) + [{"state": "closed"}])

    def test_invisible_write_fails_closed(self):
        api = MilestoneRaceApi(visible=False)
        result, messages = self.run_sync(api)
        self.assert_left_open(api, result, messages)
        self.assertEqual(api.issues[1]["milestone"], {"number": 4})
        self.assertIn("write cannot be verified", " ".join(messages))

    def test_malformed_event_after_inherit_fails_closed(self):
        for invalid in (None, {}, {"event": "milestoned"}, {"event": []}):
            with self.subTest(invalid=invalid):
                api = MilestoneRaceApi(comments={COMMENTS: [landing()]}, junk=[invalid])
                result, messages = self.run_sync(api)
                self.assert_left_open(api, result, messages)
                self.assertEqual(self.patches(api), [{"milestone": 4}])
        # The baseline needs every ID, so unreadable history stops the run before the write.
        for invalid in (None, {"id": "7"}, {"id": 0}, {"id": True}, {"id": 7.0}):
            with self.subTest(before_write=invalid):
                api = MilestoneRaceApi(comments={COMMENTS: [landing()]}, events={EVENTS: [invalid]})
                result, messages = self.run_sync(api)
                self.assert_left_open(api, result, messages)
                self.assertEqual(self.patches(api), [])

    def test_full_final_scan_fails_closed_past_an_early_reopen(self):
        page_two = EVENTS.replace("&page=1", "&page=2")
        for failure in ("offline", "invalid", "cap"):
            with self.subTest(failure=failure):
                api = MilestoneRaceApi(comments={COMMENTS: [landing()]})
                if failure == "cap":
                    api.events = {
                        EVENTS.replace("&page=1", f"&page={page}"): [{"event": "labeled"}] * 100
                        for page in range(1, sync.MAX_COMMENT_PAGES + 1)}
                    # Leave room for the three overwrite events on the first page.
                    api.events[EVENTS] = [reopened()] + [{"event": "labeled"}] * 96
                else:
                    api.events[EVENTS] = [reopened()] + [{"event": "labeled"}] * 96
                    api.events[page_two] = [None]
                    if failure == "offline":
                        api.failures["GET", page_two] = sync.ApiError("partial read")
                result, messages = self.run_sync(api)
                self.assert_left_open(api, result, messages)
                self.assertEqual(self.patches(api), [{"milestone": 4}])
                self.assertIn(("GET", page_two, None), api.calls)

    def test_lookup_and_restore_failures_retry_from_history(self):
        full = [{"number": number, "title": "other"} for number in range(1, 301)]
        for failure in ("offline", "missing", "cap", "restore"):
            with self.subTest(failure=failure):
                api = MilestoneRaceApi()
                if failure == "offline":
                    api.failures["GET", MILESTONES] = sync.ApiError("offline")
                elif failure == "missing":
                    api.milestones = []
                elif failure == "cap":
                    api.milestones = full
                else:
                    original_request = api.request

                    def request(method, path, data=None):
                        if method == "PATCH" and data == {"milestone": 8}:
                            api.calls.append((method, path, data))
                            raise sync.ApiError("restore unavailable")
                        return original_request(method, path, data)

                    api.request = request
                result, messages = self.run_sync(api)
                self.assert_left_open(api, result, messages)
                self.assertEqual(api.issues[1]["milestone"], {"number": 4})
                self.assertEqual(self.patches(api), [{"milestone": 4}] + (
                    [{"milestone": 8}] if failure == "restore" else []))
                if failure == "cap":
                    self.assertEqual(sum(path.startswith("/milestones?") for _, path, _ in api.calls), 3)
                api.failures.clear()
                api.milestones = [{"number": 8, "title": "maintainer"}]
                if failure == "restore":
                    api.request = original_request
                api.calls.clear()
                self.assertEqual(self.run_sync(api)[0], 0)
                self.assertEqual(self.patches(api), [{"milestone": 8}, {"state": "closed"}])

    def test_milestone_lookup_validates_entire_page_and_reads_later_pages(self):
        invalid_entries = [None, [], {}, {"number": 8}, {"number": True, "title": "x"},
                           {"number": 0, "title": "x"}, {"number": -1, "title": "x"},
                           {"number": 8.0, "title": "x"}, {"number": "8", "title": "x"},
                           {"number": sync.MAX_NUMBER + 1, "title": "x"},
                           {"title": "x"}, {"number": 8, "title": None},
                           {"number": 8, "title": 9}, {"number": 8, "title": []}]
        for milestones in (None, {}, "partial", *[[{"number": 8, "title": "maintainer"}, item]
                                                  for item in invalid_entries]):
            with self.subTest(milestones=milestones):
                api = MilestoneRaceApi()
                api.milestones = milestones
                result, messages = self.run_sync(api)
                self.assert_left_open(api, result, messages)
                self.assertEqual(self.patches(api), [{"milestone": 4}])
        for page in (2, 3):
            api = MilestoneRaceApi()
            api.milestones = [{"number": n, "title": "other"} for n in range(1, 100 * (page - 1) + 1)]
            api.milestones.append({"number": 8, "title": "maintainer"})
            self.assertEqual(self.run_sync(api)[0], 0)
            self.assertEqual(sum(path.startswith("/milestones?") for _, path, _ in api.calls), page)

    def test_invalid_or_failed_later_milestone_page_fails_closed(self):
        for response in ([{}] * 101, [None], sync.ApiError("deadline expired")):
            with self.subTest(response=str(response)[:80]):
                api = MilestoneRaceApi()
                api.milestones = [{"number": n, "title": "other"} for n in range(1, 101)]
                original_request = api.request

                def request(method, path, data=None):
                    result = original_request(method, path, data)
                    if path == MILESTONES.replace("&page=1", "&page=2"):
                        if isinstance(response, sync.ApiError):
                            raise response
                        return response
                    return result

                api.request = request
                result, messages = self.run_sync(api)
                self.assert_left_open(api, result, messages)
                self.assertEqual(self.patches(api), [{"milestone": 4}])

    def test_overwrite_budget_exhaustion_fails_closed_and_retries(self):
        # Nine normal requests, then the marker scan, milestone page, marker POST,
        # re-read, restore PATCH, reopen refresh and the close.
        for cap in range(8, 17):
            with self.subTest(cap=cap):
                api = MilestoneRaceApi()
                with patch.object(sync, "MAX_REQUESTS", cap):
                    result, messages = self.run_sync(api)
                self.assertEqual(len(api.calls), cap)
                if cap < 16:
                    self.assert_left_open(api, result, messages)
                    self.assertIn("request budget exhausted", " ".join(messages))
                    self.assertEqual(api.issues[1]["milestone"], {"number": 8 if cap >= 14 else 4})
                    api.calls.clear()
                    self.assertEqual(self.run_sync(api)[0], 0)
                    self.assertEqual(api.issues[1], issue(state="closed", milestone={"number": 8}))
                else:
                    self.assertEqual(result, 0)


    def restore_comments(self, api):
        return [comment["body"] for comment in api.comments.get(COMMENTS, [])
                if "devel-issue-sync:restore" in comment["body"]]

    def test_restore_leaves_a_newer_maintainer_assignment_alone(self):
        """A maintainer assigns between the final scan and the restore PATCH."""
        hooks = {
            "lookup": lambda m, p, d: (m, p) == ("GET", "/milestones?state=all&per_page=100&page=1"),
            "marker": lambda m, p, d: m == "POST" and "devel-issue-sync:restore" in d["body"],
        }
        for name, matches in hooks.items():
            with self.subTest(race=name):
                api = MilestoneRaceApi(hooks=[(matches, lambda api: api.maintainer_assigns())])
                result, messages = self.run_sync(api)
                self.assertEqual(result, 0)
                self.assertEqual(api.issues[1], issue(milestone={"number": 9}))
                self.assertEqual(self.patches(api), [{"milestone": 4}])
                self.assertIn('WARNING #1: milestone changed before restoring "maintainer"; '
                              "leaving the issue open for the next run", messages)
                # The next run sees the maintainer's choice end the claim and closes.
                api.hooks.clear()
                api.calls.clear()
                self.assertEqual(self.run_sync(api)[0], 0)
                self.assertEqual(api.issues[1], issue(state="closed", milestone={"number": 9}))
                self.assertEqual(self.patches(api), [{"state": "closed"}])

    def test_restore_leaves_a_closed_or_unmilestoned_issue_alone(self):
        for change in ({"state": "closed"}, {"milestone": None}):
            with self.subTest(change=change):
                api = MilestoneRaceApi(hooks=[(
                    lambda m, p, d: (m, p) == ("GET", "/milestones?state=all&per_page=100&page=1"),
                    lambda api: api.issues[1].update(change))])
                result, messages = self.run_sync(api)
                self.assertEqual(result, 0)
                self.assertEqual(self.patches(api), [{"milestone": 4}])
                self.assertTrue(any("milestone changed before restoring" in m for m in messages))

    def test_restore_is_verified_before_closing(self):
        class Lossy(MilestoneRaceApi):
            def request(self, method, path, data=None):
                result = super().request(method, path, data)
                if method == "PATCH" and data == {"milestone": 8}:
                    # A maintainer assigned again as the restore landed.
                    self.issues[1]["milestone"] = {"number": 9}
                    result = copy.deepcopy(self.issues[1])
                return result

        api = Lossy()
        result, messages = self.run_sync(api)
        self.assert_left_open(api, result, messages)
        self.assertEqual(self.patches(api), [{"milestone": 4}, {"milestone": 8}])
        self.assertIn("restored milestone cannot be verified", " ".join(messages))

    def restore_markers(self, api):
        return [(int(match[1]), match[2]) for body in self.restore_comments(api)
                for match in [sync.RESTORE_MARKER.search(body)]]

    def window_race(self, action, hooks=(), milestones=None, **kwargs):
        """A maintainer acts between the re-read and the restore PATCH."""
        def at_restore(method, path, data):
            return method == "PATCH" and data == {"milestone": 8}

        if milestones is None:
            milestones = [{"number": 8, "title": "maintainer"}, {"number": 9, "title": "later"}]
        return MilestoneRaceApi(milestones=milestones, hooks=[(at_restore, action), *hooks], **kwargs)

    def test_assignment_between_the_re_read_and_restore_is_put_back(self):
        for numbered in (False, True):
            with self.subTest(numbered=numbered):
                api = self.window_race(lambda api: api.maintainer_assigns(9, "later", numbered))
                result, messages = self.run_sync(api)
                self.assertEqual(result, 0)
                self.assertEqual(api.issues[1], issue(state="closed", milestone={"number": 9}))
                self.assertEqual(self.patches(api), [
                    {"milestone": 4}, {"milestone": 8}, {"milestone": 9}, {"state": "closed"}])
                self.assertIn('WARNING #1: a maintainer assigned "later" while the milestone was '
                              "restored; putting that assignment back", messages)
                # The event names no number unless the fake adds one; then no lookup is needed.
                lookups = sum(path.startswith("/milestones?") for _, path, _ in api.calls)
                self.assertEqual(lookups, 1 if numbered else 2)
                # Each write has a marker, posted before it, naming the milestone it assigns.
                first, second = self.restore_markers(api)
                self.assertEqual(first[1], sync.title_digest("maintainer"))
                self.assertEqual(second[1], sync.title_digest("later"))
                self.assertGreater(second[0], first[0])

    def test_removal_between_the_re_read_and_restore_is_put_back(self):
        api = self.window_race(lambda api: api.maintainer_clears())
        result, messages = self.run_sync(api)
        self.assertEqual(result, 0)
        self.assertEqual(api.issues[1], issue(state="closed", milestone=None))
        self.assertEqual(self.patches(api), [
            {"milestone": 4}, {"milestone": 8}, {"milestone": None}, {"state": "closed"}])
        self.assertIn("WARNING #1: a maintainer removed the milestone while it was restored; "
                      "removing it again", messages)
        # The marker names the held milestone, whose removal is the restoration, so a
        # later sync assignment onto the empty issue replaced nothing.
        markers = self.restore_markers(api)
        self.assertEqual(markers[1][1], sync.title_digest("maintainer"))
        history = api.served_events(EVENTS)
        history.append(milestone_event("milestoned", "other", sync.LANDING_AUTHOR,
                                       id=max(item["id"] for item in history) + 1))
        self.assertEqual(sync.replaced_milestone(history, "other"), {"title": "maintainer"})
        self.assertIsNone(sync.replaced_milestone(history, "other", None, markers))

    def final_race(self, again, hooks=()):
        """Two maintainer assignments: one before the restore, one before the put-back."""
        def at_put_back(method, path, data):
            return method == "PATCH" and data == {"milestone": 9}

        return self.window_race(
            lambda api: api.maintainer_assigns(9, "later"),
            hooks=[(at_put_back, again), *hooks],
            milestones=[{"number": 8, "title": "maintainer"}, {"number": 9, "title": "later"},
                        {"number": 10, "title": "third"}])

    def test_a_second_assignment_while_putting_it_back_fails_loudly(self):
        api = self.final_race(lambda api: api.maintainer_assigns(10, "third"))
        result, messages = self.run_sync(api)
        self.assert_left_open(api, result, messages)
        self.assertIn("maintainer changed the milestone again", " ".join(messages))
        # The final write must not leave the sync's own value over the maintainer's
        # last choice: it puts "third" back, with a marker, and keeps the issue open.
        self.assertEqual(self.patches(api), [
            {"milestone": 4}, {"milestone": 8}, {"milestone": 9}, {"milestone": 10}])
        self.assertEqual(api.issues[1], issue(milestone={"number": 10}))
        self.assertIn("put back the maintainer's last milestone", " ".join(messages))
        self.assertEqual(self.restore_markers(api)[-1][1], sync.title_digest("third"))
        # The next run sees the maintainer's choice end the claim and closes.
        api.hooks.clear()
        api.calls.clear()
        self.assertEqual(self.run_sync(api)[0], 0)
        self.assertEqual(api.issues[1], issue(state="closed", milestone={"number": 10}))
        self.assertEqual(self.patches(api), [{"state": "closed"}])

    def test_a_removal_while_putting_it_back_is_kept(self):
        api = self.final_race(lambda api: api.maintainer_clears())
        result, messages = self.run_sync(api)
        self.assert_left_open(api, result, messages)
        self.assertEqual(self.patches(api), [
            {"milestone": 4}, {"milestone": 8}, {"milestone": 9}, {"milestone": None}])
        self.assertEqual(api.issues[1], issue(milestone=None))
        # The marker names the milestone whose removal the write produces.
        self.assertEqual(self.restore_markers(api)[-1][1], sync.title_digest("later"))

    def test_a_removal_put_back_by_the_final_write_survives_a_retry(self):
        # The maintainer's removal is put back by the final write, which then fails
        # loudly. The next run must not inherit the pull request's milestone onto
        # the emptied issue again: the recorded removal is the maintainer's choice.
        api = self.final_race(lambda api: api.maintainer_clears())
        result, messages = self.run_sync(api)
        self.assert_left_open(api, result, messages)
        self.assertEqual(api.issues[1], issue(milestone=None))
        api.hooks.clear()
        api.calls.clear()
        result, messages = self.run_sync(api)
        self.assertEqual(result, 0)
        self.assertEqual(api.issues[1], issue(state="closed", milestone=None))
        self.assertEqual(self.patches(api), [{"state": "closed"}])
        # A third run has nothing left to do.
        api.calls.clear()
        self.assertEqual(self.run_sync(api)[0], 0)
        self.assertEqual(self.patches(api), [])

    def test_a_failed_repair_after_the_restore_is_recovered_by_the_next_run(self):
        # Restoring milestone 8 overwrites a maintainer assignment of "later" (9).
        # Whichever step of putting it back then fails, the issue keeps 8; the next
        # run must recover the pending repair from the recorded events and markers
        # instead of closing with the overwritten milestone.
        steps = {
            "lookup": lambda m, p, d: m == "GET" and p.startswith("/milestones?"),
            "marker": lambda m, p, d: m == "POST" and "devel-issue-sync:restore" in d["body"],
            "patch": lambda m, p, d: m == "PATCH" and d == {"milestone": 9},
        }
        for name, matches in steps.items():
            for numbered in (False, True):
                if name == "lookup" and numbered:
                    continue
                with self.subTest(failing=name, numbered=numbered):
                    api = self.window_race(lambda api: api.maintainer_assigns(9, "later", numbered))
                    original = api.request
                    state = {"restored": False, "fired": False}

                    def request(method, path, data=None):
                        if state["restored"] and not state["fired"] and matches(method, path, data):
                            state["fired"] = True
                            api.calls.append((method, path, copy.deepcopy(data)))
                            raise sync.ApiError("repair unavailable")
                        result = original(method, path, data)
                        if method == "PATCH" and data == {"milestone": 8}:
                            state["restored"] = True
                        return result

                    api.request = request
                    result, messages = self.run_sync(api)
                    self.assert_left_open(api, result, messages)
                    self.assertTrue(state["fired"])
                    self.assertEqual(api.issues[1]["milestone"], {"number": 8})
                    api.request = original
                    api.hooks.clear()
                    api.calls.clear()
                    result, messages = self.run_sync(api)
                    self.assertEqual(result, 0)
                    self.assertEqual(api.issues[1], issue(state="closed", milestone={"number": 9}))
                    self.assertEqual(self.patches(api), [{"milestone": 9}, {"state": "closed"}])
                    # Once repaired, a further run only finds the issue closed.
                    api.calls.clear()
                    self.assertEqual(self.run_sync(api)[0], 0)
                    self.assertEqual(self.patches(api), [])

    def test_the_final_put_back_leaves_a_newer_maintainer_choice_alone(self):
        def after_marker(method, path, data):
            return (method == "POST" and "devel-issue-sync:restore" in data["body"]
                    and sync.title_digest("third") in data["body"])

        api = self.final_race(lambda api: api.maintainer_assigns(10, "third"),
                              hooks=[(after_marker, lambda api: api.maintainer_assigns(8, "maintainer"))])
        result, messages = self.run_sync(api)
        self.assert_left_open(api, result, messages)
        self.assertEqual(self.patches(api), [{"milestone": 4}, {"milestone": 8}, {"milestone": 9}])
        self.assertEqual(api.issues[1], issue(milestone={"number": 8}))
        self.assertIn("WARNING #1: milestone changed again before it was put back; leaving it as it is",
                      messages)

    def pending_repair_api(self, *, clearing=False, removed=False, numbered=False, **kwargs):
        history = [milestone_event("milestoned", "v0.3.2", sync.LANDING_AUTHOR, id=1),
                   milestone_event("demilestoned" if removed else "milestoned", "later",
                                   number=9 if numbered else None, id=2),
                   milestone_event("demilestoned" if clearing else "milestoned", "maintainer",
                                   sync.LANDING_AUTHOR, number=8 if numbered else None, id=3)]
        return MilestoneRaceApi(
            race=False, issues={1: issue(milestone=None if clearing else {"number": 8})},
            comments={COMMENTS: [landing(), landing(sync.restoration_comment(70, 1, "maintainer"))]},
            events={EVENTS: history},
            milestones=[{"number": n, "title": TITLES[n]} for n in (8, 9, 10)], **kwargs)

    def test_recorded_removal_skips_inheritance_and_warns(self):
        for existing_comment in (False, True):
            with self.subTest(landing=existing_comment):
                api = self.pending_repair_api(clearing=True)
                # No maintainer action in the window: this was a completed clearing.
                api.events[EVENTS].pop(1)
                if not existing_comment:
                    api.comments[COMMENTS].pop(0)
                result, messages = self.run_sync(api)
                self.assertEqual(result, 0)
                self.assertEqual(api.issues[1], issue(state="closed"))
                self.assertEqual(self.patches(api), [{"state": "closed"}])
                self.assertIn("WARNING #1: recorded maintainer milestone removal; skipping inheritance", messages)
                # The pre-inheritance marker read is reused by the final scan.
                self.assertEqual(sum(m == "GET" and p == COMMENTS for m, p, _ in api.calls), 2)

    def test_clean_inheritance_with_old_unrelated_sync_events_needs_no_marker_scan(self):
        api = MilestoneRaceApi(race=False, comments={COMMENTS: [landing()]},
                               events={EVENTS: [{"event": "labeled", "actor": {"login": sync.LANDING_AUTHOR}},
                                                milestone_event("milestoned", "v0.3.2", sync.LANDING_AUTHOR)]})
        self.assertEqual(self.run_sync(api)[0], 0)
        self.assertEqual(sum(m == "GET" and p == COMMENTS for m, p, _ in api.calls), 1)
        self.assertEqual(self.patches(api), [{"milestone": 4}, {"state": "closed"}])

    def test_pending_repairs_recover_assignments_and_removals_over_both_restore_kinds(self):
        for clearing in (False, True):
            for removed in (False, True):
                for numbered in (False, True):
                    with self.subTest(clearing=clearing, removed=removed, numbered=numbered):
                        api = self.pending_repair_api(clearing=clearing, removed=removed, numbered=numbered)
                        self.assertEqual(self.run_sync(api)[0], 0)
                        target = None if removed else 9
                        self.assertEqual(api.issues[1], issue(state="closed", milestone=(
                            None if removed else {"number": 9})))
                        expected = ([] if clearing and removed else [{"milestone": target}])
                        self.assertEqual(self.patches(api), expected + [{"state": "closed"}])
                        # Reopening the fake without a maintainer event isolates completion replay.
                        api.issues[1]["state"] = "open"
                        api.calls.clear()
                        self.assertEqual(self.run_sync(api)[0], 0)
                        self.assertEqual(self.patches(api), [{"state": "closed"}])
                        self.assertEqual(len(self.restore_comments(api)), 1 if clearing and removed else 2)

    def test_pending_repair_survives_another_interrupted_retry(self):
        api = self.window_race(lambda api: api.maintainer_assigns(9, "later"))
        original = api.request

        def request(method, path, data=None):
            if method == "PATCH" and data == {"milestone": 9}:
                api.calls.append((method, path, copy.deepcopy(data)))
                raise sync.ApiError("repair unavailable")
            return original(method, path, data)

        api.request = request
        for attempt in range(2):
            result, messages = self.run_sync(api)
            self.assert_left_open(api, result, messages)
            self.assertEqual(api.issues[1]["milestone"], {"number": 8})
            api.hooks.clear()
            api.calls.clear()
        api.request = original
        self.assertEqual(self.run_sync(api)[0], 0)
        self.assertEqual(api.issues[1], issue(state="closed", milestone={"number": 9}))
        self.assertEqual(self.patches(api), [{"milestone": 9}, {"state": "closed"}])
        self.assertEqual(len(self.restore_comments(api)), 2)

    def test_a_retry_overwrite_with_a_failed_scan_is_recovered_on_the_third_run(self):
        api = self.pending_repair_api()
        original = api.request
        restored = []

        def request(method, path, data=None):
            if restored and method == "GET" and path == EVENTS:
                api.calls.append((method, path, None))
                raise sync.ApiError("partial read")
            result = original(method, path, data)
            if method == "PATCH" and data == {"milestone": 9}:
                restored.append(True)
            return result

        api.request = request
        api.hooks.append((lambda m, p, d: m == "PATCH" and d == {"milestone": 9},
                          lambda api: api.maintainer_assigns(10, "third")))
        self.assert_left_open(api, *self.run_sync(api))
        self.assertEqual(api.issues[1]["milestone"], {"number": 9})
        api.hooks.clear()
        api.calls.clear()
        api.request = original
        self.assertEqual(self.run_sync(api)[0], 0)
        self.assertEqual(api.issues[1], issue(state="closed", milestone={"number": 10}))
        self.assertEqual(self.patches(api), [{"milestone": 10}, {"state": "closed"}])
        self.assertEqual(len(self.restore_comments(api)), 3)

    def clearing_race(self, api):
        """Run a clearing write that a maintainer assignment races, then fail its scan."""
        original = api.request
        cleared = []

        def request(method, path, data=None):
            if cleared and method == "GET" and path == EVENTS:
                api.calls.append((method, path, None))
                raise sync.ApiError("partial read")
            result = original(method, path, data)
            if method == "PATCH" and data == {"milestone": None}:
                cleared.append(True)
            return result

        api.request = request
        api.hooks.append((lambda m, p, d: m == "PATCH" and d == {"milestone": None},
                          lambda api: api.maintainer_assigns(10, "third", self.numbered)))
        self.assert_left_open(api, *self.run_sync(api))
        self.assertEqual(cleared, [True])
        # The write overwrote the assignment, and its event names the maintainer's title.
        self.assertEqual(api.issues[1]["milestone"], None)
        sync_events = [item for item in api.served_events(EVENTS) if item["actor"]["login"] == sync.LANDING_AUTHOR]
        self.assertEqual((sync_events[-1]["event"], sync_events[-1]["milestone"]["title"]),
                         ("demilestoned", "third"))
        api.request = original
        api.hooks.clear()
        api.calls.clear()

    def test_a_racing_assignment_over_a_clearing_write_is_restored_on_retry(self):
        for numbered in (False, True):
            with self.subTest(numbered=numbered):
                self.numbered = numbered
                # The recorded maintainer removal is recovered by clearing the held milestone.
                api = self.pending_repair_api(removed=True)
                self.clearing_race(api)
                self.assertEqual(self.run_sync(api)[0], 0)
                self.assertEqual(api.issues[1], issue(state="closed", milestone={"number": 10}))
                self.assertEqual(self.patches(api), [{"milestone": 10}, {"state": "closed"}])
                self.assertLessEqual(len(api.calls), sync.MAX_REPAIR_REQUESTS)
                # Once restored, a further run only finds the issue closed.
                api.issues[1]["state"] = "open"
                api.calls.clear()
                self.assertEqual(self.run_sync(api)[0], 0)
                self.assertEqual(self.patches(api), [{"state": "closed"}])

    def test_a_racing_assignment_over_the_final_clearing_put_back_is_restored_on_retry(self):
        for numbered in (False, True):
            with self.subTest(numbered=numbered):
                self.numbered = numbered
                # The maintainer assigns, then removes, then assigns again while the sync restores.
                api = self.final_race(lambda api: api.maintainer_clears(),
                                      hooks=[(lambda m, p, d: m == "PATCH" and d == {"milestone": None},
                                              lambda api: api.maintainer_assigns(10, "third", numbered))])
                result, messages = self.run_sync(api)
                self.assert_left_open(api, result, messages)
                self.assertEqual(self.patches(api), [
                    {"milestone": 4}, {"milestone": 8}, {"milestone": 9}, {"milestone": None}])
                self.assertEqual(api.issues[1]["milestone"], None)
                api.hooks.clear()
                api.calls.clear()
                self.assertEqual(self.run_sync(api)[0], 0)
                self.assertEqual(api.issues[1], issue(state="closed", milestone={"number": 10}))
                self.assertEqual(self.patches(api), [{"milestone": 10}, {"state": "closed"}])
                self.assertLessEqual(len(api.calls), sync.MAX_REPAIR_REQUESTS)

    def test_pending_repair_retries_every_request_budget_boundary(self):
        complete = self.pending_repair_api()
        self.assertEqual(self.run_sync(complete)[0], 0)
        for cap in range(1, len(complete.calls) + 1):
            with self.subTest(cap=cap):
                api = self.pending_repair_api()
                with patch.object(sync, "MAX_REQUESTS", cap):
                    result, messages = self.run_sync(api)
                self.assertEqual(len(api.calls), cap)
                self.assertEqual(result, int(cap < len(complete.calls)))
                if result:
                    self.assert_left_open(api, result, messages)
                    self.assertIn("request budget exhausted", " ".join(messages))
                api.calls.clear()
                self.assertEqual(self.run_sync(api)[0], 0)
                self.assertEqual(api.issues[1], issue(state="closed", milestone={"number": 9}))
                self.assertEqual(len(self.restore_comments(api)), 2)

    def test_pending_repair_leaves_a_later_maintainer_choice_alone(self):
        for removed in (False, True):
            with self.subTest(removed=removed):
                api = self.pending_repair_api()
                if removed:
                    api.maintainer_clears()
                else:
                    api.maintainer_assigns(10, "third")
                result, messages = self.run_sync(api)
                self.assertEqual(result, 0)
                self.assertEqual(self.patches(api), [{"state": "closed"}])
                self.assertEqual(len(self.restore_comments(api)), 1)
                if removed:
                    self.assertIn("WARNING #1: maintainer changed the milestone after restoration; "
                                  "skipping inheritance", messages)

    def test_pending_repair_guard_preserves_a_concurrent_choice(self):
        api = self.pending_repair_api(hooks=[(
            lambda m, p, d: m == "POST" and sync.title_digest("later") in d["body"],
            lambda api: api.maintainer_assigns(10, "third"))])
        result, messages = self.run_sync(api)
        self.assertEqual(result, 0)
        self.assertEqual(api.issues[1], issue(milestone={"number": 10}))
        self.assertEqual(self.patches(api), [])
        self.assertIn("milestone changed before restoring", " ".join(messages))
        api.hooks.clear()
        self.assertEqual(self.run_sync(api)[0], 0)
        self.assertEqual(self.patches(api), [{"state": "closed"}])

    def test_pending_repair_is_recovered_even_if_the_pull_milestone_was_removed(self):
        api = self.pending_repair_api()
        api.pulls[LOOKUP][0]["milestone"] = None
        self.assertEqual(self.run_sync(api)[0], 0)
        self.assertEqual(api.issues[1], issue(state="closed", milestone={"number": 9}))

    def test_forged_marker_does_not_claim_a_pending_repair(self):
        api = self.pending_repair_api()
        api.comments[COMMENTS][1]["user"]["login"] = "maintainer"
        self.assertEqual(self.run_sync(api)[0], 0)
        self.assertEqual(self.patches(api), [{"state": "closed"}])

    def test_pending_repair_scan_and_lookup_failures_leave_the_issue_open(self):
        for path in (COMMENTS, EVENTS, MILESTONES):
            for error in (sync.ApiError("partial read"), sync.ApiError("deadline expired")):
                with self.subTest(path=path, error=error):
                    api = self.pending_repair_api(failures={("GET", path): error})
                    self.assert_left_open(api, *self.run_sync(api))
                    self.assertEqual(self.patches(api), [])
        for milestones in ([], [{"number": 9, "title": "later"}],
                           [{"number": 9, "title": "later"}, {"number": 8, "title": "maintainer"},
                            {"number": 10, "title": "maintainer"}], [{}]):
            with self.subTest(milestones=milestones):
                api = self.pending_repair_api()
                api.milestones = milestones
                self.assert_left_open(api, *self.run_sync(api))
                self.assertEqual(self.patches(api), [])

    def test_a_refused_restore_leaves_a_marker_that_explains_nothing_later(self):
        api = MilestoneRaceApi(hooks=[(
            lambda m, p, d: m == "POST" and "devel-issue-sync:restore" in d["body"],
            lambda api: api.maintainer_assigns())])
        result, messages = self.run_sync(api)
        self.assertEqual(result, 0)
        self.assertEqual(self.patches(api), [{"milestone": 4}])
        markers = self.restore_markers(api)
        self.assertEqual(len(markers), 1)
        # A later sync assignment of the marked title over the maintainer's "later" is
        # a fresh overwrite, not the restoration the refused intent promised.
        history = api.served_events(EVENTS) + [milestone_event(
            "milestoned", "maintainer", sync.LANDING_AUTHOR,
            id=max(item["id"] for item in api.served_events(EVENTS)) + 1)]
        self.assertEqual(sync.replaced_milestone(history, "maintainer", None, markers),
                         {"title": "later"})

    def test_inheritance_after_a_refused_restore_keeps_the_marked_milestone(self):
        def assign_later(api):
            api.events[EVENTS].append(milestone_event("demilestoned", "v0.3.2"))
            api.maintainer_assigns()

        api = MilestoneRaceApi(hooks=[(
            lambda m, p, d: m == "POST" and "devel-issue-sync:restore" in d["body"],
            assign_later)])
        api.next_event_id = 0
        result, messages = self.run_sync(api)
        self.assertEqual(result, 0)
        self.assertEqual(api.issues[1], issue(milestone={"number": 9}))
        self.assertEqual(self.patches(api), [{"milestone": 4}])
        self.assertIn("milestone changed before restoring", " ".join(messages))
        markers = [(3, sync.title_digest("maintainer"))]
        self.assertEqual(self.restore_markers(api), markers)
        self.assertTrue(any(comment["body"] == COMMENT for comment in api.comments[COMMENTS]))

        api.hooks.clear()
        api.race = False
        api.events[EVENTS].append(milestone_event("demilestoned", "later"))
        api.issues[1]["milestone"] = None
        api.pulls[LOOKUP][0]["milestone"] = {"number": 8, "title": "maintainer"}
        api.calls.clear()
        result, messages = self.run_sync(api)
        self.assertEqual(result, 0)
        self.assertEqual(api.issues[1], issue(state="closed", milestone={"number": 8}))
        self.assertEqual(self.patches(api), [{"milestone": 8}, {"state": "closed"}])
        self.assertFalse(any(message.startswith("WARNING") for message in messages))
        self.assertEqual(self.restore_markers(api), markers)
        self.assertEqual([item["id"] for item in api.served_events(EVENTS)], list(range(1, 8)))

    def refused_restoration_api(self, **kwargs):
        """Restoration of "maintainer" refused (a maintainer assigns "later"), then removed."""
        def assign_later(api):
            api.events[EVENTS].append(milestone_event("demilestoned", "v0.3.2"))
            api.maintainer_assigns()

        api = MilestoneRaceApi(hooks=[(
            lambda m, p, d: m == "POST" and "devel-issue-sync:restore" in d["body"],
            assign_later)], **kwargs)
        api.next_event_id = 0
        self.assertEqual(self.run_sync(api)[0], 0)
        self.assertEqual(api.issues[1], issue(milestone={"number": 9}))
        api.hooks.clear()
        api.race = False
        api.events[EVENTS].append(milestone_event("demilestoned", "later"))
        api.issues[1]["milestone"] = None
        api.pulls[LOOKUP][0]["milestone"] = {"number": 8, "title": "maintainer"}
        api.calls.clear()
        return api

    def test_an_inheritance_whose_close_failed_is_not_cleared_by_an_abandoned_restoration(self):
        api = self.refused_restoration_api()
        markers = self.restore_markers(api)
        self.assertEqual(len(markers), 1)
        # The later run inherits the very milestone the refused restoration named,
        # then fails to close. Its retry has no baseline: the milestone exists.
        api.close_error = sync.ApiError("close unavailable")
        result, messages = self.run_sync(api)
        self.assertEqual(result, 1)
        self.assertEqual(self.patches(api), [{"milestone": 8}, {"state": "closed"}])
        self.assertEqual(api.issues[1], issue(milestone={"number": 8}))
        api.calls.clear()
        result, messages = self.run_sync(api)
        self.assertEqual(result, 0)
        self.assertEqual(api.issues[1], issue(state="closed", milestone={"number": 8}))
        self.assertEqual(self.patches(api), [{"state": "closed"}])
        self.assertFalse(any(message.startswith("WARNING") for message in messages))
        self.assertEqual(self.restore_markers(api), markers)
        # The inheritance left its own marker, which later readings of the history use.
        recorded = sync.issue_markers("/issues/1", api)
        self.assertEqual(recorded.restorations, markers)
        self.assertEqual(len(recorded.inheritances), 1)
        self.assertEqual(recorded.inheritances[0][1], markers[0][1])
        history = api.served_events(EVENTS)
        self.assertIsNone(sync.replay_repairs(history, markers, None, recorded.inheritances).pending)
        self.assertIsNone(sync.replaced_milestone(history, "maintainer", None, markers,
                                                  recorded.inheritances))
        # Without that marker the same history is read as the restoration it resembles.
        self.assertIsNotNone(sync.replay_repairs(history, markers).pending)

    def test_the_inheritance_marker_is_written_once_and_only_for_a_marked_title(self):
        def inherit_comments(api):
            return [comment["body"] for comment in api.comments.get(COMMENTS, [])
                    if "devel-issue-sync:inherit" in comment["body"]]

        # An earlier restoration of the same title: the write is preceded by one marker,
        # and a failed PATCH leaves it for the retry to reuse rather than repeat.
        api = self.refused_restoration_api()
        patch_failure = sync.ApiError("write unavailable")
        api.failures[("PATCH", "/issues/1")] = patch_failure
        self.assertEqual(self.run_sync(api)[0], 1)
        self.assertEqual(len(inherit_comments(api)), 1)
        del api.failures[("PATCH", "/issues/1")]
        self.assertEqual(self.run_sync(api)[0], 0)
        self.assertEqual(len(inherit_comments(api)), 1)
        self.assertEqual(api.issues[1], issue(state="closed", milestone={"number": 8}))
        match = sync.INHERIT_MARKER.search(inherit_comments(api)[0])
        self.assertEqual(match[2], sync.title_digest("maintainer"))
        # No restoration marker names the title: the inheritance needs no marker.
        api = MilestoneRaceApi(race=False, close_error=sync.ApiError("close unavailable"))
        self.assertEqual(self.run_sync(api)[0], 1)
        self.assertEqual(self.run_sync(api)[0], 0)
        self.assertEqual(inherit_comments(api), [])
        self.assertEqual(api.issues[1], issue(state="closed", milestone={"number": 4}))

    def test_a_later_restoration_still_follows_its_own_marker_over_an_inheritance_marker(self):
        history = [milestone_event("milestoned", "maintainer", "maintainer", id=1),
                   milestone_event("demilestoned", "maintainer", sync.LANDING_AUTHOR, id=3),
                   milestone_event("milestoned", "v0.3.2", sync.LANDING_AUTHOR, id=4)]
        inheritance = [(2, sync.title_digest("v0.3.2"))]
        # The restoration of "maintainer" over the inherited v0.3.2 follows a later marker.
        history += [milestone_event("demilestoned", "v0.3.2", sync.LANDING_AUTHOR, id=6),
                    milestone_event("milestoned", "maintainer", sync.LANDING_AUTHOR, id=7)]
        restoration = [(5, sync.title_digest("maintainer"))]
        self.assertIsNone(sync.replaced_milestone(history, "v0.3.2", 0, restoration))
        self.assertEqual(sync.replaced_milestone(history[:3], "v0.3.2", None, restoration, inheritance),
                         {"title": "maintainer"})
        self.assertIsNone(sync.replaced_milestone(history, "v0.3.2", None, restoration, inheritance))

    def test_reopen_during_the_restore_is_seen_before_closing(self):
        api = MilestoneRaceApi()
        original_request = api.request

        def request(method, path, data=None):
            result = original_request(method, path, data)
            if method == "PATCH" and data == {"milestone": 8}:
                api.events[EVENTS].append(reopened())
            return result

        api.request = request
        result, messages = self.run_sync(api)
        self.assertEqual(result, 0)
        self.assertEqual(api.issues[1], issue(milestone={"number": 8}))
        self.assertEqual(self.patches(api), [{"milestone": 4}, {"milestone": 8}])
        self.assertEqual(messages[-1], "Skipping #1: reopened after merge.")

    def test_restoration_is_not_mistaken_for_inheritance_by_a_later_run(self):
        # Inheritance of A over the maintainer's B is restored, the close fails, and
        # the pull request's milestone is then edited to B.
        api = MilestoneRaceApi(
            milestones=[{"number": 8, "title": "maintainer"}, {"number": 4, "title": "v0.3.2"}],
            close_error=sync.ApiError("close unavailable"))
        result, messages = self.run_sync(api)
        self.assertEqual(result, 1)
        self.assertEqual(api.issues[1], issue(milestone={"number": 8}))
        self.assertIn("ERROR issue #1: close unavailable", messages)
        self.assertEqual(self.patches(api), [{"milestone": 4}, {"milestone": 8}, {"state": "closed"}])
        api.race = False
        api.pulls = {LOOKUP: [pull(milestone={"number": 8, "title": "maintainer"})]}
        api.calls.clear()
        result, messages = self.run_sync(api)
        self.assertEqual(result, 0)
        self.assertEqual(api.issues[1], issue(state="closed", milestone={"number": 8}))
        self.assertEqual(self.patches(api), [{"state": "closed"}])
        self.assertFalse(any(message.startswith("WARNING") for message in messages))
        self.assertEqual(len(self.restore_comments(api)), 1)

    def test_restoration_marker_precedes_the_restore_and_is_not_duplicated_on_retry(self):
        api = MilestoneRaceApi()
        original_request = api.request
        failed = []

        def request(method, path, data=None):
            if method == "PATCH" and data == {"milestone": 8} and not failed:
                failed.append(True)
                api.calls.append((method, path, data))
                raise sync.ApiError("restore unavailable")
            return original_request(method, path, data)

        api.request = request
        result, messages = self.run_sync(api)
        self.assert_left_open(api, result, messages)
        markers = self.restore_comments(api)
        self.assertEqual(len(markers), 1)
        match = sync.RESTORE_MARKER.search(markers[0])
        self.assertEqual(match[2], sync.title_digest("maintainer"))
        # The marker names the newest event seen before the restore.
        self.assertEqual(int(match[1]), max(event["id"] for event in api.events[EVENTS]))
        kinds = [(method, data) for method, _, data in api.calls if method in ("POST", "PATCH")]
        self.assertLess(next(index for index, (method, _) in enumerate(kinds)
                             if method == "POST" and "restore" in kinds[index][1]["body"]),
                        kinds.index(("PATCH", {"milestone": 8})))
        api.calls.clear()
        self.assertEqual(self.run_sync(api)[0], 0)
        self.assertEqual(len(self.restore_comments(api)), 1)
        self.assertEqual(api.issues[1], issue(state="closed", milestone={"number": 8}))

    def test_restoration_markers_come_only_from_the_bot(self):
        api = MilestoneRaceApi(comments={COMMENTS: [
            landing(f"fake {sync.restoration_comment(70, 1, 'maintainer')}", login="maintainer")]})
        result, _ = self.run_sync(api)
        self.assertEqual(result, 0)
        self.assertEqual(self.patches(api)[:2], [{"milestone": 4}, {"milestone": 8}])
        self.assertEqual(len(self.restore_comments(api)), 2)

    def test_old_same_title_assignment_does_not_verify_the_current_write(self):
        old = milestone_event("milestoned", "v0.3.2", sync.LANDING_AUTHOR, id=1)
        removed = milestone_event("demilestoned", "v0.3.2", sync.LANDING_AUTHOR, id=2)
        for race in (True, False):
            for history in ([old], [old, removed]):
                for comments in (None, {COMMENTS: [landing()]}):
                    with self.subTest(race=race, history=len(history), comments=comments is not None):
                        api = MilestoneRaceApi(race=race, visible=False, comments=comments,
                                               events={EVENTS: copy.deepcopy(history)})
                        result, messages = self.run_sync(api)
                        self.assert_left_open(api, result, messages)
                        self.assertEqual(self.patches(api), [{"milestone": 4}])
                        self.assertIn("write cannot be verified", " ".join(messages))

    def test_only_the_current_write_verifies_and_restores(self):
        old = milestone_event("milestoned", "v0.3.2", sync.LANDING_AUTHOR, id=1)
        removed = milestone_event("demilestoned", "v0.3.2", sync.LANDING_AUTHOR, id=2)
        for comments in (None, {COMMENTS: [landing()]}):
            with self.subTest(comments=comments is not None):
                api = MilestoneRaceApi(comments=comments, events={EVENTS: [old, removed]})
                result, _ = self.run_sync(api)
                self.assertEqual(result, 0)
                self.assertEqual(api.issues[1], issue(state="closed", milestone={"number": 8}))
                self.assertEqual(self.patches(api),
                                 [{"milestone": 4}, {"milestone": 8}, {"state": "closed"}])

    def test_baseline_is_read_before_the_write_when_a_landing_comment_exists(self):
        api = MilestoneRaceApi(race=False, comments={COMMENTS: [landing()]})
        result, _ = self.run_sync(api)
        self.assertEqual(result, 0)
        patch_index = api.calls.index(("PATCH", "/issues/1", {"milestone": 4}))
        self.assertEqual([call for call in api.calls if call == ("GET", EVENTS, None)],
                         [("GET", EVENTS, None)] * 2)
        self.assertEqual(api.calls[patch_index - 1], ("GET", EVENTS, None))
        self.assertEqual(api.calls[patch_index + 1], ("GET", EVENTS, None))

    def test_restore_uses_the_event_milestone_number_even_when_titles_repeat(self):
        api = MilestoneRaceApi(
            race_event=milestone_event(number=8),
            milestones=[{"number": 8, "title": "maintainer"}, {"number": 9, "title": "maintainer"}])
        result, messages = self.run_sync(api)
        self.assertEqual(result, 0)
        self.assertEqual(self.patches(api), [{"milestone": 4}, {"milestone": 8}, {"state": "closed"}])
        self.assertFalse(any(path.startswith("/milestones?") for _, path, _ in api.calls))
        self.assertEqual(api.issues[1], issue(state="closed", milestone={"number": 8}))

    def test_restore_refuses_an_ambiguous_title(self):
        duplicates = [
            [{"number": 8, "title": "maintainer"}, {"number": 9, "title": "maintainer"}],
            [{"number": 9, "title": "maintainer"}, {"number": 8, "title": "maintainer"}],
            [{"number": n, "title": "other"} for n in range(20, 119)]
            + [{"number": 8, "title": "maintainer"}] + [{"number": 9, "title": "maintainer"}],
        ]
        for milestones in duplicates:
            with self.subTest(milestones=len(milestones)):
                api = MilestoneRaceApi(milestones=milestones)
                result, messages = self.run_sync(api)
                self.assert_left_open(api, result, messages)
                self.assertEqual(self.patches(api), [{"milestone": 4}])
                self.assertIn("ambiguous", " ".join(messages))
        # The duplicate on a later page is still found.
        api = MilestoneRaceApi(milestones=[{"number": n, "title": "maintainer" if n == 8 else "other"}
                                           for n in range(1, 101)]
                               + [{"number": 200, "title": "maintainer"}])
        result, messages = self.run_sync(api)
        self.assert_left_open(api, result, messages)
        self.assertIn("ambiguous", " ".join(messages))

    def test_malformed_event_milestone_number_fails_closed(self):
        for number in (0, "8", True):
            with self.subTest(number=number):
                api = MilestoneRaceApi(race_event=milestone_event(number=number))
                result, messages = self.run_sync(api)
                self.assert_left_open(api, result, messages)
                self.assertEqual(self.patches(api), [{"milestone": 4}])

    def test_reopen_without_a_milestone_stops_the_final_scan(self):
        # Every later page is full; reading them all would exhaust the page cap.
        events = {EVENTS.replace("&page=1", f"&page={page}"): [{"event": "labeled"}] * 100
                  for page in range(1, sync.MAX_COMMENT_PAGES + 1)}
        events[EVENTS] = [reopened()] + [{"event": "labeled"}] * 99
        api = FakeApi(comments={COMMENTS: [landing()]}, events=events)
        result, messages = MilestoneVerificationTests.run_sync(self, api)
        self.assertEqual(result, 0)
        self.assertEqual(api.issues[1]["state"], "open")
        self.assertEqual(messages[-1], "Skipping #1: reopened after merge.")
        self.assertEqual([call for call in api.calls if call[1].startswith("/issues/1/events")],
                         [("GET", EVENTS, None)])
        self.assertEqual(self.patches(api), [])

    def test_reopen_with_a_milestone_still_reads_the_whole_history(self):
        api = MilestoneRaceApi(comments={COMMENTS: [landing()]})
        original_request = api.request

        def request(method, path, data=None):
            if method == "GET" and path == EVENTS and any(
                    call[:3] == ("PATCH", "/issues/1", {"milestone": 4}) for call in api.calls):
                api.events[EVENTS].insert(0, reopened())
            return original_request(method, path, data)

        api.request = request
        result, _ = self.run_sync(api)
        self.assertEqual(result, 0)
        self.assertEqual(api.issues[1], issue(milestone={"number": 8}))


class ParsingTests(unittest.TestCase):
    def test_distinct_fence_marker_preserves_default_masking(self):
        body = "Closes `#1` and #2\n```\nCloses #3\n```\nCloses #4\0\n"
        expected = "Closes \0 and #2\n\0\n\0\n\0\nCloses #4\ufffd\n"
        self.assertEqual(sync.visible_body(body), expected)
        self.assertEqual(sync.visible_body(body, fence_mark="\x01"),
                         "Closes \0 and #2\n\x01\n\x01\n\x01\nCloses #4\ufffd\n")
        self.assertEqual(sync.closing_issues(body), [4])
        self.assertEqual(sync.visible_body("Closes #1\x01\0", fence_mark="\x01"),
                         "Closes #1\ufffd\ufffd")

    def test_mask_fences_leaves_inline_text_for_the_caller(self):
        body = "a `#1` <!-- `x\n```\nCloses #3\n```\nb `#2`"
        self.assertEqual(sync.mask_fences(body, "\x01"), "a `#1` <!-- `x\n\x01\n\x01\n\x01\nb `#2`")

    def test_keywords_case_boundaries_multiple_and_deduplication(self):
        self.assertEqual(sync.closing_issues(
            "FIXES #1, cLoSeS\t#2; Resolves\n#3; fixes #1; encloses #4; fixed #5; closes #0006"),
            [1, 2, 3, 6])

    def test_colon_forms_accept_optional_whitespace_but_require_a_separator(self):
        self.assertEqual(sync.closing_issues(
            "Closes: #42; fixes:#7; resolves :#8; CLOSES : #9; fixes #10; closes\t#11; "
            "closes#12; fixes:other/repository#13; resolves: owner/repository#14; "
            "`closes:#15`; encloses:#16"), [42, 7, 8, 9, 10, 11])

    def test_cross_repository_and_unrelated_references(self):
        self.assertEqual(sync.closing_issues(
            "fixes other/repository#1; closes owner/repository#2; resolves #3; #4; "
            "fixes https://github.com/owner/repository/issues/5; closes #6"), [3, 6])

    def test_keyword_boundaries_and_whitespace_follow_unicode_regex_semantics(self):
        self.assertEqual(sync.closing_issues("préfixes #1; fixes\u00a0#2; resolves #٣"), [2, 3])

    def test_code_spans_with_equal_delimiters_multiline_and_unmatched_runs(self):
        cases = [
            ("`closes #1` fixes #2", [2]),
            ("``literal ` closes #1`` resolves #2", [2]),
            ("```closes #1``` fixes #2", [2]),
            ("`code\nfixes #1\n` closes #2", [2]),
            ("unmatched ` closes #1", [1]),
            ("closes `literal` #1; fixes #2", [2]),
            ("clo`literal`ses #1; fixes #2", [2]),
            ("``closes #1` fixes #2`` resolves #3", [3]),
            (r"\`closes #1\` fixes #2", [1, 2]),
            (r"\\`closes #1` fixes #2", [2]),
            (r"`code\` closes #1", [1]),
            (r"\``closes #1` fixes #2", [2]),
            (r"\```closes #1`` fixes #2", [2]),
            (r"`code\`` closes #1` fixes #2", [2]),
            ("`unmatched\n\ncloses #1 `other`", [1]),
            ("`unmatched\r\n \t\r\ncloses #1 `other`", [1]),
            ("closes\n\n#1", [1]),
            ("`literal\0closes #1` fixes #2", [2]),
        ]
        for body, expected in cases:
            with self.subTest(body=body):
                self.assertEqual(sync.closing_issues(body), expected)

    def test_fences_indentation_quotes_longer_closers_and_unclosed_blocks(self):
        cases = [
            ("```python\ncloses #1\n```\nfixes #2", [2]),
            ("~~~text\nresolves #1\n~~~\nfixes #2", [2]),
            ("  ````\nfixes #1\n```\ncloses #2\n`````\ncloses #3", [3]),
            ("> ```\n> fixes #1\n> ```\ncloses #2", [2]),
            ("- ~~~\n  fixes #1\n  ~~~\ncloses #2", [2]),
            ("1. ````\n   fixes #1\n   `````\ncloses #2", [2]),
            ("- - ~~~\n    fixes #1\n    ~~~\ncloses #2", [2]),
            ("```\nfixes #1\n~~~\ncloses #2", []),
            ("~~~\nfixes #1\n~~~ trailing\ncloses #2\n~~~\nfixes #3", [3]),
            ("fixes\n```\ncode\n```\n#1; closes #2", [2]),
            ("`unmatched\n```\nfixes #1\n```\ncloses #2 `unmatched", [2]),
            ("~~~\r\nfixes #1\r\n~~~\r\ncloses\r\n#2", [2]),
        ]
        for body, expected in cases:
            with self.subTest(body=body):
                self.assertEqual(sync.closing_issues(body), expected)

    def test_closing_fence_requires_at_most_three_spaces_same_character_and_length(self):
        for character in ("`", "~"):
            for indentation, expected in (("", [42]), ("   ", [42]), ("    ", []), ("\t", [])):
                for newline in ("\n", "\r\n", "\r"):
                    body = (character * 3 + newline + indentation + character * 3
                            + newline + "closes #42")
                    with self.subTest(character=character, indentation=repr(indentation), newline=repr(newline)):
                        self.assertEqual(sync.closing_issues(body), expected)
            for closer, expected in ((character * 2, []), (character * 4, [42]),
                                     (character * 3 + " trailing", []),
                                     (("~" if character == "`" else "`") * 3, [])):
                with self.subTest(closer=closer):
                    self.assertEqual(sync.closing_issues(character * 3 + "\n" + closer + "\ncloses #42"), expected)

    def test_fence_quote_spacing_and_container_indentation_are_independent(self):
        for opening in ("> ", ">", "   > "):
            for closing in ("> ", ">", "   >"):
                with self.subTest(opening=opening, closing=closing):
                    self.assertEqual(sync.closing_issues(
                        opening + "```\n> closes #1\n" + closing + "```\ncloses #42"), [42])
        for prefix, content_prefix in (("> > ", ">> "), ("> - ", ">   "), ("- - ", "    ")):
            for indentation, expected in (("   ", [42]), ("    ", [])):
                with self.subTest(prefix=prefix, indentation=repr(indentation)):
                    self.assertEqual(sync.closing_issues(
                        prefix + "```\n" + content_prefix + indentation + "```\n" + content_prefix
                        + "closes #42"), expected)
        self.assertEqual(sync.closing_issues("```\n> ```\ncloses #42"), [])

    def test_blank_lines_end_paragraphs_before_inline_code_matching(self):
        for blank_line in ("\n\n", "\n   \n", "\r\n\t\r\n"):
            with self.subTest(blank_line=repr(blank_line)):
                self.assertEqual(sync.closing_issues("`example" + blank_line + "closes #42 `"), [42])
        self.assertEqual(sync.closing_issues("`example\ncloses #42 `"), [])

    def test_fences_end_with_their_quote_or_list_container(self):
        cases = [
            ("> ~~~\n> example\n\ncloses #42", [42]),
            ("> ~~~\n> closes #1\ncloses #42", [42]),
            ("> ~~~\n> closes #1\n\n> closes #2", [2]),
            ("> ~~~\n>\n> closes #1\n> ~~~\ncloses #42", [42]),
            ("> > ~~~\n> > example\n> closes #42", [42]),
            ("> > ~~~\n> > closes #1\n> > closes #2", []),
            ("- ~~~\n  example\ncloses #42", [42]),
            ("- ~~~\n  closes #1\n\n  closes #2\n  ~~~\ncloses #3", [3]),
            ("1. ```\n   closes #1\ncloses #42", [42]),
            ("- - ~~~\n    closes #1\n  closes #42", [42]),
            ("> - ~~~\n>   closes #1\n> closes #42", [42]),
            ("> ~~~\n\n~~~\ncloses #1\n~~~\ncloses #42", [42]),
            ("~~~\ncloses #1\n\n> closes #2\n~~~\ncloses #42", [42]),
        ]
        for body, expected in cases:
            with self.subTest(body=body):
                self.assertEqual(sync.closing_issues(body), expected)

    def test_cap_is_first_hundred_unique_references_in_body_order(self):
        for count in (0, 99, 100, 101, 105):
            body = " ".join(f"fixes #{number} closes #{number}" for number in range(1, count + 1))
            if count > 100:
                with self.assertRaises(sync.TooManyIssues) as raised:
                    sync.closing_issues(body)
                self.assertEqual(raised.exception.issues, list(range(1, 101)))
            else:
                self.assertEqual(sync.closing_issues(body), list(range(1, count + 1)))

    def test_invalid_numbers_are_refused_before_mutation(self):
        for digits in ("0", "000", str(1 << 63), "9" * 5000):
            api = FakeApi(pulls={LOOKUP: [pull("closes #1; fixes #" + digits)]})
            with self.subTest(digits=digits[:30]):
                self.assertEqual(sync.sync_issues(event(), api, log=lambda _: None, now=NOW), 1)
            self.assertEqual(api.calls, [("GET", LOOKUP, None)])


class SyncTests(unittest.TestCase):
    def run_sync(self, api=None, payload=None, **kwargs):
        api = FakeApi() if api is None else api
        messages = []
        result = sync.sync_issues(event() if payload is None else payload, api, log=messages.append, now=NOW, **kwargs)
        return result, api, messages

    def test_close_comment_and_repeat_skip_are_idempotent(self):
        result, api, _ = self.run_sync()
        self.assertEqual(result, 0)
        self.assertEqual(api.calls, [
            ("GET", LOOKUP, None),
            ("GET", ISSUE_LIST, None),
            ("GET", "/issues/1", None),
            ("GET", COMMENTS, None),
            ("GET", EVENTS, None),
            ("POST", "/issues/1/comments", {"body": COMMENT}),
            ("GET", EVENTS, None),
            ("PATCH", "/issues/1", {"state": "closed"})])
        api.calls.clear()
        self.assertEqual(self.run_sync(api)[0], 0)
        self.assertEqual(api.calls, [("GET", LOOKUP, None), ("GET", ISSUE_LIST, None)])

    def test_existing_marker_on_open_issue_retries_patch_without_second_comment(self):
        for existing, inherited in ((None, {"number": 4, "title": "v0.3.2"}),
                                    ({"number": 8}, {"number": 4, "title": "v0.3.2"})):
            api = FakeApi({1: issue(milestone=existing)}, pulls={LOOKUP: [pull(milestone=inherited)]},
                          comments={COMMENTS: [landing()]})
            result, api, _ = self.run_sync(api)
            self.assertEqual(result, 0)
            self.assertFalse(any(method == "POST" for method, _, _ in api.calls))
            self.assertEqual(api.issues[1]["state"], "closed")
            self.assertEqual(api.issues[1]["milestone"], 4 if existing is None else existing)
            self.assertEqual([data for method, _, data in api.calls if method == "PATCH"],
                             ([{"milestone": 4}] if existing is None else []) + [{"state": "closed"}])
            self.assertEqual(api.calls[-1], ("PATCH", "/issues/1", {"state": "closed"}))

    def test_failed_patch_rerun_reuses_persisted_marker(self):
        api = FakeApi(failures={("PATCH", "/issues/1"): sync.ApiError("offline")})
        result, api, messages = self.run_sync(api)
        self.assertEqual(result, 1)
        self.assertIn("offline", " ".join(messages))
        self.assertEqual(api.issues[1]["state"], "open")
        self.assertEqual(api.comments[COMMENTS], [landing()])
        api.failures.clear()
        self.assertEqual(self.run_sync(api)[0], 0)
        self.assertEqual(api.issues[1]["state"], "closed")
        self.assertEqual(sum(method == "POST" for method, _, _ in api.calls), 1)

    def test_deliberate_reopen_after_landing_is_left_open(self):
        for events, closes in (([reopened()], False),
                               ([{"event": "closed", "created_at": "2026-11-30T12:10:00Z"}, reopened(LANDED_AT)], False),
                               ([reopened("2026-11-30T11:59:59Z")], True),
                               ([{"event": "closed", "created_at": "2026-11-30T12:10:00Z"},
                                 {"event": "labeled", "created_at": "2026-11-30T12:20:00Z"}], True),
                               ([], True)):
            with self.subTest(events=events):
                api = FakeApi(comments={COMMENTS: [landing()]}, events={EVENTS: events})
                result, api, messages = self.run_sync(api)
                self.assertEqual(result, 0)
                self.assertEqual(api.issues[1]["state"], "closed" if closes else "open")
                self.assertEqual(any(method == "PATCH" for method, _, _ in api.calls), closes)
                self.assertFalse(any(method == "POST" for method, _, _ in api.calls))
                if not closes:
                    self.assertIn("reopened after merge", " ".join(messages))

    def test_reopen_after_merge_without_current_landing_comment_is_left_open(self):
        for events, closes in (([reopened()], False), ([reopened(LANDED_AT)], False),
                               ([reopened("2026-11-30T11:59:59Z")], True),
                               ([{"event": "closed", "created_at": "2026-11-30T12:30:00Z"}], True),
                               ([], True)):
            for comments in ([], [landing(body=COMMENT.replace("#70", "#69").replace("pr=70", "pr=69"))]):
                with self.subTest(events=events, comments=comments):
                    api = FakeApi(comments={COMMENTS: comments}, events={EVENTS: events})
                    result, api, messages = self.run_sync(api)
                    self.assertEqual(result, 0)
                    self.assertEqual(api.issues[1]["state"], "closed" if closes else "open")
                    self.assertEqual(any(method == "POST" for method, _, _ in api.calls), closes)
                    self.assertEqual(any(method == "PATCH" for method, _, _ in api.calls), closes)
                    if not closes:
                        self.assertEqual(api.calls, [("GET", LOOKUP, None), ("GET", ISSUE_LIST, None),
                                                     ("GET", "/issues/1", None), ("GET", COMMENTS, None),
                                                     ("GET", EVENTS, None)])
                        self.assertEqual(messages, ["Skipping #1: reopened after merge."])

    def test_reopen_during_comment_post_is_left_open(self):
        class Reopening(FakeApi):
            def request(self, method, path, data=None):
                result = super().request(method, path, data)
                if method == "POST":
                    self.events.setdefault(EVENTS, []).append(reopened(timestamp))
                return result

        for timestamp, closes in ((LANDED_AT, False), ("2026-11-30T12:00:01Z", False),
                                  ("2026-11-30T11:59:59Z", True)):
            with self.subTest(timestamp=timestamp):
                result, api, messages = self.run_sync(Reopening())
                self.assertEqual(result, 0)
                self.assertEqual(api.issues[1]["state"], "closed" if closes else "open")
                self.assertEqual(api.comments[COMMENTS], [landing()])
                self.assertEqual(any(method == "PATCH" for method, _, _ in api.calls), closes)
                self.assertEqual(api.calls[4:7], [("GET", EVENTS, None),
                                                 ("POST", "/issues/1/comments", {"body": COMMENT}),
                                                 ("GET", EVENTS, None)])
                if not closes:
                    self.assertEqual(messages, ["Skipping #1: reopened after merge."])

    def test_reopen_during_milestone_reread_is_left_open(self):
        # The re-read happens after the last event scan of the earlier phases.
        # The final scan must follow it, immediately before the close.
        class Reopening(FakeApi):
            def request(self, method, path, data=None):
                result = super().request(method, path, data)
                if method == "GET" and path == "/issues/1":
                    reads = sum(call[:2] == ("GET", "/issues/1") for call in self.calls)
                    if reads == 2:
                        self.events.setdefault(EVENTS, []).append(reopened(timestamp))
                return result

        for existing_comment in (False, True):
            for timestamp, closes in (("2026-11-30T12:00:01Z", False), (LANDED_AT, False),
                                      ("2026-11-30T11:59:59Z", True)):
                with self.subTest(existing_comment=existing_comment, timestamp=timestamp):
                    api = Reopening(pulls={LOOKUP: [pull(milestone={"number": 4, "title": "v0.3.2"})]},
                                    comments={COMMENTS: [landing()]} if existing_comment else None)
                    result, api, messages = self.run_sync(api)
                    self.assertEqual(result, 0)
                    self.assertEqual(api.issues[1]["state"], "closed" if closes else "open")
                    self.assertEqual([data for method, _, data in api.calls if method == "PATCH"],
                                     [{"milestone": 4}] + ([{"state": "closed"}] if closes else []))
                    self.assertEqual(api.issues[1]["milestone"], 4)
                    self.assertEqual(api.calls[-1][0], "PATCH" if closes else "GET")
                    self.assertEqual(api.calls[-1][1], "/issues/1" if closes else EVENTS)
                    self.assertEqual(sum(method == "POST" for method, _, _ in api.calls),
                                     int(not existing_comment))
                    if not closes:
                        self.assertEqual(messages, ["Skipping #1: reopened after merge."])

    def test_invalid_post_timestamp_fails_closed_and_retry_reuses_comment(self):
        class InvalidTimestamp(FakeApi):
            def request(self, method, path, data=None):
                result = super().request(method, path, data)
                if method == "POST":
                    return response
                return result

        for response in ({}, {"created_at": None}, {"created_at": 1}, {"created_at": "yesterday"},
                         {"created_at": "2026-02-30T12:00:00Z"}):
            with self.subTest(response=response):
                result, api, messages = self.run_sync(InvalidTimestamp())
                self.assertEqual(result, 1)
                self.assertEqual(api.issues[1]["state"], "open")
                self.assertEqual(api.comments[COMMENTS], [landing()])
                self.assertFalse(any(method == "PATCH" for method, _, _ in api.calls))
                self.assertIn("ERROR issue #1", " ".join(messages))
                self.assertEqual(self.run_sync(api)[0], 0)
                self.assertEqual(api.issues[1]["state"], "closed")
                self.assertEqual(sum(method == "POST" for method, _, _ in api.calls), 1)

    def test_merge_time_is_the_reopen_cutoff_during_delayed_comment_post(self):
        comment_time = "2026-11-30T12:05:00Z"

        class LaterComment(FakeApi):
            def request(self, method, path, data=None):
                result = super().request(method, path, data)
                if method == "POST":
                    result["created_at"] = comment_time
                    self.events[EVENTS] = [reopened(timestamp)]
                return result

        for timestamp, closes in (("2026-11-30T11:59:59Z", True), (LANDED_AT, False),
                                  ("2026-11-30T12:02:00Z", False), (comment_time, False),
                                  ("2026-11-30T12:05:01Z", False)):
            with self.subTest(timestamp=timestamp):
                result, api, messages = self.run_sync(LaterComment())
                self.assertEqual(result, 0)
                self.assertEqual(api.issues[1]["state"], "closed" if closes else "open")
                self.assertEqual(api.comments[COMMENTS], [landing(created_at=comment_time)])
                self.assertEqual(sum(method == "POST" for method, _, _ in api.calls), 1)
                self.assertEqual(any(method == "PATCH" for method, _, _ in api.calls), closes)
                self.assertEqual(api.calls[4:7], [("GET", EVENTS, None),
                                                 ("POST", "/issues/1/comments", {"body": COMMENT}),
                                                 ("GET", EVENTS, None)])
                if not closes:
                    self.assertEqual(messages, ["Skipping #1: reopened after merge."])

    def test_merge_time_is_the_reopen_cutoff_when_retrying_delayed_comment(self):
        comment_time = "2026-11-30T12:05:00Z"
        for timestamp, closes in (("2026-11-30T11:59:59Z", True), (LANDED_AT, False),
                                  ("2026-11-30T12:02:00Z", False), (comment_time, False),
                                  ("2026-11-30T12:05:01Z", False)):
            with self.subTest(timestamp=timestamp):
                api = FakeApi(comments={COMMENTS: [landing(created_at=comment_time)]},
                              events={EVENTS: [reopened(timestamp)]})
                result, api, messages = self.run_sync(api)
                self.assertEqual(result, 0)
                self.assertEqual(api.issues[1]["state"], "closed" if closes else "open")
                self.assertEqual(any(method == "PATCH" for method, _, _ in api.calls), closes)
                self.assertFalse(any(method == "POST" for method, _, _ in api.calls))
                self.assertEqual(sum(path == EVENTS for _, path, _ in api.calls), 1)
                if not closes:
                    self.assertEqual(messages, ["Skipping #1: reopened after merge."])

    def test_same_second_reopen_stays_open_on_initial_sync_and_retries(self):
        class ReopeningOnPost(FakeApi):
            def request(self, method, path, data=None):
                result = super().request(method, path, data)
                if method == "POST":
                    self.events[EVENTS] = [reopened(result["created_at"])]
                return result

        for phase in ("merge", "existing", "post"):
            with self.subTest(phase=phase):
                api = (ReopeningOnPost() if phase == "post" else FakeApi(
                    comments={COMMENTS: [landing()]} if phase == "existing" else {},
                    events={EVENTS: [reopened(LANDED_AT)]}))
                for attempt in range(2):
                    result, api, messages = self.run_sync(api)
                    self.assertEqual(result, 0)
                    self.assertEqual(api.issues[1]["state"], "open")
                    self.assertEqual(messages, ["Skipping #1: reopened after merge."])
                    self.assertFalse(any(method == "PATCH" for method, _, _ in api.calls))
                    self.assertEqual(sum(method == "POST" for method, _, _ in api.calls), int(phase == "post"))

    def test_reopen_search_reads_every_event_page_and_fails_closed_on_errors(self):
        page_two = EVENTS.replace("&page=1", "&page=2")
        api = FakeApi(comments={COMMENTS: [landing()]},
                      events={EVENTS: [{"event": "labeled", "created_at": LANDED_AT}] * 100,
                              page_two: [reopened()]})
        result, api, _ = self.run_sync(api)
        self.assertEqual(result, 0)
        self.assertEqual(api.issues[1]["state"], "open")
        self.assertIn(("GET", page_two, None), api.calls)
        pages = {EVENTS.replace("&page=1", f"&page={page}"): [{"event": "labeled", "created_at": LANDED_AT}] * 100
                 for page in range(1, sync.MAX_COMMENT_PAGES + 1)}

        class EventsAfterPost(FakeApi):
            def request(self, method, path, data=None):
                result = super().request(method, path, data)
                if method == "POST":
                    self.events = events
                    self.failures = failures
                return result

        cases = [(pages, {}), ({EVENTS: None}, {}), ({EVENTS: {}}, {}), ({EVENTS: [None]}, {}),
                 ({EVENTS: [{"event": "labeled"}] * 101}, {}),
                 ({EVENTS: [{"event": "reopened"}]}, {}),
                 ({EVENTS: [{"event": "reopened", "created_at": "yesterday"}]}, {})]
        cases.extend(({}, {("GET", EVENTS): sync.ApiError(message)})
                     for message in ("offline", "partial read", "deadline expired"))
        for events, failures in cases:
            for phase in ("existing", "before", "after"):
                with self.subTest(events=str(events)[:80], failures=failures, phase=phase):
                    api = (EventsAfterPost() if phase == "after" else FakeApi(
                        comments={COMMENTS: [landing()]} if phase == "existing" else {},
                        events=events, failures=failures))
                    result, api, messages = self.run_sync(api)
                    self.assertEqual(result, 1)
                    self.assertEqual(api.issues[1]["state"], "open")
                    self.assertEqual(sum(method == "POST" for method, _, _ in api.calls), int(phase == "after"))
                    self.assertFalse(any(method == "PATCH" for method, _, _ in api.calls))
                    self.assertIn("ERROR issue #1", " ".join(messages))
                    if phase == "after":
                        self.assertEqual(api.comments[COMMENTS], [landing()])
                    else:
                        self.assertTrue(all(method == "GET" for method, _, _ in api.calls))

    def test_only_the_exact_bot_landing_comment_suppresses_the_explanation(self):
        forged = [landing(login="someone"), landing(login="github-actions"),
                  landing(body=COMMENT + "\nforged"), landing(body="quoted: " + COMMENT),
                  {"body": COMMENT}, {"body": COMMENT, "user": None, "created_at": LANDED_AT}]
        for comment in forged:
            with self.subTest(comment=comment):
                api = FakeApi(comments={COMMENTS: [comment]})
                result, api, _ = self.run_sync(api)
                self.assertEqual(result, 0)
                self.assertEqual(sum(method == "POST" for method, _, _ in api.calls), 1)
                self.assertEqual(api.issues[1]["state"], "closed")
        for created_at in (None, "yesterday"):
            api = FakeApi(comments={COMMENTS: [landing(created_at=created_at)]})
            result, api, _ = self.run_sync(api)
            self.assertEqual(result, 1)
            self.assertEqual(api.issues[1]["state"], "open")

    def test_milestone_or_state_changed_while_landing_is_preserved(self):
        class Racing(FakeApi):
            def __init__(self, change, **kwargs):
                super().__init__(**kwargs)
                self.change = change

            def request(self, method, path, data=None):
                result = super().request(method, path, data)
                if method == "POST":
                    self.issues[1].update(self.change)
                return result

        for change, patched in (({"milestone": {"number": 8}}, [{"state": "closed"}]),
                                ({"state": "closed"}, []),
                                ({"milestone": None}, [{"milestone": 4}, {"state": "closed"}])):
            with self.subTest(change=change):
                api = Racing(change, pulls={LOOKUP: [pull(milestone={"number": 4, "title": "v0.3.2"})]})
                result, api, _ = self.run_sync(api)
                self.assertEqual(result, 0)
                patches = [data for method, _, data in api.calls if method == "PATCH"]
                self.assertEqual(patches, patched)

    def test_maintainer_milestone_during_final_reopen_scan_is_preserved(self):
        class Racing(FakeApi):
            assigned_at = None

            def request(self, method, path, data=None):
                reads = sum(call[:2] == ("GET", "/issues/1") for call in self.calls)
                patched = any(call[0] == "PATCH" for call in self.calls)
                if (method == "GET" and path == EVENTS and reads == 2 and patched
                        and self.assigned_at is None):
                    self.issues[1]["milestone"] = {"number": 8}
                    self.assigned_at = len(self.calls)
                return super().request(method, path, data)

        for existing_comment in (False, True):
            with self.subTest(existing_comment=existing_comment):
                api = Racing(pulls={LOOKUP: [pull(milestone={"number": 4, "title": "v0.3.2"})]},
                             comments={COMMENTS: [landing()]} if existing_comment else None)
                result, api, _ = self.run_sync(api)
                self.assertEqual(result, 0)
                self.assertIsNotNone(api.assigned_at)
                self.assertFalse(any(method == "PATCH" and data.get("milestone") == 4
                                     for method, _, data in api.calls[api.assigned_at:]))
                self.assertEqual(api.issues[1], issue(state="closed", milestone={"number": 8}))
                self.assertEqual(api.calls[-1], ("PATCH", "/issues/1", {"state": "closed"}))
                self.assertEqual(sum(method == "POST" for method, _, _ in api.calls),
                                 int(not existing_comment))

    def test_maintainer_milestone_before_reread_is_preserved(self):
        class Racing(FakeApi):
            def request(self, method, path, data=None):
                result = super().request(method, path, data)
                if method == "GET" and path == "/issues/1":
                    self.issues[1]["milestone"] = {"number": 8}
                return result

        for existing_comment in (False, True):
            with self.subTest(existing_comment=existing_comment):
                api = Racing(pulls={LOOKUP: [pull(milestone={"number": 4, "title": "v0.3.2"})]},
                             comments={COMMENTS: [landing()]} if existing_comment else None)
                result, api, _ = self.run_sync(api)
                self.assertEqual(result, 0)
                self.assertEqual(api.issues[1], issue(state="closed", milestone={"number": 8}))
                self.assertEqual([data for method, _, data in api.calls if method == "PATCH"],
                                 [{"state": "closed"}])
                self.assertEqual(sum(call == ("GET", "/issues/1", None) for call in api.calls), 2)
                self.assertEqual(api.calls[-1], ("PATCH", "/issues/1", {"state": "closed"}))

    def test_failed_milestone_patch_leaves_issue_open_and_retries(self):
        class FailingMilestone(FakeApi):
            fail_milestone = True

            def request(self, method, path, data=None):
                if method == "PATCH" and "milestone" in data and self.fail_milestone:
                    self.calls.append((method, path, copy.deepcopy(data)))
                    raise sync.ApiError("milestone unavailable")
                return super().request(method, path, data)

        api = FailingMilestone(pulls={LOOKUP: [pull(milestone={"number": 4, "title": "v0.3.2"})]})
        result, api, messages = self.run_sync(api)
        self.assertEqual(result, 1)
        self.assertEqual(api.issues[1], issue())
        self.assertEqual([data for method, _, data in api.calls if method == "PATCH"],
                         [{"milestone": 4}])
        self.assertEqual(api.calls[-1], ("PATCH", "/issues/1", {"milestone": 4}))
        self.assertEqual(messages, ["ERROR issue #1: milestone unavailable"])
        self.assertEqual(api.comments[COMMENTS], [landing()])
        api.fail_milestone = False
        api.calls.clear()
        self.assertEqual(self.run_sync(api)[0], 0)
        self.assertEqual(api.issues[1], issue(state="closed", milestone=4))
        self.assertEqual([data for method, _, data in api.calls if method == "PATCH"],
                         [{"milestone": 4}, {"state": "closed"}])
        self.assertFalse(any(method == "POST" for method, _, _ in api.calls))
        self.assertEqual(api.calls[-1], ("PATCH", "/issues/1", {"state": "closed"}))

    def test_failed_close_retries_without_inheriting_milestone_again(self):
        class FailingClose(FakeApi):
            fail_close = True

            def request(self, method, path, data=None):
                if method == "PATCH" and data == {"state": "closed"} and self.fail_close:
                    self.calls.append((method, path, copy.deepcopy(data)))
                    raise sync.ApiError("close unavailable")
                result = super().request(method, path, data)
                if method == "PATCH" and "milestone" in data:
                    # Issue GETs return a milestone object rather than the PATCH number.
                    self.issues[1]["milestone"] = {"number": data["milestone"]}
                return result

        api = FailingClose(pulls={LOOKUP: [pull(milestone={"number": 4, "title": "v0.3.2"})]})
        result, api, messages = self.run_sync(api)
        self.assertEqual(result, 1)
        self.assertEqual(api.issues[1], issue(milestone={"number": 4}))
        self.assertEqual([data for method, _, data in api.calls if method == "PATCH"],
                         [{"milestone": 4}, {"state": "closed"}])
        self.assertEqual(messages, ["ERROR issue #1: close unavailable"])
        api.fail_close = False
        api.calls.clear()
        self.assertEqual(self.run_sync(api)[0], 0)
        self.assertEqual(api.issues[1], issue(state="closed", milestone={"number": 4}))
        self.assertEqual([data for method, _, data in api.calls if method == "PATCH"],
                         [{"state": "closed"}])
        self.assertFalse(any(method == "POST" for method, _, _ in api.calls))
        self.assertEqual(api.calls[-1], ("PATCH", "/issues/1", {"state": "closed"}))

    def test_malformed_reference_fails_only_its_own_pull_request(self):
        later = {**pull("closes #2"), "number": 71, "merge_commit_sha": OTHER_SHA}
        for body in ("closes #0", "fixes #" + "9" * 5000):
            api = FakeApi({1: issue(), 2: issue(2)}, pulls={LOOKUP: [pull(body), later]})
            result, api, messages = self.run_sync(api)
            self.assertEqual(result, 1)
            self.assertTrue(messages[0].startswith("ERROR") and "#70" in messages[0])
            self.assertEqual(api.issues[1]["state"], "open")
            self.assertEqual(api.issues[2]["state"], "closed")
            self.assertIn(("PATCH", "/issues/2", {"state": "closed"}), api.calls)

    def test_closed_prefix_cannot_starve_outstanding_issues_within_budget(self):
        issues = {number: issue(number, state="closed") for number in range(1, 40)}
        issues[40] = issue(40)
        later = {**pull(" ".join(f"closes #{number}" for number in range(20, 39)) + " closes #40"),
                 "number": 71, "merge_commit_sha": OTHER_SHA}
        first = pull(" ".join(f"closes #{number}" for number in range(1, 20)))
        # Lookup, listing, issue, comments, two event scans, POST and PATCH;
        # closed issues do not consume individual requests.
        with patch.object(sync, "MAX_REQUESTS", 8):
            result, api, _ = self.run_sync(FakeApi(issues, pulls={LOOKUP: [first, later]}))
        self.assertEqual(result, 0)
        self.assertEqual(api.issues[40]["state"], "closed")
        self.assertEqual(len(api.calls), 8)

    def test_open_issue_list_is_paged_and_falls_back_to_reading_each_issue(self):
        issues = {number: issue(number) for number in range(1, 151)}
        api = FakeApi(issues, pulls={LOOKUP: [pull("closes #150")]})
        result, api, _ = self.run_sync(api)
        self.assertEqual(result, 0)
        self.assertIn(("GET", ISSUE_LIST.replace("&page=1", "&page=2"), None), api.calls)
        self.assertEqual(api.issues[150]["state"], "closed")
        for failures, pages in (({("GET", ISSUE_LIST): sync.ApiError("offline")}, sync.MAX_ISSUE_PAGES),
                                ({}, 1)):
            with self.subTest(failures=failures, pages=pages), patch.object(sync, "MAX_ISSUE_PAGES", pages):
                api = FakeApi({**{number: issue(number) for number in range(10, 120)},
                               1: issue(), 2: issue(2, state="closed")},
                              failures=failures, pulls={LOOKUP: [pull("closes #2 closes #1")]})
                result, api, messages = self.run_sync(api)
                self.assertEqual(result, 0)
                self.assertIn("WARNING open issue list unavailable", " ".join(messages))
                self.assertIn("Skipping #2: already closed.", messages)
                self.assertEqual(api.issues[1]["state"], "closed")

    def test_issue_listing_remains_complete_when_a_listed_issue_closes(self):
        class ClosingAfterPage(FakeApi):
            def request(self, method, path, data=None):
                result = super().request(method, path, data)
                if method == "GET" and path.startswith("/issues?") and parse_qs(urlsplit(path).query)["page"] == ["1"]:
                    self.issues[1]["state"] = "closed"
                return result

        api = ClosingAfterPage({number: issue(number) for number in range(1, 102)},
                               pulls={LOOKUP: [pull("closes #1 closes #101")]})
        result, api, messages = self.run_sync(api)
        self.assertEqual(result, 0)
        self.assertEqual(api.issues[101]["state"], "closed")
        self.assertEqual([path for _, path, _ in api.calls if path.startswith("/issues?")],
                         [ISSUE_LIST, ISSUE_LIST.replace("&page=1", "&page=2")])
        self.assertIn("Skipping #1: already closed.", messages)
        self.assertFalse(any(message.startswith("WARNING") for message in messages))
        self.assertEqual([path for method, path, _ in api.calls if method == "PATCH"], ["/issues/101"])

    def test_invalid_issue_listing_falls_back_to_individual_reads(self):
        class InvalidListing(FakeApi):
            def request(self, method, path, data=None):
                result = super().request(method, path, data)
                return response if path.startswith("/issues?") else result

        responses = [None, {}, [issue()] * 101, [None], [{}], [{"number": True, "state": "open"}],
                     [{"number": 1}], [{"number": 1, "state": None}], [{"number": 1, "state": 1}],
                     [{"number": 1, "state": []}], [{"number": 1, "state": "unknown"}]]
        for response in responses:
            with self.subTest(response=str(response)[:80]):
                result, api, messages = self.run_sync(InvalidListing())
                self.assertEqual(result, 0)
                self.assertTrue(messages[0].startswith("WARNING open issue list unavailable"))
                self.assertEqual(api.calls[2], ("GET", "/issues/1", None))
                self.assertEqual(api.issues[1]["state"], "closed")

    def test_comment_pagination_finds_marker_or_proves_it_absent(self):
        page_two = COMMENTS.replace("&page=1", "&page=2")
        for second_page, posts in (([], 1), ([landing()], 0),
                                   ([{"body": "<!-- devel-issue-sync:pr=700 -->"}], 1)):
            with self.subTest(second_page=second_page):
                api = FakeApi(comments={COMMENTS: [{"body": "unrelated"}] * 100, page_two: second_page})
                result, api, _ = self.run_sync(api)
                self.assertEqual(result, 0)
                self.assertEqual(api.calls[3:5], [("GET", COMMENTS, None), ("GET", page_two, None)])
                self.assertEqual(sum(method == "POST" for method, _, _ in api.calls), posts)
                self.assertEqual(api.issues[1]["state"], "closed")

    def test_later_comment_page_failure_never_posts_or_closes(self):
        page_two = COMMENTS.replace("&page=1", "&page=2")
        for response in (None, {}, [{}], sync.ApiError("partial read"), sync.ApiError("deadline expired")):
            failures = {("GET", page_two): response} if isinstance(response, sync.ApiError) else {}
            api = FakeApi(comments={COMMENTS: [{"body": "unrelated"}] * 100, page_two: response}, failures=failures)
            result, api, messages = self.run_sync(api)
            self.assertEqual(result, 1)
            self.assertEqual(api.issues[1]["state"], "open")
            self.assertTrue(all(method == "GET" for method, _, _ in api.calls))
            self.assertIn("ERROR issue #1", " ".join(messages))

    def test_comment_page_cap_is_visible_and_last_page_marker_is_accepted(self):
        comments = {COMMENTS.replace("&page=1", f"&page={page}"): [{"body": "unrelated"}] * 100
                    for page in range(1, sync.MAX_COMMENT_PAGES + 1)}
        for found in (False, True):
            pages = copy.deepcopy(comments)
            if found:
                pages[COMMENTS.replace("&page=1", f"&page={sync.MAX_COMMENT_PAGES}")][-1] = landing()
            result, api, messages = self.run_sync(FakeApi(comments=pages))
            self.assertEqual(result, int(not found))
            # Lookup, open list and issue, the comment pages, then events and PATCH.
            self.assertEqual(len(api.calls), 3 + sync.MAX_COMMENT_PAGES + 2 * int(found))
            self.assertEqual(api.issues[1]["state"], "closed" if found else "open")
            self.assertFalse(any(method == "POST" for method, _, _ in api.calls))
            if not found:
                self.assertIn("comments pagination cap exhausted", " ".join(messages))
                self.assertTrue(all(method == "GET" for method, _, _ in api.calls))

    def test_invalid_partial_or_oversized_comments_prevent_writes(self):
        for comments in (None, {}, [{}], [None], [{"body": None}], [{"body": 1}],
                         [{"body": "x" * (sync.MAX_BODY_CHARS + 1)}], [{"body": ""}] * 101,
                         [landing(), {}]):
            with self.subTest(comments=str(comments)[:80]):
                result, api, messages = self.run_sync(FakeApi(comments={COMMENTS: comments}))
                self.assertEqual(result, 1)
                self.assertTrue(all(method == "GET" for method, _, _ in api.calls))
                self.assertEqual(api.issues[1]["state"], "open")
                self.assertIn("ERROR issue #1", " ".join(messages))
        api = FakeApi(comments={COMMENTS: [{"body": "x" * sync.MAX_BODY_CHARS}]})
        self.assertEqual(self.run_sync(api)[0], 0)

    def test_closed_issues_and_pull_requests_never_get_writes(self):
        api = FakeApi({1: issue(state="closed"), 2: {**issue(2), "pull_request": {}}},
                      pulls={LOOKUP: [pull("closes #1 fixes #2", {"number": 4, "title": "v0.3.2"})]})
        result, api, messages = self.run_sync(api)
        self.assertEqual(result, 0)
        self.assertEqual([call[0] for call in api.calls], ["GET", "GET", "GET"])
        self.assertEqual(api.calls[2], ("GET", "/issues/2", None))
        self.assertIn("not open", messages[0])
        self.assertIn("pull request", messages[1])

    def test_milestone_inheritance_preserves_existing_milestones(self):
        for existing in (None, {"number": 8}):
            for inherited in (None, {"number": 4, "title": "v0.3.2"}):
                with self.subTest(existing=existing, inherited=inherited):
                    api = FakeApi({1: issue(milestone=existing)}, pulls={LOOKUP: [pull(milestone=inherited)]})
                    result, api, _ = self.run_sync(api)
                    self.assertEqual(result, 0)
                    inherits = existing is None and inherited is not None
                    self.assertEqual([data for method, _, data in api.calls if method == "PATCH"],
                                     ([{"milestone": 4}] if inherits else []) + [{"state": "closed"}])
                    self.assertEqual(api.calls[-1], ("PATCH", "/issues/1", {"state": "closed"}))
                    if inherits:
                        self.assertEqual(api.calls[-4:], [
                            ("GET", "/issues/1", None),
                            ("PATCH", "/issues/1", {"milestone": 4}),
                            ("GET", EVENTS, None),
                            ("PATCH", "/issues/1", {"state": "closed"})])
                    # Only inheritance re-reads the issue before its milestone PATCH.
                    rereads = [call for call in api.calls if call == ("GET", "/issues/1", None)]
                    self.assertEqual(len(rereads), 1 + int(inherits))

    def test_dry_run_prints_conditional_actions_without_issue_api_calls(self):
        for milestone in (None, {"number": 4, "title": "v0.3.2"}):
            api = FakeApi(pulls={LOOKUP: [pull(milestone=milestone)]})
            result, _, messages = self.run_sync(api, dry_run=True)
            self.assertEqual(result, 0)
            self.assertIn("DRY RUN owner/repository#1", messages[0])
            self.assertIn("skip closed issues and pull requests", messages[0])
            self.assertIn("Landed on devel in #70 (1234567890).", messages[0])
            self.assertEqual("inherit milestone 4 if missing" in messages[0], milestone is not None)
            self.assertEqual(api.calls, [("GET", LOOKUP, None)])

    def test_cap_bounds_requests_even_with_many_ignored_and_duplicate_references(self):
        body = "`closes #99` fixes other/repository#98 " * 100
        body += " ".join(f"fixes #{number} closes #{number}" for number in range(1, 106))
        api = FakeApi({number: issue(number) for number in range(1, 101)}, pulls={LOOKUP: [pull(body)]})
        result, api, messages = self.run_sync(api)
        # Naming more than a hundred issues fails the run after reconciling the first hundred.
        self.assertEqual(result, 1)
        self.assertEqual(len(api.calls), 603)
        self.assertEqual([path for method, path, _ in api.calls if method == "GET"],
                         [LOOKUP, ISSUE_LIST, ISSUE_LIST.replace("&page=1", "&page=2")]
                         + [path for number in range(1, 101)
                                                  for path in (f"/issues/{number}",
                                                               f"/issues/{number}/comments?per_page=100&page=1",
                                                               f"/issues/{number}/events?per_page=100&page=1",
                                                               f"/issues/{number}/events?per_page=100&page=1")])
        self.assertEqual({number for number, item in api.issues.items() if item["state"] == "closed"},
                         set(range(1, 101)))
        self.assertIn("more than 100 closing issues", messages[0])

    def test_batch_landing_closes_every_named_issue(self):
        # Integration batch #2905 named 36 issues; a cap of 20 left 16 open and
        # failed every run, including later merges that named no issue at all.
        numbers = range(1, 37)
        batch = pull(" ".join(f"closes #{number}" for number in numbers))
        unreferenced = {**pull("No issue is named here."), "number": 71}
        api = FakeApi({number: issue(number) for number in numbers},
                      pulls={LOOKUP: [batch, unreferenced]})
        result, api, messages = self.run_sync(api)
        self.assertEqual(result, 0, messages)
        self.assertEqual({number for number, item in api.issues.items() if item["state"] == "closed"},
                         set(numbers))
        self.assertIn("No closing issue references.", messages)

    def test_each_request_failure_fails_batch_but_other_issues_continue(self):
        class FailingRequest(FakeApi):
            def request(self, method, path, data=None):
                result = super().request(method, path, data)
                if (method, path) == failed_request and sum(
                        (verb, endpoint) == failed_request for verb, endpoint, _ in self.calls) == occurrence:
                    raise sync.ApiError("network unavailable")
                return result

        for method, path, occurrence, calls_before_next in (("GET", "/issues/1", 1, 3),
                                                           ("GET", COMMENTS, 1, 4),
                                                           ("GET", EVENTS, 1, 5),
                                                           ("POST", "/issues/1/comments", 1, 6),
                                                           ("GET", EVENTS, 2, 7),
                                                           ("PATCH", "/issues/1", 1, 8)):
            with self.subTest(method=method, path=path, occurrence=occurrence):
                failed_request = (method, path)
                # Fail writes before the fake can apply them, but select the
                # first or second event scan independently.
                api = (FailingRequest({1: issue(), 2: issue(2)},
                                     pulls={LOOKUP: [pull("fixes #1 closes #2")]})
                       if path == EVENTS else FakeApi(
                           {1: issue(), 2: issue(2)}, {(method, path): sync.ApiError("network unavailable")},
                           pulls={LOOKUP: [pull("fixes #1 closes #2")]}))
                result, api, messages = self.run_sync(api)
                self.assertEqual(result, 1)
                self.assertEqual(api.calls[calls_before_next], ("GET", "/issues/2", None))
                self.assertEqual(api.issues[2]["state"], "closed")
                self.assertIn("ERROR issue #1", messages[0])
                self.assertIn("network unavailable", messages[0])
                self.assertEqual(api.issues[1]["state"], "open")

    def test_unknown_or_partial_issue_metadata_refuses_writes_and_continues(self):
        invalid = [None, [], {}, {"number": 2}, {**issue(), "number": True}, {**issue(), "state": "unknown"},
                   {"number": 1, "state": "open"}, {**issue(), "milestone": {}},
                   {**issue(), "milestone": {"number": -1}}]
        for response in invalid:
            with self.subTest(response=response):
                api = FakeApi({1: response, 2: issue(2)}, pulls={LOOKUP: [pull("closes #1 fixes #2")]})
                result, api, _ = self.run_sync(api)
                self.assertEqual(result, 1)
                self.assertEqual([call for call in api.calls if call[1] == "/issues/1"],
                                 [("GET", "/issues/1", None)])
                self.assertEqual(api.issues[2]["state"], "closed")

    def test_empty_and_null_body_do_no_issue_api_work(self):
        for body in (None, "", "No closing references"):
            result, api, messages = self.run_sync(FakeApi(pulls={LOOKUP: [pull(body)]}))
            self.assertEqual(result, 0)
            self.assertEqual(api.calls, [("GET", LOOKUP, None)])
            self.assertEqual(messages, ["No closing issue references."])

    def test_invalid_event_metadata_refuses_all_writes(self):
        invalid = [None, [], {}, {**event(), "repository": {"full_name": "owner/../elsewhere"}}]
        for key in ("ref", "repository", "deleted", "forced"):
            payload = event()
            del payload[key]
            invalid.append(payload)
        for key, value in (("repository", {"full_name": "owner/.."}), ("repository", {"full_name": 1}),
                           ("deleted", 1), ("forced", None)):
            invalid.append({**event(), key: value})
        for payload in invalid:
            api = Mock()
            with self.subTest(payload=str(payload)[:150]), self.assertRaises(ValueError):
                sync.sync_issues(payload, api)
            api.request.assert_not_called()

    def test_maximal_body_and_issue_numbers_are_accepted(self):
        body = "x" * sync.MAX_BODY_CHARS
        api = FakeApi(pulls={LOOKUP: [pull(body)]})
        self.assertEqual(self.run_sync(api)[0], 0)
        self.assertEqual(sync.closing_issues(f"closes #{sync.MAX_NUMBER}"), [sync.MAX_NUMBER])


class PushTests(unittest.TestCase):
    def run_sync(self, payload=None, api=None):
        api = FakeApi() if api is None else api
        messages = []
        result = sync.sync_issues(event() if payload is None else payload, api, log=messages.append, now=NOW)
        return result, api, messages

    def test_push_commit_messages_do_not_supply_closing_references(self):
        payload = {**event(), "head_commit": {"message": "Closes #2"},
                   "commits": [{"id": SHA, "message": "Closes #2"}]}
        api = FakeApi({1: issue(), 2: issue(2)}, pulls={LOOKUP: [pull("Closes #1; `fixes #2`")]})
        result, api, _ = self.run_sync(payload, api)
        self.assertEqual(result, 0)
        self.assertEqual(api.issues[1]["state"], "closed")
        self.assertEqual(api.issues[2]["state"], "open")
        self.assertEqual(api.calls[0], ("GET", LOOKUP, None))

    def test_non_landed_or_foreign_pull_requests_are_ignored(self):
        for key, value in (("state", "open"), ("merged_at", None),
                           ("base", {"ref": "main", "repo": {"full_name": "owner/repository"}}),
                           ("base", {"ref": "devel", "repo": {"full_name": "other/repository"}})):
            with self.subTest(key=key, value=value):
                result, api, _ = self.run_sync(api=FakeApi(pulls={LOOKUP: [{**pull(), key: value}]}))
                self.assertEqual(result, 0)
                self.assertEqual(api.calls, [("GET", LOOKUP, None)])

    def test_other_ref_deleted_and_forced_pushes_are_logged_without_requests(self):
        cases = [{**event(), "ref": "refs/heads/main"}, {**event(), "deleted": True},
                 {**event(), "forced": True}]
        for payload in cases:
            with self.subTest(payload=str(payload)[:150]):
                result, api, messages = self.run_sync(payload)
                self.assertEqual(result, 0)
                self.assertEqual(api.calls, [])
                self.assertTrue(messages)

    def test_burst_reconciles_all_three_merges_when_event_names_only_last(self):
        pulls = [{**pull(f"closes #{number}"), "number": number + 70,
                  "merge_commit_sha": f"{number:040x}"} for number in range(1, 4)]
        payload = {**event(), "commits": [{"id": pulls[-1]["merge_commit_sha"]}],
                   "after": pulls[-1]["merge_commit_sha"]}
        api = FakeApi({number: issue(number) for number in range(1, 4)}, pulls={LOOKUP: pulls})
        result, api, _ = self.run_sync(payload, api)
        self.assertEqual(result, 0)
        self.assertEqual([api.issues[number]["state"] for number in range(1, 4)], ["closed"] * 3)
        self.assertEqual(sum(method == "POST" for method, _, _ in api.calls), 3)

    def test_commit_count_and_contents_do_not_limit_reconciliation(self):
        for commits in ([{"id": f"{number:040x}"} for number in range(100)], None, [{}]):
            result, api, _ = self.run_sync({**event(), "commits": commits, "after": "unused"})
            self.assertEqual(result, 0)
            self.assertEqual(sum(path.startswith("/pulls?") for _, path, _ in api.calls), 1)
            self.assertEqual(api.issues[1]["state"], "closed")

    def test_repeated_pages_process_same_pull_once(self):
        page_two = LOOKUP.replace("&page=1", "&page=2")
        api = FakeApi(pulls={LOOKUP: [pull()] * 100, page_two: [pull()]})
        result, api, _ = self.run_sync(api=api)
        self.assertEqual(result, 0)
        self.assertEqual(sum(method == "POST" for method, _, _ in api.calls), 1)
        self.assertEqual(sum(path.startswith("/pulls?") for _, path, _ in api.calls), 2)

    def test_pagination_reads_later_pages_and_empty_results(self):
        page_two = LOOKUP.replace("&page=1", "&page=2")
        ignored = {**pull(), "merged_at": None}
        for second_page in ([], [pull()]):
            with self.subTest(second_page=second_page):
                api = FakeApi(pulls={LOOKUP: [ignored] * 100, page_two: second_page})
                result, api, _ = self.run_sync(api=api)
                self.assertEqual(result, 0)
                self.assertEqual(api.calls[:2], [("GET", LOOKUP, None), ("GET", page_two, None)])
                self.assertEqual(api.issues[1]["state"], "closed" if second_page else "open")
        result, api, _ = self.run_sync(api=FakeApi(pulls={}))
        self.assertEqual(result, 0)
        self.assertEqual(api.calls, [("GET", LOOKUP, None)])

    def test_window_boundaries_and_old_merges_updated_recently(self):
        cutoff = NOW - timedelta(hours=sync.WINDOW_HOURS)
        for merged, expected in ((NOW, "closed"), (cutoff, "closed"),
                                 (cutoff - timedelta(seconds=1), "open")):
            timestamp = merged.strftime("%Y-%m-%dT%H:%M:%SZ")
            with self.subTest(merged=timestamp):
                api = FakeApi(pulls={LOOKUP: [{**pull(), "merged_at": timestamp}]})
                result, api, _ = self.run_sync(api=api)
                self.assertEqual(result, 0)
                self.assertEqual(api.issues[1]["state"], expected)
        old = {**pull(), "merged_at": (cutoff - timedelta(days=1)).strftime("%Y-%m-%dT%H:%M:%SZ")}
        api = FakeApi(pulls={LOOKUP: [old] * 100, LOOKUP.replace("&page=1", "&page=2"): [pull()]})
        self.assertEqual(self.run_sync(api=api)[0], 0)
        self.assertEqual(api.issues[1]["state"], "closed")

    def test_old_updated_boundary_completes_even_a_full_last_page(self):
        old = {**pull(), "merged_at": None, "updated_at": "2026-11-22T00:00:00Z"}
        pages = {LOOKUP.replace("&page=1", f"&page={page}"): [{**pull(), "merged_at": None}] * 100
                 for page in range(1, sync.MAX_PULL_PAGES + 1)}
        pages[LOOKUP.replace("&page=1", f"&page={sync.MAX_PULL_PAGES}")][-1] = old
        result, api, _ = self.run_sync(api=FakeApi(pulls=pages))
        self.assertEqual(result, 0)
        self.assertEqual(len(api.calls), sync.MAX_PULL_PAGES)
        self.assertTrue(all(method == "GET" for method, _, _ in api.calls))

    def test_full_pull_page_cap_cannot_succeed_with_incomplete_window(self):
        pages = {LOOKUP.replace("&page=1", f"&page={page}"): [pull()] * 100
                 for page in range(1, sync.MAX_PULL_PAGES + 1)}
        result, api, messages = self.run_sync(api=FakeApi(pulls=pages))
        self.assertEqual(result, 1)
        self.assertEqual(len(api.calls), sync.MAX_PULL_PAGES)
        self.assertIn("pagination cap exhausted", " ".join(messages))
        self.assertTrue(all(method == "GET" for method, _, _ in api.calls))

    def test_timestamp_failures_and_unsorted_results_prevent_writes(self):
        bad = []
        for key in ("updated_at", "merged_at"):
            for value in (False, "", "2026-11-30", "2026-02-30T12:00:00Z", "2026-11-30T12:00:00+00:00"):
                bad.append([{**pull(), key: value}])
        bad.extend(([{**pull(), "merged_at": "2026-12-01T12:00:00Z", "updated_at": "2026-12-01T12:00:00Z"}],
                    [{**pull(), "updated_at": "2026-11-29T12:00:00Z"}],
                    [{**pull(), "merged_at": None, "updated_at": "2026-11-29T12:00:00Z"}, pull()]))
        for pulls in bad:
            with self.subTest(pulls=pulls):
                result, api, messages = self.run_sync(api=FakeApi(pulls={LOOKUP: pulls}))
                self.assertEqual(result, 1)
                self.assertEqual(api.calls, [("GET", LOOKUP, None)])
                self.assertIn("ERROR discovering", " ".join(messages))

    def test_lookup_failures_or_partial_metadata_prevent_all_writes(self):
        bad_pulls = [None, {}, {**pull(), "number": True}, {**pull(), "number": -1},
                     {**pull(), "body": []}, {**pull(), "body": "x" * 65537},
                     {**pull(), "milestone": {}},
                     {**pull(), "milestone": {"number": 4}},
                     *[{**pull(), "milestone": {"number": 4, "title": title}}
                       for title in (None, 4, [], {})], {**pull(), "milestone": {"number": True}},
                     {**pull(), "base": None}, {**pull(), "base": {"ref": "devel"}},
                     {**pull(), "merge_commit_sha": None}, {**pull(), "merge_commit_sha": "abc"}]
        for key in pull():
            partial = pull()
            del partial[key]
            bad_pulls.append(partial)
        responses = [None, {}, [pull()] * 101] + [[pull(), bad] for bad in bad_pulls]
        for response in responses:
            with self.subTest(response=str(response)[:100]):
                result, api, messages = self.run_sync(api=FakeApi(pulls={LOOKUP: response}))
                self.assertEqual(result, 1)
                self.assertEqual(api.calls, [("GET", LOOKUP, None)])
                self.assertIn("ERROR discovering", messages[0])
        for error in (sync.ApiError("offline"), sync.ApiError("deadline expired"), sync.ApiError("partial read")):
            api = FakeApi(failures={("GET", LOOKUP): error})
            self.assertEqual(self.run_sync(api=api)[0], 1)
            self.assertEqual(api.calls, [("GET", LOOKUP, None)])

    def test_later_pull_page_failure_prevents_partial_reconciliation(self):
        page_two = LOOKUP.replace("&page=1", "&page=2")
        for response in (None, {}, [{}], sync.ApiError("partial read"), sync.ApiError("deadline expired")):
            failures = {("GET", page_two): response} if isinstance(response, sync.ApiError) else {}
            api = FakeApi(pulls={LOOKUP: [pull()] * 100, page_two: response}, failures=failures)
            result, api, messages = self.run_sync(api=api)
            self.assertEqual(result, 1)
            self.assertEqual(api.calls, [("GET", LOOKUP, None), ("GET", page_two, None)])
            self.assertEqual(api.issues[1]["state"], "open")
            self.assertIn("ERROR discovering", " ".join(messages))

    def test_discovery_budget_and_context_cap_refuse_before_writes(self):
        for cap in (0, 1):
            with self.subTest(cap=cap), patch.object(sync, "MAX_REQUESTS", cap):
                api = FakeApi(pulls={LOOKUP: [pull()] * 100})
                result, api, messages = self.run_sync(api=api)
                self.assertEqual(result, 1)
                self.assertLessEqual(len(api.calls), cap)
                self.assertTrue(messages)
        for count in (50, 51):
            with self.subTest(merged_pulls=count), patch.object(sync, "MAX_PULLS", 50):
                pulls = [{**pull(), "number": number} for number in range(1, count + 1)]
                result, api, messages = self.run_sync(api=FakeApi(pulls={LOOKUP: pulls}))
                self.assertEqual(result, int(count > 50))
                if count > 50:
                    self.assertIn("more than 50 merged pull requests", " ".join(messages))
                if count > 50:
                    self.assertEqual(api.calls, [("GET", LOOKUP, None)])
                else:
                    self.assertEqual(api.issues[1]["state"], "closed")

    def test_write_budget_is_shared_with_discovery(self):
        for milestone in (None, {"number": 4, "title": "v0.3.2"}):
            sequence = ["GET", "GET", "GET", "GET", "GET", "POST"]
            if milestone is not None:
                sequence += ["GET", "PATCH"]
            sequence += ["GET", "PATCH"]
            for cap in range(1, len(sequence) + 1):
                with self.subTest(milestone=milestone, cap=cap), patch.object(sync, "MAX_REQUESTS", cap):
                    api = FakeApi(pulls={LOOKUP: [pull(milestone=milestone)]})
                    result, api, messages = self.run_sync(api=api)
                    self.assertEqual(result, int(cap < len(sequence)))
                    if cap < len(sequence):
                        self.assertIn("request budget exhausted", " ".join(messages))
                    self.assertEqual([method for method, _, _ in api.calls], sequence[:cap])
                    self.assertEqual(api.issues[1]["state"], "closed" if cap == len(sequence) else "open")
                    self.assertEqual(api.issues[1]["milestone"],
                                     4 if milestone is not None and cap >= 8 else None)


class FullPagesApi(MilestoneRaceApi):
    """Page the racing issue's event history and comments, including new writes."""

    def request(self, method, path, data=None):
        if method == "GET" and "/comments?" in path:
            self.calls.append((method, path, None))
            page = int(parse_qs(urlsplit(path).query)["page"][0])
            history = [comment for p in range(1, sync.MAX_COMMENT_PAGES + 1)
                       for comment in self.comments.get(COMMENTS.replace("&page=1", f"&page={p}"), [])]
            return copy.deepcopy(history[(page - 1) * 100:page * 100])
        return super().request(method, path, data)

    def served_events(self, path):
        page = int(parse_qs(urlsplit(path).query)["page"][0])
        history = super().served_events(EVENTS)
        return history[(page - 1) * 100:page * 100]


class PagedIssuesApi(FakeApi):
    """Page flat comment and event histories independently for each issue."""

    def served_events(self, path):
        page = int(parse_qs(urlsplit(path).query)["page"][0])
        first = path.split("?")[0] + "?per_page=100&page=1"
        history = super().served_events(first)
        return history[(page - 1) * 100:page * 100]

    def request(self, method, path, data=None):
        if method == "GET" and "/comments?" in path:
            self.calls.append((method, path, None))
            page = int(parse_qs(urlsplit(path).query)["page"][0])
            first = path.split("?")[0] + "?per_page=100&page=1"
            return copy.deepcopy(self.comments.get(first, [])[(page - 1) * 100:page * 100])
        result = super().request(method, path, data)
        if method == "PATCH" and "milestone" in data:
            number = int(path.rsplit("/", 1)[1])
            self.issues[number]["milestone"] = {"number": data["milestone"]}
            return copy.deepcopy(self.issues[number])
        return result


class CapacityTests(unittest.TestCase):
    def test_repair_retry_allowance_is_the_measured_worst_case(self):
        # A previous run restored 8 over 9 and failed before putting 9 back.
        # If its landing comment was deleted, the retry must also recreate it.
        pages = {COMMENTS.replace("&page=1", f"&page={page}"): [landing("x", "someone")] * 100
                 for page in range(1, sync.MAX_COMMENT_PAGES)}
        last = COMMENTS.replace("&page=1", f"&page={sync.MAX_COMMENT_PAGES}")
        pages[last] = [landing(sync.restoration_comment(70, 1, "maintainer"))]
        milestones = [{"number": n, "title": "other"} for n in range(100, 300)]
        milestones += [{"number": n, "title": TITLES[n]} for n in (8, 9, 10)]
        history = [milestone_event("milestoned", "v0.3.2", sync.LANDING_AUTHOR, id=1),
                   milestone_event(title="later", id=2),
                   milestone_event("milestoned", "maintainer", sync.LANDING_AUTHOR, id=3)]
        history += [{"event": "labeled"} for _ in range(980)]
        costs = []
        for landed, clearing, expected in ((False, False, 82), (True, False, 71),
                                           (False, True, 80), (True, True, 79)):
            with self.subTest(landed=landed, clearing=clearing):
                comments = copy.deepcopy(pages)
                if landed:
                    comments[last].append(landing())
                events = copy.deepcopy(history)
                if clearing:
                    events[2]["event"] = "demilestoned"
                api = FullPagesApi(race=False, issues={1: issue(milestone=None if clearing else {"number": 8})},
                                   comments=comments, milestones=milestones, events={EVENTS: events},
                                   hooks=[(lambda m, p, d: m == "PATCH" and d == {"milestone": 9},
                                           lambda api: api.maintainer_assigns(10, "third")),
                                          (lambda m, p, d: m == "PATCH" and d == {"milestone": 10},
                                           lambda api: api.maintainer_assigns(8, "maintainer"))])
                messages = []
                self.assertEqual(sync.sync_issues(event(), api, log=messages.append, now=NOW), 1)
                self.assertIn("maintainer changed the milestone again", " ".join(messages))
                self.assertEqual(api.issues[1], issue(milestone={"number": 8}))
                self.assertEqual(api.calls[-1], ("PATCH", "/issues/1", {"milestone": 8}))
                costs.append(len(api.calls) - 2)
                self.assertEqual(costs[-1], expected)
        self.assertEqual(max(costs), sync.MAX_REPAIR_REQUESTS)

    def test_overwrite_allowance_is_the_measured_worst_case(self):
        # Every list the overwrite reads is at its page limit, a maintainer assigns
        # between the re-read and the restore PATCH, and again before the put-back,
        # so the sync puts the last assignment back with its final write and fails.
        pages = {COMMENTS.replace("&page=1", f"&page={page}"): [landing(f"x{page}", "someone")] * 100
                 for page in range(2, sync.MAX_COMMENT_PAGES)}
        pages[COMMENTS] = [landing()] + [landing("y", "someone")] * 99
        milestones = [{"number": number, "title": "other"} for number in range(100, 300)]
        milestones += [{"number": 8, "title": "maintainer"}, {"number": 9, "title": "later"},
                       {"number": 10, "title": "third"}]
        self.assertLess(len(milestones), sync.MAX_MILESTONE_PAGES * 100)
        api = FullPagesApi(comments=pages, milestones=milestones,
                           events={EVENTS: [{"event": "labeled"}] * 990},
                           hooks=[(lambda m, p, d: m == "PATCH" and d == {"milestone": 8},
                                   lambda api: api.maintainer_assigns(9, "later")),
                                  (lambda m, p, d: m == "PATCH" and d == {"milestone": 9},
                                   lambda api: api.maintainer_assigns(10, "third"))])
        messages = []
        self.assertEqual(sync.sync_issues(event(), api, log=messages.append, now=NOW), 1)
        self.assertEqual(api.issues[1], issue(milestone={"number": 10}))
        patched = api.calls.index(("PATCH", "/issues/1", {"milestone": 4}))
        # Past the final event scan, which every inheritance pays for: the marker
        # scan starts the overwrite and the put-back PATCH ends the issue's work.
        start = next(index for index in range(patched, len(api.calls))
                     if api.calls[index][1].startswith("/issues/1/comments"))
        self.assertEqual(api.calls[-1], ("PATCH", "/issues/1", {"milestone": 10}))
        self.assertEqual(len(api.calls) - start, sync.MAX_OVERWRITE_REQUESTS)
        self.assertLessEqual(len(api.calls), sync.MAX_REQUESTS)

    MILESTONE = {"number": 4, "title": "v0.3.2"}

    def run_landings(self, merges, issues_per_merge):
        """Run the real sync over merges that each name open issues needing inheritance."""
        pulls, issues = [], {}
        for merge in range(merges):
            numbers = [1 + merge * issues_per_merge + offset for offset in range(issues_per_merge)]
            pulls.append({**pull("\n".join(f"Closes #{number}" for number in numbers),
                                 milestone=self.MILESTONE), "number": 70 + merge})
            issues.update({number: issue(number) for number in numbers})
        api = FakeApi(issues, pulls={LOOKUP: pulls})
        result = sync.sync_issues(event(), api, log=lambda message: None, now=NOW)
        return result, api

    def test_a_single_page_inheriting_issue_costs_the_measured_eight_requests(self):
        # The pull page and the issue listing are the only discovery requests when
        # every list fits one page; each issue then adds its own requests, however
        # the issues are spread over merges.
        for merges, per_merge in ((1, 1), (3, 1), (2, 2)):
            with self.subTest(merges=merges, per_merge=per_merge):
                result, api = self.run_landings(merges, per_merge)
                self.assertEqual(result, 0)
                self.assertTrue(all(item["state"] == "closed" for item in api.issues.values()))
                self.assertEqual(len(api.calls), 2 + merges * per_merge * self.INHERITING_ISSUE_REQUESTS)

    def full_history_api(self, count, comment_pages=10, event_pages=10, *, landed=False, marked=False):
        """Give each issue full comment and event histories; marked ones need the marker path.

        A marked history holds a restoration marker for the pull request's own
        milestone title and an earlier sync milestone event of another title, so the
        inheritance scans the markers and posts an inheritance marker before its write.
        """
        pulls, comments, events = [], {}, {}
        for number in range(1, count + 1):
            item = {**pull(f"closes #{number}", milestone=self.MILESTONE), "number": 70 + number}
            pulls.append(item)
            body = f"Landed on devel in #{item['number']} ({SHA[:10]}).\n\n"
            body += f"<!-- devel-issue-sync:pr={item['number']} -->"
            tail = [landing(sync.restoration_comment(item["number"], 0, self.MILESTONE["title"]))] if marked else []
            if landed:
                tail.append(landing(body))
            elif not marked:
                tail.append(landing("unrelated", "maintainer"))
            comments[f"/issues/{number}/comments?per_page=100&page=1"] = [
                landing("unrelated", "maintainer") for _ in range((comment_pages - 1) * 100)] + tail
            events[f"/issues/{number}/events?per_page=100&page=1"] = (
                [milestone_event("demilestoned", "other", sync.LANDING_AUTHOR, id=1)] if marked else []) + [
                {"event": "labeled"} for _ in range((event_pages - 1) * 100)]
        return PagedIssuesApi({n: issue(n) for n in range(1, count + 1)},
                              pulls={LOOKUP: pulls}, comments=comments, events=events)

    def test_inheritance_with_paged_histories_matches_the_request_formula(self):
        for comments, events in ((1, 1), (3, 7), (10, 10)):
            for marked in (False, True):
                with self.subTest(comments=comments, events=events, marked=marked):
                    api = self.full_history_api(3, comments, events, marked=marked)
                    self.assertEqual(sync.sync_issues(event(), api, log=lambda m: None, now=NOW), 0)
                    # The marker path scans the comments a second time and posts its marker.
                    cost = 6 + 2 * comments + 2 * events if marked else 5 + comments + 2 * events
                    self.assertEqual(len(api.calls), 2 + 3 * cost)
                    self.assertEqual(any("devel-issue-sync:inherit" in str(call[2]) for call in api.calls), marked)
                    if comments == events == 10 and marked:
                        self.assertEqual(cost, sync.MAX_INHERITING_ISSUE_REQUESTS)
                    self.assertLessEqual(cost, sync.MAX_INHERITING_ISSUE_REQUESTS)
                    self.assertTrue(all(i["state"] == "closed" and i["milestone"] == {"number": 4}
                                        for i in api.issues.values()))
        for marked in (False, True):
            api = self.full_history_api(1, landed=True, marked=marked)
            self.assertEqual(sync.sync_issues(event(), api, log=lambda m: None, now=NOW), 0)
            self.assertEqual(len(api.calls), 2 + (sync.MAX_INHERITING_ISSUE_REQUESTS if marked else 5 + 3 * 10) - 1)

    def pinned_full_history_capacity(self, overwrites=0):
        """How many worst-case full-history issues fit the budget, from the module's own bounds."""
        capacity = 0
        while self.worst_case_requests(capacity + 1, overwrites, 10, 10) <= sync.MAX_REQUESTS:
            capacity += 1
        return capacity

    def test_full_history_run_at_the_pinned_capacity_completes_within_the_budget(self):
        # Every issue takes the marker path, the costliest inheritance. Discovery is
        # two requests here but 50 at its limit, so the budget shrinks by the 48 the
        # run does not spend: the accounting is then the real one.
        capacity = self.pinned_full_history_capacity()
        spared = sync.MAX_PULL_PAGES + sync.MAX_ISSUE_PAGES - 2
        self.assertGreater(capacity, 0)
        with patch.object(sync, "MAX_REQUESTS", sync.MAX_REQUESTS - spared):
            api = self.full_history_api(capacity, marked=True)
            messages = []
            self.assertEqual(sync.sync_issues(event(), api, log=messages.append, now=NOW), 0)
            self.assertNotIn("budget exhausted", " ".join(messages))
            self.assertTrue(all(i["state"] == "closed" and i["milestone"] == {"number": 4}
                                for i in api.issues.values()))
            self.assertEqual(len(api.calls), 2 + capacity * sync.MAX_INHERITING_ISSUE_REQUESTS)
            self.assertLessEqual(len(api.calls) + spared, 960)
            # One issue more than the pin cannot finish, and fails cleanly.
            api = self.full_history_api(capacity + 1, marked=True)
            messages = []
            self.assertEqual(sync.sync_issues(event(), api, log=messages.append, now=NOW), 1)
            self.assertIn("request budget exhausted", " ".join(messages))
            self.assertEqual(len(api.calls), sync.MAX_REQUESTS)
        # The pin is what the module's per-issue bound leaves after discovery.
        self.assertEqual(capacity, (sync.MAX_REQUESTS - sync.MAX_PULL_PAGES - sync.MAX_ISSUE_PAGES)
                         // sync.MAX_INHERITING_ISSUE_REQUESTS)

    def test_full_history_budget_exhaustion_resumes_without_skipping_milestone_work(self):
        count = sync.MAX_REQUESTS // sync.MAX_INHERITING_ISSUE_REQUESTS + 2
        api = self.full_history_api(count, marked=True)
        messages = []
        self.assertEqual(sync.sync_issues(event(), api, log=messages.append, now=NOW), 1)
        self.assertIn("request budget exhausted", " ".join(messages))
        self.assertEqual(len(api.calls), sync.MAX_REQUESTS)
        remaining = {n for n, i in api.issues.items() if i["state"] == "open"}
        self.assertTrue(remaining)
        self.assertLess(len(remaining), count)
        for n, i in api.issues.items():
            if n not in remaining:
                self.assertEqual(i["milestone"], {"number": 4})
                self.assertLess(api.calls.index(("PATCH", f"/issues/{n}", {"milestone": 4})),
                                api.calls.index(("PATCH", f"/issues/{n}", {"state": "closed"})))
        api.calls.clear()
        self.assertEqual(sync.sync_issues(event(), api, log=messages.append, now=NOW), 0)
        self.assertTrue(all(i["state"] == "closed" and i["milestone"] == {"number": 4}
                            for i in api.issues.values()))
        self.assertTrue(all(not re.fullmatch(r"/issues/[0-9]+", path) or int(path.rsplit("/", 1)[1]) in remaining
                            for _, path, _ in api.calls))

    # Devel merged 55 pull requests in 48 hours and 172 in seven days (2026-11-30).
    # The peak is supported for single-page histories and three worst-case repairs.
    # Full histories use the bounded lower volume below; excess work resumes.
    SUPPORTED_MERGES = 55
    SUPPORTED_ISSUES_PER_MERGE = 1
    SUPPORTED_OVERWRITES = 3
    # An issue GET, one comment page, two event pages, the landing POST, the
    # milestone re-read, the milestone PATCH and the close PATCH.
    INHERITING_ISSUE_REQUESTS = 8

    def worst_case_repair(self, comment_pages=1, event_pages=1, *, retries=True):
        """The costliest issue with an overwrite or a repair retry.

        An overwrite reuses the marker scan of a marker-path inheritance, so that
        path adds only its POST, which the marked-overwrite test measures inside
        this bound.
        """
        normal = 5 + comment_pages + 2 * event_pages
        overwritten = normal + sync.MAX_OVERWRITE_REQUESTS
        return max(overwritten, sync.MAX_REPAIR_REQUESTS) if retries else overwritten

    def worst_case_requests(self, issues, overwrites, comment_pages=1, event_pages=1, *, retries=True):
        # Every issue without an overwrite is charged the marker path: it scans the
        # comments twice and posts an inheritance marker (6 + 2 * comments + 2 * events).
        marked = 6 + 2 * comment_pages + 2 * event_pages
        return (sync.MAX_PULL_PAGES + sync.MAX_ISSUE_PAGES + (issues - overwrites) * marked
                + overwrites * self.worst_case_repair(comment_pages, event_pages, retries=retries))

    def overwrite_after_inheritance_api(self, *, marked):
        """Every list at its page limit, and a maintainer assigns before each overwrite write."""
        pages = {COMMENTS.replace("&page=1", f"&page={page}"): [landing(f"x{page}", "someone")] * 100
                 for page in range(2, sync.MAX_COMMENT_PAGES)}
        last = [landing(sync.restoration_comment(70, 0, "v0.3.2"))] if marked else [landing("y", "someone")]
        pages[COMMENTS] = [landing("y", "someone")] * 99 + last
        milestones = [{"number": number, "title": "other"} for number in range(100, 300)]
        milestones += [{"number": 8, "title": "maintainer"}, {"number": 9, "title": "later"},
                       {"number": 10, "title": "third"}]
        history = [milestone_event("demilestoned", "other", sync.LANDING_AUTHOR, id=1)] if marked else []
        history += [{"event": "labeled"} for _ in range(990 - len(history))]
        return FullPagesApi(comments=pages, milestones=milestones, events={EVENTS: history},
                            hooks=[(lambda m, p, d: m == "PATCH" and d == {"milestone": 8},
                                    lambda api: api.maintainer_assigns(9, "later")),
                                   (lambda m, p, d: m == "PATCH" and d == {"milestone": 9},
                                    lambda api: api.maintainer_assigns(10, "third"))])

    def test_a_marked_inheritance_overwrite_stays_within_the_allowance(self):
        # The inheritance posts its marker and scans the markers; the overwrite then
        # reuses that scan. The whole issue costs what an unmarked inheritance plus an
        # overwrite is allowed, not the marker path's cost on top of it.
        costs = {}
        for marked in (False, True):
            api = self.overwrite_after_inheritance_api(marked=marked)
            messages = []
            self.assertEqual(sync.sync_issues(event(), api, log=messages.append, now=NOW), 1)
            self.assertIn("maintainer changed the milestone again", " ".join(messages))
            self.assertEqual(api.calls[-1], ("PATCH", "/issues/1", {"milestone": 10}))
            self.assertEqual(any("devel-issue-sync:inherit" in str(call[2]) for call in api.calls), marked)
            costs[marked] = len(api.calls) - 2
        self.assertGreater(costs[True], costs[False])
        self.assertLessEqual(costs[True], self.worst_case_repair(10, 10))
        self.assertEqual(costs[True], 5 + 10 + 2 * 10 + sync.MAX_OVERWRITE_REQUESTS)

    def test_caps_cover_observed_devel_landing_rate_within_the_token_limit(self):
        # A cap below the real rate would make every scheduled run exit non-zero.
        self.assertEqual(sync.WINDOW_HOURS, 48)
        self.assertGreaterEqual(sync.MAX_PULLS, 5 * self.SUPPORTED_MERGES)
        self.assertLessEqual(sync.MAX_PULLS, sync.MAX_PULL_PAGES * sync.PULLS_PER_PAGE)
        self.assertGreaterEqual(sync.MAX_ISSUE_PAGES, 40)
        # The supported volume fits the budget, which stays under the token limit
        # (see test_overwrite_allowance_is_the_measured_worst_case for the overwrites).
        issues = self.SUPPORTED_MERGES * self.SUPPORTED_ISSUES_PER_MERGE
        self.assertEqual(self.worst_case_requests(issues, self.SUPPORTED_OVERWRITES, retries=False), 735)
        supported = self.worst_case_requests(issues, self.SUPPORTED_OVERWRITES)
        self.assertEqual(supported, 816)
        self.assertLessEqual(supported, sync.MAX_REQUESTS)
        self.assertLess(sync.MAX_REQUESTS, 1000)
        # The bound is real: the next step up needs more than the budget, so
        # raising the supported volume means changing this test and the module note.
        self.assertGreater(self.worst_case_requests(issues + self.SUPPORTED_MERGES,
                                                    self.SUPPORTED_OVERWRITES), sync.MAX_REQUESTS)
        # The full-history capacities follow from the module's per-issue bound, and the
        # module note quotes them.
        self.assertEqual(sync.MAX_INHERITING_ISSUE_REQUESTS, 6 + 2 * 10 + 2 * 10)
        for overwrites, full_issues in ((0, 19), (self.SUPPORTED_OVERWRITES, 17)):
            self.assertEqual(self.pinned_full_history_capacity(overwrites), full_issues)
            self.assertLessEqual(self.worst_case_requests(full_issues, overwrites, 10, 10), sync.MAX_REQUESTS)
            self.assertGreater(self.worst_case_requests(full_issues + 1, overwrites, 10, 10), sync.MAX_REQUESTS)


class RestTests(unittest.TestCase):
    def setUp(self):
        self.api = sync.GitHubApi("owner/repository", "test-token")
        self.opener = MagicMock()
        self.api.opener = self.opener

    def response(self, payload):
        response = Mock()
        response.read1 = io.BytesIO(payload).read
        self.opener.open.return_value.__enter__.return_value = response
        return response

    def test_authenticated_rest_requests_use_fixed_origin_and_bounded_timeout(self):
        for method, data in (("GET", None), ("PATCH", {"state": "closed"}), ("POST", {"body": "comment"})):
            self.response(b'{"number":1}')
            self.assertEqual(self.api.request(method, "/issues/1", data), {"number": 1})
            args, kwargs = self.opener.open.call_args
            request = args[0]
            self.assertEqual(request.full_url, "https://api.github.com/repos/owner/repository/issues/1")
            self.assertEqual(request.method, method)
            self.assertEqual(request.get_header("Authorization"), "Bearer test-token")
            self.assertEqual(request.get_header("X-github-api-version"), "2022-11-28")
            self.assertEqual(None if request.data is None else json.loads(request.data), data)
            self.assertGreater(kwargs["timeout"], 0)
            self.assertLessEqual(kwargs["timeout"], 20)

    def test_network_http_partial_read_and_malformed_responses_are_clear_errors(self):
        for error in (URLError("offline"), TimeoutError("deadline"),
                      HTTPError("https://api.github.com", 403, "forbidden", {}, None),
                      IncompleteRead(b'{"number":')):
            with self.subTest(error=error):
                self.opener.open.side_effect = error
                with self.assertRaisesRegex(sync.ApiError, "GET /issues/1 failed"):
                    self.api.request("GET", "/issues/1")
        self.opener.open.side_effect = None
        for payload in (b"", b'{"number":', b"[]", b"null", b"\xff"):
            with self.subTest(payload=payload):
                self.response(payload)
                with self.assertRaises(sync.ApiError):
                    self.api.request("GET", "/issues/1")
        response = self.response(b"{}")
        response.read1 = Mock(side_effect=IncompleteRead(b"partial"))
        with self.assertRaises(sync.ApiError):
            self.api.request("GET", "/issues/1")

    def test_rest_accepts_pull_and_comment_arrays_without_weakening_issue_shapes(self):
        for path in (LOOKUP, COMMENTS, EVENTS, ISSUE_LIST, MILESTONES):
            self.response(b"[]")
            self.assertEqual(self.api.request("GET", path), [])
            self.response(b"{}")
            with self.assertRaises(sync.ApiError):
                self.api.request("GET", path)
        self.response(json.dumps([pull()]).encode("utf-8"))
        self.assertEqual(self.api.request("GET", LOOKUP), [pull()])
        for method, path in (("GET", "/issues/1"), ("POST", "/issues/1/comments"), ("PATCH", "/issues/1")):
            with self.subTest(method=method), self.assertRaises(sync.ApiError):
                self.response(b"[]")
                self.api.request(method, path)

    def test_full_discovery_page_of_real_sized_pulls_fits_the_response_limit(self):
        # List-pulls records nest full head/base repository objects (about 13 KB
        # each on this repository); with the longest allowed body, a full page of
        # them must still parse instead of failing every run before reconciliation.
        repo = {"full_name": "owner/repository", "description": "x" * 12000}
        record = pull(body="Closes #1 " + "\u00e9" * (sync.MAX_BODY_CHARS - 10))
        record["head"] = {"ref": "feature", "repo": repo}
        record["base"] = {"ref": "devel", "repo": repo}
        payload = json.dumps([record] * sync.PULLS_PER_PAGE, ensure_ascii=False).encode("utf-8")
        self.assertGreater(len(payload), 1024 * 1024)
        self.assertLess(len(payload), sync.MAX_RESPONSE_BYTES)
        self.response(payload)
        self.assertEqual(len(self.api.request("GET", LOOKUP)), sync.PULLS_PER_PAGE)

    def test_response_limit_and_expired_deadline_refuse_further_work(self):
        self.response(b" " * (sync.MAX_RESPONSE_BYTES - 2) + b"{}")
        self.assertEqual(self.api.request("GET", "/issues/1"), {})
        self.response(b" " * (sync.MAX_RESPONSE_BYTES + 1))
        with self.assertRaisesRegex(sync.ApiError, "exceeds 32 MiB"):
            self.api.request("GET", "/issues/1")
        self.opener.reset_mock()
        with patch.object(sync.time, "monotonic", return_value=self.api.deadline + 1):
            with self.assertRaisesRegex(sync.ApiError, "deadline expired"):
                self.api.request("GET", "/issues/1")
        self.opener.open.assert_not_called()

    def test_deadline_is_checked_during_streaming(self):
        self.response(b"{}")
        with patch.object(sync.time, "monotonic", side_effect=[self.api.deadline - 1, self.api.deadline + 1]):
            with self.assertRaisesRegex(sync.ApiError, "deadline expired"):
                self.api.request("GET", "/issues/1")

    def test_redirects_refused_and_missing_token_rejected(self):
        with self.assertRaises(HTTPError):
            sync.NoRedirect().redirect_request(Mock(full_url="https://api.github.com"), None,
                                               302, "redirect", {}, "https://elsewhere.invalid")
        with self.assertRaisesRegex(ValueError, "missing GITHUB_TOKEN"):
            sync.GitHubApi("owner/repository", "")


class EntryPointTests(unittest.TestCase):
    def setUp(self):
        clock = patch.object(sync, "datetime", wraps=datetime)
        self.addCleanup(clock.stop)
        clock.start().now.return_value = NOW

    def test_schedule_dispatch_and_push_repository_fallback(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "event.json"
            for name in ("push", "schedule", "workflow_dispatch"):
                for from_event in (False, True):
                    payload = event() if name == "push" else {"schedule": "0 * * * *"} if name == "schedule" else {"inputs": {}}
                    if from_event:
                        payload["repository"] = event()["repository"]
                    else:
                        payload.pop("repository", None)
                    path.write_text(json.dumps(payload), encoding="utf-8")
                    api = FakeApi()
                    with self.subTest(name=name, from_event=from_event), patch.dict(
                            os.environ, {"GITHUB_EVENT_PATH": str(path), "GITHUB_TOKEN": "test-token",
                                         "GITHUB_REPOSITORY": "owner/repository", "GITHUB_EVENT_NAME": name},
                            clear=True), patch.object(sync, "GitHubApi", return_value=api) as constructor, redirect_stdout(io.StringIO()):
                        self.assertEqual(sync.main([]), 0)
                    constructor.assert_called_once_with("owner/repository", "test-token")
                    self.assertEqual(api.issues[1]["state"], "closed")

    def test_unknown_event_and_missing_or_invalid_repository_refuse_api(self):
        cases = [("pull_request", {}, "owner/repository"), ("schedule", {}, None),
                 ("workflow_dispatch", {}, "owner/.."), ("schedule", {"repository": None}, "owner/repository"),
                 ("schedule", {"repository": {}}, "owner/repository"),
                 ("schedule", {"repository": {"full_name": ""}}, "owner/repository")]
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "event.json"
            for name, payload, repository in cases:
                path.write_text(json.dumps(payload), encoding="utf-8")
                environment = {"GITHUB_EVENT_PATH": str(path), "GITHUB_TOKEN": "test-token", "GITHUB_EVENT_NAME": name}
                if repository is not None:
                    environment["GITHUB_REPOSITORY"] = repository
                with self.subTest(name=name, payload=payload, repository=repository), patch.dict(
                        os.environ, environment, clear=True), patch.object(sync, "GitHubApi") as constructor, redirect_stderr(io.StringIO()) as output:
                    self.assertEqual(sync.main([]), 1)
                constructor.assert_not_called()
                self.assertIn("ERROR devel issue sync", output.getvalue())

    def test_dry_run_cli_reads_event_and_only_looks_up_landed_pulls(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "event file \u03a9.json"
            path.write_text(json.dumps(event()), encoding="utf-8")
            output = io.StringIO()
            api = FakeApi(pulls={LOOKUP: [pull(milestone={"number": 4, "title": "v0.3.2"})]})
            with patch.dict(os.environ, {"GITHUB_EVENT_PATH": str(path), "GITHUB_TOKEN": "test-token"}, clear=True), patch.object(
                    sync, "GitHubApi", return_value=api), redirect_stdout(output):
                self.assertEqual(sync.main(["--dry-run"]), 0)
            self.assertEqual(api.calls, [("GET", LOOKUP, None)])
            self.assertIn("inherit milestone 4", output.getvalue())

    def test_cli_ignored_pushes_do_not_construct_api(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "event.json"
            cases = [{**event(), "ref": "refs/heads/main"}, {**event(), "deleted": True},
                     {**event(), "forced": True}]
            for payload in cases:
                path.write_text(json.dumps(payload), encoding="utf-8")
                with self.subTest(payload=str(payload)[:100]), patch.dict(
                        os.environ, {"GITHUB_EVENT_PATH": str(path)}, clear=True), patch.object(
                        sync, "GitHubApi") as api, redirect_stdout(io.StringIO()):
                    self.assertEqual(sync.main([]), 0)
                api.assert_not_called()

    def test_cli_calls_fake_api_and_propagates_issue_failure(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "event.json"
            path.write_text(json.dumps(event()), encoding="utf-8")
            for fails in (False, True):
                api = FakeApi(failures={("GET", "/issues/1"): sync.ApiError("offline")} if fails else {})
                with patch.dict(os.environ, {"GITHUB_EVENT_PATH": str(path), "GITHUB_TOKEN": "test-token"},
                                clear=True), patch.object(sync, "GitHubApi", return_value=api) as constructor, redirect_stdout(io.StringIO()):
                    self.assertEqual(sync.main([]), int(fails))
                constructor.assert_called_once_with("owner/repository", "test-token")
                self.assertTrue(api.calls)

    def test_missing_unreadable_partial_and_oversized_event_files(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "event.json"
            for content in (None, b'{"pull_request":', b"x" * 101):
                if content is not None:
                    path.write_bytes(content)
                with patch.dict(os.environ, {"GITHUB_EVENT_PATH": str(path)}, clear=True), patch.object(
                        sync, "MAX_EVENT_BYTES", 100), patch.object(sync, "GitHubApi") as api, redirect_stderr(io.StringIO()) as output:
                    self.assertEqual(sync.main(["--dry-run"]), 1)
                self.assertIn("ERROR devel issue sync", output.getvalue())
                api.assert_not_called()
            with patch.dict(os.environ, {}, clear=True), redirect_stderr(io.StringIO()):
                self.assertEqual(sync.main([]), 1)
            with patch.dict(os.environ, {"GITHUB_EVENT_PATH": str(path)}, clear=True), patch.object(
                    sync.os, "open", side_effect=PermissionError("unreadable")), redirect_stderr(io.StringIO()):
                self.assertEqual(sync.main([]), 1)

    def test_event_descriptor_is_regular_bounded_and_used_after_validation(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "event.json"
            content = json.dumps(event()).encode("utf-8")
            path.write_bytes(content)
            with patch.object(sync, "MAX_EVENT_BYTES", len(content)):
                self.assertEqual(sync.read_event(path), event())
            metadata = os.stat(path)
            # Inspect the opened descriptor, including wrong type and a file
            # that grows past its initial stat size. No path is checked/reopened.
            with patch.object(sync.os, "fstat", return_value=Mock(st_mode=0)):
                with self.assertRaisesRegex(ValueError, "regular file"):
                    sync.read_event(path)
            with patch.object(sync.os, "fstat", return_value=metadata), patch.object(sync, "MAX_EVENT_BYTES", len(content) - 1):
                with self.assertRaisesRegex(ValueError, "exceeds 25 MiB"):
                    sync.read_event(path)
            with patch.object(sync.os, "fstat", return_value=Mock(st_mode=metadata.st_mode, st_size=1)), patch.object(
                    sync, "MAX_EVENT_BYTES", len(content) - 1):
                with self.assertRaisesRegex(ValueError, "exceeds 25 MiB"):
                    sync.read_event(path)


class WiringTests(unittest.TestCase):
    def test_workflow_runs_only_trusted_base_with_exact_permissions_and_trigger(self):
        workflow = (ROOT / ".github/workflows/devel-issue-sync.yml").read_text(encoding="utf-8")
        trigger = workflow.split("\non:\n", 1)[1].split("\npermissions:\n", 1)[0]
        self.assertEqual(trigger.strip(), 'push:\n    branches: [devel]\n  schedule:\n    - cron: "0 * * * *"\n  workflow_dispatch:')
        permissions = workflow.split("\npermissions:\n", 1)[1].split("\nconcurrency:\n", 1)[0]
        self.assertEqual(permissions.strip(), "issues: write\n  pull-requests: read\n  contents: read")
        self.assertEqual(workflow.count("permissions:"), 1)
        self.assertNotIn("pull_request_target", workflow)
        concurrency = workflow.split("\nconcurrency:\n", 1)[1].split("\njobs:\n", 1)[0]
        self.assertEqual(concurrency.strip(), "group: devel-issue-sync\n  cancel-in-progress: false")
        self.assertIn("    timeout-minutes: 5\n", workflow)
        self.assertIn("          ref: devel\n", workflow)
        self.assertIn("          sparse-checkout: tools/ci/devel_issue_sync.py\n", workflow)
        self.assertIn("          persist-credentials: false\n", workflow)
        self.assertIn("          sparse-checkout-cone-mode: false\n", workflow)
        self.assertEqual(re.findall(r"^\s+run: (.+)$", workflow, re.MULTILINE),
                         ["python3 -I -B tools/ci/devel_issue_sync.py"])
        actions = re.findall(r"uses: (\S+)", workflow)
        self.assertEqual(len(actions), 1)
        self.assertRegex(actions[0], r"^actions/checkout@[0-9a-f]{40}$")
        self.assertIn("uses: " + actions[0], (ROOT / ".github/workflows/base-retarget.yml").read_text(encoding="utf-8"))
        self.assertNotIn(".head", workflow)
        self.assertNotIn("${{ github.event.", workflow)
        self.assertIn("          GITHUB_TOKEN: ${{ github.token }}", workflow)

    def test_registration_reaches_standalone_and_ctest_on_all_platforms(self):
        spec = importlib.util.spec_from_file_location("ci_paths", ROOT / "tools/ci/ci_paths.py")
        paths = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(paths)
        suite = "tools/ci/test_devel_issue_sync.py"
        self.assertEqual(paths.python_test_commands(ROOT).count((suite,)), 1)
        for path in (suite, "tools/ci/devel_issue_sync.py", ".github/workflows/devel-issue-sync.yml"):
            self.assertTrue(paths.needs_python(path))
            self.assertTrue(paths.needs_cpp(path))
        self.assertIn("tools/ci/devel_issue_sync.py", paths.PYTHON_MODULES)
        cmake = (ROOT / "test/CMakeLists.txt").read_text(encoding="utf-8")
        self.assertIn('add_test(NAME DevelIssueSyncContract COMMAND "${Python3_EXECUTABLE}" -I -B\n'
                      '    "${CMAKE_SOURCE_DIR}/' + suite + '")', cmake)


if __name__ == "__main__":
    unittest.main()
