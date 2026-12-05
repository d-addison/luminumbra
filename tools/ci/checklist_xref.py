#!/usr/bin/env python3
"""Report unticked checklist items whose referenced work has already landed.

Read-only: reads the open issues of a milestone (or of every open milestone),
and for every unticked "- [ ]" item that names #N, reports whether N is a pull
request merged into devel or an issue that is now closed (an issue closed as not
planned is reported for review, never as landed). It writes a step summary and never edits
an issue. Devel landings do not auto-close or auto-tick, because devel is not
the default branch, so checklists drift behind the code. Task paragraphs follow
list and quote containers, including lazy text; code and HTML comments are hidden.
"""

import argparse
import importlib.util
import os
from pathlib import Path
import re
import sys
from typing import NamedTuple
from urllib.error import HTTPError


# The GitHub client, request budget and Markdown masking belong to the devel
# issue sync. Load that sibling by path: -I removes this directory from sys.path.
_SPEC = importlib.util.spec_from_file_location("devel_issue_sync", Path(__file__).with_name("devel_issue_sync.py"))
sync = importlib.util.module_from_spec(_SPEC)
_SPEC.loader.exec_module(sync)


# Request bound. The GITHUB_TOKEN allows 1,000 requests per hour per repository,
# shared with the devel issue sync. Reserve its full request budget and cap this
# report at the remainder, so even without quota headers both runs fit in the
# hourly limit. The report is deliberately small (40 requests today); its cap
# can never be raised without lowering the sync's cap. Read the remaining-quota
# header on every response, including HTTP errors, and stop before drawing the
# bucket below the reserve needed by a full sync run.
# One request lists each page of open milestones and each page of 100 issues of a
# milestone, then one issue GET per distinct reference plus one pull GET when
# that reference is a closed pull request. The whole listing is read first, so
# the cheap part is never starved by lookups. When either bound is reached the
# report stops early, says "partial report" and names what was not read. A
# listing failure or the page cap is still an error. A missing header leaves
# only the fixed cap in force.
TOKEN_LIMIT = 1000
QUOTA_RESERVE = sync.MAX_REQUESTS
MAX_LIST_PAGES = 10
MAX_REQUESTS = TOKEN_LIMIT - QUOTA_RESERVE
PER_PAGE = 100
LANDING_BRANCH = "devel"
TEXT_LIMIT = 120
FENCE_MARK = "\x01"

REPOSITORY = re.compile(r"[A-Za-z0-9-]+/[A-Za-z0-9_.-]+")
MILESTONE = re.compile(r"[1-9][0-9]{0,18}")
# GFM task list item, unticked: a bullet or ordered marker, then "[ ]" and text.
ITEM = re.compile(r"(?:[-*+]|[0-9]{1,9}[.)])[ \t]+\[ \][ \t]+(\S.*?)[ \t]*$")
QUOTE_PREFIX = re.compile(r" {0,3}> ?")
SPACES = re.compile(r" *")
LIST_MARKER = re.compile(r"([-*+]|([0-9]{1,9})[.)])(?:[ \t]+(\S)|[ \t]*$)")
HEADING = re.compile(r" {0,3}#{1,6}(?:[ \t]|$)")
# Characters that can start or continue an image, link, autolink, emphasis, code span,
# table cell or HTML in a Markdown cell.
MARKDOWN_ACTIVE = re.compile(r"[\\`*_~\[\]()!|:/@<>&]")
WWW_AUTOLINK = re.compile(r"(?i)(?<![A-Za-z0-9])(www)\.")
THEMATIC_BREAK = re.compile(r" {0,3}([-*_])(?:[ \t]*\1){2,}[ \t]*$")
# Same-repository #N only: not owner/repo#N, URL fragments or word#N.
REFERENCE = re.compile(r"(?<![\w/#&])#([0-9]{1,9})(?!\w)")

LANDED_PULL = "merged PR"
CLOSED_ISSUE = "closed issue"
LANDED = (LANDED_PULL, CLOSED_ISSUE)
# Closed without doing the work: not landed, and never a reason to tick an item.
NOT_PLANNED = "closed as not planned"
REQUEST_CAP = "request cap"
QUOTA_LOW = "quota"
NOT_CHECKED = "not checked"
UNRESOLVED = "unresolved"


