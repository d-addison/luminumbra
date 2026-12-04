#!/usr/bin/env python3
"""Reconcile local issues named by pull requests recently merged into devel."""

import argparse
from datetime import datetime, timedelta, timezone
import hashlib
from http.client import HTTPException
import json
import os
import re
import stat
import sys
import time
from typing import NamedTuple
from urllib.error import HTTPError, URLError
from urllib.request import HTTPRedirectHandler, Request, build_opener


# Bound event input to GitHub's 25 MiB payload limit, bodies to 65,536 characters,
# and individual REST responses to 32 MiB. A full discovery page is the largest
# response: each list-pulls record carries nested head/base repository objects
# (about 13 KB observed, allowed 16 KB) plus a body of at most 65,536 characters
# (at most 256 KB as UTF-8), so 100 records stay under 28 MB.
#
# Each run reconciles merges from the last 48 hours, so a run dropped by the
# one-pending concurrency group or a late hourly schedule is covered by the next.
# Devel peaked at 55 merges in 48 hours (172 in seven days, 2026-11-30); discovery
# scans at most 10 * 100 pulls and allows 300 merges. Each merge names at most 20
# issues; naming more fails the run after the first 20 are reconciled. One listing
# of all issue states in creation order (at most 40 pages) tells the run which
# named issues can still need work, so already-closed issues cost no request.
# Each open issue costs one GET and up to 10 comment-page GETs. Without a landing
# comment, it then costs up to 10 event-page GETs, one POST and up to 10 more
# event-page GETs; with a landing comment, up to 10 event-page GETs suffice.
# Milestone inheritance adds an issue re-read and a milestone-only PATCH before
# the final event scan and state-only close. The write's event baseline comes
# from the pre-comment event scan; with a landing comment already present it
# costs a further scan of up to 10 event pages. GitHub has no conditional issue
# update, so verification after the write reuses that final scan, which accepts
# only events newer than the baseline. An overwrite adds up to 10 comment-page GETs
# for restoration markers, up to 3 milestone-page GETs when the event names no
# milestone number, one marker POST, an issue re-read, the restore PATCH (whose
# response verifies it) and up to 10 event-page GETs that refresh the reopen check
# and reveal a maintainer assignment the PATCH overwrote. That assignment is put
# back with a further lookup, marker POST, PATCH and event scan. If the last
# scan still shows an assignment, the sync's own value is replaced by the
# maintainer's newest one with a final lookup, marker POST, re-read and PATCH,
# and no scan (MAX_OVERWRITE_REQUESTS in all). If the listing is incomplete,
# every named issue costs one GET instead.
# A retry can recover an unfinished restoration from events and marker comments.
# It also looks up the restoration's held title (up to 3 milestone pages) when
# the event omits its number. MAX_REPAIR_REQUESTS bounds that entire issue retry.
# A clearing write that a maintainer assignment raced removes that assignment, so
# its event names the maintainer's title and no marker digest. The retry still
# recognises it from the marker and the assignment before it, and restores the
# assignment within the same bound.
# An inheritance of a title that an earlier restoration marker names (rare) posts
# one inheritance marker before its PATCH, so a retry without a baseline can tell
# the sync's own write from that restoration. That inheritance also pays for the
# marker scan (up to 10 comment pages) itself, because it must know the markers
# before it writes; an overwrite that follows reuses that scan, so the marker
# POST is the only request it adds, and it stays within the overwrite allowance.
# The shared budget is a fixed 960 requests, under the GITHUB_TOKEN limit of
# 1,000 per hour per repository. With at most one page of comments and of events
# per issue, inheritance costs 8 requests besides the 50 of discovery (10 with the
# marker scan and POST): 55 issues plus three first-run overwrite allowances cost
# 735. Allowing three worst-case repair retries instead costs 816. A full
# landing-comment search costs at most 5 + comment pages + 2 * event pages, or 35
# requests per inheriting issue, including a landing POST if absent (one fewer
# when already present). With the marker scan and POST it costs
# 6 + 2 * comment pages + 2 * event pages, or 46 (MAX_INHERITING_ISSUE_REQUESTS;
# 45 when the landing comment is present). With 50 discovery requests, 19 such
# full-history issues fit (17 when allowing three worst-case overwrites or repair
# retries). Exceeding the request budget is a clean error; the next run resumes
# because closed issues cost no request.
# CapacityTests measures these bounds and pins both history scenarios.
# Exhausting any page, merge, or request cap is an error, never a successful
# partial scan; writes are idempotent, so the next run resumes with only the
# outstanding issues.
MAX_EVENT_BYTES = 25 * 1024 * 1024
MAX_BODY_CHARS = 65536
MAX_RESPONSE_BYTES = 32 * 1024 * 1024
MAX_ISSUES = 20
MAX_PULLS = 300
MAX_PULL_PAGES = 10
MAX_COMMENT_PAGES = 10
MAX_ISSUE_PAGES = 40
MAX_MILESTONE_PAGES = 3
MAX_RESTORE_WRITES = 2
# The most requests one overwrite adds to the issue's normal reconciliation: the
# first restore (marker scan, milestone lookup, marker POST, re-read, PATCH and
# the event scan after it), when a maintainer assigned meanwhile, one more
# write (lookup, marker POST, PATCH and event scan) and, when one assigned yet
# again, the final put-back of that assignment (lookup, marker POST, re-read and
# PATCH, with no scan).
MAX_OVERWRITE_REQUESTS = (
    MAX_COMMENT_PAGES + MAX_MILESTONE_PAGES + 3 + MAX_COMMENT_PAGES
    + (MAX_RESTORE_WRITES - 1) * (MAX_MILESTONE_PAGES + 2 + MAX_COMMENT_PAGES)
    + MAX_MILESTONE_PAGES + 3)
# The most requests one inheriting issue costs without an overwrite: the issue GET,
# a comment scan for the landing comment, an event scan, the landing POST, the
# milestone re-read, a second comment scan for restoration markers, an inheritance
# marker POST, the milestone PATCH, the final event scan and the close PATCH.
MAX_INHERITING_ISSUE_REQUESTS = 6 + 4 * MAX_COMMENT_PAGES
# A retry with a missing landing comment pays an issue GET, a comment scan, two
# event scans and a landing POST, then the overwrite allowance and a held-title
# lookup. Its last put-back fails loudly without closing; shorter repairs cost less.
MAX_REPAIR_REQUESTS = (2 + 3 * MAX_COMMENT_PAGES
                       + MAX_OVERWRITE_REQUESTS + MAX_MILESTONE_PAGES)
