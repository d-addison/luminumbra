#!/usr/bin/env python3
"""Require a recent green CI push before landing on a branch."""
import argparse
import json
import subprocess
import sys
from urllib.parse import quote, urlencode


def api(endpoint: str) -> dict:
    data = json.loads(subprocess.check_output(["gh", "api", endpoint], encoding="utf-8", timeout=30))
    if not isinstance(data, dict):
        raise ValueError("expected a GitHub API object")
    return data


def commit_sha(commit: dict) -> str:
    sha = commit["sha"]
    if not isinstance(sha, str) or not sha.strip():
        raise ValueError("missing commit SHA")
    return sha


def first_parent_window(repo: str, branch: str, k: int) -> list[str]:
    # A list of the latest K commits can include side branches. Follow only
    # parent zero and stop as soon as we know the Kth SHA.
    commit = api(f"repos/{repo}/commits/{quote(branch, safe='')}")
    window = [commit_sha(commit)]
    while len(window) < k and commit["parents"]:
        parent = commit_sha(commit["parents"][0])
        window.append(parent)
        if len(window) < k:
            commit = api(f"repos/{repo}/commits/{parent}")
            if commit_sha(commit) != parent:
                raise ValueError("unexpected first-parent commit")
    return window


def push_runs(repo: str, branch: str):
    """Read newest first, fetching another page only if no run has decided the gate."""
    page = 1
    seen = 0
    while True:
        query = urlencode({"branch": branch, "event": "push", "per_page": 100, "page": page})
        data = api(f"repos/{repo}/actions/workflows/ci.yml/runs?{query}")
        runs = data["workflow_runs"]
        if not isinstance(runs, list) or not all(isinstance(run, dict) for run in runs):
            raise ValueError("invalid CI run listing")
        # A rerun keeps the original push's run number even if it finished later.
        yield from sorted(runs, key=lambda run: run.get("run_number", 0), reverse=True)
        seen += len(runs)
        if seen >= data["total_count"]:
            return
        if not runs:
            raise ValueError("incomplete CI run listing")
        page += 1


def assess(branch: str, window: list[str], runs) -> tuple[bool, str]:
    """Evaluate newest-first workflow run JSON against first-parent SHAs."""
    cancelled = pending = 0
    stale = ""
    for run in runs:
        if run["event"] != "push" or run["head_branch"] != branch:
            continue
        if run["status"] != "completed":
            pending += 1
            continue
        conclusion = run["conclusion"]
        if conclusion == "cancelled":
            cancelled += 1
            continue
        sha = run["head_sha"]
        if conclusion != "success":
            return False, f"{branch} CI red at {sha[:12]} ({conclusion})"
        if sha in window:
            return True, f"{branch} CI green at {sha[:12]}"
        stale = f"last success at {sha[:12]} outside the first-parent window"
        break

    reasons = []
    if cancelled:
        reasons.append(f"last {cancelled} runs cancelled")
    if pending:
        reasons.append(f"{pending} pending")
    if stale:
        reasons.append(stale)
    reason = ", ".join(reasons) or "no push runs found"
    return False, f"no completed {branch} CI since {window[-1][:12]}: {reason}"


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repo", required=True, metavar="OWNER/REPO")
    parser.add_argument("--branch", default="devel")
    parser.add_argument("-k", "--k", type=int, default=3, help="first-parent commits including the tip (default 3)")
    args = parser.parse_args(argv)
    if args.k < 1:
        parser.error("--k must be positive")
    try:
        window = first_parent_window(args.repo, args.branch, args.k)
        ok, message = assess(args.branch, window, push_runs(args.repo, args.branch))
    except (OSError, subprocess.SubprocessError, ValueError, KeyError, TypeError, IndexError) as error:
        print(f"cannot check {args.branch} CI: {error}", file=sys.stderr)
        return 2
    print(message, file=sys.stdout if ok else sys.stderr)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