class Finding(NamedTuple):
    issue: int
    title: str
    text: str
    landed: tuple
    pending: tuple
    review: tuple = ()

    @property
    def complete(self):
        return not self.pending and not self.review


class Report(NamedTuple):
    scanned: int
    unticked: int
    references: int
    findings: tuple
    unresolved: tuple
    truncated: bool
    requests: int
    listing_cut: bool = False
    stops: tuple = ()
    quota_left: object = None


class BodyLine(NamedTuple):
    text: str
    paragraph: int
    task: object = None


def split_quotes(line, position):
    """Match one quote after the enclosing containers, in expanded columns."""
    return QUOTE_PREFIX.match(line, position)


def ends_paragraph(line, position, indent, unmatched):
    """Whether the remainder interrupts a paragraph in its matched containers.

    Indented code cannot interrupt. When a container is missing, any list marker
    starts an outer list; otherwise only nonempty bullets and ordered 1 interrupt.
    """
    if indent >= 4:
        return False
    if (HEADING.match(line, position) or THEMATIC_BREAK.match(line, position)
            or split_quotes(line, position) or line.startswith("<!--", position + indent)):
        return True
    marker = LIST_MARKER.match(line, position + indent)
    return bool(marker and (unmatched or marker[3] and (marker[2] is None or int(marker[2]) == 1)))


def item_continuation(lines, index, paragraph):
    """Collect text assigned to the task's paragraph by the container walk.

    A fenced-block marker stays in the result: it ends the inline text before it.
    """
    parts = []
    for following in range(index, len(lines)):
        line = lines[following]
        if line.paragraph != paragraph:
            break
        parts.append(line.text)
    return parts


def mask_inline(parts):
    """Mask code spans in one paragraph's lines, once its block structure is known.

    Code and comment blocks, blank lines and fences were classified per line
    first, so an opener inside indented code starts nothing here and a span
    cannot pair across a paragraph boundary. Inside the paragraph, an inline
    comment and the spans around it are parsed together in source order.
    """
    segments = [[]]
    for part in parts:
        if part == FENCE_MARK:
            segments.append([])
        else:
            segments[-1].append(part)
    return " ".join(sync.visible_spans(" ".join(segment), True) for segment in segments if segment)