MAX_REQUESTS = 960
PULLS_PER_PAGE = 100
COMMENTS_PER_PAGE = 100
WINDOW_HOURS = 48
MAX_NUMBER = (1 << 63) - 1
LANDING_AUTHOR = "github-actions[bot]"
KEYWORD = re.compile(r"\b(fixes|closes|resolves)(?:\s*:\s*|\s+)#(\d+)", re.IGNORECASE)
RESTORE_MARKER = re.compile(r"<!-- devel-issue-sync:restore pr=[0-9]+ after=([0-9]+) title=([0-9a-f]{16}) -->")
INHERIT_MARKER = re.compile(r"<!-- devel-issue-sync:inherit pr=[0-9]+ after=([0-9]+) title=([0-9a-f]{16}) -->")


class Context(NamedTuple):
    repository: str
    number: int
    body: str
    sha: str
    milestone: int | None
    merged: datetime
    milestone_title: str | None


def positive_number(value):
    if type(value) is not int or not 0 < value <= MAX_NUMBER:
        raise ValueError("expected a positive issue or milestone number within 64 bits")
    return value


def milestone_number(value):
    if value is None:
        return None
    if not isinstance(value, dict):
        raise ValueError("invalid milestone metadata")
    return positive_number(value.get("number"))


def event_context(event, log=print):
    try:
        if not isinstance(event, dict):
            raise ValueError("invalid event metadata")
        event_name = os.environ.get("GITHUB_EVENT_NAME", "push")
        if event_name not in ("push", "schedule", "workflow_dispatch"):
            raise ValueError("unsupported issue sync event")
        repository = (event["repository"]["full_name"] if "repository" in event
                      else os.environ["GITHUB_REPOSITORY"])
        if (not isinstance(repository, str)
                or not re.fullmatch(r"[A-Za-z0-9-]+/[A-Za-z0-9_.-]+", repository)
                or repository.split("/")[1] in (".", "..")):
            raise ValueError("invalid event repository")
        if event_name == "push":
            if event["ref"] != "refs/heads/devel":
                log("Ignoring push outside refs/heads/devel.")
                return None
            if type(event["deleted"]) is not bool or type(event["forced"]) is not bool:
                raise ValueError("invalid push flags")
            if event["deleted"] or event["forced"]:
                log("Ignoring deleted or forced push.")
                return None
        return repository
    except (KeyError, TypeError) as error:
        raise ValueError("missing or malformed event metadata") from error


def api_timestamp(value):
    if not isinstance(value, str) or not re.fullmatch(
            r"[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}Z", value):
        raise ValueError("invalid pull-request timestamp")
    return datetime.fromisoformat(value[:-1] + "+00:00")


def pull_context(pull, repository, cutoff, now):
    try:
        if not isinstance(pull, dict):
            raise ValueError("invalid pull-request metadata")
        updated = api_timestamp(pull["updated_at"])
        merged = None if pull["merged_at"] is None else api_timestamp(pull["merged_at"])
        if merged is not None and (merged > updated or merged > now):
            raise ValueError("inconsistent pull-request timestamps")
        if (merged is None or merged < cutoff or pull["state"] != "closed"
                or pull["base"]["ref"] != "devel"
                or pull["base"]["repo"]["full_name"] != repository):
            return None
        number = positive_number(pull["number"])
        sha = pull["merge_commit_sha"]
        if not isinstance(sha, str) or not re.fullmatch(r"[0-9a-fA-F]{40}", sha):
            raise ValueError("invalid merge commit SHA")
        body = pull["body"]
        if body is None:
            body = ""
        if not isinstance(body, str) or len(body) > MAX_BODY_CHARS:
            raise ValueError("invalid or oversized pull-request body")
        milestone = milestone_number(pull["milestone"])
        title = None if milestone is None else pull["milestone"].get("title")
        if milestone is not None and not isinstance(title, str):
            raise ValueError("invalid pull-request milestone title")
        return Context(repository, number, body, sha.lower(), milestone, merged, title)
    except (KeyError, TypeError) as error:
        raise ValueError("missing or malformed pull-request metadata") from error


def fence_content(fence, line):
    """Return a fenced line without its quote prefixes, or None once its container ended."""
    quote_depth, list_padding = fence[2], fence[3]
    content = line.expandtabs(4)
    quotes = re.match(r"(?: {0,3}> ?){%d}" % quote_depth, content)
    if quotes is None:
        return None
    content = content[quotes.end():]
    # Blank lines stay inside a list item; other lines must keep its indentation.
    if content.strip() and not content.startswith(list_padding):
        return None
    return content


def visible_body(body, *, fence_mark="\0", comments=False):
    """Mask fenced blocks and exact-length backtick spans without joining words.

    With comments=True, HTML comments are parsed together with the spans in
    source order: a backtick inside a comment is comment text and starts no
    span. The comments themselves are left in place for the caller to remove.
    """
    # Reserve NUL for spans and the caller's marker for fenced blocks.
    body = body.replace("\0", "\ufffd").replace(fence_mark, "\ufffd")
    lines = []
    fence = None
    for line in body.splitlines(keepends=True):
        # Also mask fences nested in quotes, indentation and list items.
        marker = re.match(r"^([ \t>]*(?:(?:[-+*]|[0-9]{1,9}[.)])[ \t]+)*)"
                          r"(`{3,}|~{3,})([^\r\n]*)", line)
        if fence is not None:
            content = fence_content(fence, line)
            if content is not None:
                character, length, _, list_padding = fence
                closer = re.fullmatch(r" {0,3}(`{3,}|~{3,})[ \t]*(?:\r\n?|\n)?",
                                      content[len(list_padding):])
                if (closer and content.startswith(list_padding) and closer[1][0] == character
                        and len(closer[1]) >= length):
                    fence = None
                lines.append(fence_mark + "\n")
                continue
            # A fence ends with its container; reconsider this line outside it.
            fence = None
        if marker and (marker[2][0] == "~" or "`" not in marker[3]):
            # List indentation and quote prefixes belong to the container, not
            # the fence's at-most-three-space closing indentation (GFM 4.5).
            prefix = marker[1].expandtabs(4)
            quotes = re.match(r"(?: {0,3}> ?)*", prefix)
            list_prefix = prefix[quotes.end():]
            list_indent = (len(list_prefix) if re.search(r"[-+*]|[0-9]{1,9}[.)]", list_prefix)
                           else 0)
            fence = (marker[2][0], len(marker[2]), quotes[0].count(">"), " " * list_indent)
            lines.append(fence_mark + "\n")
        else:
            lines.append(line)
    # Fences end paragraphs; inline spans cannot cross them.
    return fence_mark.join(visible_spans(part, comments) for part in "".join(lines).split(fence_mark))


