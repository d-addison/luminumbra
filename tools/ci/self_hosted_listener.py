#!/usr/bin/env python3
"""One Linux assignment per isolated supervisor process. No stock runner path.

The trusted host passes an accepted Unix stream as stdin. Its peer is the
dedicated service bridge, which must keep its read half open until completion.
Only the authenticated dispatch and event projection below can supply metadata.
"""

from contextlib import ExitStack, contextmanager
import ctypes
import json
import os
from pathlib import Path
import select
import signal
import socket
import struct
import subprocess
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
import qualify_self_hosted as host  # noqa: E402
import self_hosted_admission as admission  # noqa: E402
from self_hosted_admission import Denied, require  # noqa: E402


def fields(value, *names):
    require(type(value) is dict and value.keys() == set(names), "incomplete or unknown service metadata")
    return value


def repository(value):
    return fields(value, "full_name")["full_name"]


def normalize(data, policy, pid):
    """Bind launch identity to the dispatch, and derive head/base from its event."""
    job = fields(admission.parse_json(data), "job_id", "run_id", "run_attempt", "LUM_SELF_HOSTED",
                 "repository", "event", "ref", "revision", "cancelled", "payload")
    plan = admission.LaunchPlan(policy.command, pid, policy.source_uid, policy.worker_uid, policy.worker_gid,
                                job["job_id"], job["run_id"], job["run_attempt"], job["LUM_SELF_HOSTED"])
    admission.validate_plan(plan)
    assignment = {key: value for key, value in job.items() if key not in ("payload", "LUM_SELF_HOSTED")}
    event = job["payload"]
    if job["event"] == "pull_request":
        fields(event, "repository", "number", "pull_request")
        pr = fields(event["pull_request"], "number", "head", "base")
        require(admission.positive_integer(pr["number"]) and pr["number"] == event["number"],
                "pull request number mismatch")
        head = fields(pr["head"], "repo", "sha")
        base = fields(pr["base"], "repo")
        assignment.update(head_repository=repository(head["repo"]), base_repository=repository(base["repo"]),
                          head_revision=head["sha"], pull_request=event["number"])
    elif job["event"] == "push":
        fields(event, "repository", "ref", "after")
        require(job["ref"] == event["ref"], "push ref mismatch")
        assignment.update(head_repository=job["repository"], base_repository=job["repository"],
                          head_revision=event["after"], pull_request=None)
    else:
        raise Denied("unsupported event")
    require(repository(event["repository"]) == job["repository"], "event repository mismatch")
    normalized = json.dumps(assignment, separators=(",", ":"), sort_keys=True, allow_nan=False).encode("ascii")
    admission.validate_assignment(normalized, plan)
    return plan, normalized


class Cancellation:
    def __init__(self, channel):
        self.stopped = False
        self.poller = select.poll()
        # A write-half close terminates the frame. Full close, including a
        # crashed or cancelling source, yields POLLHUP even with mask zero.
        self.poller.register(channel, 0)

    def stop(self, *_args):
        self.stopped = True

    def check(self, policy):
        require(host.switch(policy), "host kill switch off")
        require(not self.stopped and not self.poller.poll(0), "assignment cancelled or source lost")


def reserve(state, job_id):
    # No deletion on any path, even if exec fails. One UUID, across attempts,
    # processes and restarts. Persist the directory entry before allowing exec.
    require(admission.valid_job_id(job_id), "invalid replay key")
    try:
        descriptor = os.open(job_id, os.O_CREAT | os.O_EXCL | os.O_WRONLY | os.O_NOFOLLOW, 0o600, dir_fd=state)
    except FileExistsError as error:
        raise Denied("assignment replay") from error
    os.close(descriptor)
    os.fsync(state)


def prepare_supervisor():
    # This one-shot process owns waitpid(-1). It must never run in a shared
    # service process, or call Python preexec_fn from a multithreaded parent.
    require(len(os.listdir("/proc/self/task")) == 1, "single-threaded supervisor required")
    with open("/proc/thread-self/children", "rb") as children:
        require(not children.read(1), "supervisor already owns children")
    signal.signal(signal.SIGCHLD, signal.SIG_DFL)
    prctl = ctypes.CDLL(None, use_errno=True).prctl
    for option in (36, 38):  # PR_SET_CHILD_SUBREAPER and PR_SET_NO_NEW_PRIVS
        if prctl(option, 1, 0, 0, 0) != 0:
            raise OSError(ctypes.get_errno(), "cannot establish supervisor isolation")


