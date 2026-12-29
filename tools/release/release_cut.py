#!/usr/bin/env python3
"""Decide release cuts from captured inputs; never mutate repository state."""

import argparse
from dataclasses import asdict, dataclass
from datetime import datetime, timedelta, timezone
import json
import os
from pathlib import Path
import re
import stat
import subprocess
import sys
import time


# main (RC and final cuts) needs the validator's release record and the native
# verdicts. devel only reports CI readiness for promotion: its record and verdicts
# cannot exist before the version change reaches main.
REQUIRED_GATES = ("release-gates", "native-evidence", "windows-hosted")
PROMOTE_GATES = ("release-gates", "windows-self-hosted", "windows-hosted")
# Owner decision, 2026-12-23: the full Windows run starts with 1.0.0. Earlier releases
# need CI alone; release.yml still builds and packages Windows before it can publish.
PRE_1_0_GATES = ("release-gates",)
# Three days tolerates two missed daily runs without hiding a multi-week gap.
WINDOWS_MAX_AGE_DAYS = 3
# Discover delayed/queued runs too; freshness is measured at job completion.
WINDOWS_DISCOVERY_DAYS = 35
WINDOWS_WORKFLOW = "398983695"
WINDOWS_PATH = ".github/workflows/windows-daily.yml"
VERSION = re.compile(r"(0|[1-9]\d*)\.(0|[1-9]\d*)\.(0|[1-9]\d*)(-dev|-rc\.([1-9]\d*))?")
SHA = re.compile(r"[0-9a-fA-F]{40}")
# Workflows whose runs on main's head say nothing about main's code, keyed by exact path
# with the triggers that qualify. Their runs neither block a cut nor satisfy a required
# check. Everything else that reports on main's head counts.
RELEASE_CUT_PATH = ".github/workflows/release-cut.yml"
RELEASE_PATH = ".github/workflows/release.yml"
NON_EVIDENCE_WORKFLOWS = {
    # The deciding run itself is in progress, and an earlier failed cut must stay repairable.
    RELEASE_CUT_PATH: frozenset({"schedule", "workflow_dispatch"}),
    # Repository-wide cleanup and issue bookkeeping; both report on main only because
    # GitHub runs these triggers from the default branch.
    ".github/workflows/cache-cleanup.yml": frozenset({"workflow_run"}),
    ".github/workflows/devel-issue-sync.yml": frozenset({"schedule", "workflow_dispatch"}),
}
RELEASE_TAG = re.compile(r"v(0|[1-9]\d*)\.(0|[1-9]\d*)\.(0|[1-9]\d*)(-rc\.[1-9]\d*)?")
MILESTONE = re.compile(r"^v?(\d+\.\d+\.\d+)(?=$|\s|[:—–-])")


@dataclass(frozen=True)
class Decision:
    action: str
    tag: str
    sha: str
    reason: str
    # Pull request actions only: the branch to create, its base, and the new VERSION.
    branch: str = ""
    base: str = ""
    version: str = ""


def _noop(reason):
    return Decision("NOOP", "", "", reason)


def _version(text):
    if not isinstance(text, str) or not VERSION.fullmatch(text.strip()):
        return None
    return text.strip()


def _core(version):
    """Return (core, kind, rc number text) for a version accepted by _version."""
    match = VERSION.fullmatch(version)
    core = version.split("-", 1)[0]
    if match[4] == "-dev":
        return core, "dev", ""
    if match[5]:
        return core, "rc", match[5]
    return core, "final", ""


def tag_matches_version(tag, version_text) -> str | None:
    """Return the gate-record version only when tag and VERSION agree exactly.

    Only main carries a taggable VERSION (X.Y.Z-rc.N or X.Y.Z); an X.Y.Z-dev
    VERSION on devel matches no tag.
    """
    version = _version(version_text)
    if version is None or not isinstance(tag, str):
        return None
    if version.endswith("-dev"):
        return None
    return version if tag == "v" + version else None


def decide(version_text, branch, head_sha, milestones, gates, tags, *,
           main_version_text=None, branches=None, open_prs=None,
           devel_in_main=None, releases=None, devel_version_text=None,
           resumable_branches=None, weekly_rc=False) -> Decision:
    """Fail closed on incomplete inputs, in the documented decision order.

    Every tag is cut on main, because the release validator only qualifies commits
    on main's first-parent history. devel never yields a cut: with release gates
    green at its head it yields PROMOTE (a pull request to main that sets
    VERSION to the next X.Y.Z-rc.N), and BUMP-DEVEL (move devel to the next -dev)
    once the final tag exists. main at X.Y.Z-rc.N yields CUT-RC, then FINALIZE
    (a pull request that sets VERSION to X.Y.Z, once that RC's release is
    published and its gates still pass at the head), unless same-core devel
    changes are absent from main: those require re-promotion as rc.N+1 first.
    CUT-RC, CUT-FINAL and FINALIZE also need the "main-checks" result (main_ready) at
    every version, 0.x included; a missing result refuses.
    A later devel core does not block finalization. main at X.Y.Z yields
    CUT-FINAL. The pull request actions need main_version_text (empty text means
    main has no VERSION file yet), the remote branch names, the head branches of
    open pull requests, devel_in_main (is the devel head already in main) and,
    for FINALIZE, the releases list and a valid devel_version_text. Missing or
    malformed devel VERSION or unknown ancestry refuses finalization.

    Two resumptions repair a run that failed after its first irreversible step.
    RESUME-CUT: the release tag already exists at the qualified main head but its
    release is not published (dispatch failed after the tag push, or publication
    never finished); the tag is not touched again, and main-checks is reported but does
    not block, because refusing would leave a public tag without its release. RESUME-PR: the exact release
    branch exists, with no pull request of any state, and resumable_branches names
    it as matching (its tip contains this head and carries the version); only the
    pull request is created.
    """
    try:
        return _decide(version_text, branch, head_sha, milestones, gates, tags,
                       main_version_text, branches, open_prs, devel_in_main, releases, devel_version_text,
                       resumable_branches, weekly_rc)
    except Exception:
        # Malformed captured data must never turn a scheduled decision into a cut.
        return _noop("Malformed release input prevents a cut.")


def _parts(core):
    return tuple(int(piece) for piece in core.split("."))


# Returned by _in_flight when the exact branch exists but its pull request was never created.
RESUME_BRANCH = "resume-branch"


