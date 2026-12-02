#!/usr/bin/env python3
"""Refuse draft creation unless qualification syntax and required CI pass."""

from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import re
import stat
import subprocess
import sys
from typing import NamedTuple
from urllib.parse import parse_qs, urlsplit


GATE_IDS = (
    "required-ci-strict-promotion",
    "final-revision-native-manual",
    "ucrt64-120-second-guard",
    "server-load-qualification",
    "paired-performance-gates",
    "owner-native-windows-smoke",
)
RECORD_LIMIT = 64 * 1024
RULES_LIMIT = 1024 * 1024
CHECKS_LIMIT = 16 * 1024 * 1024
DEPTH_LIMIT = 32
MAIN_HISTORY_LIMIT = 100_000
GIT_STDERR_LIMIT = 4096
SHA = re.compile(r"[0-9a-fA-F]{40}")
NUMBER = r"(?:0|[1-9][0-9]*)"
CORE_VERSION = rf"{NUMBER}\.{NUMBER}\.{NUMBER}"
RELEASE_VERSION = re.compile(rf"({CORE_VERSION})(?:-(rc\.[1-9][0-9]*|dev))?")
VERDICT_SCHEMA = "luminumbra.verdict.v1"
VERDICT_REQUIRED_CHECK_IDS = {
    "timelapse": frozenset({"twilight_cliff", "clear_moon_night_underexposed",
                            "weather_churn", "frame_health"}),
    "survey": frozenset({"frame_health"}),
}
VERDICT_CHECK_KEYS = frozenset({"id", "measured", "limit", "status", "detail"})
VERDICT_LIMIT = 16 * 1024 * 1024
VERDICT_FILE_LIMIT = 64
VERDICT_SHA = re.compile(r"[0-9a-f]{12,40}")
RESULT_URL = re.compile(
    r"https://github\.com/[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+/"
    r"(?:actions/runs/[1-9][0-9]*(?:/artifacts/[1-9][0-9]*)?"
    r"|issues/[1-9][0-9]*#issuecomment-[1-9][0-9]*)"
)


class GateError(ValueError):
    """A missing, malformed, or unsatisfied publication prerequisite."""


def require(condition: bool, message: str) -> None:
    if not condition:
        raise GateError(message)


def unique_object(pairs: list[tuple[str, object]]) -> dict:
    result = {}
    for key, value in pairs:
        require(key not in result, f"duplicate JSON key: {key}")
        result[key] = value
    return result


def reject_constant(value: str) -> None:
    raise GateError(f"invalid JSON constant: {value}")


def bounded_json_text(data: bytes, limit: int) -> str:
    require(len(data) <= limit, "JSON exceeds size limit")
    depth, quoted, escaped = 0, False, False
    for byte in data:
        if quoted:
            if escaped:
                escaped = False
            elif byte == 92:
                escaped = True
            elif byte == 34:
                quoted = False
        elif byte == 34:
            quoted = True
        elif byte in (91, 123):
            depth += 1
            require(depth <= DEPTH_LIMIT, "JSON exceeds nesting limit")
        elif byte in (93, 125):
            depth -= 1
    try:
        return data.decode("utf-8")
    except UnicodeError as error:
        raise GateError(f"invalid JSON: {error}") from error


def parse_json(data: bytes, limit: int) -> object:
    try:
        return json.loads(bounded_json_text(data, limit), object_pairs_hook=unique_object,
                          parse_constant=reject_constant)
    except (UnicodeError, ValueError, RecursionError) as error:
        raise GateError(f"invalid JSON: {error}") from error


def parse_check_pages(data: bytes, limit: int = CHECKS_LIMIT) -> list:
    """Decode concatenated gh pagination objects, or one array of pages."""
    content = bounded_json_text(data, limit)
    decoder = json.JSONDecoder(object_pairs_hook=unique_object, parse_constant=reject_constant)
    pages = []
    position = 0
    try:
        while position < len(content):
            if content[position] in " \t\r\n":
                position += 1
                continue
            page, position = decoder.raw_decode(content, position)
            pages.append(page)
    except (ValueError, RecursionError) as error:
        raise GateError(f"invalid check-run JSON: {error}") from error
    if len(pages) == 1 and type(pages[0]) is list:
        pages = pages[0]
    require(bool(pages) and all(type(page) is dict for page in pages),
            "check-run input must contain page objects")
    return pages


