#!/usr/bin/env python3
"""Offline bridge contracts. No runner, token or network needed."""

from contextlib import ExitStack, redirect_stderr
import io
import json
import os
from pathlib import Path
import socket
import struct
import sys
import tempfile
import threading
from types import SimpleNamespace
import unittest
from unittest.mock import patch
import urllib.error

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from hang_guard import HANG_GUARD_SECONDS  # noqa: E402
import qualify_self_hosted as host  # noqa: E402
import self_hosted_admission as admission  # noqa: E402
import self_hosted_bridge as bridge  # noqa: E402
import self_hosted_listener as listener  # noqa: E402


REPOSITORY = {"full_name": admission.REPOSITORY}
FORK = {"full_name": "someone/luminumbra"}
VARIABLE = "/actions/variables/LUM_SELF_HOSTED"
POLICY = host.Policy(2001, 2001, 2002, 2002, ("/host/worker",), "/host/home", "/host/state",
                     "/host/leaf", "/host/switch", 60)
CONFIG = bridge.Config("/run/lum-ci/admission.sock", "/etc/lum-ci/token", "lum-linux", 5)


def run(event="pull_request", **changes):
    value = {"id": 81, "run_attempt": 1, "event": event, "head_sha": "b" * 40, "head_branch": "devel",
             "repository": REPOSITORY, "head_repository": REPOSITORY, "pull_requests": [{"number": 7}]}
    value.update(changes)
    return value


def job(**changes):
    value = {"id": 9, "run_id": 81, "run_attempt": 1, "head_sha": "b" * 40, "status": "queued",
             "labels": ["self-hosted", "Linux", "lum-linux"]}
    value.update(changes)
    return value


def pull(**changes):
    value = {"number": 7, "state": "open", "mergeable": True, "merge_commit_sha": "a" * 40,
             "head": {"repo": REPOSITORY, "sha": "b" * 40}, "base": {"repo": REPOSITORY}}
    value.update(changes)
    return value


class Api:
    def __init__(self, item=None, queued=None, **answers):
        self.calls = []
        self.answers = {
            VARIABLE: {"value": "true"},
            "/actions/runs?status=queued&per_page=100": {"workflow_runs": [item or run()]},
            "/actions/runs?status=in_progress&per_page=100": {"workflow_runs": []},
            "/actions/runs/81/jobs?filter=latest&per_page=100": {"jobs": [queued or job()]},
            "/pulls/7": pull(),
            "/git/ref/heads/devel": {"ref": "refs/heads/devel", "object": {"sha": "b" * 40}},
            "/actions/jobs/9": {"status": "in_progress", "conclusion": None},
        }
        self.answers.update(answers)

    def get(self, path):
        self.calls.append(path)
        answer = self.answers[path]
        if isinstance(answer, Exception):
            raise answer
        return answer


class DispatchTests(unittest.TestCase):
    def serve(self, api):
        sent = []

        def hand_off(_api, _channel, dispatch, _job_id, _poll):
            sent.append(dispatch)
            return "closed"

        with patch.object(bridge, "hand_off", hand_off), redirect_stderr(io.StringIO()):
            served = bridge.serve_once(api, CONFIG, set(), lambda _path: None)
        self.assertEqual(served, bool(sent))
        return sent

    def test_both_events_satisfy_the_listener(self):
        for event, revision in (("pull_request", "a" * 40), ("push", "b" * 40)):
            with self.subTest(event=event):
                (dispatch,) = self.serve(Api(run(event)))
                _, normalized = listener.normalize(json.dumps(dispatch).encode(), POLICY, 41)
                assignment = json.loads(normalized)
                self.assertEqual((assignment["revision"], assignment["head_revision"], assignment["run_id"]),
                                 (revision, "b" * 40, 81))

    def test_job_identity_is_stable_and_new_per_attempt(self):
        first = self.serve(Api())[0]["job_id"]
        self.assertEqual(first, self.serve(Api())[0]["job_id"])
        second = self.serve(Api(run(run_attempt=2), job(run_attempt=2)))[0]["job_id"]
        self.assertNotEqual(first, second)

    def test_switch_off_reads_nothing_else(self):
        for value in ("false", "1", "", "true "):
            api = Api(**{VARIABLE: {"value": value}})
            self.assertEqual(self.serve(api), [])
            self.assertEqual(api.calls, [VARIABLE])
        with self.assertRaises(admission.Denied):
            self.serve(Api(**{VARIABLE: admission.Denied("absent")}))

    def test_fork_and_unsupported_runs_are_dropped_before_their_jobs_are_read(self):
        for item in (run(head_repository=FORK), run(head_repository=None), run(repository=FORK),
                     run("pull_request_target"), run("workflow_dispatch"), run("schedule")):
            with self.subTest(run=item):
                api = Api(item)
                self.assertEqual(self.serve(api), [])
                self.assertFalse(any("/jobs" in call for call in api.calls))

    def test_labels_and_state_must_match_exactly(self):
        for queued in (job(labels=["self-hosted", "windows", "lum-windows"]), job(labels=["lum-linux"]),
                       job(labels=["self-hosted", "linux", "lum-linux", "gpu"]), job(status="in_progress")):
            with self.subTest(job=queued):
                self.assertEqual(self.serve(Api(queued=queued)), [])

    def test_disagreeing_event_facts_are_refused(self):
        refused = [Api(**{"/pulls/7": value}) for value in (
            pull(head={"repo": FORK, "sha": "b" * 40}), pull(base={"repo": FORK}), pull(state="closed"),
            pull(head={"repo": REPOSITORY, "sha": "c" * 40}), pull(mergeable=None), pull(mergeable=False),
            pull(number=8), pull(head={"repo": None, "sha": "b" * 40}))]
        refused += [Api(run(pull_requests=[])), Api(queued=job(head_sha="c" * 40)), Api(queued=job(run_id=82)),
                    Api(run("push"), **{"/git/ref/heads/devel": {"ref": "refs/heads/devel",
                                                                 "object": {"sha": "c" * 40}}}),
                    Api(run("push"), **{"/git/ref/heads/devel": admission.Denied("a tag, not a branch")})]
        for index, api in enumerate(refused):
            with self.subTest(case=index):
                self.assertEqual(self.serve(api), [])

    def test_one_offer_per_attempt(self):
        offered, opened = set(), []
        with patch.object(bridge, "hand_off", return_value="closed"), redirect_stderr(io.StringIO()):
            for _ in range(2):
                bridge.serve_once(Api(), CONFIG, offered, opened.append)
        self.assertEqual(opened, [CONFIG.socket])