def _in_flight(branches, open_prs, *, name, core=None, resumable=()):
    """Return a refusal reason unless no branch or open pull request uses this name.

    With core, an open pull request from any release branch of that X.Y.Z (RC or
    final) also counts, so a promotion never races a finalization of the same
    version. Merged branches may persist, so only the exact name checks branches.
    An exact-name branch that has no open pull request and is listed in resumable
    (verified against the head, with no pull request of any state) is not a
    refusal: RESUME_BRANCH asks the caller to resume its pull request instead.
    """
    for values in (branches, open_prs):
        if not isinstance(values, (list, set, tuple, frozenset)) or any(
                not isinstance(value, str) for value in values):
            return "Branch and pull request lists are required to promote."
    refusal = f"Promotion branch {name} is already in flight."
    if name in open_prs:
        return refusal
    resume = False
    if name in branches:
        if not (isinstance(resumable, (list, set, tuple, frozenset)) and name in resumable):
            return refusal
        resume = True
    for value in open_prs:
        if core is not None and (value == f"release/v{core}" or value.startswith(f"release/v{core}-rc.")):
            return f"Pull request {value} for {core} is already in flight."
    return RESUME_BRANCH if resume else None


def _resume_pr(head_sha, branch, base, version):
    return Decision("RESUME-PR", "", head_sha,
                    f"Branch {branch} exists without a pull request; resuming its pull request for {version}.",
                    branch, base, version)


def _next_number(numbers):
    """Return the decimal successor of the largest number (digit strings, no leading zeros)."""
    highest = max(numbers, key=lambda text: (len(text), text), default="0")
    # Decimal carry avoids Python's integer-string length limit for captured refs.
    prefix = highest.rstrip("9")
    return (prefix[:-1] + str(int(prefix[-1]) + 1) if prefix else "1") + "0" * (len(highest) - len(prefix))


def _promote(core, head_sha, tags, main_version_text, branches, open_prs, devel_in_main, resumable):
    if not isinstance(main_version_text, str):
        return _noop("Release gates pass for devel, but main VERSION input is missing.")
    if type(devel_in_main) is not bool:
        return _noop("Whether main already contains the devel head is required to promote.")
    if devel_in_main:
        return _noop("Main already contains the devel head; it was already promoted.")
    numbers = [match[1] for tag in tags
               if (match := re.fullmatch(re.escape("v" + core) + r"-rc\.([1-9]\d*)", tag))]
    main = main_version_text.strip()
    if main:
        main_version = _version(main)
        if main_version is None:
            return _noop("Main VERSION is malformed; promotion refused.")
        main_core, kind, number = _core(main_version)
        if kind == "dev":
            return _noop("Main VERSION must not be a -dev version (mismatch).")
        if _parts(main_core) > _parts(core):
            return _noop("Main VERSION is newer than devel (mismatch).")
        if main_core == core:
            if kind == "final":
                return _noop(f"Main already carries {core}; it was already promoted.")
            # An RC on main that was never tagged is superseded, not repeated.
            numbers.append(number)
    version = f"{core}-rc.{_next_number(numbers)}"
    refusal = _in_flight(branches, open_prs, name=f"release/v{version}", core=core, resumable=resumable)
    if refusal is RESUME_BRANCH:
        return _resume_pr(head_sha, f"release/v{version}", "main", version)
    if refusal:
        return _noop(refusal)
    return Decision("PROMOTE", "", head_sha,
                    f"Release gates pass for the devel head; promoting {version} to main.",
                    f"release/v{version}", "main", version)


def _finalize(core, rc_tag, head_sha, releases, branches, open_prs, devel_in_main, devel_version_text, resumable):
    devel_version = _version(devel_version_text)
    if devel_version is None:
        return _noop("Devel VERSION is missing or malformed; finalization refused.")
    if type(devel_in_main) is not bool:
        return _noop("Whether main already contains the devel head is required to finalize.")
    if not devel_in_main and _core(devel_version)[0] == core:
        return _noop(f"Devel has {core} changes absent from main; finalization waits for re-promotion as rc.N+1.")
    if not _valid_releases(releases):
        return _noop("The release list is required to finalize.")
    if not any(release["tagName"] == rc_tag and not release["isDraft"] for release in releases):
        return _noop(f"Release {rc_tag} is not published yet; finalization waits for it.")
    refusal = _in_flight(branches, open_prs, name=f"release/v{core}", core=core, resumable=resumable)
    if refusal is RESUME_BRANCH:
        return _resume_pr(head_sha, f"release/v{core}", "main", core)
    if refusal:
        return _noop(refusal)
    return Decision("FINALIZE", "", head_sha,
                    f"{rc_tag} is published and qualified at the main head; promoting main to {core}.",
                    f"release/v{core}", "main", core)


def _valid_releases(releases):
    return isinstance(releases, list) and all(
        isinstance(release, dict) and isinstance(release.get("tagName"), str)
        and type(release.get("isDraft")) is bool for release in releases)


def release_state(releases, tag):
    """Classify a tag only after validating the complete captured release list."""
    if not _valid_releases(releases):
        return None
    state = "absent"
    for release in releases:
        if release["tagName"] == tag:
            if not release["isDraft"]:
                return "published"
            state = "draft"
    return state


def resume_build(releases, tag, run_status, run_conclusion):
    """Choose a build without reusing a successful run whose draft was deleted."""
    state = release_state(releases, tag)
    if state is None:
        raise ValueError("Invalid release list; refusing to resume the release build.")
    if state == "published":
        return "published"
    if run_status is None and run_conclusion is None:
        return "dispatch"
    if run_status in ("queued", "in_progress", "waiting", "pending", "requested"):
        return "reuse"
    if run_status == "completed":
        if not isinstance(run_conclusion, str) or not run_conclusion:
            raise ValueError("Completed release run has no conclusion; refusing to resume.")
        return "reuse" if run_conclusion == "success" and state == "draft" else "dispatch"
    raise ValueError("Unknown release run status; refusing to resume.")


def _resume_cut(tag, head_sha, releases, checks_refusal=None):
    """Return RESUME-CUT when the tag exists at the qualified head with no published release.

    The caller has already checked that the tag's commit is the head and that the
    gates pass for it. A missing or draft release means dispatch or publication did
    not finish; a published release, or an unreadable release list, resumes nothing.
    The tag is already public, so main's optional checks cannot undo the cut:
    checks_refusal is only added to the reason.
    """
    if release_state(releases, tag) in (None, "published"):
        return None
    return Decision("RESUME-CUT", tag, head_sha,
                    f"{tag} exists at the qualified head but its release is not published; "
                    "resuming the release build and publication without retagging."
                    + (f" Not blocking an existing tag: {checks_refusal}" if checks_refusal else ""))


