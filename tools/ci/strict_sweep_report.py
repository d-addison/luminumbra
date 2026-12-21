#!/usr/bin/env python3
"""Maintain a single bot-owned issue across failures and recoveries on devel."""
from __future__ import annotations

import json
import os
import re
import subprocess

LABEL = "strict-sweep"
TITLE = "Nightly strict diagnostics on devel"


def gh(*arguments: str) -> str:
    return subprocess.run(["gh", *arguments], check=True, capture_output=True,
                          encoding="utf-8", timeout=60).stdout


def rows(endpoint: str) -> list[dict]:
    pages = json.loads(gh("api", "--paginate", "--slurp", endpoint))
    if not isinstance(pages, list) or not pages or not all(isinstance(p, list) for p in pages):
        raise ValueError("Invalid paginated GitHub response")
    return [item for page in pages for item in page]


def report(environment: dict[str, str]) -> None:
    # No candidate scripts, artifacts, job names or compiler output reach the writer.
    sha = environment["SWEEP_SHA"]
    result = environment["SWEEP_RESULT"]
    if not re.fullmatch(r"[0-9a-f]{40}", sha) or result not in ("success", "failure"):
        raise ValueError("Invalid sweep revision or result")
    repository = environment["GITHUB_REPOSITORY"]
    run = (f"{environment['GITHUB_SERVER_URL']}/{repository}/actions/runs/"
           f"{environment['GITHUB_RUN_ID']}/attempts/{environment['GITHUB_RUN_ATTEMPT']}")
    endpoint = f"repos/{repository}/issues"
    issues = rows(f"{endpoint}?state=all&labels={LABEL}&per_page=100")
    issue = min((item for item in issues if "pull_request" not in item
                 and item["user"]["login"] == "github-actions[bot]" and item["title"] == TITLE),
                key=lambda item: item["number"], default=None)
    passed = result == "success"
    if passed and (issue is None or issue["state"] == "closed"):
        return
    body = f"The [nightly strict sweep]({run}) {'passed' if passed else 'failed'} on devel `{sha}`."
    if not passed:
        body += ("\n\nCheck the failed shards for new diagnostics or setup errors. "
                 "Fix new warnings without increasing the baseline.")
    if issue is not None:
        state = "closed" if passed else "open"
        gh("api", "--method", "PATCH", f"{endpoint}/{issue['number']}",
           "-f", f"state={state}", "-f", f"body={body}")
        return
    labels = rows(f"repos/{repository}/labels?per_page=100")
    if not any(label["name"] == LABEL for label in labels):
        gh("label", "create", LABEL, "--repo", repository, "--description", TITLE)
    gh("issue", "create", "--repo", repository, "--title", TITLE, "--label", LABEL, "--body", body)


if __name__ == "__main__":
    report(dict(os.environ))