def visible_spans(text, comments=False):
    # A blank line ends a Markdown paragraph, including an unmatched span.
    return "".join(visible_span_paragraph(part, comments)
                   for part in re.split(r"(\r?\n[ \t]*\r?\n)", text))


def next_comment(text, start):
    """Return the (start, end) of the next complete unescaped comment, or None."""
    search = start
    while True:
        opening = text.find("<!--", search)
        if opening < 0:
            return None
        escapes = 0
        while opening - escapes > 0 and text[opening - escapes - 1] == "\\":
            escapes += 1
        if escapes % 2 == 1:
            search = opening + 1
            continue
        # The short forms <!--> and <!---> overlap the opening delimiter.
        closing = text.find("-->", opening + 2)
        if closing < 0:
            # Every later opener is unclosed too.
            return None
        return opening, closing + 3


def visible_span_paragraph(text, comments=False):
    runs = list(re.finditer(r"`+", text))
    following = {}
    pairs = {}
    # Precompute the next equal-length delimiter so unmatched spans stay linear.
    for index in range(len(runs) - 1, -1, -1):
        length = len(runs[index][0])
        position = runs[index].start()
        escapes = 0
        while position > 0 and text[position - 1] == "\\":
            position -= 1
            escapes += 1
        # Outside a span, an escape consumes only the first backtick in a run.
        # Inside a span, closing delimiters retain their complete run length.
        opening_length = length - escapes % 2
        if opening_length in following:
            pairs[index] = following[opening_length]
        following[length] = index
    parts = []
    start = 0
    index = 0
    position = 0
    comment = None
    searching = comments
    while index < len(runs):
        if searching:
            # Source order: a comment that starts first owns every run it covers.
            if comment is None or comment[0] < position:
                comment = next_comment(text, position)
                # No complete comment remains after the last scan.
                searching = comment is not None
            if comment is not None and comment[0] < runs[index].start():
                position = comment[1]
                while index < len(runs) and runs[index].start() < position:
                    index += 1
                continue
        closing = pairs.get(index)
        if closing is None:
            position = runs[index].end()
            index += 1
            continue
        parts.extend((text[start:runs[index].start()], "\0"))
        position = runs[closing].end()
        start = runs[closing].end()
        index = closing + 1
    parts.append(text[start:])
    return "".join(parts)


class TooManyIssues(ValueError):
    """A pull request names more than MAX_ISSUES distinct issues."""

    def __init__(self, issues):
        super().__init__(f"more than {MAX_ISSUES} closing issues; reconciling only the first {MAX_ISSUES}")
        self.issues = issues


def closing_issues(body):
    issues = []
    seen = set()
    for match in KEYWORD.finditer(visible_body(body)):
        digits = match[2].lstrip("0")
        if len(digits) > 19:
            raise ValueError("closing issue number exceeds 64 bits")
        number = positive_number(int(digits or "0"))
        if number in seen:
            continue
        if len(issues) == MAX_ISSUES:
            raise TooManyIssues(issues)
        seen.add(number)
        issues.append(number)
    return issues


class ApiError(RuntimeError):
    """A failed or incomplete GitHub REST request."""


class NoRedirect(HTTPRedirectHandler):
    def redirect_request(self, request, response, code, message, headers, new_url):
        raise HTTPError(request.full_url, code, "API redirect refused", headers, response)


class GitHubApi:
    def __init__(self, repository, token):
        if not token:
            raise ValueError("missing GITHUB_TOKEN")
        self.root = f"https://api.github.com/repos/{repository}"
        self.token = token
        self.opener = build_opener(NoRedirect())
        # The entire batch, including streamed response reads, has four minutes.
        self.deadline = time.monotonic() + 240

    def remaining(self):
        remaining = self.deadline - time.monotonic()
        if remaining <= 0:
            raise TimeoutError("issue sync API deadline expired")
        return min(20, remaining)

    def request(self, method, path, data=None):
        request = Request(self.root + path, method=method,
                          data=None if data is None else json.dumps(data).encode("utf-8"),
                          headers={"Authorization": f"Bearer {self.token}",
                                   "Accept": "application/vnd.github+json",
                                   "Content-Type": "application/json",
                                   "X-GitHub-Api-Version": "2022-11-28"})
        try:
            with self.opener.open(request, timeout=self.remaining()) as response:
                payload = bytearray()
                while len(payload) <= MAX_RESPONSE_BYTES:
                    chunk = response.read1(min(65536, MAX_RESPONSE_BYTES + 1 - len(payload)))
                    self.remaining()
                    if not chunk:
                        break
                    payload.extend(chunk)
            if len(payload) > MAX_RESPONSE_BYTES:
                raise ValueError(f"API response exceeds {MAX_RESPONSE_BYTES // (1024 * 1024)} MiB")
            result = json.loads(payload)
            expected = (list if method == "GET" and re.fullmatch(
                r"/(?:pulls|issues|milestones|issues/[0-9]+/(?:comments|events))(?:\?[^#]*)?", path)
                        else dict)
            if not isinstance(result, expected):
                raise ValueError(f"expected an API {expected.__name__}")
            return result
        except (OSError, URLError, HTTPException, ValueError) as error:
            if isinstance(error, HTTPError):
                error.close()
            raise ApiError(f"{method} {path} failed: {error}") from error


class RequestBudget:
    def __init__(self, api):
        self.api = api
        self.remaining = MAX_REQUESTS

    def request(self, method, path, data=None):
        if self.remaining == 0:
            raise ApiError("issue sync request budget exhausted")
        self.remaining -= 1
        return self.api.request(method, path, data)


