#!/usr/bin/env python3
"""Resolve a published release and its independently expected source commit.

Only read-only gh commands are used. A missing publication is a normal empty
result; ambiguous, incomplete or malformed lookup results fail closed.
"""

from __future__ import annotations

import argparse
from datetime import datetime
import json
from pathlib import Path
import re
import sys
from typing import Optional, Sequence

sys.path.append(str(Path(__file__).resolve().parent))
import verify_release as verifier  # noqa: E402

# Bound release enumeration. A saturated response is refused, never truncated
# into a possibly false unique match. gh follows pagination up to this limit.
RELEASE_LIMIT = 200
RUN_ID = re.compile(r"[1-9][0-9]{0,19}")
TIMESTAMP = re.compile(r"[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}Z")
OUTPUT_PATH = re.compile(r"[^\x00\r\n]+")
CONCLUSIONS = frozenset({"success", "failure", "neutral", "cancelled", "skipped",
                         "timed_out", "action_required", "stale", "startup_failure"})


def valid_conclusion(value) -> bool:
    return value is None or (isinstance(value, str) and value in CONCLUSIONS)


def lookup(runner: verifier.Runner, argv: Sequence[str]):
    rc, out, err = runner.run(argv)
    if rc:
        raise ValueError(f"lookup failed (exit {rc}): {err.strip()[:300]}")
    try:
        return json.loads(out)
    except ValueError as exc:
        raise ValueError("lookup returned invalid JSON") from exc


def timestamp(value) -> datetime:
    if not isinstance(value, str) or TIMESTAMP.fullmatch(value) is None:
        raise ValueError("missing or invalid publication/run timestamp")
    return datetime.strptime(value, "%Y-%m-%dT%H:%M:%SZ")


def release_commit(repo: str, tag: str, runner: verifier.Runner) -> str:
    for event in ("workflow_dispatch", "push"):
        runs = lookup(runner, ["gh", "run", "list", "--repo", repo, "--workflow", "release.yml",
                               "--branch", tag, "--event", event, "--status", "success",
                               "--limit", "1", "--json", "headSha"])
        if not isinstance(runs, list) or len(runs) > 1:
            raise ValueError("malformed successful release run lookup")
        if runs:
            sha = runs[0].get("headSha") if isinstance(runs[0], dict) else None
            if not isinstance(sha, str) or verifier.SHA40_PATTERN.fullmatch(sha) is None:
                raise ValueError("successful release run has an invalid headSha")
            return sha
    raise ValueError(f"no successful release.yml run for {tag}; pass expected_commit on manual dispatch")


def published_tag(repo: str, run_id: str, runner: verifier.Runner) -> str:
    run = lookup(runner, ["gh", "api", f"repos/{repo}/actions/runs/{run_id}"])
    if not isinstance(run, dict) or "conclusion" not in run or not valid_conclusion(run["conclusion"]):
        raise ValueError("malformed Release cut run")
    if run["conclusion"] != "success":
        return ""
    started = timestamp(run.get("run_started_at") or run.get("created_at"))
    pages = lookup(runner, ["gh", "api", f"repos/{repo}/actions/runs/{run_id}/jobs?per_page=100",
                            "--paginate", "--slurp"])
    # GitHub limits jobs per workflow; also refuse abnormal pagination explicitly.
    if not isinstance(pages, list) or not pages or len(pages) > 100:
        raise ValueError("malformed or oversized Release cut job pages")
    publish = []
    for page in pages:
        if not isinstance(page, dict) or not isinstance(page.get("jobs"), list) or len(page["jobs"]) > 100:
            raise ValueError("malformed Release cut jobs")
        for job in page["jobs"]:
            if (not isinstance(job, dict) or not isinstance(job.get("name"), str)
                    or "conclusion" not in job or not valid_conclusion(job["conclusion"])):
                raise ValueError("malformed Release cut job")
            if job["name"] == "publish":
                publish.append(job["conclusion"])
    if len(publish) > 1:
        raise ValueError("ambiguous Release cut publish jobs")
    if publish != ["success"]:
        return ""
    releases = lookup(runner, ["gh", "release", "list", "--repo", repo, "--exclude-drafts",
                               "--limit", str(RELEASE_LIMIT), "--json", "tagName,isDraft,publishedAt"])
    if not isinstance(releases, list) or len(releases) >= RELEASE_LIMIT:
        raise ValueError("malformed or saturated release lookup; cannot prove a unique publication")
    matches = []
    for release in releases:
        if not isinstance(release, dict) or not isinstance(release.get("isDraft"), bool):
            raise ValueError("malformed release lookup")
        if release["isDraft"]:
            continue
        published = timestamp(release.get("publishedAt"))
        if published >= started:
            tag = release.get("tagName")
            if not isinstance(tag, str):
                raise ValueError("missing published tag")
            matches.append(verifier._release_tag(tag))
    if len(matches) > 1:
        raise ValueError("multiple releases published since the Release cut run started")
    return matches[0] if matches else ""


def parse_args(argv: Optional[Sequence[str]] = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repo", required=True, type=verifier._pattern(verifier.REPO_PATTERN, "OWNER/NAME"))
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--tag", type=verifier._release_tag)
    mode.add_argument("--release-cut-run", type=verifier._pattern(RUN_ID, "positive run ID"))
    parser.add_argument("--expected-commit", type=verifier._pattern(verifier.SHA40_PATTERN, "40 lowercase hex"))
    parser.add_argument("--github-output", required=True, type=verifier._pattern(OUTPUT_PATH, "output path"))
    args = parser.parse_args(argv)
    if args.expected_commit and not args.tag:
        parser.error("--expected-commit requires --tag")
    return args


def main(argv: Optional[Sequence[str]] = None, runner: Optional[verifier.Runner] = None) -> int:
    args = parse_args(argv)
    runner = runner or verifier.Runner()
    try:
        tag = args.tag or published_tag(args.repo, args.release_cut_run, runner)
        commit = (args.expected_commit or release_commit(args.repo, tag, runner)) if tag else ""
        # Validate all lookup data before appending either workflow output.
        with Path(args.github_output).open("a", encoding="utf-8", newline="\n") as output:
            output.write(f"tag={tag}\ncommit={commit}\n")
        print(f"Resolved {tag} at {commit}" if tag else "Nothing published; no verification needed")
        return 0
    except (ValueError, OSError, argparse.ArgumentTypeError) as exc:
        print(f"Cannot resolve release target: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
