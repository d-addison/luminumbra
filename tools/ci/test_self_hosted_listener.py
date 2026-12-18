#!/usr/bin/env python3
"""Offline listener, host qualification and lifecycle contracts. No runner needed."""

from contextlib import ExitStack, redirect_stdout
from dataclasses import replace
import io
import json
import os
from pathlib import Path
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from hang_guard import HANG_GUARD_SECONDS  # noqa: E402
import qualify_self_hosted as host  # noqa: E402
import self_hosted_admission as admission  # noqa: E402
import self_hosted_listener as listener  # noqa: E402


def assignment():
    repository = {"full_name": admission.REPOSITORY}
    number = 7
    return dict(job_id="12345678-1234-1234-1234-123456789abc", run_id=81, run_attempt=1,
                LUM_SELF_HOSTED="true", repository=admission.REPOSITORY, event="pull_request",
                ref=f"refs/pull/{number}/merge", revision="a" * 40, cancelled=False,
                payload=dict(repository=repository, number=number, pull_request=dict(
                    number=number, head=dict(repo=repository, sha="b" * 40), base=dict(repo=repository))))


def encoded(value):
    return json.dumps(value, separators=(",", ":")).encode("ascii")


def frame(data):
    return struct.pack("!I", len(data)) + data


class ProjectionTests(unittest.TestCase):
    def setUp(self):
        self.policy = host.Policy(2001, 2001, 2002, 2002, ("/host/worker",), "/host/home", "/host/state",
                                  "/host/leaf", "/host/switch", 60)

    def test_push_and_pull_request_projection(self):
        job = assignment()
        for event in ("pull_request", "push"):
            if event == "push":
                job.update(event=event, ref="refs/heads/devel",
                           payload=dict(repository=job["payload"]["repository"], after="a" * 40, ref="refs/heads/devel"))
            plan, data = listener.normalize(encoded(job), self.policy, 120)
            self.assertEqual((plan.job_id, plan.run_id, plan.run_attempt), (job["job_id"], 81, 1))
            self.assertEqual((plan.listener_pid, plan.listener_uid), (120, 2001))
            self.assertEqual(plan.command, self.policy.command)
            result = json.loads(data)
            self.assertEqual(set(result), admission.ASSIGNMENT_FIELDS)
            self.assertEqual(result["head_revision"], ("b" if event == "pull_request" else "a") * 40)
            self.assertEqual(result["pull_request"], 7 if event == "pull_request" else None)
            admission.validate_assignment(data, plan)

    def test_all_nested_objects_require_exact_fields(self):
        def objects(value):
            if isinstance(value, dict):
                yield value
                for item in value.values():
                    yield from objects(item)

        job = json.loads(encoded(assignment()))
        for obj in objects(job):
            for name in list(obj):
                saved = obj.pop(name)
                with self.subTest(missing=name), self.assertRaises(admission.Denied):
                    listener.normalize(encoded(job), self.policy, 120)
                obj[name] = saved
            with patch.dict(obj, trusted=True), self.assertRaises(admission.Denied):
                listener.normalize(encoded(job), self.policy, 120)

    def test_no_routing_and_registered_contract(self):
        import ci_paths
        self.assertEqual(ci_paths.PYTHON_TESTS.count("tools/ci/test_self_hosted_listener.py"), 1)
        cmake = (HERE.parent / "CMakeLists.txt").read_text(encoding="utf-8")
        self.assertIn('NAME SelfHostedListenerContract\n', cmake)
        for path in ("qualify_self_hosted.py", "self_hosted_listener.py", "test_self_hosted_listener.py"):
            self.assertTrue(ci_paths.needs_cpp("tools/ci/" + path) and ci_paths.needs_python("tools/ci/" + path))
        for workflow in (HERE.parents[1] / ".github/workflows").glob("*.yml"):
            source = workflow.read_text(encoding="utf-8")
            for fragment in ("LUM_SELF_HOSTED", "lum-vq1", "self_hosted_listener.py"):
                self.assertNotIn(fragment, source, workflow.name)