def landed_contexts(repository, api, now):
    contexts = []
    seen = set()
    cutoff = now - timedelta(hours=WINDOW_HOURS)
    previous_updated = None
    for page in range(1, MAX_PULL_PAGES + 1):
        pulls = api.request("GET", "/pulls?state=closed&base=devel&sort=updated&direction=desc"
                            f"&per_page={PULLS_PER_PAGE}&page={page}")
        if not isinstance(pulls, list) or len(pulls) > PULLS_PER_PAGE:
            raise ValueError("invalid pull-request list response")
        for pull in pulls:
            context = pull_context(pull, repository, cutoff, now)
            updated = api_timestamp(pull["updated_at"])
            if previous_updated is not None and updated > previous_updated:
                raise ValueError("pull requests are not sorted by updated time")
            previous_updated = updated
            # A merge cannot follow its update. Older updates therefore prove
            # the remaining sorted pages are outside the reconciliation window.
            if updated < cutoff:
                return contexts
            if context is None or context.number in seen:
                continue
            if len(contexts) == MAX_PULLS:
                raise ValueError(f"more than {MAX_PULLS} merged pull requests in the reconciliation window")
            seen.add(context.number)
            contexts.append(context)
        if len(pulls) < PULLS_PER_PAGE:
            return contexts
    raise ApiError("pull-request pagination cap exhausted before completing the reconciliation window")


def open_issue_numbers(api, log):
    """Collect open numbers from at most 40 pages of all states in creation order.

    Closing or reopening entries cannot shift this traversal's page boundaries.
    Return None if the list is incomplete so callers read each named issue.
    """
    numbers = set()
    try:
        for page in range(1, MAX_ISSUE_PAGES + 1):
            issues = api.request("GET", "/issues?state=all&sort=created&direction=asc"
                                 f"&per_page={PULLS_PER_PAGE}&page={page}")
            if not isinstance(issues, list) or len(issues) > PULLS_PER_PAGE:
                raise ValueError("invalid open issue list response")
            for item in issues:
                if not isinstance(item, dict) or type(item.get("number")) is not int:
                    raise ValueError("open issue list entry has a missing or invalid number")
                if item.get("state") not in ("open", "closed"):
                    raise ValueError("open issue list entry has a missing or invalid state")
                if item["state"] == "open":
                    numbers.add(item["number"])
            if len(issues) < PULLS_PER_PAGE:
                return numbers
        raise ApiError("open issue pagination cap exhausted")
    except (ApiError, ValueError) as error:
        log(f"WARNING open issue list unavailable; reading each named issue: {error}")
        return None


def sync_issues(event, api, *, dry_run=False, log=print, now=None):
    repository = event_context(event, log)
    if repository is None:
        return 0
    api = RequestBudget(api)
    try:
        contexts = landed_contexts(repository, api, datetime.now(timezone.utc) if now is None else now)
    except (ApiError, ValueError) as error:
        log(f"ERROR discovering landed pull requests: {error}")
        return 1
    # Validate every body before the first write, including numeric bounds. One
    # malformed or oversized reference list fails the run but not the other pulls.
    failed = False
    batches = []
    for context in contexts:
        try:
            batches.append((context, closing_issues(context.body)))
        except TooManyIssues as error:
            log(f"ERROR pull request #{context.number}: {error}")
            batches.append((context, error.issues))
            failed = True
        except ValueError as error:
            log(f"ERROR pull request #{context.number}: {error}")
            failed = True
    if not contexts:
        log("No merged devel pull requests in the reconciliation window.")
    # Closed issues need no request: only open issues can still need work.
    open_numbers = (open_issue_numbers(api, log)
                    if not dry_run and any(issues for _, issues in batches) else None)
    for context, issues in batches:
        if sync_pull_issues(context, issues, api, dry_run=dry_run, log=log,
                            open_numbers=open_numbers):
            failed = True
    return int(failed)


def read_issue(api, path, number):
    issue = api.request("GET", path)
    if (not isinstance(issue, dict) or type(issue.get("number")) is not int
            or issue["number"] != number):
        raise ValueError("issue response has missing or mismatched number")
    return issue


def comment_pages(api, path, kind):
    for page in range(1, MAX_COMMENT_PAGES + 1):
        items = api.request("GET", path + f"/{kind}?per_page={COMMENTS_PER_PAGE}&page={page}")
        if not isinstance(items, list) or len(items) > COMMENTS_PER_PAGE:
            raise ValueError(f"invalid issue {kind} response")
        yield items
        if len(items) < COMMENTS_PER_PAGE:
            return
    raise ApiError(f"issue {kind} pagination cap exhausted before completing the scan")


def find_landing_comment(path, expected, api):
    """Return the creation time of the bot's own landing comment, or None."""
    created = None
    for comments in comment_pages(api, path, "comments"):
        for comment in comments:
            if (not isinstance(comment, dict) or not isinstance(comment.get("body"), str)
                    or len(comment["body"]) > MAX_BODY_CHARS):
                raise ValueError("missing, invalid or oversized issue comment body")
            user = comment.get("user")
            # The marker is predictable, so only the exact bot comment counts.
            if (created is None and comment["body"].strip() == expected
                    and isinstance(user, dict) and user.get("login") == LANDING_AUTHOR):
                created = api_timestamp(comment.get("created_at"))
        if created is not None:
            return created
    return None


def event_reopened_since(event, since):
    if not isinstance(event, dict):
        raise ValueError("invalid issue event")
    return event.get("event") == "reopened" and api_timestamp(event.get("created_at")) >= since


def reopen_scan(path, since, api, track=False):
    """Return (reopened, newest event ID, tracked history) for an issue's events.

    An issue reopened at or after the merge cutoff stops the scan at once; its ID
    is then None. The newest ID is tracked only on request, as the baseline of a
    pending write, and is 0 for an issue without events.

    GitHub timestamps have second precision, so a same-second tie with the merge
    leaves the issue open on retries until a maintainer closes it.
    """
    latest = 0
    history = []
    for events in comment_pages(api, path, "events"):
        for event in events:
            if event_reopened_since(event, since):
                return True, None, history
            if track:
                if not isinstance(event, dict):
                    raise ValueError("invalid issue event")
                latest = max(latest, event_id(event))
                history.append(event)
    return False, latest, history