@contextmanager
def containment(policy):
    import fcntl

    with host.directory(policy.cgroup) as cgroup, ExitStack() as stack:
        fcntl.flock(cgroup, fcntl.LOCK_EX | fcntl.LOCK_NB)
        host.check_leaf(cgroup)

        def control(name):
            descriptor = os.open(name, os.O_WRONLY | os.O_NOFOLLOW | os.O_CLOEXEC, dir_fd=cgroup)
            stack.callback(os.close, descriptor)
            return descriptor

        yield cgroup, control("cgroup.procs"), control("cgroup.kill")


def cleanup(process, cgroup, kill_fd):
    """Kill the whole leaf even on normal exit. Reap adopted orphans as well."""
    deadline = time.monotonic() + admission.ADMISSION_SECONDS
    try:
        if os.write(kill_fd, b"1") != 1:
            raise OSError("cgroup kill failed")
    except OSError:
        if process is not None:
            process.kill()
        raise
    finally:
        if process is not None:
            process.wait(timeout=admission.remaining(deadline))
        while True:
            remaining = admission.remaining(deadline)
            try:
                child, _ = os.waitpid(-1, os.WNOHANG)
            except ChildProcessError:
                break
            if not child:
                time.sleep(min(0.01, remaining))
    host.check_empty(cgroup)


def supervise(channel, policy, cancellation):
    require(sys.platform == "linux" and os.geteuid() == 0, "privileged Linux supervisor required")
    deadline = time.monotonic() + admission.ADMISSION_SECONDS
    pid, uid, gid = admission.peer_credentials(channel)
    require(pid > 0 and (uid, gid) == (policy.source_uid, policy.source_gid), "unauthenticated service bridge")
    cancellation.check(policy)
    plan, data = normalize(admission.receive_frame(channel, deadline), policy, pid)
    cancellation.check(policy)
    host.check_accounts(policy)
    host.check_home(policy)
    host.check_worker(policy)
    host.check_state(policy)
    prepare_supervisor()
    with host.directory(policy.state) as state, containment(policy) as (cgroup, procs_fd, kill_fd):
        reserve(state, plan.job_id)
        # Even a late failure returning the process handle must drain the
        # exclusively owned leaf. waitpid also covers an unreturned leader.
        process = None
        try:
            expires = time.monotonic() + policy.max_seconds
            process = admission.spawn_worker(data, plan, deadline, before_spawn=lambda: cancellation.check(policy),
                                             cgroup_fd=procs_fd)
            while True:
                cancellation.check(policy)
                remaining = admission.remaining(expires)
                try:
                    result = process.wait(timeout=min(0.25, remaining))
                except subprocess.TimeoutExpired:
                    continue
                cancellation.check(policy)
                admission.remaining(expires)
                return result
        finally:
            cleanup(process, cgroup, kill_fd)


def main(path):
    require(sys.platform == "linux" and sys.flags.isolated and sys.flags.no_site and sys.dont_write_bytecode,
            "isolated Linux interpreter required")
    policy = host.load_policy(path)
    with socket.socket(fileno=0) as channel:
        cancellation = Cancellation(channel)
        for signum in (signal.SIGTERM, signal.SIGHUP, signal.SIGINT):
            signal.signal(signum, cancellation.stop)
        return supervise(channel, policy, cancellation)


if __name__ == "__main__":
    if len(sys.argv) != 2:
        raise SystemExit("Usage: self_hosted_listener.py ABSOLUTE_POLICY_PATH")
    try:
        result = main(sys.argv[1])
    except (OSError, ValueError, KeyError, struct.error, subprocess.SubprocessError):
        raise SystemExit("Assignment refused or supervisor failed")
    raise SystemExit(result if result >= 0 else 1)