def _main_checks_refusal(gates):
    """Return why main's own check runs refuse a new tag or finalization, or None."""
    if gates["results"].get("main-checks") == "pass":
        return None
    reason = gates.get("main-checks-reason")
    reason = " ".join(reason.split()) if isinstance(reason, str) else ""
    return f"Main checks are not ready: {reason or 'no main-checks result was captured.'}"


def _bump_devel(core, head_sha, entries, branches, open_prs, resumable):
    current = _parts(core)
    later = sorted({_parts(found) for found, milestone in entries
                    if milestone.get("state") == "open" and _parts(found) > current})
    if not later:
        return _noop(f"VERSION {core} is already released as v{core}; "
                     "no later open milestone to move devel to.")
    following = ".".join(str(piece) for piece in later[0]) + "-dev"
    refusal = _in_flight(branches, open_prs, name=f"release/v{following}", resumable=resumable)
    if refusal is RESUME_BRANCH:
        return _resume_pr(head_sha, f"release/v{following}", "devel", following)
    if refusal:
        return _noop(refusal)
    return Decision("BUMP-DEVEL", "", head_sha,
                    f"v{core} exists; moving devel to {following}.", f"release/v{following}",
                    "devel", following)


def _milestone_refusal(entries, core, *, allow_open_issues=False):
    """Return a NOOP unless the single milestone for core is open and valid (and empty unless weekly RC)."""
    matches = [milestone for found, milestone in entries if found == core]
    if not matches:
        return _noop(f"VERSION {core} has no milestone (mismatch).")
    if len(matches) != 1:
        return _noop(f"VERSION {core} has multiple matching milestones.")
    milestone = matches[0]
    if milestone.get("state") != "open":
        return _noop("Release milestone must be open.")
    open_issues = milestone.get("open_issues")
    if type(open_issues) is not int or open_issues < 0:
        return _noop("Milestone has invalid open issues count.")
    if not allow_open_issues and open_issues != 0:
        return _noop(f"Milestone has {open_issues} open issues.")
    closed_issues = milestone.get("closed_issues")
    if type(closed_issues) is not int or closed_issues < 1:
        return _noop("Milestone must have at least 1 closed issue.")
    return None


def required_gates(branch, core):
    """Gate names that must pass for one version core on one branch."""
    if int(core.split(".", 1)[0]) < 1:
        return PRE_1_0_GATES
    return PROMOTE_GATES if branch == "devel" else REQUIRED_GATES


def _decide(version_text, branch, head_sha, milestones, gates, tags,
            main_version_text=None, branches=None, open_prs=None,
            devel_in_main=None, releases=None, devel_version_text=None, resumable_branches=None,
            weekly_rc=False):
    resumable = resumable_branches if isinstance(resumable_branches, (list, set, tuple, frozenset)) and all(
        isinstance(name, str) for name in resumable_branches) else ()
    version = _version(version_text)
    if version is None:
        return _noop("VERSION must be X.Y.Z, X.Y.Z-rc.N or X.Y.Z-dev.")
    core, kind, _ = _core(version)
    if branch not in ("devel", "main"):
        return _noop("Branch must be devel or main.")
    if branch == "devel" and kind != "dev":
        return _noop("Branch devel requires a -dev VERSION suffix (mismatch).")
    if branch == "main" and kind == "dev":
        return _noop("Branch main requires VERSION without the -dev suffix (mismatch).")
    if not isinstance(head_sha, str) or not SHA.fullmatch(head_sha):
        return _noop("Head commit must be a full 40-hex SHA.")
    head_sha = head_sha.lower()

    if isinstance(milestones, dict):
        milestones = [milestones]
    if not isinstance(milestones, list):
        return _noop("Milestones must be a list of milestone objects.")
    entries = []
    for milestone in milestones:
        if not isinstance(milestone, dict) or not isinstance(milestone.get("title"), str):
            return _noop("Malformed milestone object.")
        match = MILESTONE.match(milestone["title"])
        if match:
            entries.append((match[1], milestone))

    if not isinstance(tags, dict) or any(
        not isinstance(name, str) or not isinstance(sha, str) or not SHA.fullmatch(sha)
        for name, sha in tags.items()
    ):
        return _noop("Tags must map names to full 40-hex commit SHAs.")
    final_tag = "v" + core
    if final_tag in tags:
        if branch == "devel":
            return _bump_devel(core, head_sha, entries, branches, open_prs, resumable)
        # A final tag at the qualified head may still need its release built and published.
        if kind != "final" or tags[final_tag].lower() != head_sha:
            return _noop(f"VERSION {core} is already released as {final_tag}.")
    rc_tag = f"{final_tag}-rc.{_core(version)[2]}"
    # A tag already cut at this head is resumed or finalized after the gates, and a
    # resumed release is not gated on the milestone, which cannot undo the cut.
    cut_at_head = (final_tag in tags) if kind == "final" else str(tags.get(rc_tag, "")).lower() == head_sha
    # Weekly automated RC runs allow promoting devel and cutting main RCs even
    # while the open milestone still has remaining issues. Finalization
    # (FINALIZE / CUT-FINAL) always requires open_issues == 0.
    allow_open_for_weekly = bool(weekly_rc and (branch == "devel" or (branch == "main" and kind == "rc")))
    if not cut_at_head:
        refusal = _milestone_refusal(entries, core, allow_open_issues=allow_open_for_weekly)
        if refusal:
            return refusal

    if not isinstance(gates, dict) or not isinstance(gates.get("commit"), str):
        return _noop("Gate results must identify their commit.")
    if gates["commit"].lower() != head_sha:
        return _noop("Gate results are stale: commit differs from head.")
    results = gates.get("results")
    if branch == "main" and isinstance(results, dict) and results.get("release-gates") == "waiting":
        return _noop(f"waiting for CI on {head_sha}")
    for name in required_gates(branch, core):
        if not isinstance(results, dict) or results.get(name) != "pass":
            return _noop(f"Required gate {name} is missing or not pass.")
    if branch == "devel":
        return _promote(core, head_sha, tags, main_version_text, branches, open_prs, devel_in_main, resumable)
    checks_refusal = _main_checks_refusal(gates)
    if kind == "final":
        if final_tag in tags:
            return (_resume_cut(final_tag, head_sha, releases, checks_refusal)
                    or _noop(f"VERSION {core} is already released as {final_tag}."))
        if checks_refusal:
            return _noop(checks_refusal)
        return Decision("CUT-FINAL", final_tag, head_sha,
                        "Milestone is empty and every required gate passed for main.")
    if rc_tag in tags:
        if tags[rc_tag].lower() != head_sha:
            return _noop(f"{rc_tag} already exists at another commit.")
        resumed = _resume_cut(rc_tag, head_sha, releases, checks_refusal)
        if resumed:
            return resumed
        refusal = _milestone_refusal(entries, core)
        if refusal:
            return refusal
        if checks_refusal:
            return _noop(checks_refusal)
        return _finalize(
            core, rc_tag, head_sha, releases, branches, open_prs, devel_in_main, devel_version_text, resumable)
    if checks_refusal:
        return _noop(checks_refusal)
    reason = (
        "Weekly RC cadence active and every required gate passed for main."
        if allow_open_for_weekly
        else "Milestone is empty and every required gate passed for main."
    )
    return Decision("CUT-RC", rc_tag, head_sha, reason)