def mask_indented_code(lines):
    """Walk list/quote containers once, masking code and HTML comment blocks.

    List widths are relative to the enclosing container. Lazy paragraph text
    keeps unmatched containers open, but cannot introduce a task. Blank lines
    match list ancestors without walking the stack, and end unmatched quotes.
    The stack and output are bounded by input size (MAX_BODY_CHARS per body).
    Matching consumes columns or stops at the first unmatched container; each
    container is pushed and popped once, so the walk is linear in body size.
    """
    # A zero width denotes a quote; positive widths denote list item padding.
    containers = []
    quote_indices = []
    paragraph = False
    group = 0
    after_fence = False
    comment = False
    masked = []
    for raw in lines:
        if raw == FENCE_MARK:
            paragraph = False
            after_fence = True
            masked.append(BodyLine(FENCE_MARK, group))
            continue
        line = raw.expandtabs(4)
        content_end = len(line.rstrip(" "))
        position = 0
        matched = 0
        quote_cursor = 0
        while matched < len(containers):
            if position >= content_end:
                # A blank remainder matches all lists up to the next quote.
                matched = (quote_indices[quote_cursor] if quote_cursor < len(quote_indices)
                           else len(containers))
                break
            width = containers[matched]
            if width:
                end = position + width
                start = position
                while position < end and position < len(line) and line[position] == " ":
                    position += 1
                if position != end:
                    position = start
                    break
            else:
                quote = split_quotes(line, position)
                if quote is None:
                    break
                position = quote.end()
                quote_cursor += 1
            matched += 1
        blank = position >= content_end
        unmatched = matched < len(containers)
        if comment:
            if not unmatched:
                masked.append(BodyLine(FENCE_MARK, group))
                comment = "-->" not in line
                continue
            # HTML blocks cannot use lazy continuation across a container exit.
            comment = False
        indent = SPACES.match(line, position).end() - position
        lazy = (paragraph and not blank
                and not ends_paragraph(line, position, indent, unmatched))
        if lazy:
            masked.append(BodyLine(line[position:].strip(), group))
            continue
        del containers[matched:]
        del quote_indices[quote_cursor:]
        if blank:
            group += 1
            paragraph = after_fence = False
            masked.append(BodyLine("", group))
            continue
        resume = after_fence and not unmatched
        after_fence = False
        paragraph = False
        task = None
        # Only a suffix containing spaces and one marker character can be a
        # thematic break. Find it once, avoiding rescans for nested list markers.
        thematic_start = content_end
        if content_end and line[content_end - 1] in "-*_":
            character = line[content_end - 1]
            while thematic_start and line[thematic_start - 1] in (" ", character):
                thematic_start -= 1
        # Open new containers in the unmatched remainder, each consuming input.
        while True:
            indent = SPACES.match(line, position).end() - position
            if indent >= 4:
                break
            quote = split_quotes(line, position)
            if quote:
                quote_indices.append(len(containers))
                containers.append(0)
                position = quote.end()
                resume = False
                continue
            marker = LIST_MARKER.match(line, position + indent)
            if not marker or (position >= thematic_start and THEMATIC_BREAK.match(line, position)):
                break
            width = len(marker[1])
            spaces = marker.end() - (position + indent) - width - bool(marker[3])
            padding = spaces if marker[3] and spaces <= 4 else 1
            # Five or more spaces after the marker leave indented code as the
            # item content: the checkbox text is code, never a task.
            indented_code = bool(marker[3]) and spaces > 4
            match = None if indented_code else ITEM.match(line, position + indent)
            task = match[1] if match else None
            containers.append(indent + width + padding)
            position = min(len(line), position + indent + width + padding)
            resume = False
            if task is not None:
                break
        if not resume:
            group += 1
        if indent >= 4:
            masked.append(BodyLine(FENCE_MARK, group))
            after_fence = True
        elif line.startswith("<!--", position + indent):
            if resume:
                group += 1
            comment = "-->" not in line[position + indent:]
            masked.append(BodyLine(FENCE_MARK, group))
        elif HEADING.match(line, position) or THEMATIC_BREAK.match(line, position):
            if resume:
                group += 1
            masked.append(BodyLine(line[position:].strip(), group))
        else:
            paragraph = bool(line[position:].strip())
            masked.append(BodyLine(task if task is not None else line[position:].strip(), group, task))
    return masked


def escaped_opener(text, position):
    """Whether an odd run of backslashes escapes the character at position."""
    start = position
    while start > 0 and text[start - 1] == "\\":
        start -= 1
    return (position - start) % 2 == 1


def remove_comments(text):
    """Remove complete inline comments, retaining an unclosed opener literally.

    An opener escaped by an odd number of backslashes renders literally, so it
    starts no comment and its references stay visible. A removed comment leaves a
    separator: the text on either side stays separate reference tokens.
    """
    parts = []
    position = 0
    search = 0
    while True:
        opening = text.find("<!--", search)
        if opening < 0:
            break
        if escaped_opener(text, opening):
            search = opening + 1
            continue
        # The short forms <!--> and <!---> overlap the opening delimiter.
        closing = text.find("-->", opening + 2)
        if closing < 0:
            break
        parts.append(text[position:opening])
        position = search = closing + 3
    if position == 0:
        return text
    parts.append(text[position:])
    return " ".join(" ".join(parts).split())


def unticked_items(body):
    """Return unticked task paragraphs outside code and HTML comment blocks.

    A single container walk assigns indented and lazy continuation text to its
    paragraph, including omitted quote prefixes. Code spans are masked and inline
    comments removed only after that, on the joined paragraph, before its
    references can be extracted.
    """
    items = []
    lines = mask_indented_code(sync.mask_fences(body, FENCE_MARK).splitlines())
    for index, line in enumerate(lines):
        if line.task is not None:
            parts = [line.task] + item_continuation(lines, index + 1, line.paragraph)
            items.append(remove_comments(mask_inline(parts)))
    return items


def item_references(text):
    """Return the distinct same-repository numbers named by an item, in order."""
    numbers = []
    for match in REFERENCE.finditer(text):
        number = int(match[1])
        if number > 0 and number not in numbers:
            numbers.append(number)
    return numbers