def event_id(event):
    """Return an event's unique, increasing GitHub event ID."""
    return positive_number(event.get("id"))


def latest_event_id(path, api):
    """Return the newest event ID (0 without events) and the scanned history."""
    latest = 0
    history = []
    for events in comment_pages(api, path, "events"):
        for event in events:
            if not isinstance(event, dict):
                raise ValueError("invalid issue event")
            latest = max(latest, event_id(event))
            history.append(event)
    return latest, history


def title_digest(title):
    return hashlib.sha256(title.encode("utf-8")).hexdigest()[:16]


def restoration_comment(pull, after, title):
    """Explain a restoration and record its provenance for later reconciliations.

    The marker names the newest event the sync had seen and the title of the
    milestone event the restoration will produce. It is written before the PATCH
    so that it survives a failure between the write and the close, which makes it
    an intent: it only explains the first milestone event after the one it names
    (see restoration_event), and any other event first makes it inert.
    """
    return (f"Restored the milestone that the devel issue sync in #{pull} overwrote.\n\n"
            f"<!-- devel-issue-sync:restore pr={pull} after={after} title={title_digest(title)} -->")


def inheritance_comment(pull, after, title):
    """Record that the sync is about to inherit title over an issue without a milestone.

    A restoration marker for the same title can precede the inheritance and,
    without a baseline on a retry, make the sync's own write look like the
    restoration it promised. This marker names the newest event the sync had seen
    before the write, so replay can tell the two apart. It is written, before the
    PATCH, only when an earlier restoration marker names the same title.
    """
    return (f"Inheriting the pull request milestone for the devel issue sync in #{pull}.\n\n"
            f"<!-- devel-issue-sync:inherit pr={pull} after={after} title={title_digest(title)} -->")


class Markers(NamedTuple):
    """(after, title digest) pairs from the bot's restoration and inheritance comments."""
    restorations: list
    inheritances: list


def issue_markers(path, api):
    """Read the bot's restoration and inheritance markers in one comment scan."""
    markers = Markers([], [])
    for comments in comment_pages(api, path, "comments"):
        for comment in comments:
            if (not isinstance(comment, dict) or not isinstance(comment.get("body"), str)
                    or len(comment["body"]) > MAX_BODY_CHARS):
                raise ValueError("missing, invalid or oversized issue comment body")
            user = comment.get("user")
            if isinstance(user, dict) and user.get("login") == LANDING_AUTHOR:
                markers.restorations.extend((int(match[1]), match[2])
                                            for match in RESTORE_MARKER.finditer(comment["body"]))
                markers.inheritances.extend((int(match[1]), match[2])
                                            for match in INHERIT_MARKER.finditer(comment["body"]))
    return markers


def event_by_sync(event):
    actor = event.get("actor")
    return isinstance(actor, dict) and actor.get("login") == LANDING_AUTHOR


def sync_milestoned(event, title):
    return (event.get("event") == "milestoned" and event_by_sync(event)
            and event["milestone"]["title"] == title)


def sync_write(event, title, baseline):
    """Return whether an event is a sync assignment of title newer than the baseline."""
    return sync_milestoned(event, title) and (baseline is None or event_id(event) > baseline)


def milestone_change(event):
    """Return (kind, {"title", optional "number"}) of a milestone event, or None."""
    if not isinstance(event, dict) or not isinstance(event.get("event"), str):
        raise ValueError("invalid issue event")
    kind = event["event"]
    if kind not in ("milestoned", "demilestoned"):
        return None
    milestone = event.get("milestone")
    if not isinstance(milestone, dict) or not isinstance(milestone.get("title"), str):
        raise ValueError("invalid issue milestone event")
    changed = {"title": milestone["title"]}
    if "number" in milestone:
        changed["number"] = positive_number(milestone["number"])
    return kind, changed


def inheritance_claims(events, restorations, inheritances):
    """Return the IDs of the sync assignments that inheritance markers name.

    An inheritance marker claims the first sync assignment of its title after the
    event it names, unless a restoration marker of that title written since then
    covers it: a restoration is always preceded by its own, newer marker. A claimed
    assignment is the sync's own inheritance, never a restoration an older marker
    promised, even when no baseline survives to say so.
    """
    claimed = set()
    for after, digest in inheritances:
        for event in events:
            change = milestone_change(event)
            if (change is None or change[0] != "milestoned" or not event_by_sync(event)
                    or title_digest(change[1]["title"]) != digest or event_id(event) <= after):
                continue
            position = event_id(event)
            if not any(marked == digest and after < marker < position
                       for marker, marked in restorations):
                claimed.add(position)
            break
    return claimed


def restoration_event(event, kind, changed, pending, baseline, inherited=False):
    """Return whether this milestone event is the restoration a marker covers.

    A marker covers the first milestone event after the one it names, and only
    when the sync made it. The removal half of a replacement (a sync
    demilestoned event for another title) does not end the claim. Any other
    milestone event retires every marker it follows, so a marker whose restore
    was refused or never happened cannot explain a later, unrelated assignment.
    The sync's own current write, newer than the baseline, is never a restoration,
    and neither is an assignment an inheritance marker claims (inherited).
    Matched or retired markers are removed from pending.
    """
    if not pending:
        return False
    position = event_id(event)
    covering = [marker for marker in pending if marker[0] < position]
    if not covering:
        return False
    ours = event_by_sync(event) and not inherited and (baseline is None or position <= baseline)
    digest = title_digest(changed["title"])
    if ours and any(marked == digest for _, marked in covering):
        pending[:] = [marker for marker in pending if marker not in covering]
        return True
    if not (ours and kind == "demilestoned"):
        pending[:] = [marker for marker in pending if marker not in covering]
    return False