def read_bytes(path: str, limit: int) -> bytes:
    if path == "-":
        return sys.stdin.buffer.read(limit + 1)
    with open(path, "rb") as stream:
        return stream.read(limit + 1)


def read_json(path: str, limit: int) -> object:
    return parse_json(read_bytes(path, limit), limit)


def repository_endpoint(repository: str, repository_id: str, endpoint: str) -> str:
    require(re.fullmatch(r"[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+", repository) is not None,
            "repository must be OWNER/REPO")
    require(re.fullmatch(r"[1-9][0-9]*", repository_id) is not None,
            "repository ID must be a positive decimal integer")
    # Both identities come from the caller, never from response links. Only the
    # repository name is case-insensitive, not the endpoint suffix.
    return (rf"/(?:repos/(?ai:{re.escape(repository)})|repositories/{repository_id})/"
            rf"{re.escape(endpoint)}")


def pagination_links(value: str, page_number: int, resource: str, path_pattern: str) -> tuple[str | None, str | None, int | None]:
    """Check pagination links and return the endpoint, next URL and final page."""
    links = {}
    endpoint = None
    last = None
    for entry in value.split(",") if value else ():
        match = re.fullmatch(r'\s*<([^<>\s]+)>;\s*rel="(next|prev|first|last)"\s*', entry)
        require(match is not None, f"invalid {resource} pagination link")
        url, relation = match.groups()
        require(relation not in links, f"duplicate {resource} pagination relation")
        parsed = urlsplit(url)
        query = parse_qs(parsed.query, keep_blank_values=True)
        require(parsed.scheme == "https" and parsed.netloc == "api.github.com"
                and re.fullmatch(path_pattern, parsed.path)
                and not parsed.fragment
                and set(query) == ({"page", "per_page", "filter"} if resource == "check runs"
                                   else {"page", "per_page"})
                and (resource != "check runs" or query["filter"] == ["all"])
                and query["per_page"] == ["100"] and len(query["page"]) == 1
                and re.fullmatch(r"[1-9][0-9]*", query["page"][0]) is not None,
                f"invalid {resource} pagination endpoint")
        target = int(query["page"][0])
        if relation == "next":
            require(target == page_number + 1, f"{resource} pagination skipped a page")
        elif relation == "prev":
            require(target == page_number - 1, f"inconsistent previous {resource} page")
        elif relation == "first":
            require(target == 1, f"inconsistent first {resource} page")
        else:
            require(target >= page_number, f"inconsistent last {resource} page")
            last = target
        # Both URL forms bind to the same trusted repository and exact suffix.
        endpoint = path_pattern
        links[relation] = url
    require(page_number == 1 or "prev" in links, f"missing previous {resource} page link")
    require(last is None or (last > page_number) == ("next" in links),
            f"inconsistent last {resource} page link")
    return endpoint, links.get("next"), last


HEADER_SEPARATOR = re.compile(r"\r?\n\r?\n")