def _windows_time(value):
    if not isinstance(value, str) or not re.fullmatch(r"\d{4}-\d\d-\d\dT\d\d:\d\d:\d\dZ", value):
        raise ValueError("Invalid Windows evidence timestamp")
    return datetime.strptime(value, "%Y-%m-%dT%H:%M:%SZ").replace(tzinfo=timezone.utc)


def _windows_pages(api, endpoint, field):
    # GitHub limits filtered workflow searches to 1000 runs. Refuse truncation;
    # jobs/artifacts use the same explicit bound, across every returned page.
    return _api_rows(api(endpoint), field, "Windows")


def _api_rows(pages, field, source, limit=1000):
    """Return every row of captured API pages, refusing truncated or changing captures."""
    if not isinstance(pages, list) or not 1 <= len(pages) <= limit // 100:
        raise ValueError(f"Incomplete {source} API pages")
    rows = []
    total = None
    for page in pages:
        if (not isinstance(page, dict) or type(page.get("total_count")) is not int
                or not 0 <= page["total_count"] <= limit
                or not isinstance(page.get(field), list) or len(page[field]) > 100):
            raise ValueError(f"Malformed {source} API page")
        if total is not None and total != page["total_count"]:
            raise ValueError(f"{source} API changed during pagination")
        total = page["total_count"]
        rows.extend(page[field])
    if len(rows) != total or any(not isinstance(row, dict) for row in rows):
        raise ValueError(f"Partial {source} API response")
    ids = [row.get("id") for row in rows]
    if any(type(identity) is not int or identity <= 0 for identity in ids) or len(set(ids)) != len(ids):
        raise ValueError(f"Invalid or duplicate {source} API identity")
    return rows


def windows_gates(repository, head, now, api, is_ancestor):
    """Evaluate captured API pages and ancestry, with an explicit UTC decision time.

    Artifact names bind the actual checkout SHA, not the scheduled run's main SHA.
    Only the current attempt's green jobs on the expected runners qualify. All
    scans are bounded to 1000 runs, each with at most 1000 jobs/artifacts.
    """
    if (not isinstance(repository, str) or not isinstance(head, str)
            or not re.fullmatch(r"[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+", repository)
            or any(part in (".", "..") for part in repository.split("/")) or not SHA.fullmatch(head)):
        raise ValueError("Invalid Windows repository or candidate")
    head = head.lower()
    current = _windows_time(now)
    cutoff = current - timedelta(days=WINDOWS_MAX_AGE_DAYS)
    discovery = current - timedelta(days=WINDOWS_DISCOVERY_DAYS)
    prefix = f"repos/{repository}/actions"
    runs = _windows_pages(api, f"{prefix}/workflows/{WINDOWS_WORKFLOW}/runs?"
                          f"created={discovery.strftime('%Y-%m-%dT%H:%M:%SZ')}..{now}&per_page=100", "workflow_runs")
    results = {"windows-self-hosted": "fail", "windows-hosted": "fail"}
    for run in runs:
        if (run.get("workflow_id") != int(WINDOWS_WORKFLOW) or run.get("path") != WINDOWS_PATH
                or run.get("event") not in ("schedule", "workflow_dispatch")
                or run.get("head_branch") not in ("main", "devel")):
            continue
        attempt = run.get("run_attempt")
        created = _windows_time(run.get("created_at"))
        if type(attempt) is not int or attempt <= 0 or not discovery <= created <= current:
            raise ValueError("Invalid Windows run metadata")
        workflow_sha = run.get("head_sha")
        if not isinstance(workflow_sha, str) or not SHA.fullmatch(workflow_sha):
            raise ValueError("Invalid Windows workflow revision")
        # head_branch alone cannot distinguish a branch from a same-named tag.
        # The workflow code must itself belong to fetched trusted history.
        if not any(is_ancestor(workflow_sha, ref) for ref in
                   ("refs/remotes/origin/main", "refs/remotes/origin/devel")):
            continue
        run_id = run["id"]
        jobs = _windows_pages(api, f"{prefix}/runs/{run_id}/attempts/{attempt}/jobs?per_page=100", "jobs")
        artifacts = _windows_pages(api, f"{prefix}/runs/{run_id}/artifacts?per_page=100", "artifacts")
        green = {}
        names = set()
        for job in jobs:
            name, labels = job.get("name"), job.get("labels")
            if not isinstance(name, str) or not isinstance(labels, list) or any(not isinstance(label, str) for label in labels):
                raise ValueError("Invalid Windows job metadata")
            if name in names:
                raise ValueError("Duplicate Windows job name")
            names.add(name)
            if job.get("status") == "completed" and job.get("conclusion") == "success":
                completed = _windows_time(job.get("completed_at"))
                if max(cutoff, created) <= completed <= current:
                    green[name] = {label.lower() for label in labels}
        proofs = {}
        hosted = False
        for artifact in artifacts:
            if not isinstance(artifact.get("name"), str) or type(artifact.get("expired")) is not bool:
                raise ValueError("Invalid Windows artifact metadata")
            if artifact["expired"]:
                continue
            name = artifact["name"]
            if name == f"hosted-msvc-compile-{head}-{run_id}-{attempt}":
                hosted = True
            match = re.fullmatch(r"(msvc|ucrt64)-junit-([0-9a-f]{40})-" + str(run_id)
                                 + r"-shard-([012])-attempt-" + str(attempt), name)
            if match:
                proofs.setdefault(match[2], {}).setdefault(match[1], set()).add(match[3])
        hosted_labels = green.get("Windows / Hosted MSVC compile", set())
        if hosted and "windows-2025" in hosted_labels and "self-hosted" not in hosted_labels:
            results["windows-hosted"] = "pass"
        self_labels = {"self-hosted", "windows", "x64", "lum-windows"}
        if all(self_labels <= green.get(f"build / Windows / {lane}", set())
               for lane in ("MSVC", "MSYS2 UCRT64")):
            for sha, lanes in proofs.items():
                if all(lanes.get(lane) in ({"0"}, {"1", "2"}) for lane in ("msvc", "ucrt64")) and is_ancestor(sha, head):
                    results["windows-self-hosted"] = "pass"
    return results


