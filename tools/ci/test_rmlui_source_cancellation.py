#!/usr/bin/env python3
"""End-to-end POSIX cancellation contract for the RmlUi source Git helper.

A fake `git` is found through PATH, exactly as the production lookup finds the
real one. It runs in its own session (the helper starts it that way) and keeps a
descendant writer alive in that group that acknowledges the forwarded signal and
carries on writing. A real SIGTERM or SIGINT is then delivered to a separate
driver process that runs the helper, from the main thread or from a worker
thread under an explicit owner.

Every scenario asserts the same contract:

* the forwarded original signal reached the Git process group;
* no member of that group is alive when the call raises or termination
  propagates (a FIFO that each member holds open reads as end-of-file only
  after every holder has exited);
* the previous signal dispositions are restored before the original signal is
  forwarded to the application, exactly once, even when the same signal repeats
  during cleanup;
* the caller sees the termination: its previous handler runs, a default
  SIGINT handler raises KeyboardInterrupt, and a default disposition ends the
  driver with that signal.

Wall-clock limits only guard against hangs; ordering comes from marker files.
"""
from __future__ import annotations

import json
import os
import shlex
import signal
import subprocess
import sys
import tempfile
import textwrap
import time
import unittest
from pathlib import Path

MODULE_PATH = Path(__file__).with_name("dependency_source.py")
HANG_GUARD = 60
# Fixture processes end themselves after this long, bounding the leak of a
# reverted implementation far above any loaded-host scheduling delay.
CHILD_LIFETIME = 30
# How long a kill waits for the writer to handle a signal that was sent to it.
FORWARD_LIMIT = 15

WRITER = textwrap.dedent("""\
    import os, signal, sys, threading, time
    from pathlib import Path
    root = Path(sys.argv[1])
    def acknowledge(signum, frame):
        (root / 'forwarded').touch()
    signal.signal(signal.SIGTERM, acknowledge)
    signal.signal(signal.SIGINT, acknowledge)
    watch = threading.Timer(@LIFETIME@, lambda: os._exit(8))
    watch.daemon = True
    watch.start()
    work = (root / 'work').open('ab', buffering=0)
    (root / 'writer-ready').touch()
    while True:
        work.write(b'x')
        time.sleep(0.005)
    """)

LEADER = textwrap.dedent("""\
    import os, signal, subprocess, sys, threading, time
    from pathlib import Path
    root = Path(@ROOT@)
    (root / 'spawned').touch()
    watch = threading.Timer(@LIFETIME@, lambda: os._exit(8))
    watch.daemon = True
    watch.start()
    disposition = signal.SIG_IGN if (root / 'mode').read_text(encoding='utf-8') == 'ignore' else signal.SIG_DFL
    signal.signal(signal.SIGTERM, disposition)
    signal.signal(signal.SIGINT, disposition)
    witness = os.open(root / 'witness', os.O_WRONLY)
    subprocess.Popen([sys.executable, '-I', '-B', '-c', @WRITER@, str(root)], pass_fds=(witness,))
    until = time.monotonic() + @LIFETIME@
    while not (root / 'writer-ready').exists():
        assert time.monotonic() < until, 'writer did not start'
        time.sleep(0.005)
    (root / 'ready.tmp').write_text(str(os.getpgrp()), encoding='ascii')
    os.rename(root / 'ready.tmp', root / 'ready')
    time.sleep(@LIFETIME@)
    """)

DRIVER = textwrap.dedent("""\
    import importlib.util, json, os, signal, sys, threading, time
    from pathlib import Path
    spec = importlib.util.spec_from_file_location('source_helper', sys.argv[1])
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    root = Path(sys.argv[2])
    placement, kind, signum, repeat = sys.argv[3], sys.argv[4], int(sys.argv[5]), sys.argv[6] == 'repeat'
    os.environ.clear()
    os.environ['PATH'] = str(root / 'bin')
    source = root / 'source'
    witness = os.open(root / 'witness', os.O_RDONLY | os.O_NONBLOCK)
    def retired():
        try:
            return os.read(witness, 1) == b''
        except BlockingIOError:
            return False
    report = {'calls': [], 'retired_in_handler': [], 'restored_in_handler': []}
    signals = (signal.SIGINT, signal.SIGTERM)
    def application(sig, frame):
        report['calls'].append(sig)
        report['retired_in_handler'].append(retired())
        report['restored_in_handler'].append(all(signal.getsignal(s) is application for s in signals))
    if kind == 'handler':
        previous = {s: application for s in signals}
    elif kind == 'python-default':
        previous = {signal.SIGINT: signal.default_int_handler, signal.SIGTERM: signal.SIG_DFL}
    else:
        previous = {s: signal.SIG_DFL for s in signals}
    for s, callback in previous.items():
        signal.signal(s, callback)
    fired = []
    forwarding = []
    native_killpg = os.killpg
    def killpg(pgid, sig):
        if repeat and not fired:
            # The same signal again, while the first is being retired.
            fired.append(sig)
            os.kill(os.getpid(), signum)
        if sig != signal.SIGKILL:
            native_killpg(pgid, sig)
            forwarding.append(sig)
            return
        # The helper allows the group 100 ms. A loaded host may not schedule the
        # writer in that time, so hold the kill until the writer has handled the
        # signal that was sent. Nothing is held when no signal was sent.
        until = time.monotonic() + @FORWARD_LIMIT@
        late = False
        while forwarding and not (root / 'forwarded').exists() and time.monotonic() < until:
            late = True
            time.sleep(0.005)
        if late:
            time.sleep(0.1)
        native_killpg(pgid, sig)
    os.killpg = killpg
    outcome = []
    try:
        if placement == 'main':
            module.git(source, '--version')
        else:
            errors = []
            with module.CommandCancellation() as owner:
                def run():
                    try:
                        module.git(source, '--version', **({} if placement == 'worker-no-owner' else {'cancellation': owner}))
                    except BaseException as error:
                        errors.append(error)
                worker = threading.Thread(target=run)
                worker.start()
                worker.join()
                if placement == 'worker-no-owner':
                    outcome.append(repr(errors))
            if placement != 'worker-no-owner':
                outcome.append('worker-' + type(errors[0]).__name__ if errors else 'worker-returned')
        outcome.append('returned')
    except BaseException as error:
        outcome.append(type(error).__name__)
    report['outcome'] = outcome
    report['retired_after'] = retired()
    report['restored_after'] = all(signal.getsignal(s) is previous[s] for s in signals)
    report['fired'] = fired
    print(json.dumps(report), flush=True)
    """)