def replaced_milestone(events, title, baseline=None, restorations=(), inheritances=()):
    """Replay ordered events and return the milestone our last surviving write replaced.

    The result holds the replaced milestone's title and, when the event names it,
    its number. With a baseline, only assignments newer than it count as the
    current write. A restoration (see restoration_comment) is never a write, but
    an assignment an inheritance marker claims is, whatever the baseline.
    """
    pending = list(restorations)
    claimed = inheritance_claims(events, pending, inheritances) if inheritances else ()
    current = None
    removed = None
    replaced = None
    for event in events:
        change = milestone_change(event)
        if change is None:
            continue
        kind, changed = change
        restoring = restoration_event(event, kind, changed, pending, baseline,
                                      bool(claimed) and event_id(event) in claimed)
        replaced = None
        if kind == "milestoned":
            if sync_milestoned(event, title) and not restoring:
                if baseline is None or event_id(event) > baseline:
                    previous = removed if removed is not None else current
                    if previous is not None and previous["title"] != title:
                        replaced = previous
            current = changed
            removed = None
        else:
            removed = (current if not restoring and current is not None
                       and current["title"] == changed["title"] and event_by_sync(event)
                       else None)
            current = None
    return replaced


class PendingRepair(NamedTuple):
    choice: tuple
    restored: tuple


class RepairReplay(NamedTuple):
    pending: PendingRepair | None
    recorded_removal: bool
    maintainer_changed: bool = False


def restoration_possible(events, title):
    """Avoid a marker scan for histories containing only clean inheritance."""
    possible = False
    for event in events:
        change = milestone_change(event)
        if change is not None and event_by_sync(event) and change[1]["title"] != title:
            possible = True
    return possible


def overwrote_assignment(human, change, active):
    """Return whether this sync removal undid the maintainer assignment just before it.

    The removal names the title the maintainer assigned, and that assignment is
    newer than an active marker's event: the marker was written before the write
    whose PATCH the assignment raced, but its digest names the held milestone the
    write meant to remove, so it cannot match this event itself.
    """
    kind, changed = change
    return (kind == "demilestoned" and human is not None and human[1][0] == "milestoned"
            and human[1][1]["title"] == changed["title"]
            and any(after < human[0] for after in active.values()))


def replay_repairs(events, markers, baseline=None, inheritances=()):
    """Find a recorded restoration's unfinished repair and its final removal.

    Unlike inheritance replay, maintainer changes keep intents alive: they may
    be precisely what a restoration overwrote. Only a sync assignment consumes
    all earlier intents; a sync removal consumes matching intents alone.
    The sync's own current write, newer than the baseline, is never a restoration.
    Without a baseline, an abandoned intent can still explain a later inheritance.
    An assignment an inheritance marker claims is the sync's own write, whatever
    the baseline (see inheritance_claims).
    Events are bounded by the event page cap; each marker is activated once.
    """
    claimed = inheritance_claims(events, markers, inheritances) if inheritances else ()
    ordered = iter(sorted(markers))
    following = next(ordered, None)
    active = {}
    human = None
    pending = None
    recorded_removal = False
    restored = False
    maintainer_changed = False
    for event in events:
        change = milestone_change(event)
        if change is None:
            continue
        position = event_id(event)
        while following is not None and following[0] < position:
            after, digest = following
            # All matching intents cover this event. Keep the oldest baseline
            # so a newer duplicate cannot hide a choice the earlier one lost.
            active.setdefault(digest, after)
            following = next(ordered, None)
        kind, changed = change
        recorded_removal = False
        if not event_by_sync(event):
            human = (position, change)
            pending = None
            maintainer_changed = restored
            continue
        after = (active.pop(title_digest(changed["title"]), None)
                 if (baseline is None or position <= baseline) and position not in claimed else None)
        if after is not None:
            pending = (PendingRepair(human[1], change)
                       if human is not None and human[0] > after else None)
            recorded_removal = kind == "demilestoned"
            restored = True
            maintainer_changed = False
        elif kind == "milestoned":
            pending = None
            restored = False
            maintainer_changed = False
        elif overwrote_assignment(human, change, active):
            # A clearing write removes whatever the issue holds when it lands. A
            # maintainer assignment that raced it is removed instead of the held
            # milestone, so the event names the maintainer's title and no marker
            # digest matches it. The marker and the preceding assignment explain it.
            pending = PendingRepair(human[1], change)
            restored = True
            maintainer_changed = True
        if kind == "milestoned":
            active.clear()
    return RepairReplay(pending, recorded_removal, maintainer_changed)


class EventScan(NamedTuple):
    reopened: bool
    replaced: dict | None
    write_seen: bool
    latest: int
    markers: list
    pending: PendingRepair | None


def final_event_scan(path, since, api, milestone_title, baseline=None, markers=None):
    # At most MAX_COMMENT_PAGES * COMMENTS_PER_PAGE events are retained/replayed.
    history = []
    reopened = False
    for events in comment_pages(api, path, "events"):
        for event in events:
            if event_reopened_since(event, since):
                reopened = True
                if milestone_title is None:
                    # Without a milestone nothing needs verifying, so a busy
                    # issue cannot fail the run by paginating past the reopen.
                    return EventScan(True, None, False, 0, [], None)
            history.append(event)
    replaced = (replaced_milestone(history, milestone_title, baseline)
                if milestone_title is not None else None)
    pending = None
    latest = 0
    if replaced is not None or restoration_possible(history, milestone_title):
        # A restoration by an earlier run looks like an inheritance, so consult
        # its recorded provenance before treating the claim as ours.
        if markers is None:
            markers = issue_markers(path, api)
        if milestone_title is not None:
            replaced = replaced_milestone(history, milestone_title, baseline,
                                          markers.restorations, markers.inheritances)
        pending = replay_repairs(history, markers.restorations, baseline, markers.inheritances).pending
        if replaced is not None or pending is not None:
            latest = max(event_id(event) for event in history)
    write_seen = (milestone_title is not None
                  and any(sync_write(event, milestone_title, baseline) for event in history))
    return EventScan(reopened, replaced, write_seen, latest,
                     markers.restorations if markers is not None else [], pending)


def milestone_by_title(api, title):
    """Return the one milestone number with this title; refuse an ambiguous title."""
    matches = []
    for page in range(1, MAX_MILESTONE_PAGES + 1):
        milestones = api.request("GET", f"/milestones?state=all&per_page=100&page={page}")
        if not isinstance(milestones, list) or len(milestones) > 100:
            raise ValueError("invalid milestone list response")
        for milestone in milestones:
            if not isinstance(milestone, dict) or not isinstance(milestone.get("title"), str):
                raise ValueError("invalid milestone list entry")
            number = positive_number(milestone.get("number"))
            if milestone["title"] == title:
                matches.append(number)
        if len(matches) > 1:
            raise ApiError(f'milestone "{title}" is ambiguous; refusing to restore by title')
        if len(milestones) < 100:
            if not matches:
                raise ApiError(f'milestone "{title}" not found')
            return matches[0]
    raise ApiError("milestone pagination cap exhausted before finding the replaced milestone")


