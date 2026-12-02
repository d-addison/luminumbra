#!/usr/bin/env python3
"""Report unticked checklist items whose referenced work has already landed.

Read-only: reads the open issues of a milestone, and for every unticked
"- [ ]" item that names #N, reports whether N is a pull request merged into
devel or an issue that is now closed. It writes a step summary and never edits
an issue. Devel landings do not auto-close or auto-tick, because devel is not
the default branch, so checklists drift behind the code.
"""

import argparse
import importlib.util
import os
from pathlib import Path
import re
import sys
from typing import NamedTuple


# The GitHub client, request budget and Markdown masking belong to the devel
# issue sync. Load that sibling by path: -I removes this directory from sys.path.
_SPEC = importlib.util.spec_from_file_location("devel_issue_sync", Path(__file__).with_name("devel_issue_sync.py"))
sync = importlib.util.module_from_spec(_SPEC)
_SPEC.loader.exec_module(sync)


# Request bound. One listing request per page of 100 open issues (at most 10
# pages), then one issue GET per distinct reference plus one pull GET when that
# reference is a closed pull request. At most 120 distinct references are read,
# so a run costs at most 10 + 2 * 120 = 250 requests, a quarter of the
# GITHUB_TOKEN limit of 1,000 per hour and under half of the fixed 900-request
# issue sync budget the two workflows share. A reference is only looked up when
# both of its requests still fit; the rest are reported as not checked, and the
# report says so. A listing failure or page cap is an error, never a partial scan.
MAX_LIST_PAGES = 10
MAX_REFS = 120
MAX_REQUESTS = 250
PER_PAGE = 100
LANDING_BRANCH = "devel"
TEXT_LIMIT = 120

REPOSITORY = re.compile(r"[A-Za-z0-9-]+/[A-Za-z0-9_.-]+")
MILESTONE = re.compile(r"[1-9][0-9]{0,18}")
# GFM task list item, unticked: a bullet or ordered marker, then "[ ]" and text.
ITEM = re.compile(r"^[ \t]*(?:>[ \t]*)*(?:[-*+]|[0-9]{1,9}[.)])[ \t]+\[ \][ \t]+(\S.*?)[ \t]*$")
# Same-repository #N only: not owner/repo#N, URL fragments or word#N.
REFERENCE = re.compile(r"(?<![\w/#&])#([0-9]{1,9})(?!\w)")

LANDED_PULL = "merged PR"
CLOSED_ISSUE = "closed issue"
LANDED = (LANDED_PULL, CLOSED_ISSUE)
NOT_CHECKED = "not checked"
UNRESOLVED = "unresolved"


class Finding(NamedTuple):
    issue: int
    title: str
    text: str
    landed: tuple
    pending: tuple

    @property
    def complete(self):
        return not self.pending


class Report(NamedTuple):
    scanned: int
    unticked: int
    references: int
    findings: tuple
    unresolved: tuple
    truncated: bool
    requests: int


def unticked_items(body):
    """Return the text of each unticked task item outside code, in order."""
    items = []
    for line in sync.visible_body(body).splitlines():
        match = ITEM.match(line)
        if match:
            items.append(match[1])
    return items


def item_references(text):
    """Return the distinct same-repository numbers named by an item, in order."""
    numbers = []
    for match in REFERENCE.finditer(text):
        number = int(match[1])
        if number > 0 and number not in numbers:
            numbers.append(number)
    return numbers


def open_issues(api, milestone):
    """Yield the open issues of a milestone ("*" is every open milestone)."""
    for page in range(1, MAX_LIST_PAGES + 1):
        issues = api.request("GET", f"/issues?state=open&milestone={milestone}&sort=created&direction=asc"
                             f"&per_page={PER_PAGE}&page={page}")
        if not isinstance(issues, list) or len(issues) > PER_PAGE:
            raise ValueError("invalid open issue list response")
        for issue in issues:
            if not isinstance(issue, dict) or type(issue.get("number")) is not int:
                raise ValueError("open issue list entry has a missing or invalid number")
            yield issue
        if len(issues) < PER_PAGE:
            return
    raise sync.ApiError("open issue pagination cap exhausted")


def reference_state(api, number):
    """Classify #number with at most two GETs: an issue read, then a pull read."""
    issue = api.request("GET", f"/issues/{number}")
    if issue.get("number") != number or issue.get("state") not in ("open", "closed"):
        raise ValueError("issue response has a missing or mismatched number or state")
    if issue["state"] == "open":
        return "open"
    if "pull_request" not in issue:
        return CLOSED_ISSUE + (" (not planned)" if issue.get("state_reason") == "not_planned" else "")
    pull = api.request("GET", f"/pulls/{number}")
    base = pull.get("base")
    if pull.get("number") != number or not isinstance(base, dict):
        raise ValueError("pull response has a missing or mismatched number or base")
    if not isinstance(pull.get("merged_at"), str):
        return "closed PR, not merged"
    return LANDED_PULL if base.get("ref") == LANDING_BRANCH else f"merged into {base.get('ref')}"


def landed(kind):
    return kind.startswith(LANDED)


