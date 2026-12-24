#!/usr/bin/env python3
"""Local service bridge between GitHub and the one-shot admission supervisor.

It runs as the policy's source account under a host service manager. It reads
the assignment, the event and the repository variable from the GitHub REST API
with a host-owned read-only token, never from anything a job can write, and
hands one assignment at a time to self_hosted_listener.py over the root-owned
supervisor socket. It implements no part of the Actions runner protocol and no
workflow requests its label, so installing it routes nothing.
"""

from dataclasses import dataclass
import json
import os
from pathlib import Path, PurePosixPath
import re
import select
import signal
import socket
import stat
import struct
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
import uuid

sys.path.insert(0, str(Path(__file__).resolve().parent))
import qualify_self_hosted as host  # noqa: E402
import self_hosted_admission as admission  # noqa: E402
from self_hosted_admission import Denied, require  # noqa: E402


API = "https://api.github.com"
PREFIX = f"/repos/{admission.REPOSITORY}"
MAX_RESPONSE = 8 * 1024 * 1024  # One page of 100 runs or jobs is far smaller.
REQUEST_SECONDS = 20
SEND_SECONDS = 5
# A completed job with one of these conclusions still owns its worker until it exits.
FINISHED_NORMALLY = ("success", "failure", "neutral")


@dataclass(frozen=True)
class Config:
    socket: str
    token: str
    label: str
    poll_seconds: int


def load_config(path):
    require(sys.platform == "linux", "Linux required")
    raw = admission.parse_json(host.read_file(path, admission.MAX_JSON))
    require(type(raw) is dict and set(raw) == set(Config.__annotations__), "invalid bridge fields")
    config = Config(**raw)
    admission.absolute_path(config.socket)
    admission.absolute_path(config.token)
    require(type(config.label) is str and re.fullmatch(r"lum-[a-z0-9-]{1,40}", config.label), "invalid label")
    require(admission.positive_integer(config.poll_seconds) and 5 <= config.poll_seconds <= 300,
            "invalid poll interval")
    return config


def read_token(path):
    descriptor = admission.open_protected(path)
    try:
        require(not os.fstat(descriptor).st_mode & stat.S_IRWXO, "token readable by other accounts")
        data = os.read(descriptor, 4096)
    finally:
        os.close(descriptor)
    token = data.removesuffix(b"\n")
    require(re.fullmatch(rb"[A-Za-z0-9_]{20,255}", token), "invalid token")
    return token.decode("ascii")


class NoRedirect(urllib.request.HTTPRedirectHandler):
    # urllib would repeat the Authorization header to the redirect target.
    def redirect_request(self, *_args):
        return None


class GitHub:
    """Read-only client for this one repository. Fixed host, no proxy or redirect."""

    def __init__(self, token, opener=None):
        self.token = token
        self.opener = opener or urllib.request.build_opener(urllib.request.ProxyHandler({}), NoRedirect)

    def get(self, path):
        request = urllib.request.Request(API + PREFIX + path, headers={
            "Accept": "application/vnd.github+json", "Authorization": f"Bearer {self.token}",
            "User-Agent": "luminumbra-runner-bridge", "X-GitHub-Api-Version": "2022-11-28"})
        try:
            fetch = self.opener.open
            with fetch(request, timeout=REQUEST_SECONDS) as response:
                require(response.status == 200, "unexpected API status")
                data = response.read(MAX_RESPONSE + 1)
            require(len(data) <= MAX_RESPONSE, "oversized API response")
            value = json.loads(data.decode("utf-8"), object_pairs_hook=admission.unique_object)
        except (OSError, ValueError, RecursionError) as error:
            if isinstance(error, Denied):
                raise
            raise Denied(f"API request failed: {type(error).__name__}") from error
        require(type(value) is dict, "unexpected API response")
        return value


def member(value, *names):
    for name in names:
        require(type(value) is dict and name in value, "incomplete API response")
        value = value[name]
    return value


def enabled(api):
    """The repository variable, exactly as stored. A missing variable is off."""
    value = member(api.get("/actions/variables/LUM_SELF_HOSTED"), "value")
    require(type(value) is str, "invalid repository variable")
    return value if value.lower() == "true" else None


def trusted_run(run):
    """Same-repository push or pull request only. Forks stop here, before their jobs are read."""
    return (member(run, "event") in ("push", "pull_request")
            and type(run.get("repository")) is dict and run["repository"].get("full_name") == admission.REPOSITORY
            and type(run.get("head_repository")) is dict
            and run["head_repository"].get("full_name") == admission.REPOSITORY)


def queued_jobs(api, label):
    """Yield (run, job) pairs that ask for exactly this host's labels."""
    wanted = {"self-hosted", "linux", label}
    seen = set()
    for status in ("queued", "in_progress"):
        for run in member(api.get(f"/actions/runs?status={status}&per_page=100"), "workflow_runs"):
            run_id = member(run, "id")
            require(admission.positive_integer(run_id), "invalid run identity")
            if run_id in seen or not trusted_run(run):
                continue
            seen.add(run_id)
            for job in member(api.get(f"/actions/runs/{run_id}/jobs?filter=latest&per_page=100"), "jobs"):
                labels = member(job, "labels")
                require(type(labels) is list and all(type(item) is str for item in labels), "invalid labels")
                if member(job, "status") == "queued" and {item.lower() for item in labels} == wanted:
                    yield run, job