def capture_windows_gates(repository, head, now):
    # One deadline bounds all pagination, API requests and ancestry subprocesses.
    deadline = time.monotonic() + 120

    def command(arguments):
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise ValueError("Windows evidence deadline expired")
        return subprocess.run(arguments, capture_output=True, text=True, encoding="utf-8",
                              timeout=remaining, check=False)

    def api(endpoint):
        response = command(["gh", "api", "--paginate", "--slurp", endpoint])
        if response.returncode:
            raise ValueError("Windows API request failed")
        return json.loads(response.stdout)

    def ancestor(sha, candidate):
        response = command(["git", "merge-base", "--is-ancestor", sha, candidate])
        if response.returncode not in (0, 1):
            raise ValueError("Windows evidence ancestry unavailable")
        return response.returncode == 0

    return windows_gates(repository, head, now, api, ancestor)


def required_contexts(rules, branch=None):
    """Return the status-check contexts a branch ruleset or classic protection requires.

    rules is the list of rule objects `rules/branches/<name>` returns; branch is the
    optional `branches/<name>` object, whose protection lists classic contexts.
    Preserve (context, app ID) pairs. Returns None for malformed input, so the
    caller fails closed. Classic -1 means any App, matching the main validator.
    """
    if not isinstance(rules, list):
        return None
    contexts = []
    for rule in rules:
        if not isinstance(rule, dict):
            return None
        if rule.get("type") != "required_status_checks":
            continue
        parameters = rule.get("parameters")
        checks = parameters.get("required_status_checks") if isinstance(parameters, dict) else None
        if not isinstance(checks, list):
            return None
        for check in checks:
            requirement = _check_requirement(check, "integration_id")
            if requirement is None:
                return None
            contexts.append(requirement)
    if branch is not None:
        protection = branch.get("protection") if isinstance(branch, dict) else None
        classic = protection.get("required_status_checks") if isinstance(protection, dict) else None
        if isinstance(classic, dict):
            names = classic.get("contexts", [])
            bound = classic.get("checks", [])
            if not isinstance(names, list) or not isinstance(bound, list):
                return None
            bindings = []
            for check in bound:
                requirement = _check_requirement(check, "app_id")
                if requirement is None:
                    return None
                bindings.append(requirement)
            contexts.extend(bindings)
            bound_names = {name for name, _ in bindings}
            for name in names:
                if not isinstance(name, str) or not name.strip():
                    return None
                # contexts duplicates checks without its App metadata; never erase
                # the stronger classic binding by adding an unbound alternative.
                if name not in bound_names:
                    contexts.append((name, None))
    return tuple(dict.fromkeys(contexts))


def _check_requirement(check, app_field):
    if not isinstance(check, dict) or not isinstance(check.get("context"), str) or not check["context"].strip():
        return None
    app_id = check.get(app_field)
    if app_field == "app_id" and type(app_id) is int and app_id == -1:
        app_id = None
    if app_id is not None and (type(app_id) is not int or app_id <= 0):
        return None
    return check["context"], app_id


PULL_REQUEST_EVENTS = frozenset({"pull_request", "pull_request_target", "merge_group"})


def _yaml_scalar(text) -> str:
    """Return a YAML scalar with its trailing comment and quotes removed."""
    text = text.strip()
    if text[:1] in ("'", '"') and text.count(text[0]) >= 2:
        return text[1:text.rindex(text[0])]
    return re.sub(r"\s+#.*$", "", text).strip()


def _block_lines(lines, start):
    """Return the indented lines that follow lines[start], without blanks and comments."""
    block = []
    for line in lines[start + 1:]:
        if not line.strip() or line.lstrip().startswith("#"):
            continue
        if not line[:1].isspace():
            break
        block.append(line)
    return block


def _indent(line) -> int:
    return len(line) - len(line.lstrip())


def _workflow_events(lines):
    """Return the set of trigger events a workflow declares, or None when unreadable."""
    for number, line in enumerate(lines):
        match = re.match(r"""^(?:on|"on"|'on'):(.*)$""", line)
        if not match:
            continue
        inline = re.sub(r"\s+#.*$", "", match.group(1)).strip()
        if inline.startswith("{"):
            return None
        if inline.startswith("["):
            return {_yaml_scalar(item) for item in inline.strip("[]").split(",") if item.strip()}
        if inline:
            return {_yaml_scalar(inline)}
        block = _block_lines(lines, number)
        if not block:
            return None
        depth = min(_indent(entry) for entry in block)
        events = set()
        for entry in block:
            if _indent(entry) != depth:
                continue
            item = entry.strip()
            item = item[1:].strip() if item.startswith("-") else item
            events.add(_yaml_scalar(item.split(":", 1)[0]))
        return events
    return None


def _workflow_jobs(lines):
    """Return (job id, job name or None) pairs of a workflow, or None when unreadable."""
    for number, line in enumerate(lines):
        if not re.match(r"^jobs:\s*(?:#.*)?$", line):
            continue
        block = _block_lines(lines, number)
        if not block:
            return None
        depth = min(_indent(entry) for entry in block)
        jobs = []
        for position, entry in enumerate(block):
            match = re.match(r"^([A-Za-z0-9_-]+):\s*(?:#.*)?$", entry.strip())
            if _indent(entry) != depth or not match:
                continue
            name, child_depth = None, None
            for child in block[position + 1:]:
                if _indent(child) <= depth:
                    break
                child_depth = _indent(child) if child_depth is None else child_depth
                if _indent(child) == child_depth and child.strip().startswith("name:"):
                    name = _yaml_scalar(child.strip()[len("name:"):])
            jobs.append((match.group(1), name))
        return jobs
    return None