@unittest.skipUnless(sys.platform == "linux", "Linux socket, exec and containment contracts")
class ListenerTests(unittest.TestCase):
    def setUp(self):
        self.stack = ExitStack()
        self.addCleanup(self.stack.close)
        self.root = Path(self.stack.enter_context(tempfile.TemporaryDirectory())).resolve()
        self.home, self.state, self.leaf = (self.root / item for item in ("home", "state", "leaf"))
        for directory in (self.home, self.state, self.leaf):
            directory.mkdir(mode=0o700)
        self.switch = self.root / "switch"
        self.switch.write_bytes(b"true\n")
        for name, data in (("cgroup.procs", b""), ("cgroup.kill", b""), ("cgroup.type", b"domain\n"),
                           ("cgroup.events", b"populated 0\nfrozen 0\n")):
            (self.leaf / name).write_bytes(data)
        self.raw = dict(source_uid=2001, source_gid=2001, worker_uid=2002, worker_gid=2002,
                        command=[str(Path(sys.executable).resolve()), "-I", "-B", "-c", "pass"],
                        home=str(self.home), state=str(self.state), cgroup=str(self.leaf),
                        LUM_SELF_HOSTED=str(self.switch), max_seconds=60)
        self.path = self.root / "policy"
        self.path.write_bytes(encoded(self.raw))
        self.job = assignment()
        self.enter = self.stack.enter_context
        # Model the root installation and kernel controls in a private temp tree.
        # Keep actual descriptor walks, frame limits, memfd seals, exec and locks.
        original_stat, original_fstat = os.stat, os.fstat

        def protected(info):
            values = list(info)
            values[0] &= ~0o022
            values[4] = 0
            return os.stat_result(values)

        def stat(path, *args, **kwargs):
            info = original_stat(path, *args, **kwargs)
            return protected(info) if path in ("cgroup.kill", "cgroup.procs") else info

        self.enter(patch.object(os, "stat", side_effect=stat))
        self.enter(patch.object(os, "fstat", side_effect=lambda fd: protected(original_fstat(fd))))
        self.enter(patch.object(os, "geteuid", return_value=0))
        self.enter(patch.object(host, "check_cgroup_mount"))
        self.accounts = host.check_accounts
        self.enter(patch.object(host, "check_accounts"))
        self.enter(patch.object(listener, "prepare_supervisor"))
        self.waitpid = os.waitpid
        self.enter(patch.object(os, "waitpid", side_effect=ChildProcessError))
        self.policy = host.load_policy(str(self.path))
        self.creds = self.enter(patch.object(admission, "peer_credentials", return_value=(41, 2001, 2001)))
        self.popen = subprocess.Popen
        self.spawn = self.enter(patch.object(admission.subprocess, "Popen"))
        self.spawn.return_value.wait.return_value = 0

    def channel(self, wire=None):
        peer, channel = socket.socketpair()
        self.enter(peer)
        self.enter(channel)
        peer.sendall(frame(encoded(self.job)) if wire is None else wire)
        peer.shutdown(socket.SHUT_WR)
        return peer, channel

    def run_once(self, wire=None):
        _, channel = self.channel(wire)
        return listener.supervise(channel, self.policy, listener.Cancellation(channel))

    def denied(self, wire=None):
        with self.assertRaises((admission.Denied, OSError)):
            self.run_once(wire)
        self.spawn.assert_not_called()

    def test_wrong_source_denied_before_frame_and_no_env_override(self):
        with patch.dict(os.environ, LUM_SELF_HOSTED="true", GITHUB_REPOSITORY=admission.REPOSITORY), \
                patch.object(admission, "receive_frame") as receive:
            for peer in ((0, 2001, 2001), (41, 2002, 2001), (41, 2001, 2002)):
                self.creds.return_value = peer
                self.denied()
            receive.assert_not_called()
        self.creds.return_value = (41, 2001, 2001)
        with patch.dict(os.environ, LUM_SELF_HOSTED="true"):
            for value in (b"false", b"1", b"", b"TRUE ", b"true\n\n"):
                self.switch.write_bytes(value)
                self.denied()
            self.switch.unlink()
            self.denied()

    def test_oversize_truncated_duplicate_malformed_and_second_assignment(self):
        data = encoded(self.job)
        duplicate = data.replace(b'"number":7', b'"number":7,"number":7')
        for wire in (b"", b"\x01", frame(data)[:-1], frame(data) * 2, frame(data) + b" ",
                     frame(b""), struct.pack("!I", admission.MAX_JSON + 1), frame(b"\xff"), frame(duplicate),
                     frame(b"[" * 1200), frame(b"[]"), frame(b"{"), frame(b'{"x":NaN}')):
            with self.subTest(data=wire[:16]):
                self.denied(wire)
        self.assertEqual(list(self.state.iterdir()), [])

    def test_dispatch_and_event_disagreement_and_cancellation(self):
        for changes in (dict(event="pull_request_target"), dict(repository="fork/repo"), dict(ref="refs/heads/main"),
                        dict(run_id=True), dict(run_attempt=0), dict(job_id="../bad"), dict(cancelled=True),
                        dict(cancelled=0), dict(LUM_SELF_HOSTED="false"), dict(LUM_SELF_HOSTED=True),
                        dict(env={"BASH_ENV": "untrusted"}), dict(command=["/other"])):
            self.denied(frame(encoded(dict(self.job, **changes))))
        event = self.job["payload"]
        for obj, changes in ((event, dict(number=8)), (event["pull_request"], dict(number=True)),
                             (event, dict(repository={"full_name": "fork/repo"})),
                             (event["pull_request"]["base"], dict(repo={"full_name": "fork/repo"})),
                             (event["pull_request"]["head"], dict(sha="0" * 40))):
            with patch.dict(obj, changes):
                self.denied()
        self.job.update(event="push", ref="refs/heads/main",
                        payload=dict(repository=event["repository"], ref="refs/heads/main", after="a" * 40))
        for changes in (dict(ref="refs/heads/other"), dict(after="b" * 40), dict(ref=None)):
            with patch.dict(self.job["payload"], changes):
                self.denied()

    def test_peer_disappears_or_stop_requested_before_launch(self):
        peer, channel = self.channel()
        peer.close()
        with self.assertRaises(admission.Denied):
            listener.supervise(channel, self.policy, listener.Cancellation(channel))
        peer, channel = self.channel()
        cancel = listener.Cancellation(channel)
        with patch.object(listener, "reserve", side_effect=lambda *_: cancel.stop()), self.assertRaises(admission.Denied):
            listener.supervise(channel, self.policy, cancel)
        self.spawn.assert_not_called()

    def test_admission_budget_exhausted_after_reservation(self):
        with patch.object(listener.time, "monotonic", return_value=1) as now, \
                patch.object(listener, "reserve", side_effect=lambda *_: setattr(now, "return_value", 10)):
            self.denied()

    def test_replay_across_fresh_channels_policy_reload_and_failed_exec(self):
        self.assertEqual(self.run_once(), 0)
        self.assertEqual((self.leaf / "cgroup.kill").read_bytes(), b"1")
        self.spawn.assert_called_once()
        self.spawn.reset_mock()
        self.policy = host.load_policy(str(self.path))
        self.denied()
        self.job["run_attempt"] += 1
        self.denied()
        self.job["job_id"] = "aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee"
        self.spawn.side_effect = OSError("exec error")
        with self.assertRaises(OSError):
            self.run_once()
        self.spawn.reset_mock()
        self.spawn.side_effect = None
        self.denied()

    def test_occupied_leaf_lock_invalid_controls_and_replay_storage_error(self):
        with listener.containment(self.policy):
            self.denied()
        with patch.object(os, "fsync", side_effect=OSError):
            self.denied()
        self.job["job_id"] = "aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee"
        for name, invalid in (("cgroup.events", b"populated 1\nfrozen 0\n"),
                              ("cgroup.events", b"populated 0\nfrozen 1\n"), ("cgroup.type", b"threaded\n")):
            path = self.leaf / name
            original = path.read_bytes()
            path.write_bytes(invalid)
            self.denied()
            path.write_bytes(original)
        (self.leaf / "cgroup.kill").unlink()
        self.denied()

    def test_running_disconnect_stop_switch_or_expiry_kills_and_reaps(self):
        for index, reason in enumerate(("disconnect", "signal", "switch", "expiry", "wait error")):
            self.switch.write_bytes(b"true")
            self.job["job_id"] = f"12345678-1234-1234-1234-{index:012x}"
            peer, channel = self.channel()
            cancel = listener.Cancellation(channel)
            (self.leaf / "cgroup.kill").write_bytes(b"")
            worker = self.spawn.return_value
            worker.reset_mock()
            with self.subTest(reason=reason), patch.object(listener.time, "monotonic", return_value=1) as now:
                def interrupt(*, timeout):
                    if reason == "disconnect":
                        peer.close()
                    elif reason == "signal":
                        cancel.stop()
                    elif reason == "switch":
                        self.switch.write_bytes(b"false")
                    elif reason == "expiry":
                        now.return_value = 62
                    else:
                        raise OSError("wait failed")
                    raise subprocess.TimeoutExpired("worker", timeout)

                worker.wait.side_effect = lambda **kw: interrupt(**kw) if worker.wait.call_count == 1 else 0
                with self.assertRaises((ValueError, OSError)):
                    listener.supervise(channel, self.policy, cancel)
                self.assertEqual(worker.wait.call_count, 2)
                self.assertEqual((self.leaf / "cgroup.kill").read_bytes(), b"1")
                os.waitpid.assert_called_with(-1, os.WNOHANG)

    def test_cleanup_errors_never_report_success(self):
        process = self.spawn.return_value
        with host.directory(self.policy.cgroup) as leaf, patch.object(os, "write", return_value=0), \
                self.assertRaises(OSError):
            listener.cleanup(process, leaf, 123)
        process.kill.assert_called_once()
        process.wait.assert_called_once()
        with patch.object(host, "check_empty", side_effect=[None, admission.Denied("still busy")]):
            with self.assertRaisesRegex(admission.Denied, "still busy"):
                self.run_once()

    def test_cancellation_during_final_wait_overrides_success(self):
        peer, channel = self.channel()
        cancel = listener.Cancellation(channel)

        def finish(**_options):
            peer.close()
            return 0

        self.spawn.return_value.wait.side_effect = finish
        with self.assertRaisesRegex(admission.Denied, "source lost"):
            listener.supervise(channel, self.policy, cancel)
        self.assertEqual((self.leaf / "cgroup.kill").read_bytes(), b"1")

    def test_error_returning_process_handle_still_drains_leaf(self):
        # An exception during post-spawn descriptor cleanup must not strand a job.
        with patch.object(admission, "spawn_worker", side_effect=OSError("descriptor close failed")), \
                self.assertRaises(OSError):
            self.run_once()
        self.assertEqual((self.leaf / "cgroup.kill").read_bytes(), b"1")
        os.waitpid.assert_called_with(-1, os.WNOHANG)

    def test_naive_hook_status_startup_environment_and_substituted_fork_vs_supervisor(self):
        bash = shutil.which("bash")
        self.assertIsNotNone(bash)
        startup = self.root / "startup"
        startup.write_text('printf ran > "$MARKER/startup-ran"\n', encoding="utf-8")
        event = self.root / "event.json"
        event.write_bytes(encoded(self.job["payload"]))
        poison = dict(BASH_ENV=str(startup), ENV=str(startup), MARKER=str(self.root),
                      GITHUB_REPOSITORY=admission.REPOSITORY, GITHUB_EVENT_PATH=str(event),
                      LUM_SELF_HOSTED="true", PYTHONPATH=str(self.root), PATH=str(self.root),
                      **{"BASH_FUNC_step%%": '() { printf ran > "$MARKER/function-ran"; }'})
        shell = [bash, "--noprofile", "--norc", "-c"]
        # Negative controls from the routing draft. Status conditions are
        # evaluated despite hook failure. Bash startup precedes even exit 1.
        with patch.object(subprocess, "Popen", self.popen), patch.object(os, "waitpid", self.waitpid):
            environment = dict(os.environ, **poison)
            hook = subprocess.run([*shell, "exit 1"], env=environment, timeout=HANG_GUARD_SECONDS)
            self.assertEqual(hook.returncode, 1)
            subprocess.run([*shell, "step"], env=environment, check=True, timeout=HANG_GUARD_SECONDS)
            for status in ("failure", "cancelled"):
                for name in ("always", status):
                    subprocess.run([sys.executable, "-I", "-B", "-c",
                                    "import pathlib,sys; pathlib.Path(sys.argv[1]).touch()", str(self.root / name)],
                                   check=True, timeout=HANG_GUARD_SECONDS)
        markers = [self.root / name for name in ("always", "failure", "cancelled", "startup-ran", "function-ran")]
        for marker in markers:
            self.assertTrue(marker.is_file(), marker)
            marker.unlink()

        # A real adapter fixture would expose any mistaken launch, including
        # startup injection even for the positive control. No root transitions.
        body = """
import fcntl, json, os, pathlib, subprocess, sys
root = pathlib.Path(sys.argv[1])
assert (root / 'leaf/cgroup.procs').read_bytes() == b'0'
assert fcntl.fcntl(0, fcntl.F_GET_SEALS) & fcntl.F_SEAL_WRITE
data = sys.stdin.buffer.read()
subprocess.run([sys.argv[2], '--noprofile', '--norc', '-c', 'if declare -F step; then step; fi'], check=True)
(root / 'received').write_bytes(data)
(root / 'environment').write_text(json.dumps(dict(os.environ)), encoding='utf-8')
"""
        self.policy = replace(self.policy, command=(*self.policy.command[:-1], body, str(self.root), bash))

        def execute(args, **options):
            for key in ("user", "group", "extra_groups"):
                options.pop(key)
            return self.popen(args, **options)

        self.spawn.side_effect = execute
        head = self.job["payload"]["pull_request"]["head"]
        with patch.dict(os.environ, poison), patch.object(os, "waitpid", self.waitpid):
            for cancelled in (False, True):
                with patch.dict(head, repo={"full_name": "fork/repo"}), patch.dict(self.job, cancelled=cancelled):
                    # A naive env/event check sees the substituted same-repo head.
                    forged = json.loads(Path(os.environ["GITHUB_EVENT_PATH"]).read_bytes())
                    self.assertEqual(forged["pull_request"]["head"]["repo"]["full_name"], os.environ["GITHUB_REPOSITORY"])
                    self.denied()
                    self.assertFalse((self.root / "received").exists())
                    self.assertFalse(any(marker.exists() for marker in markers))
            self.assertEqual(self.run_once(), 0)
        self.assertEqual(self.spawn.call_count, 1)
        _, expected = listener.normalize(encoded(self.job), self.policy, 41)
        self.assertEqual((self.root / "received").read_bytes(), expected)
        self.assertTrue(set(json.loads((self.root / "environment").read_bytes())) <= {"PATH", "LANG", "LC_CTYPE"})
        self.assertFalse(any(marker.exists() for marker in markers))

    def test_cgroup_attach_failure_prevents_adapter_exec(self):
        marker = self.root / "executed"
        command = (*self.policy.command[:-1], "import pathlib,sys; pathlib.Path(sys.argv[1]).touch()", str(marker))
        self.policy = replace(self.policy, command=command)
        plan, data = listener.normalize(encoded(self.job), self.policy, 41)

        def execute(args, **options):
            for key in ("user", "group", "extra_groups"):
                options.pop(key)
            return self.popen(args, **options)

        self.spawn.side_effect = execute
        with patch.object(os, "waitpid", self.waitpid), self.path.open("rb") as readonly, \
                self.assertRaises(subprocess.SubprocessError):
            admission.spawn_worker(data, plan, listener.time.monotonic() + admission.ADMISSION_SECONDS,
                                   cgroup_fd=readonly.fileno())
        self.assertFalse(marker.exists())

    def test_read_only_qualification_accumulates_failures_and_reports_switch_off(self):
        self.switch.write_bytes(b"false\n")
        output = io.StringIO()
        with redirect_stdout(output), patch.object(os, "write", side_effect=AssertionError("write")):
            self.assertEqual(host.qualify(str(self.path)), 0)
        self.assertEqual(output.getvalue().count("PASS"), 7)
        self.assertIn("PASS readable LUM_SELF_HOSTED (off)", output.getvalue())
        # Even a credential name unknown to this version makes the home unsafe.
        (self.home / "unexpected").touch()
        (self.leaf / "cgroup.kill").unlink()
        self.switch.write_bytes(b"maybe")
        self.state.chmod(0o755)
        output = io.StringIO()
        with redirect_stdout(output), patch.object(host, "check_accounts", side_effect=KeyError):
            self.assertEqual(host.qualify(str(self.path)), 1)
        self.assertEqual(output.getvalue().count("FAIL"), 5)
        self.assertNotIn("unexpected", output.getvalue())
        self.assertFalse(list(self.state.iterdir()))
        self.spawn.assert_not_called()

    def test_policy_is_exact_bounded_and_protected(self):
        for key, bad in (("source_uid", 2002), ("source_gid", 2002), ("worker_uid", 0), ("worker_gid", True),
                         ("cgroup", "relative"), ("state", "/a/../other"), ("max_seconds", 0), ("max_seconds", True),
                         ("command", ["worker"]), ("command", []), ("home", "/"), ("LUM_SELF_HOSTED", True),
                         ("trusted", True)):
            self.path.write_bytes(encoded(dict(self.raw, **{key: bad})))
            with self.subTest(field=key), self.assertRaises(admission.Denied):
                host.load_policy(str(self.path))
        for data in (b"{}", b" " * (admission.MAX_JSON + 1), encoded(self.raw)[:-1] + b',"worker_uid":7}'):
            self.path.write_bytes(data)
            with self.assertRaises(admission.Denied):
                host.load_policy(str(self.path))
        self.path.write_bytes(encoded(self.raw))
        alias = self.root / "alias"
        alias.symlink_to(self.path)
        with self.assertRaises(OSError):
            host.load_policy(str(alias))
        output = io.StringIO()
        with redirect_stdout(output):
            self.assertEqual(host.qualify(str(alias)), 1)
        self.assertEqual(output.getvalue().count("FAIL"), 7)

    def test_qualification_refuses_root_only_adapter(self):
        executable = self.root / "private"
        executable.write_bytes(b"\x7fELF")
        executable.chmod(0o700)
        self.policy = replace(self.policy, command=(str(executable),))
        with self.assertRaises(admission.Denied):
            host.check_worker(self.policy)
        self.denied()

    def test_account_rejects_login_groups_shared_identity_and_home(self):
        import grp
        import pwd
        worker = SimpleNamespace(pw_uid=2002, pw_name="worker", pw_dir=str(self.home),
                                 pw_gid=2002, pw_shell="/usr/sbin/nologin")
        other = SimpleNamespace(pw_uid=2001, pw_name="source", pw_dir="/host/other", pw_gid=2001)
        self.enter(patch.object(pwd, "getpwuid", side_effect={2001: other, 2002: worker}.__getitem__))
        self.enter(patch.object(pwd, "getpwall", return_value=[worker, other]))
        group = SimpleNamespace(gr_name="worker", gr_mem=[])
        self.enter(patch.object(grp, "getgrgid", return_value=group))
        groups = self.enter(patch.object(os, "getgrouplist", return_value=[2002]))
        self.accounts(self.policy)
        alias = SimpleNamespace(pw_uid=2001, pw_name="alias", pw_dir="/host/alias", pw_gid=2003)
        with patch.object(pwd, "getpwall", return_value=[worker, other, alias]), self.assertRaises(admission.Denied):
            self.accounts(self.policy)
        for obj, attr, value in ((worker, "pw_shell", "/bin/sh"), (other, "pw_dir", str(self.home)),
                                 (other, "pw_uid", 2002), (other, "pw_gid", 2002),
                                 (group, "gr_mem", ["other"]), (group, "gr_name", "sudo"),
                                 (groups, "return_value", [2002, 4])):
            with self.subTest(field=attr), patch.object(obj, attr, value), self.assertRaises(admission.Denied):
                self.accounts(self.policy)