def build_dispatch(api, run, job, variable):
    """Turn API facts into the listener's dispatch and its strict event projection."""
    require(trusted_run(run), "external or unsupported run")
    run_id, attempt, job_id = member(run, "id"), member(run, "run_attempt"), member(job, "id")
    require(all(map(admission.positive_integer, (run_id, attempt, job_id))), "invalid job identity")
    require(member(job, "run_id") == run_id and member(job, "run_attempt") == attempt, "job and run differ")
    head = member(run, "head_sha")
    require(member(job, "head_sha") == head, "job and run revisions differ")
    # Stable across bridge restarts, so the supervisor's replay store covers it.
    identity = f"https://github.com/{admission.REPOSITORY}/actions/runs/{run_id}/attempts/{attempt}/jobs/{job_id}"
    dispatch = {"job_id": str(uuid.uuid5(uuid.NAMESPACE_URL, identity)), "run_id": run_id,
                "run_attempt": attempt, "LUM_SELF_HOSTED": variable, "repository": admission.REPOSITORY,
                "event": run["event"], "cancelled": False}
    repository = {"full_name": admission.REPOSITORY}
    if run["event"] == "push":
        branch = member(run, "head_branch")
        require(type(branch) is str and branch, "missing branch")
        ref = f"refs/heads/{branch}"
        # A run does not say whether it was pushed to a branch or a tag. Only a
        # branch that still points at the run's commit is admitted.
        tip = api.get("/git/ref/heads/" + urllib.parse.quote(branch, safe="/"))
        require(member(tip, "ref") == ref and member(tip, "object", "sha") == head, "not the branch tip")
        dispatch.update(ref=ref, revision=head, payload={"repository": repository, "ref": ref, "after": head})
        return dispatch
    pulls = member(run, "pull_requests")
    require(type(pulls) is list and len(pulls) == 1, "pull request not identified")
    number = member(pulls[0], "number")
    require(admission.positive_integer(number), "invalid pull request number")
    pull = api.get(f"/pulls/{number}")
    head_name, base_name = member(pull, "head", "repo", "full_name"), member(pull, "base", "repo", "full_name")
    require(head_name == base_name == admission.REPOSITORY, "external pull request")
    require(member(pull, "number") == number and member(pull, "state") == "open"
            and member(pull, "head", "sha") == head and member(pull, "mergeable") is True,
            "pull request closed, moved or unmergeable")
    dispatch.update(ref=f"refs/pull/{number}/merge", revision=member(pull, "merge_commit_sha"), payload={
        "repository": repository, "number": number, "pull_request": {
            "number": number, "head": {"repo": {"full_name": head_name}, "sha": head},
            "base": {"repo": {"full_name": base_name}}}})
    return dispatch


def connect(path):
    """Connect to the root-owned supervisor socket through a protected directory."""
    with host.directory(str(PurePosixPath(path).parent)):
        channel = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        try:
            channel.settimeout(SEND_SECONDS)
            channel.connect(path)
            require(admission.peer_credentials(channel)[1] == 0, "supervisor socket not owned by root")
        except BaseException:
            channel.close()
            raise
    return channel


def still_wanted(api, job_id):
    if enabled(api) is None:
        return False
    job = api.get(f"/actions/jobs/{job_id}")
    return member(job, "status") != "completed" or member(job, "conclusion") in FINISHED_NORMALLY


def hand_off(api, channel, dispatch, job_id, poll_seconds):
    """Send one frame and keep the read half open. Closing the channel cancels the job."""
    data = json.dumps(dispatch, separators=(",", ":"), sort_keys=True, allow_nan=False).encode("ascii")
    require(len(data) <= admission.MAX_JSON, "invalid assignment size")
    with channel:
        channel.sendall(struct.pack("!I", len(data)) + data)
        channel.shutdown(socket.SHUT_WR)
        deadline = time.monotonic() + poll_seconds
        while True:
            if select.select([channel], [], [], max(0.0, deadline - time.monotonic()))[0]:
                # The supervisor sends nothing. Readable means it finished or died.
                return "closed"
            try:
                wanted = still_wanted(api, job_id)
            except Denied:
                wanted = False  # Unknown state cancels.
            if not wanted:
                return "cancelled"
            deadline = time.monotonic() + poll_seconds


def serve_once(api, config, offered, open_channel=connect):
    """Hand off at most one new job. Returns whether one reached the supervisor."""
    variable = enabled(api)
    if variable is None:
        return False
    for run, job in queued_jobs(api, config.label):
        key = (member(run, "id"), member(run, "run_attempt"), member(job, "id"))
        if key in offered:
            continue
        try:
            dispatch = build_dispatch(api, run, job, variable)
        except Denied as error:
            print(f"job {key[2]} not admitted: {error}", file=sys.stderr, flush=True)
            continue  # Retried on a later poll; mergeability can still be pending.
        channel = open_channel(config.socket)
        # One offer per attempt: the supervisor's replay store refuses a second.
        offered.add(key)
        outcome = hand_off(api, channel, dispatch, key[2], config.poll_seconds)
        print(f"job {key[2]}: supervisor {outcome}", file=sys.stderr, flush=True)
        return True
    return False


def main(path):
    config = load_config(path)
    api = GitHub(read_token(config.token))
    # SystemExit unwinds hand_off, closing the channel and cancelling the job.
    signal.signal(signal.SIGTERM, lambda *_args: sys.exit(0))
    offered = set()
    while True:
        try:
            serve_once(api, config, offered)
        except (Denied, OSError) as error:
            print(f"bridge poll failed: {error}", file=sys.stderr, flush=True)
        time.sleep(config.poll_seconds)


if __name__ == "__main__":
    if len(sys.argv) != 2:
        raise SystemExit("Usage: self_hosted_bridge.py ABSOLUTE_CONFIG_PATH")
    main(sys.argv[1])