class RestoreWindow(NamedTuple):
    reopened: bool
    latest: int
    changes: list


def restore_window_scan(path, since, after, api):
    """Read all events once after a restore PATCH.

    Return whether the issue was reopened, the newest event ID, and the milestone
    changes made by anyone but the sync after the event ID `after`: a maintainer's
    assignment that landed before the PATCH did and that the PATCH then overwrote.
    """
    reopened = False
    latest = 0
    changes = []
    for events in comment_pages(api, path, "events"):
        for event in events:
            reopened = event_reopened_since(event, since) or reopened
            position = event_id(event)
            latest = max(latest, position)
            if position > after and not event_by_sync(event):
                change = milestone_change(event)
                if change is not None:
                    changes.append(change)
    return RestoreWindow(reopened, latest, changes)


def restore_replaced(path, number, context, scan, api, log):
    replaced = scan.replaced
    title = replaced["title"]
    target = replaced["number"] if "number" in replaced else milestone_by_title(api, title)
    return restore_choice(path, number, context, scan, target, title, context.milestone_title,
                          context.milestone, "restored maintainer milestone", api, log)


def recover_repair(path, number, context, scan, api, log):
    kind, changed = scan.pending.choice
    title = changed["title"] if kind == "milestoned" else None
    target = None
    if kind == "milestoned":
        target = changed["number"] if "number" in changed else milestone_by_title(api, title)
    kind, held = scan.pending.restored
    current = None
    if kind == "milestoned":
        current = held["number"] if "number" in held else milestone_by_title(api, held["title"])
    return restore_choice(path, number, context, scan, target, title, held["title"], current,
                          "recovered pending maintainer milestone", api, log)


def restore_choice(path, number, context, scan, target, title, held, current, wording, api, log):
    """Restore a maintainer choice if the issue still carries the sync's value.

    Return None, leaving the issue open, when the milestone changed meanwhile.
    Otherwise return whether the issue was reopened during the restore.

    GitHub has no conditional issue update, so a maintainer can still assign
    between the re-read and the PATCH, and the PATCH response then shows only
    the sync's own value. The events after the scan reveal such an assignment;
    it is put back once, with its own marker. If another one shows after that,
    the maintainer's newest value replaces the sync's own and the run fails
    loudly, leaving the person's choice in place for the next run.
    """
    after = scan.latest
    for attempt in range(MAX_RESTORE_WRITES):
        # The marker explains the event the PATCH produces: the restored milestone
        # being assigned, or, when clearing, the held milestone being removed.
        produced = title if target is not None else held
        if (attempt > 0 or target != current) and (
                attempt > 0 or (after, title_digest(produced)) not in scan.markers):
            api.request("POST", path + "/comments",
                        {"body": restoration_comment(context.number, after, produced)})
        if attempt == 0:
            # The lookup and comment above leave a window: re-read right before writing.
            fresh = read_issue(api, path, number)
            if (fresh.get("state") != "open" or "milestone" not in fresh
                    or milestone_number(fresh["milestone"]) != current):
                log(f'WARNING #{number}: milestone changed before restoring "{title}"; '
                    "leaving the issue open for the next run")
                return None
            if target == current:
                # A redundant restore produces no event; do not leave a new intent.
                return False
        verified = api.request("PATCH", path, {"milestone": target})
        if (verified.get("number") != number or verified.get("state") != "open"
                or "milestone" not in verified or milestone_number(verified["milestone"]) != target):
            raise ApiError("restored milestone cannot be verified; issue left open for the next run")
        if attempt == 0:
            log(f'WARNING #{number}: {wording} "{title}" overwritten by the sync')
        window = restore_window_scan(path, context.merged, after, api)
        if not window.changes:
            return window.reopened
        # The last assignment wins: it is the maintainer's value, now overwritten.
        kind, changed = window.changes[-1]
        held = produced
        if kind == "milestoned":
            wanted_title = changed["title"]
            wanted = changed["number"] if "number" in changed else milestone_by_title(api, wanted_title)
        else:
            wanted_title = None
            wanted = None
        after = window.latest
        if attempt + 1 == MAX_RESTORE_WRITES:
            # No write is left to scan, but the sync's own value must not stand
            # over the maintainer's choice: put that choice back, then fail.
            put_back_last(path, number, context, wanted_title, wanted, target, produced, after, api, log)
            raise ApiError("maintainer changed the milestone again while it was restored; "
                           "issue left open for the next run")
        title = wanted_title
        target = wanted
        if kind == "milestoned":
            log(f'WARNING #{number}: a maintainer assigned "{title}" while the milestone was '
                "restored; putting that assignment back")
        else:
            log(f"WARNING #{number}: a maintainer removed the milestone while it was restored; "
                "removing it again")
    raise AssertionError("unreachable")


def put_back_last(path, number, context, title, target, current, held, after, api, log):
    """Put the maintainer's last observed milestone back over the sync's own value.

    `current` is the milestone number the sync's final restore PATCH left in place
    and `held` the title of the milestone it names. The write is skipped, leaving
    the maintainer's newest choice alone, unless a re-read still shows `current`:
    GitHub has no conditional update, so this narrows the window but cannot close it.
    Like every restore write, it follows a marker naming the event it produces.
    """
    if target == current:
        return
    produced = title if target is not None else held
    api.request("POST", path + "/comments",
                {"body": restoration_comment(context.number, after, produced)})
    fresh = read_issue(api, path, number)
    if (fresh.get("state") != "open" or "milestone" not in fresh
            or milestone_number(fresh["milestone"]) != current):
        log(f"WARNING #{number}: milestone changed again before it was put back; leaving it as it is")
        return
    verified = api.request("PATCH", path, {"milestone": target})
    if (verified.get("number") != number or verified.get("state") != "open"
            or "milestone" not in verified or milestone_number(verified["milestone"]) != target):
        raise ApiError("maintainer milestone cannot be verified after putting it back; "
                       "issue left open for the next run")
    log(f"WARNING #{number}: put back the maintainer's last milestone over the sync's value")