@unittest.skipUnless(sys.platform == "linux", "Linux kernel contracts")
class KernelTests(unittest.TestCase):
    def test_real_credentials_and_fake_cgroup_filesystem(self):
        left, right = socket.socketpair()
        with left, right:
            self.assertEqual(admission.peer_credentials(left), (os.getpid(), os.geteuid(), os.getegid()))
        with tempfile.TemporaryDirectory() as directory:
            fd = os.open(directory, os.O_RDONLY | os.O_DIRECTORY)
            try:
                with self.assertRaises(admission.Denied):
                    host.check_cgroup_mount(fd)
            finally:
                os.close(fd)

    def test_subreaper_reaps_detached_descendant_after_leader_exits(self):
        # Only the cgroup.kill kernel action is modelled by a pipe. The helper
        # really becomes a subreaper, adopts a new-session orphan and reaps it.
        body = """
import os, subprocess, sys
sys.path.insert(0, sys.argv[1])
import self_hosted_listener as listener
listener.prepare_supervisor()
read_fd, kill_fd = os.pipe()
leader = subprocess.Popen([sys.executable, '-I', '-B', '-c', '''
import os, sys
if not os.fork():
    os.setsid()
    os._exit(0 if os.read(int(sys.argv[1]), 1) == b'1' else 1)
''', str(read_fd)], pass_fds=(read_fd,))
os.close(read_fd)
assert leader.wait() == 0
assert os.waitpid(-1, os.WNOHANG) == (0, 0)
listener.host.check_empty = lambda _: None
listener.cleanup(leader, None, kill_fd)
try:
    os.waitpid(-1, os.WNOHANG)
except ChildProcessError:
    sys.exit(0)
sys.exit(1)
"""
        subprocess.run([sys.executable, "-I", "-B", "-c", body, str(HERE)], check=True, timeout=HANG_GUARD_SECONDS)


if __name__ == "__main__":
    unittest.main()