def parse_http_pages(data: bytes, limit: int, resource: str, path_pattern: str,
                     *, object_pages: bool = False) -> list:
    """Decode gh api --include --paginate bodies with a complete, bound link chain."""
    require(len(data) <= limit, "JSON exceeds size limit")
    try:
        content = data.decode("utf-8")
    except UnicodeError as error:
        raise GateError(f"invalid {resource} response: {error}") from error
    position, page_number = 0, 0
    expected_next, endpoint = None, None
    last_page = None
    items = []
    while position < len(content):
        while position < len(content) and content[position].isspace():
            position += 1
        if position == len(content):
            break
        require(page_number == 0 or expected_next is not None, f"unexpected extra {resource} page")
        separator = HEADER_SEPARATOR.search(content, position)
        require(separator is not None, f"missing {resource} response headers")
        header_end = separator.start()
        headers = content[position:header_end].splitlines()
        require(bool(headers) and re.fullmatch(r"HTTP/[0-9.]+ 200(?: .*)?", headers[0]),
                f"{resource} response must have HTTP status 200")
        link_headers = []
        for header in headers[1:]:
            name, colon, value = header.partition(":")
            require(bool(colon) and bool(name.strip()), f"invalid {resource} response header")
            if name.lower() == "link":
                link_headers.append(value.strip())
        require(len(link_headers) <= 1, f"duplicate {resource} Link header")
        page_number += 1
        page_endpoint, expected_next, last = pagination_links(
            link_headers[0] if link_headers else "", page_number, resource, path_pattern)
        require(endpoint is None or page_endpoint is None or endpoint == page_endpoint,
                f"{resource} pagination endpoint changed")
        endpoint = page_endpoint or endpoint
        require(last_page is None or last is None or last_page == last,
                f"{resource} page count changed during pagination")
        last_page = last if last is not None else last_page
        position = separator.end()
        while position < len(content) and content[position].isspace():
            position += 1
        opening = "{" if object_pages else "["
        require(position < len(content) and content[position] == opening,
                f"{resource} page must be {'an object' if object_pages else 'an array'}")
        start, depth, quoted, escaped = position, 0, False, False
        # Find one complete body, bounding nesting before JSON decoding.
        while position < len(content):
            char = content[position]
            position += 1
            if quoted:
                if escaped:
                    escaped = False
                elif char == "\\":
                    escaped = True
                elif char == '"':
                    quoted = False
            elif char == '"':
                quoted = True
            elif char in "[{":
                depth += 1
                require(depth <= DEPTH_LIMIT, "JSON exceeds nesting limit")
            elif char in "]}":
                depth -= 1
                if depth == 0:
                    break
        require(depth == 0 and not quoted, f"incomplete {resource} JSON body")
        body = content[start:position].encode("utf-8")
        if object_pages:
            items.extend(parse_check_pages(body, limit))
        else:
            page = parse_json(body, limit)
            require(type(page) is list and len(page) <= 100, f"invalid {resource} page size")
            require(expected_next is None or len(page) == 100, f"inconsistent {resource} pagination")
            items.extend(page)
    require(page_number > 0 and expected_next is None
            and (last_page is None or last_page == page_number), f"incomplete {resource} pagination")
    return items


def rules_links(value: str, page_number: int, repository: str,
                repository_id: str) -> tuple[str | None, str | None, int | None]:
    return pagination_links(value, page_number, "rules",
                            repository_endpoint(repository, repository_id, "rules/branches/main"))


def parse_rules_pages(data: bytes, repository: str, repository_id: str) -> list:
    rules = parse_http_pages(data, RULES_LIMIT, "rules",
                             repository_endpoint(repository, repository_id, "rules/branches/main"))
    seen = set()
    for rule in rules:
        require(type(rule) is dict and type(rule.get("ruleset_id")) is int
                and rule["ruleset_id"] > 0 and type(rule.get("type")) is str,
                "invalid rules pagination identity")
        identity = (rule["ruleset_id"], rule["type"])
        require(identity not in seen, "duplicate rule during pagination")
        seen.add(identity)
    return rules


def parse_status_pages(data: bytes, commit: str, repository: str, repository_id: str) -> list:
    require(SHA.fullmatch(commit) is not None, "tag commit must be a full 40-hex SHA")
    endpoint = repository_endpoint(repository, repository_id, f"commits/{commit}/statuses")
    return parse_http_pages(data, CHECKS_LIMIT, "statuses", endpoint)


def parse_check_response_pages(data: bytes, commit: str, repository: str, repository_id: str) -> list:
    require(SHA.fullmatch(commit) is not None, "tag commit must be a full 40-hex SHA")
    endpoint = repository_endpoint(repository, repository_id, f"commits/{commit}/check-runs")
    return parse_http_pages(data, CHECKS_LIMIT, "check runs", endpoint, object_pages=True)