def scan(budget, milestone):
    """Read a milestone's open issues and classify the references of unticked items."""
    start = budget.remaining
    states = {}
    unresolved = set()
    truncated = False
    scanned = unticked = 0
    findings = []
    for issue in open_issues(budget, milestone):
        # Pull requests share the issue listing; their descriptions are not checklists.
        if "pull_request" in issue:
            continue
        scanned += 1
        body = issue.get("body")
        title = issue.get("title")
        if body is None:
            body = ""
        if not isinstance(body, str) or len(body) > sync.MAX_BODY_CHARS or not isinstance(title, str):
            raise ValueError(f"issue #{issue['number']} has an invalid title or body")
        for text in unticked_items(body):
            unticked += 1
            numbers = [n for n in item_references(text) if n != issue["number"]]
            for number in numbers:
                if number in states:
                    continue
                if len(states) >= MAX_REFS or budget.remaining < 2:
                    truncated = True
                    continue
                try:
                    states[number] = reference_state(budget, number)
                except (sync.ApiError, ValueError):
                    states[number] = UNRESOLVED
                    unresolved.add(number)
            checked = [(n, states.get(n, NOT_CHECKED)) for n in numbers]
            done = tuple(pair for pair in checked if landed(pair[1]))
            if done:
                findings.append(Finding(issue["number"], title, text, done,
                                        tuple(pair for pair in checked if not landed(pair[1]))))
    return Report(scanned, unticked, len(states), tuple(findings), tuple(sorted(unresolved)),
                  truncated, start - budget.remaining)


def cell(text, limit=TEXT_LIMIT):
    text = " ".join(text.replace("\0", "[code]").split())
    if len(text) > limit:
        text = text[:limit - 3].rstrip() + "..."
    return text.replace("\\", "\\\\").replace("|", "\\|").replace("<", "&lt;").replace(">", "&gt;")


def plural(count, noun):
    return f"{count} {noun}" + ("" if count == 1 else "s")


def render(report, milestone):
    scope = "every open milestone" if milestone == "*" else f"milestone {milestone}"
    lines = ["## Checklist cross-reference (report only)", "",
             f"{plural(report.scanned, 'open issue')} scanned in {scope}; "
             f"{plural(report.unticked, 'unticked item')}, {plural(report.references, 'distinct reference')} read "
             f"({report.requests} requests).", ""]
    if report.findings:
        lines += [f"{plural(len(report.findings), 'unticked item')} flagged: the referenced work has landed "
                  f"on {LANDING_BRANCH} or the referenced issue is closed. Tick them or close the issue.", "",
                  "| Issue | Title | Item | Landed | Other references | Status |", "|---|---|---|---|---|---|"]
        for finding in report.findings:
            landed_text = ", ".join(f"#{number} {kind}" for number, kind in finding.landed)
            pending_text = ", ".join(f"#{number} {kind}" for number, kind in finding.pending)
            status = "all references landed" if finding.complete else "some references landed"
            lines.append(f"| #{finding.issue} | {cell(finding.title, 60)} | {cell(finding.text)} | "
                         f"{cell(landed_text, 200)} | {cell(pending_text, 200)} | {status} |")
    else:
        lines.append("No unticked checklist item references landed work.")
    warnings = []
    if report.unresolved:
        warnings.append("unresolved references: " + ", ".join(f"#{number}" for number in report.unresolved))
    if report.truncated:
        warnings.append(f"reference or request cap reached ({MAX_REFS} references, {MAX_REQUESTS} requests); "
                        "some references were not checked")
    if warnings:
        lines += ["", "Warnings:"] + [f"- {warning}" for warning in warnings]
    return "\n".join(lines)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--milestone", default="*",
                        help="milestone number, or * for every open milestone (default)")
    args = parser.parse_args(argv)
    if args.milestone != "*" and not MILESTONE.fullmatch(args.milestone):
        parser.error("--milestone must be a positive number or *")
    repository = os.environ.get("GITHUB_REPOSITORY", "")
    token = os.environ.get("GITHUB_TOKEN", "")
    if not REPOSITORY.fullmatch(repository) or repository.split("/")[1] in (".", ".."):
        print("ERROR checklist cross-reference: invalid GITHUB_REPOSITORY", file=sys.stderr)
        return 1
    if not token:
        print("ERROR checklist cross-reference: missing GITHUB_TOKEN", file=sys.stderr)
        return 1
    try:
        budget = sync.RequestBudget(sync.GitHubApi(repository, token))
        budget.remaining = min(MAX_REQUESTS, budget.remaining)
        report = scan(budget, args.milestone)
    except (OSError, sync.ApiError, ValueError) as error:
        print(f"ERROR checklist cross-reference: {error}", file=sys.stderr)
        return 1
    text = render(report, args.milestone)
    print(text)
    summary = os.environ.get("GITHUB_STEP_SUMMARY")
    if summary:
        with open(summary, "a", encoding="utf-8") as stream:
            stream.write(text + "\n")
    if report.findings:
        # Warn only: a finding is drift to fix by hand, never a failed run.
        print(f"::warning title=Checklist drift::{plural(len(report.findings), 'unticked checklist item')} "
              "reference landed work")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
