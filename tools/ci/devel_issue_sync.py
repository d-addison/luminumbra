#!/usr/bin/env python3
"""Close local issues named in the body of a merged devel pull request."""

import argparse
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
# and individual REST responses to 1 MiB. At most 20 issues make 60 requests.
MAX_EVENT_BYTES = 25 * 1024 * 1024
MAX_BODY_CHARS = 65536
MAX_RESPONSE_BYTES = 1024 * 1024
MAX_ISSUES = 20
MAX_NUMBER = (1 << 63) - 1
KEYWORD = re.compile(r"\b(fixes|closes|resolves)\s+#(\d+)", re.IGNORECASE)


class Context(NamedTuple):
    repository: str
    number: int
    body: str
    sha: str
    milestone: int | None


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


def event_context(event):
    try:
        pull = event["pull_request"]
        repository = event["repository"]["full_name"]
        if (event["action"] != "closed" or pull["merged"] is not True
                or pull["base"]["ref"] != "devel"
                or pull["base"]["repo"]["full_name"] != repository):
            raise ValueError("expected a merged pull request targeting this repository's devel")
        if (not isinstance(repository, str)
                or not re.fullmatch(r"[A-Za-z0-9-]+/[A-Za-z0-9_.-]+", repository)
                or repository.split("/")[1] in (".", "..")):
            raise ValueError("invalid event repository")
        number = positive_number(pull["number"])
        body = pull["body"]
        if body is None:
            body = ""
        if not isinstance(body, str) or len(body) > MAX_BODY_CHARS:
            raise ValueError("invalid or oversized pull-request body")
        sha = pull["merge_commit_sha"]
        if not isinstance(sha, str) or not re.fullmatch(r"[0-9a-fA-F]{40}", sha):
            raise ValueError("invalid merge commit SHA")
        return Context(repository, number, body, sha, milestone_number(pull["milestone"]))
    except (KeyError, TypeError) as error:
        raise ValueError("missing or malformed event metadata") from error


def visible_body(body):
    """Mask fenced blocks and exact-length backtick spans without joining words."""
    # Markdown replaces input NULs; reserve NUL exclusively for masked blocks.
    body = body.replace("\0", "\ufffd")
    lines = []
    fence = None
    for line in body.splitlines(keepends=True):
        # Also mask fences nested in quotes, indentation and list items.
        marker = re.match(r"^[ \t>]*(?:(?:[-+*]|[0-9]{1,9}[.)])[ \t]+)*"
                          r"(`{3,}|~{3,})([^\r\n]*)", line)
        if fence is not None:
            if (marker and marker[1][0] == fence[0] and len(marker[1]) >= fence[1]
                    and not marker[2].strip()):
                fence = None
            lines.append("\0\n")
        elif marker and (marker[1][0] == "~" or "`" not in marker[2]):
            fence = (marker[1][0], len(marker[1]))
            lines.append("\0\n")
        else:
            lines.append(line)
    # Fences end paragraphs; inline spans cannot cross them.
    return "\0".join(visible_spans(part) for part in "".join(lines).split("\0"))


def visible_spans(text):
    # A blank line ends a Markdown paragraph, including an unmatched span.
    return "".join(visible_span_paragraph(part)
                   for part in re.split(r"(\r?\n[ \t]*\r?\n)", text))


def visible_span_paragraph(text):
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
    while index < len(runs):
        closing = pairs.get(index)
        if closing is None:
            index += 1
            continue
        parts.extend((text[start:runs[index].start()], "\0"))
        start = runs[closing].end()
        index = closing + 1
    parts.append(text[start:])
    return "".join(parts)


def closing_issues(body, log=print):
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
            log("More than 20 closing issues; stopping after the first 20.")
            break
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
                raise ValueError("API response exceeds 1 MiB")
            result = json.loads(payload)
            if not isinstance(result, dict):
                raise ValueError("expected an API object")
            return result
        except (OSError, URLError, HTTPException, ValueError) as error:
            if isinstance(error, HTTPError):
                error.close()
            raise ApiError(f"{method} {path} failed: {error}") from error


def sync_issues(event, api, *, dry_run=False, log=print):
    context = event_context(event)
    issues = closing_issues(context.body, log)
    comment = f"Landed on devel in #{context.number} ({context.sha[:10]})."
    failed = False
    for number in issues:
        path = f"/issues/{number}"
        if dry_run:
            inheritance = (f"; inherit milestone {context.milestone} if missing"
                           if context.milestone is not None else "")
            log(f"DRY RUN {context.repository}#{number}: inspect; skip closed issues and pull requests; "
                f"otherwise close{inheritance}; comment: {comment}")
            continue
        try:
            issue = api.request("GET", path)
            if (not isinstance(issue, dict) or type(issue.get("number")) is not int
                    or issue["number"] != number):
                raise ValueError("issue response has missing or mismatched number")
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
            update = {"state": "closed"}
            if existing_milestone is None and context.milestone is not None:
                update["milestone"] = context.milestone
            # Publish the explanation before the final state/milestone update.
            # REST cannot make these two writes atomic; a failed PATCH can leave
            # the comment on an open issue, and is reported as a batch failure.
            api.request("POST", path + "/comments", {"body": comment})
            api.request("PATCH", path, update)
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
        api = None if args.dry_run else GitHubApi(context.repository, os.environ.get("GITHUB_TOKEN", ""))
        return sync_issues(event, api, dry_run=args.dry_run)
    except (OSError, KeyError, ValueError) as error:
        print(f"ERROR devel issue sync: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