class ReleaseVersion(NamedTuple):
    """A release version split into its numeric core and pre-release part."""

    text: str
    core: str
    prerelease: str

    @property
    def is_prerelease(self) -> bool:
        return bool(self.prerelease)


def parse_release_version(value: object, form: str = "tag") -> ReleaseVersion:
    """Accept X.Y.Z and X.Y.Z-rc.N; the VERSION file form also accepts X.Y.Z-dev."""
    require(form in ("tag", "file"), "version form must be tag or file")
    require(type(value) is str, "release version must be a string")
    match = RELEASE_VERSION.fullmatch(value)
    require(match is not None,
            f"release version must be X.Y.Z or X.Y.Z-rc.N (X.Y.Z-dev in the VERSION file): {value!r}")
    version = ReleaseVersion(value, match.group(1), match.group(2) or "")
    require(form == "file" or version.prerelease != "dev",
            f"X.Y.Z-dev is a development version and cannot be released: {value!r}")
    return version


def binary_package_names(version: str) -> dict[str, str]:
    """Package file names from CPACK_PACKAGE_FILE_NAME, which uses the numeric core."""
    core = parse_release_version(version).core
    return {"linux": f"luminumbra-{core}-Linux-x86_64.tar.gz",
            "windows": f"luminumbra-{core}-Windows-AMD64.zip"}


def validate_verdict(data: bytes, name: str, version: str, commits: tuple[str, ...]) -> None:
    """Require one native luminumbra.verdict.v1 report that passed for this release."""
    report = parse_json(data, VERDICT_LIMIT)
    require(type(report) is dict, f"native verdict {name} must be a JSON object")
    require(report.get("schema") == VERDICT_SCHEMA,
            f"native verdict {name} must have schema {VERDICT_SCHEMA}")
    require(report.get("verdict") == "pass",
            f"native verdict {name} is {report.get('verdict')!r}, not 'pass'")
    require(report.get("engine_version") == version,
            f"native verdict {name} was produced by engine {report.get('engine_version')!r}, "
            f"not {version}")
    sha = report.get("git_sha")
    require(type(sha) is str and VERDICT_SHA.fullmatch(sha) is not None
            and any(commit.lower().startswith(sha) for commit in commits),
            f"native verdict {name} git_sha does not match the release commit")
    frames = report.get("frames")
    require(type(frames) is int and frames > 0, f"native verdict {name} has no frames")
    mode = report.get("mode")
    require(type(mode) is str and mode in VERDICT_REQUIRED_CHECK_IDS,
            f"native verdict {name} has an unknown mode")
    revision = report.get("rules_revision")
    require(type(revision) is int and revision >= 0,
            f"native verdict {name} rules_revision must be a non-negative integer")
    records = report.get("frame_records")
    require(type(records) is list and len(records) == frames,
            f"native verdict {name} frame_records length must equal frames")
    # Check structure and identity here; authenticity comes from the reviewed
    # commit of the verdict directory.
    checks = report.get("checks")
    require(type(checks) is list, f"native verdict {name} checks must be an array")
    ids = set()
    for check in checks:
        require(type(check) is dict and set(check) == VERDICT_CHECK_KEYS,
                f"native verdict {name} check must contain exactly id, measured, limit, status, detail")
        check_id = check["id"]
        require(type(check_id) is str and bool(check_id),
                f"native verdict {name} check id must be a non-empty string")
        require(check_id not in ids, f"native verdict {name} has duplicate check id {check_id}")
        ids.add(check_id)
        require(check["status"] == "pass", f"native verdict {name} has a check that is not 'pass'")
    missing = VERDICT_REQUIRED_CHECK_IDS[mode] - ids
    require(not missing, f"native verdict {name} is missing required checks: {', '.join(sorted(missing))}")