class ChannelTests(unittest.TestCase):
    def setUp(self):
        self.resources = ExitStack()
        self.addCleanup(self.resources.close)
        self.source, self.supervisor = socket.socketpair()
        for channel in (self.source, self.supervisor):
            self.resources.enter_context(channel)
            channel.settimeout(HANG_GUARD_SECONDS)

    def test_one_frame_then_half_close_until_the_supervisor_finishes(self):
        frames = []

        def supervise():
            frames.append(admission.receive_frame(self.supervisor, admission.time.monotonic() + HANG_GUARD_SECONDS))
            self.supervisor.close()

        thread = threading.Thread(target=supervise)
        thread.start()
        outcome = bridge.hand_off(Api(), self.source, {"job_id": "x"}, 9, HANG_GUARD_SECONDS)
        thread.join(HANG_GUARD_SECONDS)
        self.assertEqual((outcome, frames), ("closed", [b'{"job_id":"x"}']))

    def test_switch_off_cancellation_and_lost_api_close_the_channel(self):
        for answers in ({VARIABLE: {"value": "false"}},
                        {"/actions/jobs/9": {"status": "completed", "conclusion": "cancelled"}},
                        {"/actions/jobs/9": admission.Denied("unreachable")}):
            with self.subTest(answers=answers):
                source, supervisor = socket.socketpair()
                with supervisor:
                    supervisor.settimeout(HANG_GUARD_SECONDS)
                    self.assertEqual(bridge.hand_off(Api(**answers), source, {}, 9, 0), "cancelled")
                    self.assertEqual(supervisor.recv(16), struct.pack("!I", 2) + b"{}")
                    self.assertEqual(supervisor.recv(16), b"")
                    self.assertEqual(source.fileno(), -1)

    def test_a_finished_job_keeps_its_worker(self):
        api = Api(**{"/actions/jobs/9": {"status": "completed", "conclusion": "failure"}})
        self.assertTrue(bridge.still_wanted(api, 9))


class ClientTests(unittest.TestCase):
    def client(self, body=b"{}", status=200, error=None):
        seen = []

        class Response(io.BytesIO):
            pass

        def open_(request, timeout):
            seen.append(request)
            if error:
                raise error
            response = Response(body)
            response.status = status
            return response

        return bridge.GitHub("t" * 40, SimpleNamespace(open=open_)), seen

    def test_requests_stay_on_this_repository(self):
        api, seen = self.client(b'{"value":"true"}')
        self.assertEqual(api.get(VARIABLE), {"value": "true"})
        self.assertEqual(seen[0].full_url,
                         "https://api.github.com/repos/d-addison/luminumbra" + VARIABLE)
        self.assertEqual(seen[0].get_method(), "GET")

    def test_bad_responses_deny(self):
        for options in (dict(body=b"[]"), dict(body=b"{"), dict(body=b'{"a":1,"a":2}'), dict(status=202),
                        dict(body=b"x" * (bridge.MAX_RESPONSE + 1)), dict(error=urllib.error.URLError("down"))):
            with self.subTest(options=str(options)[:40]), self.assertRaises(admission.Denied):
                self.client(**options)[0].get("/x")

    def test_redirects_never_carry_the_token(self):
        self.assertIsNone(bridge.NoRedirect().redirect_request(None, None, 302, "", {}, "https://example.org/"))
        handlers = bridge.GitHub("t" * 40).opener.handlers
        self.assertTrue(any(isinstance(item, bridge.NoRedirect) for item in handlers))


class ConfigTests(unittest.TestCase):
    def test_strict_fields(self):
        good = {"socket": "/run/lum-ci/admission.sock", "token": "/etc/lum-ci/token",
                "label": "lum-linux", "poll_seconds": 30}
        with patch.object(sys, "platform", "linux"), patch.object(host, "read_file") as read:
            read.return_value = json.dumps(good).encode()
            self.assertEqual(bridge.load_config("/etc/lum-ci/bridge.json").label, "lum-linux")
            for change in ({"label": "linux"}, {"poll_seconds": 1}, {"socket": "relative"}, {"extra": 1}):
                read.return_value = json.dumps({**good, **change}).encode()
                with self.subTest(change=change), self.assertRaises(admission.Denied):
                    bridge.load_config("/etc/lum-ci/bridge.json")

    @unittest.skipUnless(sys.platform == "linux", "POSIX modes")
    def test_token_must_not_be_world_readable(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "token"
            path.write_bytes(b"t" * 40 + b"\n")
            with patch.object(admission, "open_protected", lambda name: os.open(name, os.O_RDONLY)):
                path.chmod(0o640)
                self.assertEqual(bridge.read_token(str(path)), "t" * 40)
                path.chmod(0o644)
                with self.assertRaises(admission.Denied):
                    bridge.read_token(str(path))


if __name__ == "__main__":
    unittest.main()