def pull_request_only_contexts(workflows_dir) -> frozenset:
    """Return contexts confined to pull requests and merge groups.

    Such a context has no check run on a push commit, so a required one is
    expected to be absent on the devel head. A workflow counts only when every
    trigger is pull_request, pull_request_target or merge_group. A job reports the
    check name from its name:, or its id when it has no name; both that name and
    "<workflow name> / <job name>" are returned. A job whose name is an
    expression yields nothing, so an unreadable workflow never exempts a check.
    """
    contexts = set()
    try:
        files = sorted(Path(workflows_dir).glob("*.yml")) + sorted(Path(workflows_dir).glob("*.yaml"))
    except OSError:
        return frozenset()
    for path in files:
        try:
            lines = _read_text(path).splitlines()
        except (OSError, ValueError):
            continue
        events = _workflow_events(lines)
        jobs = _workflow_jobs(lines)
        if not events or jobs is None or not events <= PULL_REQUEST_EVENTS:
            continue
        workflow = next((_yaml_scalar(line[5:]) for line in lines if line.startswith("name:")), None)
        for job_id, job_name in jobs:
            name = job_id if job_name is None else job_name
            if not name or "${{" in name:
                continue
            contexts.add(name)
            if workflow and "${{" not in workflow:
                contexts.add(f"{workflow} / {name}")
    return frozenset(contexts)


def devel_ready(check_runs, status, rules, branch=None, pull_request_only=(), *, name="devel") -> str | None:
    """Return None when the named branch head is ready, otherwise the reason it is not.

    Every required context must have succeeded: a required check that was skipped,
    neutral, missing or still running is not ready. Any other latest check run only
    has to be completed without failing, because the ruleset does not require it, so
    a skipped optional check never blocks. No readable required context, no check
    runs, or a failing combined commit status is not ready. App-bound contexts need
    a check run from that App; commit statuses cannot supply App identity.

    pull_request_only lists the contexts of workflows that run only on pull
    requests or merge groups. They produce no check run on a push commit. An absent
    context is exempt even when bound. A present one still has to succeed.
    """
    contexts = required_contexts(rules, branch)
    if contexts is None:
        return f"Required status checks could not be read for {name}."
    if not contexts:
        return f"No required status-check contexts could be read for {name}."
    if not isinstance(check_runs, list) or not check_runs or not all(isinstance(run, dict) for run in check_runs):
        return f"No check runs were found for the {name} head."
    if not isinstance(status, dict):
        return f"Commit status could not be read for the {name} head."
    statuses = status.get("statuses", [])
    if not isinstance(statuses, list) or not all(isinstance(entry, dict) for entry in statuses):
        return f"Commit status could not be read for the {name} head."
    if status.get("total_count") != 0 and status.get("state") != "success":
        return f"Commit status is {status.get('state')!r}, not success."
    for run in check_runs:
        if run.get("status") != "completed":
            return f"Check run {run.get('name')} has not completed."
        if run.get("conclusion") not in ("success", "skipped", "neutral"):
            return f"Check run {run.get('name')} concluded {run.get('conclusion')!r}."
    for context, app_id in contexts:
        runs = [run for run in check_runs if run.get("name") == context and
                (app_id is None or (isinstance(run.get("app"), dict) and
                 type(run["app"].get("id")) is int and run["app"]["id"] == app_id))]
        if runs:
            if any(run.get("conclusion") != "success" for run in runs):
                return f"Required check {context} did not succeed."
        elif app_id is None and any(entry.get("context") == context and entry.get("state") == "success"
                                    for entry in statuses):
            continue
        # Status creators have user identity, not App identity, so a status cannot
        # satisfy an App-bound context. An absent pull-request-only check stays
        # exempt whatever its binding: the live ruleset binds every context to
        # GitHub Actions, including the pull-request-only one. A same-named run
        # from another App is present, not absent, and cannot satisfy it.
        elif context not in pull_request_only or any(run.get("name") == context for run in check_runs):
            return f"Required check {context} did not succeed."
    return None


def _is_non_evidence(run):
    """Is this workflow run release machinery or housekeeping rather than evidence about main?"""
    path, event, ref = run["path"], run["event"], run.get("head_branch")
    if path == RELEASE_PATH:
        # A release build runs at its tag. Its outcome is judged by the published release,
        # which finalization requires; an earlier failed build may have been repaired.
        return event in ("push", "workflow_dispatch") and isinstance(ref, str) and bool(RELEASE_TAG.fullmatch(ref))
    return ref == "main" and event in NON_EVIDENCE_WORKFLOWS.get(path, ())


def main_ready(check_pages, status, rules, branch, run_pages, head) -> str | None:
    """Return None when main's head may be tagged or finalized, otherwise the reason it may not.

    This is devel_ready on main's check runs, with three differences. A check run is
    identified by its workflow run (check suite ID), never by its name, and runs of
    NON_EVIDENCE_WORKFLOWS and tag builds of release.yml are left out. main's head stays
    the same for days, so a failed check of a scheduled workflow is superseded by a newer
    success of the same check in the same scheduled workflow; nothing else clears it but a
    re-run. A counted workflow run that is unfinished refuses even when all its current
    check runs are done, because jobs waiting on others have no check run yet.
    No pull-request-only context is exempt: every check main requires must succeed.
    """
    try:
        if not isinstance(head, str) or not SHA.fullmatch(head):
            raise ValueError("Invalid main head")
        head = head.lower()
        checks = _api_rows(check_pages, "check_runs", "check-run", 10000)
        runs = _api_rows(run_pages, "workflow_runs", "workflow-run")
        if any(row.get("head_sha") != head for row in checks + runs):
            raise ValueError("Captured runs belong to another commit")
        suites = {}
        for run in runs:
            suite = run.get("check_suite_id")
            if (type(suite) is not int or suite in suites
                    or any(not isinstance(run.get(field), str) for field in ("path", "event", "status"))):
                raise ValueError("Malformed workflow run")
            suites[suite] = run
    except ValueError as error:
        return f"Check runs could not be read for the main head: {error}."
    if not isinstance(branch, dict) or not isinstance(branch.get("protection"), dict):
        return "Branch protection could not be read for main."

    def workflow_run(check):
        suite = check.get("check_suite")
        identity = suite.get("id") if isinstance(suite, dict) else None
        # A check run of no known workflow run (another App, or a race) always counts.
        return suites.get(identity) if type(identity) is int else None

    def scheduled(check):
        run = workflow_run(check)
        return (run["path"], check.get("name")) if run and run["event"] == "schedule" else None

    counted = [check for check in checks if not (run := workflow_run(check)) or not _is_non_evidence(run)]
    successes = {}
    for check in counted:
        if scheduled(check) and check.get("status") == "completed" and check.get("conclusion") == "success":
            successes[scheduled(check)] = max(check["id"], successes.get(scheduled(check), 0))
    latest = [check for check in counted
              if check.get("status") != "completed" or check["id"] >= successes.get(scheduled(check), 0)]
    # Report a failure ahead of an unfinished check: waiting will not clear it.
    latest.sort(key=lambda check: check.get("status") != "completed")
    reason = devel_ready(latest, status, rules, branch, name="main")
    if reason:
        return reason
    for run in runs:
        if run["status"] != "completed" and not _is_non_evidence(run):
            return f"Workflow run {run.get('name')} ({run['path']}) has not completed."
    return None