def validate_native_verdicts(directory: object, version: str, commits: tuple[str, ...]) -> list[str]:
    """Fail closed unless the directory holds at least one .json file and all of them pass."""
    require(directory is not None, "native verdict directory is required (--verdicts)")
    root = Path(directory)
    try:
        listing = sorted(entry for entry in os.listdir(root) if entry.endswith(".json"))
    except OSError as error:
        raise GateError(f"native verdict directory is unreadable: {root}: {error.strerror or error}") from error
    require(bool(listing), f"native verdict directory {root} contains no .json verdict files")
    require(len(listing) <= VERDICT_FILE_LIMIT, "native verdict directory has too many files")
    for name in listing:
        path = root / name
        try:
            require(stat.S_ISREG(os.lstat(path).st_mode),
                    f"native verdict {name} must be a regular file")
            with open(path, "rb") as stream:
                data = stream.read(VERDICT_LIMIT + 1)
        except OSError as error:
            raise GateError(f"native verdict {name} is unreadable: {error.strerror or error}") from error
        validate_verdict(data, name, version, commits)
    return listing


def validate_evidence(evidence: str, qualified: str, gate_id: str) -> None:
    fields = evidence.strip().split()
    require(len(fields) == 2 and fields[0].lower() == qualified.lower(),
            f"evidence must name qualified_commit and a concrete record: {gate_id}")
    location = fields[1]
    require(RESULT_URL.fullmatch(location) is not None,
            f"evidence record location must be a supported HTTPS URL: {gate_id}")


def validate_record(record: object, version: str) -> str:
    parse_release_version(version)
    require(type(record) is dict and set(record) == {
        "schema_version", "version", "qualified_commit", "gates",
    }, "record must contain exactly schema_version, version, qualified_commit, gates")
    require(type(record["schema_version"]) is int and record["schema_version"] == 1,
            "unsupported schema_version")
    require(type(record["version"]) is str and record["version"] == version,
            "record version does not match release version")
    qualified = record["qualified_commit"]
    require(type(qualified) is str and SHA.fullmatch(qualified) is not None,
            "qualified_commit must be a full 40-hex SHA")
    gates = record["gates"]
    require(type(gates) is list and len(gates) == len(GATE_IDS),
            "record must contain every pre-publication gate")
    for expected, gate in zip(GATE_IDS, gates):
        require(type(gate) is dict and set(gate) == {"id", "status", "evidence"},
                f"invalid gate entry: {expected}")
        require(type(gate["id"]) is str and gate["id"] == expected,
                f"expected gate in order: {expected}")
        require(type(gate["status"]) is str and gate["status"] == "passed",
                f"gate has not passed: {expected}")
        require(type(gate["evidence"]) is str and bool(gate["evidence"].strip()),
                f"gate lacks evidence: {expected}")
        validate_evidence(gate["evidence"], qualified, expected)
    return qualified.lower()


def validate_record_template(record: object, version: str) -> None:
    """Check the shape of a not-yet-qualified record committed ahead of the release.

    A template names every gate in order with status "pending", no evidence and no
    qualified commit. It never satisfies validate_record, so it cannot publish anything.
    """
    parse_release_version(version)
    require(type(record) is dict and set(record) == {
        "schema_version", "version", "qualified_commit", "gates",
    }, "record must contain exactly schema_version, version, qualified_commit, gates")
    require(type(record["schema_version"]) is int and record["schema_version"] == 1,
            "unsupported schema_version")
    require(record["version"] == version, "record version does not match release version")
    require(record["qualified_commit"] is None, "a template has no qualified_commit yet")
    gates = record["gates"]
    require(type(gates) is list and len(gates) == len(GATE_IDS),
            "record must contain every pre-publication gate")
    for expected, gate in zip(GATE_IDS, gates):
        require(type(gate) is dict and set(gate) == {"id", "status", "evidence"},
                f"invalid gate entry: {expected}")
        require(gate["id"] == expected, f"expected gate in order: {expected}")
        require(gate["status"] == "pending" and gate["evidence"] == "",
                f"template gate must be pending without evidence: {expected}")