def check_entries(entries, what):
    if not isinstance(entries, list) or len(entries) > PER_PAGE:
        raise ValueError(f"invalid {what} list response")
    for entry in entries:
        if not isinstance(entry, dict) or type(entry.get("number")) is not int:
            raise ValueError(f"{what} list entry has a missing or invalid number")
        if entry.get("state") not in ("open", "closed"):
            raise ValueError(f"{what} list entry has a missing or invalid state")


def open_milestones(api, milestone):
    """Return (milestone numbers, stop reason); "*" is every open milestone."""
    if milestone != "*":
        return [milestone], None
    numbers = []
    seen = set()
    for page in range(1, MAX_LIST_PAGES + 1):
        reason = stop_reason(api, 1)
        if reason:
            return numbers, reason
        milestones = api.request("GET", f"/milestones?state=open&per_page={PER_PAGE}&page={page}")
        check_entries(milestones, "milestone")
        for entry in milestones:
            number = str(entry["number"])
            if entry["state"] == "open" and number not in seen:
                seen.add(number)
                numbers.append(number)
        if len(milestones) < PER_PAGE:
            return numbers, None
    raise sync.ApiError("milestone pagination cap exhausted")


class QuotaMeter:
    """Wrap the client's opener to remember the last X-RateLimit-Remaining header."""

    def __init__(self, opener):
        self.opener = opener
        self.remaining = None

    def open(self, request, timeout=None):
        try:
            response = self.opener.open(request, timeout=timeout)
        except HTTPError as error:
            self.record(error.headers)
            raise
        self.record(response.headers)
        return response

    def record(self, headers):
        value = None if headers is None else headers.get("X-RateLimit-Remaining")
        try:
            self.remaining = int(value) if isinstance(value, str) and value.isdigit() else None
        except ValueError:
            # Digit-like Unicode and oversized integers are invalid headers.
            self.remaining = None


def quota_left(budget):
    meter = getattr(budget, "quota", None)
    return None if meter is None else meter.remaining


def stop_reason(budget, needed):
    """Why the next `needed` requests must not be made, or None."""
    if budget.remaining < needed:
        return REQUEST_CAP
    left = quota_left(budget)
    if left is not None and left - needed < QUOTA_RESERVE:
        return QUOTA_LOW
    return None


def open_issues(api, milestone):
    """Return (open issues of a milestone, stop reason); "*" is every open milestone.

    The listing is creation ordered over every state, so an issue that closes
    during the scan cannot shift a later page; open issues are kept locally.
    The stop reason is None unless a request bound ended the listing early.
    """
    reason = stop_reason(api, 1)
    if reason:
        return [], reason
    issues = []
    milestones, listing_stop = open_milestones(api, milestone)
    for number in milestones:
        for page in range(1, MAX_LIST_PAGES + 1):
            reason = stop_reason(api, 1)
            if reason:
                return issues, reason
            entries = api.request("GET", f"/issues?state=all&milestone={number}&sort=created&direction=asc"
                                  f"&per_page={PER_PAGE}&page={page}")
            check_entries(entries, "issue")
            issues.extend(entry for entry in entries if entry["state"] == "open")
            if len(entries) < PER_PAGE:
                break
        else:
            raise sync.ApiError("issue pagination cap exhausted")
    return issues, listing_stop


def reference_state(api, number):
    """Classify #number with at most two GETs: an issue read, then a pull read."""
    issue = api.request("GET", f"/issues/{number}")
    if issue.get("number") != number or issue.get("state") not in ("open", "closed"):
        raise ValueError("issue response has a missing or mismatched number or state")
    if issue["state"] == "open":
        return "open"
    if "pull_request" not in issue:
        return NOT_PLANNED if issue.get("state_reason") == "not_planned" else CLOSED_ISSUE
    pull = api.request("GET", f"/pulls/{number}")
    base = pull.get("base")
    if pull.get("number") != number or not isinstance(base, dict):
        raise ValueError("pull response has a missing or mismatched number or base")
    if not isinstance(pull.get("merged_at"), str):
        return "closed PR, not merged"
    return LANDED_PULL if base.get("ref") == LANDING_BRANCH else f"merged into {base.get('ref')}"


def landed(kind):
    return kind in LANDED