def candidate_version(version_text, branch, head_sha) -> str | None:
    """Return the release version whose gate record and verdicts qualify this head.

    Only main qualifies a release: its VERSION, X.Y.Z-rc.N or X.Y.Z. devel
    qualifies nothing, because the validator accepts only commits on main.
    """
    version = _version(version_text)
    if version is None or not isinstance(head_sha, str) or not SHA.fullmatch(head_sha):
        return None
    if branch != "main" or version.endswith("-dev"):
        return None
    return version


def parse_ls_remote(text) -> dict:
    """Read tag refs, with peeled annotated refs winning in either line order."""
    tags, peeled = {}, {}
    if not isinstance(text, str):
        return tags
    for line in text.splitlines():
        fields = line.split()
        if len(fields) != 2 or not SHA.fullmatch(fields[0]):
            continue
        sha, ref = fields
        if not ref.startswith("refs/tags/"):
            continue
        name = ref[len("refs/tags/"):]
        if name.endswith("^{}"):
            if name[:-3]:
                peeled[name[:-3]] = sha.lower()
        elif name:
            tags[name] = sha.lower()
    tags.update(peeled)
    return tags


def parse_ls_remote_heads(text) -> list:
    """Read branch names from `git ls-remote --heads` output."""
    names = []
    if isinstance(text, str):
        for line in text.splitlines():
            fields = line.split()
            if len(fields) == 2 and SHA.fullmatch(fields[0]) and fields[1].startswith("refs/heads/"):
                names.append(fields[1][len("refs/heads/"):])
    return names


def parse_open_prs(value) -> list:
    """Accept a JSON list of head branch names or of objects with headRefName."""
    if not isinstance(value, list):
        raise ValueError("open pull requests must be a JSON list")
    names = [item.get("headRefName") if isinstance(item, dict) else item for item in value]
    if any(not isinstance(name, str) for name in names):
        raise ValueError("open pull request entries must name a head branch")
    return names


def _read_text(path):
    # Open once: nonblocking on POSIX so a FIFO cannot stall a scheduled run.
    descriptor = os.open(path, os.O_RDONLY | getattr(os, "O_NONBLOCK", 0))
    try:
        if not stat.S_ISREG(os.fstat(descriptor).st_mode):
            raise ValueError(f"not a regular input file: {path}")
        stream = os.fdopen(descriptor, encoding="utf-8")
    except BaseException:
        os.close(descriptor)
        raise
    with stream:
        return stream.read()


def _read_workflow(path):
    # Bound each captured workflow to 1 MiB, including reads after fstat.
    limit = 1024 * 1024
    descriptor = os.open(path, os.O_RDONLY | getattr(os, "O_NONBLOCK", 0) | getattr(os, "O_BINARY", 0))
    try:
        metadata = os.fstat(descriptor)
        if not stat.S_ISREG(metadata.st_mode) or metadata.st_size > limit:
            raise ValueError("workflow input must be a regular file of at most 1 MiB")
        stream = os.fdopen(descriptor, "rb")
    except BaseException:
        os.close(descriptor)
        raise
    with stream:
        data = stream.read(limit + 1)
    if len(data) > limit:
        raise ValueError("workflow input exceeds 1 MiB")
    return data


def workflow_drift(main_path, devel_path):
    """Compare captured workflow bytes; missing or unreadable inputs are drift."""
    try:
        devel = _read_workflow(devel_path)
    except (OSError, ValueError):
        return "unreadable"
    try:
        main_workflow = _read_workflow(main_path)
    except FileNotFoundError:
        return "missing-on-main"
    except (OSError, ValueError):
        return "unreadable"
    return "identical" if main_workflow == devel else "different"