def check_requirement(check: object, app_field: str) -> tuple[str, int | None]:
    require(type(check) is dict and type(check.get("context")) is str
            and bool(check["context"].strip()), "invalid required context")
    app_id = check.get(app_field)
    # Classic protection uses -1 to allow any app; ruleset IDs stay strict.
    if app_field == "app_id" and type(app_id) is int and app_id == -1:
        app_id = None
    require(app_id is None or (type(app_id) is int and app_id > 0),
            "invalid required check app ID")
    return check["context"], app_id


def classic_required_contexts(branch: object) -> tuple[tuple[str, int | None], ...]:
    """Read classic checks from the contents-readable branches/main response."""
    require(type(branch) is dict and type(branch.get("protected")) is bool,
            "invalid main branch protection response")
    if not branch["protected"]:
        return ()
    protection = branch.get("protection")
    require(type(protection) is dict and type(protection.get("enabled")) is bool,
            "missing or invalid main protection.enabled")
    checks = protection.get("required_status_checks")
    require(type(checks) is dict, "missing classic required_status_checks")
    level = checks.get("enforcement_level")
    require(type(level) is str and level in ("off", "non_admins", "everyone"),
            "invalid classic status-check enforcement_level")
    names, bindings = checks.get("contexts"), checks.get("checks")
    require(type(names) is list and all(type(name) is str and bool(name.strip()) for name in names),
            "missing or invalid classic contexts")
    require(type(bindings) is list, "missing or invalid classic checks")
    contexts = []
    for check in bindings:
        context = check_requirement(check, "app_id")
        if context not in contexts:
            contexts.append(context)
    # Legacy contexts have no binding; do not erase a binding from checks.
    bound_names = {name for name, _ in contexts}
    for name in names:
        if name not in bound_names:
            contexts.append((name, None))
            bound_names.add(name)
    if not protection["enabled"] or level == "off":
        return ()
    return tuple(contexts)


def required_contexts(rules: object,
                      classic: tuple[tuple[str, int | None], ...] = ()) -> tuple[tuple[str, int | None], ...]:
    """Preserve every (context, app) requirement, including same-name bindings."""
    # Offline callers may also supply classic required_status_checks protection.
    if type(rules) is dict:
        require(rules.get("strict") is True, "main must require strict status checks for promotion")
        sources = [(rules.get("checks"), "app_id")]
    else:
        require(type(rules) is list, "main rules response must be an array")
        sources = []
        for rule in rules:
            require(type(rule) is dict and type(rule.get("type")) is str, "invalid main rule")
            if rule["type"] != "required_status_checks":
                continue
            parameters = rule.get("parameters")
            require(type(parameters) is dict, "missing required status-check parameters")
            require(parameters.get("strict_required_status_checks_policy") is True,
                    "main must require strict status checks for promotion")
            sources.append((parameters.get("required_status_checks"), "integration_id"))
    contexts = []
    for checks, app_field in sources:
        require(type(checks) is list and bool(checks), "no required status checks in rule")
        for check in checks:
            context = check_requirement(check, app_field)
            if context not in contexts:
                contexts.append(context)
    require(bool(contexts), "no required status-check contexts could be read for main")
    for context in classic:
        if context not in contexts:
            contexts.append(context)
    return tuple(contexts)


def select_latest_statuses(statuses: object) -> dict:
    """Use immutable status IDs for newest-first semantics independent of page order."""
    require(type(statuses) is list, "invalid commit statuses")
    latest, seen = {}, set()
    for status in statuses:
        require(type(status) is dict, "invalid commit status")
        status_id, name = status.get("id"), status.get("context")
        require(type(status_id) is int and status_id > 0 and status_id not in seen,
                "invalid or duplicate commit-status ID")
        require(type(name) is str and bool(name.strip()), "invalid commit-status context")
        require(status.get("state") in ("success", "pending", "failure", "error"),
                "invalid commit-status state")
        seen.add(status_id)
        if name not in latest or status_id > latest[name]["id"]:
            latest[name] = status
    return latest