def scan(budget, milestone):
    """Read a milestone's open issues and classify the references of unticked items."""
    start = budget.remaining
    states = {}
    unresolved = set()
    truncated = False
    scanned = unticked = 0
    findings = []
    issues, listing_stop = open_issues(budget, milestone)
    stops = {listing_stop} if listing_stop else set()
    for issue in issues:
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
                reason = stop_reason(budget, 2)
                if reason:
                    truncated = True
                    stops.add(reason)
                    continue
                try:
                    states[number] = reference_state(budget, number)
                except (sync.ApiError, ValueError):
                    states[number] = UNRESOLVED
                    unresolved.add(number)
            checked = [(n, states.get(n, NOT_CHECKED)) for n in numbers]
            done = tuple(pair for pair in checked if landed(pair[1]))
            review = tuple(pair for pair in checked if pair[1] == NOT_PLANNED)
            if done or review:
                findings.append(Finding(issue["number"], title, text, done,
                                        tuple(pair for pair in checked if not landed(pair[1]) and pair not in review),
                                        review))
    return Report(scanned, unticked, len(states), tuple(findings), tuple(sorted(unresolved)),
                  truncated, start - budget.remaining, listing_stop is not None, tuple(sorted(stops)),
                  quota_left(budget))


def escape_markdown(match):
    character = match[0]
    return {"<": "&lt;", ">": "&gt;", "&": "&amp;"}.get(character, "\\" + character)


def cell(text, limit=TEXT_LIMIT):
    """Render user-controlled text as literal table cell text.

    Titles and checklist items are untrusted and land in a Markdown step summary,
    so every character that can start an image, link, autolink, emphasis, code or
    HTML is escaped or entity-encoded, and nothing external can load or link.
    """
    text = " ".join(text.replace("\0", "[code]").replace(FENCE_MARK, "\ufffd").split())
    if len(text) > limit:
        text = text[:limit - 3].rstrip() + "..."
    # Backslash escapes split the text, which also stops GFM extended autolinks
    # ("://", "@", "www.") from forming around them.
    text = MARKDOWN_ACTIVE.sub(escape_markdown, text)
    return WWW_AUTOLINK.sub(r"\g<1>\\.", text)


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
                  f"on {LANDING_BRANCH} or the referenced issue is closed. Tick an item marked "
                  "\"all references landed\", or close the issue. An item marked \"needs review\" names an "
                  "issue closed as not planned: that is not landed work, so check it by hand.", "",
                  "| Issue | Title | Item | Landed | Needs review | Other references | Status |",
                  "|---|---|---|---|---|---|---|"]
        for finding in report.findings:
            landed_text = ", ".join(f"#{number} {kind}" for number, kind in finding.landed)
            review_text = ", ".join(f"#{number} {kind}" for number, kind in finding.review)
            pending_text = ", ".join(f"#{number} {kind}" for number, kind in finding.pending)
            if finding.review:
                status = "needs review"
            else:
                status = "all references landed" if finding.complete else "some references landed"
            lines.append(f"| #{finding.issue} | {cell(finding.title, 60)} | {cell(finding.text)} | "
                         f"{cell(landed_text, 200)} | {cell(review_text, 200)} | {cell(pending_text, 200)} | "
                         f"{status} |")
    else:
        lines.append("No unticked checklist item references landed work.")
    warnings = []
    if report.unresolved:
        warnings.append("unresolved references: " + ", ".join(f"#{number}" for number in report.unresolved))
    if report.truncated or report.listing_cut:
        why = []
        if REQUEST_CAP in report.stops:
            why.append(f"the request cap of {MAX_REQUESTS} was reached")
        if QUOTA_LOW in report.stops:
            why.append(f"the shared hourly API quota ({report.quota_left} left) is down to the "
                       f"{QUOTA_RESERVE} requests kept for the devel issue sync")
        what = ["the issue listing is incomplete"] if report.listing_cut else []
        if report.truncated:
            what.append("some references were not checked")
        warnings.append(f"partial report: {' and '.join(why)}; {' and '.join(what)}")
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
        api = sync.GitHubApi(repository, token)
        budget = sync.RequestBudget(api)
        budget.remaining = min(MAX_REQUESTS, budget.remaining)
        if hasattr(api, "opener"):
            budget.quota = QuotaMeter(api.opener)
            api.opener = budget.quota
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