def promotion_preflight(root, branch, base, candidate):
    """Require the same zero-pair proof CI uses before publishing a promotion.

    Without compile databases a header's fanout cannot be bounded safely. Refuse
    an unproven promotion instead of guessing its selection or accepting a deferral.
    """
    import importlib.util
    spec = importlib.util.spec_from_file_location(
        "_release_strict_ratchet", Path(__file__).resolve().parents[1] / "ci/strict_ratchet.py")
    ratchet = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(ratchet)
    devel = ratchet.promotion_base(Path(root), head=candidate, event="pull_request",
                                  base=base, branch=branch)
    if devel is not None:
        try:
            # PROMOTE will merge previous main before changing VERSION. Prove that
            # merge cannot introduce code absent from the ratcheted candidate.
            def git(*arguments):
                return subprocess.run(["git", "--no-replace-objects", *arguments], cwd=root,
                                      check=True, capture_output=True, text=True).stdout.rstrip("\n")
            common = git("merge-base", candidate, "refs/remotes/origin/main")
            paths = git("diff", "--name-only", "-z", common, "refs/remotes/origin/main", "--").split("\0")
            if any(path and path != "VERSION" and not path.startswith("docs/release-gates/") for path in paths):
                devel = None
        except (OSError, subprocess.CalledProcessError):
            devel = None
    if devel is None:
        raise ValueError("PROMOTE refused: strict ratchet selection may defer above 40 pairs. "
                         "Fetch devel history and rebuild the release candidate from the ratcheted "
                         "devel commit; move code or conflict-resolution changes through devel first. "
                         "Do not raise the limit or add a release deferral override.")
    return ratchet.PROMOTION_MESSAGE + " (" + devel + ")"


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    preflight_parser = commands.add_parser("promotion-preflight")
    preflight_parser.add_argument("--repo-root", type=Path, default=Path("."))
    for argument in ("branch", "base", "candidate"):
        preflight_parser.add_argument("--" + argument, required=True)
    decision_parser = commands.add_parser("decide")
    for argument in ("branch", "head", "version-file", "milestones", "gates", "tags"):
        decision_parser.add_argument("--" + argument, required=True)
    decision_parser.add_argument("--github-output")
    decision_parser.add_argument("--promotion-repo-root", type=Path)
    for argument in ("main-version-file", "devel-version-file", "branches", "open-prs", "releases",
                     "resumable-branches"):
        decision_parser.add_argument("--" + argument)
    decision_parser.add_argument("--devel-in-main", choices=("true", "false"))
    decision_parser.add_argument("--weekly-rc", action="store_true")
    check_parser = commands.add_parser("check-tag")
    check_parser.add_argument("--tag", required=True)
    check_parser.add_argument("--version-file", required=True)
    candidate_parser = commands.add_parser("candidate")
    for argument in ("branch", "head", "version-file"):
        candidate_parser.add_argument("--" + argument, required=True)
    ready_parser = commands.add_parser("devel-ready")
    for argument in ("check-runs", "status", "rules"):
        ready_parser.add_argument("--" + argument, required=True)
    ready_parser.add_argument("--branch")
    ready_parser.add_argument("--workflows")
    main_parser = commands.add_parser("main-ready")
    for argument in ("head", "check-runs", "workflow-runs", "status", "rules", "branch"):
        main_parser.add_argument("--" + argument, required=True)
    drift_parser = commands.add_parser("workflow-drift")
    for argument in ("main-file", "devel-file"):
        drift_parser.add_argument("--" + argument, required=True)
    drift_parser.add_argument("--github-summary")
    resume_parser = commands.add_parser("resume-build")
    for argument in ("tag", "releases"):
        resume_parser.add_argument("--" + argument, required=True)
    for argument in ("run-status", "run-conclusion"):
        resume_parser.add_argument("--" + argument)
    windows_parser = commands.add_parser("windows-ready")
    for argument in ("repository", "head", "now"):
        windows_parser.add_argument("--" + argument, required=True)
    args = parser.parse_args(argv)
    if args.command == "windows-ready":
        try:
            results = capture_windows_gates(args.repository, args.head, args.now)
        except (OSError, ValueError, RecursionError, subprocess.TimeoutExpired) as exc:
            print("Windows evidence refused: " + " ".join(str(exc).splitlines()), file=sys.stderr)
            return 1
        print(json.dumps(results, sort_keys=True))
        return 0
    if args.command == "resume-build":
        try:
            if (args.run_status is None) != (args.run_conclusion is None):
                raise ValueError("--run-status and --run-conclusion must be given together.")
            result = resume_build(json.loads(_read_text(args.releases)), args.tag,
                                  args.run_status, args.run_conclusion)
        except (OSError, ValueError, RecursionError) as exc:
            print("Release build refused: " + " ".join(str(exc).splitlines()), file=sys.stderr)
            return 1
        print(result)
        return 0
    if args.command == "workflow-drift":
        status = workflow_drift(args.main_file, args.devel_file)
        if status == "identical":
            print(status)
            return 0
        reason = f"Release-cut workflow drift: {status}; a promotion pull request brings main up to date."
        print("::warning::" + reason)
        if args.github_summary:
            try:
                with Path(args.github_summary).open("a", encoding="utf-8") as output:
                    output.write(reason + "\n")
            except (OSError, UnicodeError) as exc:
                print(f"::warning::summary unwritable: {exc}", file=sys.stderr)
        return 0
    if args.command == "promotion-preflight":
        try:
            print(promotion_preflight(args.repo_root, args.branch, args.base, args.candidate))
            return 0
        except (OSError, ValueError) as error:
            print(str(error), file=sys.stderr)
            return 1
    if args.command in ("devel-ready", "main-ready"):
        try:
            checks, status, rules = (json.loads(_read_text(path)) for path in (args.check_runs, args.status, args.rules))
            branch = json.loads(_read_text(args.branch)) if args.branch else None
            if args.command == "main-ready":
                reason = main_ready(checks, status, rules, branch, json.loads(_read_text(args.workflow_runs)), args.head)
            else:
                reason = devel_ready(checks, status, rules, branch,
                                     pull_request_only_contexts(args.workflows) if args.workflows else ())
        except (OSError, ValueError, RecursionError) as exc:
            reason = "input unreadable: " + " ".join(str(exc).splitlines())
        if reason:
            print(reason, file=sys.stderr)
            return 1
        print("ready")
        return 0
    if args.command == "candidate":
        try:
            found = candidate_version(_read_text(args.version_file), args.branch, args.head)
        except (OSError, ValueError):
            found = None
        if found is None:
            print("No release candidate version can be derived.", file=sys.stderr)
            return 1
        print(found)
        return 0
    if args.command == "check-tag":
        try:
            core = tag_matches_version(args.tag, _read_text(args.version_file))
        except (OSError, ValueError):
            core = None
        if core is None:
            print("Tag does not match a readable, valid VERSION.", file=sys.stderr)
            return 1
        print(core)
        return 0
    try:
        version = _read_text(args.version_file)
        milestones = json.loads(_read_text(args.milestones))
        gates = json.loads(_read_text(args.gates))
        tags = parse_ls_remote(_read_text(args.tags))
        extra = {}
        if args.main_version_file:
            extra["main_version_text"] = _read_text(args.main_version_file)
        if args.devel_version_file:
            extra["devel_version_text"] = _read_text(args.devel_version_file)
        if args.branches:
            extra["branches"] = parse_ls_remote_heads(_read_text(args.branches))
        if args.open_prs:
            extra["open_prs"] = parse_open_prs(json.loads(_read_text(args.open_prs)))
        if args.resumable_branches:
            extra["resumable_branches"] = [line.strip() for line in _read_text(args.resumable_branches).splitlines()
                                           if line.strip()]
        if args.releases:
            extra["releases"] = json.loads(_read_text(args.releases))
        if args.devel_in_main:
            extra["devel_in_main"] = args.devel_in_main == "true"
        if args.weekly_rc:
            extra["weekly_rc"] = True
        decision = decide(version, args.branch, args.head, milestones, gates, tags, **extra)
        if args.promotion_repo_root and (decision.action == "PROMOTE" or
                decision.action == "RESUME-PR" and args.branch == "devel" and decision.base == "main"):
            candidate = ("refs/remotes/origin/" + decision.branch
                         if decision.action == "RESUME-PR" else decision.sha)
            try:
                promotion_preflight(args.promotion_repo_root, decision.branch, decision.base, candidate)
            except (OSError, ValueError) as error:
                decision = _noop(str(error))

    except (OSError, ValueError, RecursionError) as exc:
        reason = "input unreadable: " + " ".join(str(exc).splitlines())
        decision = _noop(reason)
        print("::warning::" + reason, file=sys.stderr)
    print(json.dumps(asdict(decision)))
    if args.github_output:
        try:
            with Path(args.github_output).open("a", encoding="utf-8") as output:
                for name, value in asdict(decision).items():
                    output.write(f"{name}={' '.join(value.splitlines())}\n")
        except (OSError, UnicodeError) as exc:
            print(f"::warning::output unwritable: {exc}", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