def validate_check_runs(pages: object, contexts: tuple[tuple[str, int | None], ...],
                        commit: str, statuses: object) -> None:
    """Require success from both APIs, filtering pinned check-run apps first."""
    latest_statuses = select_latest_statuses(statuses)
    require(type(pages) is list and bool(pages), "missing check-run pages")
    latest = {}
    seen = set()
    total = None
    count = 0
    for page in pages:
        require(type(page) is dict, "invalid check-run page")
        page_total = page.get("total_count")
        runs = page.get("check_runs")
        require(type(page_total) is int and page_total >= 0 and type(runs) is list,
                "invalid check-run page fields")
        if total is None:
            total = page_total
        require(page_total == total, "check-run count changed during pagination")
        count += len(runs)
        for run in runs:
            require(type(run) is dict, "invalid check run")
            run_id, name = run.get("id"), run.get("name")
            require(type(run_id) is int and run_id > 0 and run_id not in seen,
                    "invalid or duplicate check-run ID")
            require(type(name) is str and bool(name.strip()), "invalid check-run name")
            require(type(run.get("head_sha")) is str
                    and run["head_sha"].lower() == commit.lower(),
                    "check run is not for the tag commit")
            require(type(run.get("status")) is str
                    and (run.get("conclusion") is None
                         or type(run["conclusion"]) is str), "invalid check-run result")
            seen.add(run_id)
            app = run.get("app")
            app_id = app.get("id") if type(app) is dict else None
            selections = [(name, None)]
            if type(app_id) is int and app_id > 0:
                selections.append((name, app_id))
            for context in selections:
                if context not in latest or run_id > latest[context]["id"]:
                    latest[context] = run
    require(count == total, "incomplete check-run pagination")
    for context in contexts:
        name, app_id = context
        run = latest.get(context)
        status = latest_statuses.get(name)
        # A status creator is a user, not an authenticated GitHub App binding.
        # Pinned requirements therefore need a matching check run as well.
        require(run is not None or (app_id is None and status is not None),
                f"missing required check or status: {context}")
        require(status is None or status["state"] == "success",
                f"latest required commit status is not SUCCESS: {context}")
        require(run is None or (run["status"] == "completed"
                                and run.get("conclusion") == "success"),
                f"latest required check is not completed SUCCESS: {context}")


def git(root: Path, *arguments: str) -> bytes:
    # Ignore inherited location overrides and configuration, and replacement objects.
    # System/global settings must not affect read-only qualification checks.
    env = {key: value for key, value in os.environ.items() if not key.upper().startswith("GIT_")}
    env.update(GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL=os.devnull)
    result = subprocess.run(["git", "--no-replace-objects", "-C", str(root), *arguments],
                            env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                            check=False)
    if result.returncode != 0:
        detail = result.stderr[:GIT_STDERR_LIMIT].decode("utf-8", errors="replace").strip()
        if len(result.stderr) > GIT_STDERR_LIMIT:
            detail += "\n[stderr truncated]"
        message = f"Git prerequisite failed: {' '.join(arguments)} (exit {result.returncode})"
        raise GateError(f"{message}: {detail}" if detail else message)
    return result.stdout


def validate_qualified_tree(root: Path, qualified: str, commit: str, record_path: str) -> None:
    git(root, "merge-base", "--is-ancestor", qualified, commit)
    changed = git(root, "diff", "--name-only", "--no-renames", "--no-ext-diff",
                  "--no-textconv", "--ignore-submodules=none", "-z", qualified, commit, "--")
    verdict_prefix = f"docs/release-gates/verdicts/{Path(record_path).stem}/".encode()
    for path in changed.split(b"\0"):
        if not path or path == record_path.encode():
            continue
        name = path.removeprefix(verdict_prefix)
        require(path.startswith(verdict_prefix) and b"/" not in name and name.endswith(b".json"),
                "tag changes qualified content outside its gate record and native verdict directory")


def main_first_parent_history(root: Path) -> set[str]:
    # Limit output in Git itself; exceeding the bound refuses even a tip match.
    history = git(root, "rev-list", "--first-parent", f"--max-count={MAIN_HISTORY_LIMIT + 1}",
                  "refs/remotes/origin/main").decode("ascii").splitlines()
    require(0 < len(history) <= MAIN_HISTORY_LIMIT, "main first-parent history exceeds bound or is empty")
    require(all(SHA.fullmatch(commit) is not None for commit in history)
            and len(set(history)) == len(history), "invalid main first-parent history")
    return set(history)