def sync_pull_issues(context, issues, api, *, dry_run=False, log=print, open_numbers=None):
    marker = f"<!-- devel-issue-sync:pr={context.number} -->"
    comment = f"Landed on devel in #{context.number} ({context.sha[:10]}).\n\n{marker}"
    reopen_cutoff = context.merged
    failed = False
    for number in issues:
        path = f"/issues/{number}"
        if dry_run:
            inheritance = (f"; inherit milestone {context.milestone} if missing"
                           if context.milestone is not None else "")
            log(f"DRY RUN {context.repository}#{number}: inspect; skip closed issues and pull requests; "
                f"otherwise close{inheritance}; comment: {comment}")
            continue
        if open_numbers is not None and number not in open_numbers:
            log(f"Skipping #{number}: not open.")
            continue
        try:
            issue = read_issue(api, path, number)
            if "pull_request" in issue:
                log(f"Skipping #{number}: pull request.")
                continue
            state = issue.get("state")
            if state == "closed":
                log(f"Skipping #{number}: already closed.")
                continue
            if state != "open" or "milestone" not in issue:
                raise ValueError("issue response has missing or invalid state or milestone")
            existing_milestone = milestone_number(issue["milestone"])
            # Publish the explanation before inheriting a milestone or closing.
            # A failed PATCH can leave the comment on an open issue. The stable
            # marker makes the next reconciliation retry the remaining updates,
            # unless a maintainer reopened the issue at or after the merge.
            earlier = None
            history = []
            markers = None
            if find_landing_comment(path, comment, api) is None:
                reopened, earlier, history = reopen_scan(
                    path, reopen_cutoff, api, context.milestone is not None)
                if reopened:
                    log(f"Skipping #{number}: reopened after merge.")
                    continue
                response = api.request("POST", path + "/comments", {"body": comment})
                api_timestamp(response.get("created_at"))
            inherited = False
            baseline = None
            if existing_milestone is None and context.milestone is not None:
                # Keep the milestone check adjacent to its write so an assignment
                # during the final event scan cannot be overwritten by the close.
                fresh = read_issue(api, path, number)
                if fresh.get("state") != "open" or "milestone" not in fresh:
                    log(f"Skipping #{number}: changed while landing.")
                    continue
                if milestone_number(fresh["milestone"]) is None:
                    # Event IDs increase, so only events newer than this baseline
                    # can belong to the write below. The scan before the landing
                    # comment already supplies it; otherwise read the events now.
                    latest = earlier
                    if latest is None:
                        latest, history = latest_event_id(path, api)
                    removal = False
                    maintainer_changed = False
                    if restoration_possible(history, context.milestone_title):
                        markers = issue_markers(path, api)
                        # No current write exists yet; replay only historical repairs.
                        replay = replay_repairs(history, markers.restorations,
                                                inheritances=markers.inheritances)
                        removal = replay.recorded_removal
                        maintainer_changed = replay.maintainer_changed
                    if removal:
                        log(f"WARNING #{number}: recorded maintainer milestone removal; "
                            "skipping inheritance")
                    elif maintainer_changed:
                        log(f"WARNING #{number}: maintainer changed the milestone after restoration; "
                            "skipping inheritance")
                    else:
                        baseline = latest
                        if (markers is not None and context.milestone_title is not None
                                and (latest, title_digest(context.milestone_title)) not in markers.inheritances
                                and any(marked == title_digest(context.milestone_title)
                                        for _, marked in markers.restorations)):
                            # An earlier restoration of this title would explain the
                            # write below on a retry that has no baseline. Say so first.
                            api.request("POST", path + "/comments", {
                                "body": inheritance_comment(context.number, latest,
                                                            context.milestone_title)})
                        api.request("PATCH", path, {"milestone": context.milestone})
                        inherited = True
            # A maintainer can assign between the re-read and PATCH; GitHub has
            # no conditional issue update, so verify through the final event scan.
            # Another workflow using the same token has the same actor and cannot
            # be distinguished from this sync. Retries also verify earlier writes.
            scan = final_event_scan(path, reopen_cutoff, api, context.milestone_title, baseline, markers)
            if inherited and not scan.write_seen:
                raise ApiError("milestone write cannot be verified; issue left open for the next run")
            reopened = scan.reopened
            if scan.replaced is not None:
                restored = restore_replaced(path, number, context, scan, api, log)
                if restored is None:
                    continue
                # Restoring took several requests; the scan after it saw any reopen.
                reopened = reopened or restored
            elif scan.pending is not None:
                restored = recover_repair(path, number, context, scan, api, log)
                if restored is None:
                    continue
                reopened = reopened or restored
            if reopened:
                log(f"Skipping #{number}: reopened after merge.")
                continue
            api.request("PATCH", path, {"state": "closed"})
            log(f"Closed #{number}: {comment}")
        except (ApiError, ValueError) as error:
            log(f"ERROR issue #{number}: {error}")
            failed = True
    if not issues:
        log("No closing issue references.")
    return int(failed)


def read_event(path):
    # Open once and inspect that descriptor. Nonblocking open lets POSIX reject
    # pipes without waiting for a writer; O_BINARY preserves Windows bytes.
    descriptor = os.open(path, os.O_RDONLY | getattr(os, "O_NONBLOCK", 0) | getattr(os, "O_BINARY", 0))
    with os.fdopen(descriptor, "rb") as stream:
        metadata = os.fstat(stream.fileno())
        if not stat.S_ISREG(metadata.st_mode):
            raise ValueError("event must be a regular file")
        if metadata.st_size > MAX_EVENT_BYTES:
            raise ValueError("event exceeds 25 MiB")
        payload = stream.read(MAX_EVENT_BYTES + 1)
    if len(payload) > MAX_EVENT_BYTES:
        raise ValueError("event exceeds 25 MiB")
    return json.loads(payload)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dry-run", action="store_true")
    args = parser.parse_args(argv)
    try:
        event = read_event(os.environ["GITHUB_EVENT_PATH"])
        context = event_context(event)
        if context is None:
            return 0
        api = GitHubApi(context, os.environ.get("GITHUB_TOKEN", ""))
        return sync_issues(event, api, dry_run=args.dry_run)
    except (OSError, KeyError, ValueError) as error:
        print(f"ERROR devel issue sync: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