def fixture_text(text, **values):
    for key, value in values.items():
        text = text.replace("@" + key + "@", value)
    return text


@unittest.skipUnless(os.name == "posix" and hasattr(os, "mkfifo"), "POSIX process groups and FIFOs")
class SourceCommandCancellation(unittest.TestCase):
    def run_scenario(self, placement, kind, signum, *, repeat=False, leader="ignore",
                     external_repeat=False, deliver=True):
        with tempfile.TemporaryDirectory(prefix="rmlui-cancel-") as directory:
            root = Path(directory).resolve(strict=True)
            (root / "source").mkdir()
            (root / "bin").mkdir()
            (root / "mode").write_text(leader, encoding="utf-8")
            os.mkfifo(root / "witness")
            leader_source = fixture_text(
                LEADER, ROOT=repr(str(root)), LIFETIME=str(CHILD_LIFETIME),
                WRITER=repr(fixture_text(WRITER, LIFETIME=str(CHILD_LIFETIME))))
            (root / "git.py").write_text(leader_source, encoding="utf-8")
            executable = root / "bin" / "git"
            executable.write_text("#!/bin/sh\nexec %s -I -B %s \"$@\"\n"
                                  % (shlex.quote(sys.executable), shlex.quote(str(root / "git.py"))),
                                  encoding="utf-8")
            executable.chmod(0o755)
            (root / "driver.py").write_text(
                fixture_text(DRIVER, FORWARD_LIMIT=str(FORWARD_LIMIT)), encoding="utf-8")
            # Held for the whole scenario: its end-of-file is the group witness.
            witness = os.open(root / "witness", os.O_RDONLY | os.O_NONBLOCK)
            process = subprocess.Popen(
                [sys.executable, "-I", "-B", str(root / "driver.py"), str(MODULE_PATH.resolve()), str(root),
                 placement, kind, str(int(signum)), "repeat" if repeat else "once"],
                stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            try:
                if deliver:
                    until = time.monotonic() + HANG_GUARD
                    while not (root / "ready").exists():
                        if process.poll() is not None:
                            self.fail("driver ended before Git was ready: "
                                      + process.communicate(timeout=HANG_GUARD)[0].decode("utf-8", "replace"))
                        if time.monotonic() >= until:
                            self.fail("fake Git did not become ready")
                        time.sleep(0.005)
                    os.kill(process.pid, signum)
                    if external_repeat:
                        # The group has now received the forwarded original: the
                        # driver is mid-cleanup, retiring it.
                        until = time.monotonic() + HANG_GUARD
                        while not (root / "forwarded").exists():
                            if process.poll() is not None or time.monotonic() >= until:
                                break
                            time.sleep(0.005)
                        if process.poll() is None:
                            try:
                                os.kill(process.pid, signum)
                            except ProcessLookupError:
                                pass
                output = process.communicate(timeout=HANG_GUARD)[0].decode("utf-8", "replace")
                try:
                    members_gone = os.read(witness, 1) == b""
                except BlockingIOError:
                    members_gone = False
                lines = [line for line in output.splitlines() if line.startswith("{")]
                return {
                    "returncode": process.returncode,
                    "output": output,
                    "report": json.loads(lines[-1]) if lines else None,
                    "members_gone": members_gone,
                    "forwarded": (root / "forwarded").exists(),
                    "spawned": (root / "spawned").exists(),
                }
            finally:
                if process.poll() is None:
                    process.kill()
                    process.communicate(timeout=HANG_GUARD)
                try:
                    alive = os.read(witness, 1) != b""
                except BlockingIOError:
                    alive = True
                if alive and (root / "ready").exists():
                    # Only this scenario's own group holds the FIFO open.
                    pgid = int((root / "ready").read_text(encoding="ascii"))
                    try:
                        os.killpg(pgid, signal.SIGKILL)
                    except ProcessLookupError:
                        pass
                os.close(witness)

    def assert_group_retired_and_signal_forwarded(self, result, label):
        self.assertTrue(result["spawned"], label)
        self.assertTrue(result["forwarded"], label + ": the original signal never reached the Git group")
        self.assertTrue(result["members_gone"], label + ": a Git group member outlived the call\n" + result["output"])

    def test_default_disposition_terminates_only_after_group_retired(self):
        for placement in ("main", "worker"):
            for signum in (signal.SIGTERM, signal.SIGINT):
                for leader in ("ignore", "die"):
                    label = f"{placement} {signal.Signals(signum).name} leader-{leader}"
                    with self.subTest(label):
                        result = self.run_scenario(placement, "default", signum, leader=leader)
                        # Death by the original signal proves restoration happened
                        # before forwarding: a still-installed handler would not end it.
                        self.assertEqual(result["returncode"], -int(signum), label + "\n" + result["output"])
                        self.assert_group_retired_and_signal_forwarded(result, label)

    def test_application_handler_runs_once_after_group_retired_and_restoration(self):
        for placement in ("main", "worker"):
            for signum in (signal.SIGTERM, signal.SIGINT):
                for leader in ("ignore", "die"):
                    label = f"{placement} {signal.Signals(signum).name} leader-{leader}"
                    with self.subTest(label):
                        result = self.run_scenario(placement, "handler", signum, leader=leader)
                        self.assertEqual(result["returncode"], 0, label + "\n" + result["output"])
                        report = result["report"]
                        self.assertEqual(report["calls"], [int(signum)], label)
                        self.assertEqual(report["retired_in_handler"], [True], label + ": group alive at forwarding")
                        self.assertEqual(report["restored_in_handler"], [True], label)
                        self.assertTrue(report["restored_after"], label)
                        self.assertTrue(report["retired_after"], label)
                        self.assertIn(report["outcome"][0], ("Refusal", "worker-Refusal"),
                                      label + ": the caller never saw the cancellation")
                        self.assert_group_retired_and_signal_forwarded(result, label)

    def test_repeated_same_signal_during_cleanup_forwards_once(self):
        for placement in ("main", "worker"):
            for signum in (signal.SIGTERM, signal.SIGINT):
                label = f"{placement} {signal.Signals(signum).name}"
                with self.subTest(label):
                    result = self.run_scenario(placement, "handler", signum, repeat=True)
                    self.assertEqual(result["returncode"], 0, label + "\n" + result["output"])
                    report = result["report"]
                    self.assertEqual(report["fired"], [int(signum)], label + ": no repeat was delivered")
                    self.assertEqual(report["calls"], [int(signum)], label)
                    self.assertEqual(report["retired_in_handler"], [True], label)
                    self.assertTrue(report["restored_after"], label)
                    self.assert_group_retired_and_signal_forwarded(result, label)
                    default = self.run_scenario(placement, "default", signum, repeat=True)
                    self.assertEqual(default["returncode"], -int(signum), label + "\n" + default["output"])
                    self.assert_group_retired_and_signal_forwarded(default, label)

    def test_external_repeat_after_forwarding_cannot_leave_a_writer(self):
        for placement in ("main", "worker"):
            for signum in (signal.SIGTERM, signal.SIGINT):
                label = f"{placement} {signal.Signals(signum).name}"
                with self.subTest(label):
                    result = self.run_scenario(placement, "default", signum, external_repeat=True)
                    self.assertEqual(result["returncode"], -int(signum), label + "\n" + result["output"])
                    self.assert_group_retired_and_signal_forwarded(result, label)

    def test_default_interrupt_handler_raises_keyboard_interrupt_after_retirement(self):
        for placement in ("main", "worker"):
            with self.subTest(placement):
                result = self.run_scenario(placement, "python-default", signal.SIGINT)
                self.assertEqual(result["returncode"], 0, result["output"])
                report = result["report"]
                self.assertIn("KeyboardInterrupt", report["outcome"])
                self.assertTrue(report["restored_after"])
                self.assertTrue(report["retired_after"])
                self.assert_group_retired_and_signal_forwarded(result, placement)

    def test_worker_without_an_owner_cannot_register_handlers_and_never_spawns(self):
        result = self.run_scenario("worker-no-owner", "default", signal.SIGTERM, deliver=False)
        self.assertEqual(result["returncode"], 0, result["output"])
        self.assertIn("main-thread owner", result["report"]["outcome"][0])
        self.assertFalse(result["spawned"], "a worker without an owner launched Git")
        self.assertTrue(result["report"]["restored_after"])


if __name__ == "__main__":
    unittest.main()