def validate_git_record(root: Path, version: str, commit: str) -> str:
    """Validate the committed gate record and return its qualified commit."""
    parse_release_version(version)
    require(SHA.fullmatch(commit) is not None, "tag commit must be a full 40-hex SHA")
    commit = commit.lower()
    # Use a brace-free peel: MSYS2 runtimes brace-expand argv ("HEAD^{commit}" -> "HEAD^commit").
    require(git(root, "rev-parse", "--verify", "HEAD^0").decode().strip() == commit,
            "checkout does not match tag commit")
    history = main_first_parent_history(root)
    require(commit in history, "tag commit must lie on main first-parent history")
    record_path = f"docs/release-gates/v{version}.json"
    entry = git(root, "ls-tree", "-z", commit, "--", record_path)
    require(entry.endswith(b"\0") and entry.count(b"\0") == 1, "missing committed gate record")
    metadata, name = entry[:-1].split(b"\t", 1)
    fields = metadata.split()
    require(len(fields) == 3 and fields[0] in (b"100644", b"100755")
            and fields[1] == b"blob" and name == record_path.encode(),
            "gate record must be a regular committed file")
    blob = fields[2].decode("ascii")
    size = int(git(root, "cat-file", "-s", blob))
    require(size <= RECORD_LIMIT, "gate record exceeds size limit")
    record = parse_json(git(root, "cat-file", "blob", blob), RECORD_LIMIT)
    qualified = validate_record(record, version)
    require(qualified in history, "qualified_commit must lie on main first-parent history")
    validate_qualified_tree(root, qualified, commit, record_path)
    return qualified


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repo-root", type=Path, default=Path(__file__).resolve().parents[2])
    parser.add_argument("--repository", required=True, help="expected GitHub repository OWNER/REPO")
    parser.add_argument("--repository-id", required=True, help="trusted expected GitHub repository ID")
    parser.add_argument("--version", required=True)
    parser.add_argument("--tag-commit", required=True)
    parser.add_argument("--rules", required=True, help="main rules HTTP header/JSON page stream file")
    parser.add_argument("--branch", required=True, help="branches/main JSON response file")
    parser.add_argument("--checks", default="-", help="check-run HTTP header/JSON page stream file or stdin")
    parser.add_argument("--statuses", required=True,
                        help="commit-status HTTP header/JSON page stream file")
    parser.add_argument("--verdicts",
                        help="directory of native luminumbra.verdict.v1 files; required, and "
                             "every file must pass")
    args = parser.parse_args()
    try:
        repository_endpoint(args.repository, args.repository_id, "rules/branches/main")
        require(args.rules != "-", "rules must be a file; stdin is reserved for check runs")
        require(args.branch != "-", "branch must be a file; stdin is reserved for check runs")
        require(args.statuses != "-", "statuses must be a file; stdin is reserved for check runs")
        qualified = validate_git_record(args.repo_root, args.version, args.tag_commit)
        validate_native_verdicts(args.verdicts, args.version, (args.tag_commit, qualified))
        contexts = required_contexts(parse_rules_pages(read_bytes(args.rules, RULES_LIMIT),
                                                     args.repository, args.repository_id),
                                     classic_required_contexts(read_json(args.branch, RULES_LIMIT)))
        validate_check_runs(parse_check_response_pages(read_bytes(args.checks, CHECKS_LIMIT),
                                                       args.tag_commit, args.repository, args.repository_id),
                            contexts, args.tag_commit,
                            parse_status_pages(read_bytes(args.statuses, CHECKS_LIMIT),
                                               args.tag_commit, args.repository, args.repository_id))
    except (GateError, OSError, ValueError) as error:
        print(f"release gates: FAIL: {error}", file=sys.stderr)
        return 1
    print("release gates: PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
