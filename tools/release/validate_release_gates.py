#!/usr/bin/env python3
"""Refuse draft creation unless qualification syntax and required CI pass."""

from __future__ import annotations

import argparse
from contextlib import contextmanager
import json
import hashlib
import math
import os
from pathlib import Path
import re
import stat
import subprocess
import sys
import tempfile
from typing import Mapping, NamedTuple
from urllib.parse import parse_qs, urlsplit

# Resolve sibling tooling from this trusted script directory even under python -I.
sys.path.insert(0, str(Path(__file__).resolve().parent))


GATE_IDS = (
    "required-ci-strict-promotion",
    "final-revision-native-manual",
    "ucrt64-120-second-guard",
    "server-load-qualification",
    "paired-performance-gates",
    "owner-native-windows-smoke",
)
DETERMINISM_GATE = "cross-platform-determinism"
# Native gate records are bound to GitHub artifact attestations. Only these workflows may
# produce a record, and only a run on the trusted ref may sign one. The records workflow
# triggers on pushes to main, so main is the one trusted ref.
ATTESTATION_PREDICATE = "https://slsa.dev/provenance/v1"
ATTESTATION_ISSUER = "https://token.actions.githubusercontent.com"
ATTESTATION_TRUSTED_REF = "refs/heads/main"
ATTESTATION_TIMEOUT = 120
ATTESTATION_STDERR_LIMIT = 300
ATTESTATION_REPOSITORY = re.compile(r"[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+")
RECORDS_WORKFLOW = ".github/workflows/release-records.yml"
# Accepted workflow for each kind of committed native record. Assembly attests the smoke
# producer's validated bytes as the records workflow, alongside the gate record.
RECORD_PRODUCERS = {"record": RECORDS_WORKFLOW, "verdict": RECORDS_WORKFLOW, "smoke": RECORDS_WORKFLOW}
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
# Native detector limits are calibrated on this framebuffer; never rescale the limits.
NATIVE_VERDICT_CAPTURE_SIZE = (3840, 1600)
# The engine judges an integer-factor downsample of the framebuffer (FrameHealth.cpp Downsample(),
# FrameHealthThresholds in FrameHealth.h), so verdict frames report the analysis size, not the
# capture size: a calibrated 3840x1600 capture always reports analysis 1920x800.
FRAME_HEALTH_ANALYSIS_REFERENCE_HEIGHT = 800
FRAME_HEALTH_DOWNSAMPLE_ROUNDING_HEIGHT = 400


def native_analysis_size(width: int, height: int) -> tuple[int, int]:
    factor = max(1, (height + FRAME_HEALTH_DOWNSAMPLE_ROUNDING_HEIGHT) // FRAME_HEALTH_ANALYSIS_REFERENCE_HEIGHT)
    return width // factor, height // factor


NATIVE_VERDICT_ANALYSIS_SIZE = native_analysis_size(*NATIVE_VERDICT_CAPTURE_SIZE)
DEFECT_CHECK_IDS = ("edge_black_wedge", "bright_specks")
VERDICT_REQUIRED_CHECK_IDS = {
    "timelapse": frozenset({"twilight_cliff", "clear_moon_night_underexposed",
                            "weather_churn", "frame_health", *DEFECT_CHECK_IDS}),
    "survey": frozenset({"frame_health", *DEFECT_CHECK_IDS}),
}
VERDICT_KEYS = frozenset({"schema", "engine_version", "git_sha", "rules_revision", "mode",
                          "weather_pin", "frames", "frame_records", "checks", "verdict"})
EDGE_BLACK_KEYS = frozenset({"pixels", "fraction", "bbox", "ring_luma", "touches"})
EDGE_TOUCH_KEYS = frozenset({"left", "right", "top", "bottom"})
BRIGHT_SPECK_KEYS = frozenset({"count", "per_megapixel", "brightest_luma", "precipitation_particles",
                               "evaluated"})
VERDICT_CHECK_KEYS = frozenset({"id", "measured", "limit", "status", "detail"})
TWILIGHT_EXTRA_KEYS = frozenset({"weather_pin", "weather_eligible", "ground_band_ratio",
                                "ground_band_below_limit", "sky_band_ratio",
                                "sky_band_below_limit", "failed_layers", "passages"})
TWILIGHT_PASSAGE_KEYS = frozenset({"direction", "first_frame", "last_frame", "whole_frame_ratio",
                                   "ground_band_ratio", "sky_band_ratio", "weather_eligible",
                                   "weather_ineligible_reason", "weather_plus2", "weather_minus5"})
TWILIGHT_WEATHER_KEYS = frozenset({"cloud_coverage", "weather_intensity", "storm_intensity",
                                   "rain_intensity"})
MOON_NIGHT_EXTRA_KEYS = frozenset({"sky_band_min_luma", "ground_band_min_luma"})
# Capture-only checks the engine emits in timelapse mode only when a frame carries their input.
OPTIONAL_CHECK_EXTRA_KEYS = {
    "predawn_glow": frozenset({"achromatic_frames", "max_chroma_ratio", "first_flagged_frame"}),
    "night_horizon_row_step": frozenset({"bright_band_max_excess"}),
    "night_horizon_bright_band": frozenset(),
    "water_above_horizon": frozenset({"max_above_horizon_triangles"}),
    "water_near_vertical": frozenset(),
}
CHECK_EXTRA_KEYS = {"twilight_cliff": TWILIGHT_EXTRA_KEYS,
                    "clear_moon_night_underexposed": MOON_NIGHT_EXTRA_KEYS,
                    **OPTIONAL_CHECK_EXTRA_KEYS}
# Match the bounded native writer budget in timelapse_critique.py (67 MiB).
VERDICT_LIMIT = 70_254_592
VERDICT_FILE_LIMIT = 64
VERDICT_SHA = re.compile(r"[0-9a-f]{12,40}")
# Mirror CaptureVerdict.cpp's check limits and CaptureVerdict.h's frame bound.
TWILIGHT_LIMIT = 0.40
MOON_NIGHT_LIMIT = 35.0
# Mirror SkyBandMetrics.h and WaterMeshAudit.h: horizon bounds and the night sun elevation.
NIGHT_SUN_ELEVATION = -18.0
HORIZON_GLOW_LIMIT = 2.0
HORIZON_GLOW_ACHROMATIC_MAX_CHROMA = 0.35
HORIZON_ROW_STEP_LIMIT = 0.75
HORIZON_BRIGHT_BAND_LIMIT = 10.0
WATER_TRIANGLE_LIMIT = 0
TWILIGHT_LAYER_LIMIT = 0.40
CHURN_LIMITS = {"wind_strength": 1.0, "wind_direction_degrees": 90.0,
                "cloud_coverage": 0.5, "weather_intensity": 1.0}
# Mirror FrameHealth.h's FrameHealthThresholds for the edge-black and bright-speck defects.
EDGE_BLACK_MIN_FRACTION = 2e-5
EDGE_BLACK_MAX_FRACTION = 0.02
EDGE_BLACK_MIN_RING_LUMA = 0.10
SPECK_MIN_LUMA = 0.6
SPECK_FLAG_PER_MEGAPIXEL = 8.0
INT32_MAX = (1 << 31) - 1
UINT64_MAX = (1 << 64) - 1
FRAME_HEALTH_LIMIT = 0
MAX_VERDICT_FRAMES = 10000
# The engine emits round-trip doubles. Allow only decimal rounding, using this
# as both the relative and absolute math.isclose tolerance; statuses stay exact.
FLOAT_TOLERANCE = 1e-9
FRAME_NUMBER_BOUNDS = {
    "sun_elevation_degrees": (-90, 90), "moon_illumination": (0, 1),
    "cloud_coverage": (0, 1), "storm_intensity": (0, 1), "rain_intensity": (0, 1),
    "wind_strength": (0, 1), "wind_direction_degrees": (-360, 360),
    "weather_intensity": (0, 1), "mean_display_luma": (0, 255),
}
FRAME_HEALTH_FLAGS = frozenset({"anomalous", "likely_black_frame", "likely_unlit", "likely_blown",
                                "likely_edge_black_wedge", "likely_bright_specks"})
HORIZON_GLOW_KEYS = frozenset({"judged", "excess_rgb", "excess_luma", "chroma_ratio",
                               "peak_column_fraction"})
WATER_MESH_KEYS = frozenset({"above_horizon_triangles", "tilted_above_horizon_triangles",
                             "near_vertical_triangles", "triangles", "unaudited_chunks"})
FRAME_KEYS = frozenset(FRAME_NUMBER_BOUNDS) | {
    "simulation_tick", "frame_health", "frame_health_flags", "ground_band_luma",
    "sky_band_luma", "horizon_row_step_excess", "horizon_bright_band_excess",
    "horizon_band_unsupported", "horizon_band_unjudged", "horizon_glow", "water_mesh_horizon",
    "analysis_width", "analysis_height",
    "edge_black", "bright_specks"}
RESULT_URL = re.compile(
    r"https://github\.com/[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+/"
    r"(?:actions/runs/[1-9][0-9]*(?:/artifacts/[1-9][0-9]*)?"
    r"|issues/[1-9][0-9]*#issuecomment-[1-9][0-9]*)"
)


class GateError(ValueError):
    """A missing, malformed, or unsatisfied publication prerequisite."""


class WaitingForCI(GateError):
    """All non-CI prerequisites passed; required CI has not finished yet."""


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


def finite_number(value: object) -> bool:
    """JSON booleans are not numbers; huge integers must also fail closed."""
    try:
        return type(value) in (int, float) and math.isfinite(value)
    except OverflowError:
        return False


def validate_defects(frame: dict, context: str) -> None:
    """Mirror ValidDefects and the writer's flag derivations for one frame record."""
    width, height = frame["analysis_width"], frame["analysis_height"]
    edge, specks, flags = frame["edge_black"], frame["bright_specks"], frame["frame_health_flags"]
    require(type(width) is int and type(height) is int
            and 0 <= width <= INT32_MAX and 0 <= height <= INT32_MAX,
            f"{context} analysis_width and analysis_height must be non-negative int32 integers")
    require(type(edge) is dict and set(edge) == EDGE_BLACK_KEYS
            and type(edge["touches"]) is dict and set(edge["touches"]) == EDGE_TOUCH_KEYS
            and all(type(value) is bool for value in edge["touches"].values()),
            f"{context} edge_black must contain exactly the engine edge fields")
    require(type(specks) is dict and set(specks) == BRIGHT_SPECK_KEYS
            and type(specks["evaluated"]) is bool,
            f"{context} bright_specks must contain exactly the engine speck fields")
    particles = specks["precipitation_particles"]
    require(type(particles) is int and 0 <= particles <= UINT64_MAX,
            f"{context} bright_specks precipitation_particles must be a non-negative uint64 integer")
    pixels, count = edge["pixels"], specks["count"]
    bbox = edge["bbox"]
    require(type(pixels) is int and 0 <= pixels <= UINT64_MAX
            and type(count) is int and 0 <= count <= UINT64_MAX
            and type(bbox) is list and len(bbox) == 4
            and all(type(value) is int and -INT32_MAX - 1 <= value <= INT32_MAX for value in bbox),
            f"{context} edge_black and bright_specks counts must be integers")
    unit = (edge["fraction"], edge["ring_luma"], specks["brightest_luma"])
    rate = specks["per_megapixel"]
    require(all(finite_number(value) and 0 <= value <= 1 for value in unit)
            and finite_number(rate) and 0 <= rate <= 1e6,
            f"{context} defect measurements are out of bounds")
    area = width * height
    require(pixels <= area and count <= area and (area != 0 or (width == 0 and height == 0)),
            f"{context} defect counts exceed the analysis image")
    expected_rate = 0.0 if area == 0 else count * 1e6 / area
    require(abs(rate - expected_rate) <= 1e-9
            and (specks["brightest_luma"] == 0 if count == 0
                 else specks["brightest_luma"] >= SPECK_MIN_LUMA),
            f"{context} bright_specks values are inconsistent")
    x0, y0, x1, y1 = bbox
    touches = edge["touches"]
    if pixels == 0:
        require(edge["fraction"] == 0 and edge["ring_luma"] == 0 and not any(bbox)
                and not any(touches.values()),
                f"{context} an empty edge_black must be all zero")
    else:
        box = (x1 - x0 + 1) * (y1 - y0 + 1) if x0 >= 0 and y0 >= 0 and x1 >= x0 and y1 >= y0 else 0
        require(x0 >= 0 and y0 >= 0 and x1 < width and y1 < height and pixels <= box
                and EDGE_BLACK_MIN_FRACTION <= edge["fraction"] <= EDGE_BLACK_MAX_FRACTION
                and abs(edge["fraction"] - pixels / area) <= 1e-12
                and edge["ring_luma"] >= EDGE_BLACK_MIN_RING_LUMA
                and touches["left"] == (x0 == 0) and touches["right"] == (x1 == width - 1)
                and touches["top"] == (y0 == 0) and touches["bottom"] == (y1 == height - 1)
                and any(touches.values()),
                f"{context} edge_black values are inconsistent")
    # CaptureVerdictFrame::bright_specks_evaluated and likely_bright_specks.
    evaluated = (area > 0 and frame["weather_intensity"] <= 0 and frame["rain_intensity"] <= 0
                 and frame["storm_intensity"] <= 0 and particles == 0)
    require(specks["evaluated"] == evaluated,
            f"{context} bright_specks evaluated must match analysis area and rendered weather")
    require(flags["likely_edge_black_wedge"] == (pixels != 0)
            and flags["likely_bright_specks"] == (evaluated and rate >= SPECK_FLAG_PER_MEGAPIXEL),
            f"{context} defect flags do not match the defect measurements")


def frame_is_dry(frame: dict) -> bool:
    """Mirror CaptureVerdict.cpp's IsDry: dry weather and no live precipitation particles."""
    return (all(frame[field] <= 0 for field in ("weather_intensity", "rain_intensity", "storm_intensity"))
            and frame["bright_specks"]["precipitation_particles"] == 0)


def validate_horizon_glow(glow: object, context: str) -> None:
    """Mirror CaptureVerdict.cpp's ValidGlow."""
    if glow is None:
        return
    require(type(glow) is dict and set(glow) == HORIZON_GLOW_KEYS
            and type(glow["judged"]) is bool,
            f"{context} horizon_glow must be null or contain exactly the engine glow fields")
    rgb = glow["excess_rgb"]
    require(type(rgb) is list and len(rgb) == 3 and all(finite_number(value) for value in rgb)
            and finite_number(glow["excess_luma"]) and finite_number(glow["chroma_ratio"])
            and glow["chroma_ratio"] >= 0 and finite_number(glow["peak_column_fraction"])
            and 0 <= glow["peak_column_fraction"] <= 1,
            f"{context} horizon_glow values are out of bounds")


def validate_water_mesh(water: object, context: str) -> None:
    """Mirror CaptureVerdict.cpp's ValidWater, including unaudited chunk counts."""
    if water is None:
        return
    require(type(water) is dict and set(water) == WATER_MESH_KEYS
            and all(type(value) is int and 0 <= value <= (1 << 64) - 1 for value in water.values()),
            f"{context} water_mesh_horizon must be null or contain exactly the engine uint64 counts")
    require(water["tilted_above_horizon_triangles"] <= water["above_horizon_triangles"]
            <= water["triangles"] and water["near_vertical_triangles"] <= water["triangles"],
            f"{context} water_mesh_horizon counts are inconsistent")


def recompute_band_checks(records: list) -> dict[str, dict]:
    """Mirror AppendBandChecks; input presence determines which checks exist."""
    # One scan of at most MAX_VERDICT_FRAMES records; only scalar summaries.
    glow_input = step_input = water_input = False
    water_unaudited = False
    # A sample missing from an applicable frame (night frames for glow, row step and bright
    # band, every frame for water) leaves the check unmeasured unless a measured excess already
    # fails it. Both coverage flags owe all three horizon checks; measurements independently
    # determine coverage. Daylight frames supply inputs but are not applicable samples.
    glow_missing = step_missing = bright_missing = water_missing = False
    glow_measured = step_measured = bright_measured = False
    glow_max = step_max = bright_max = -math.inf
    chroma_max = 0.0
    achromatic = 0
    first_flagged = None
    above = tilted = vertical = 0
    for index, frame in enumerate(records):
        glow = frame["horizon_glow"]
        step = frame["horizon_row_step_excess"]
        bright = frame["horizon_bright_band_excess"]
        coverage_input = frame["horizon_band_unsupported"] or frame["horizon_band_unjudged"]
        glow_input = glow_input or glow is not None or coverage_input
        step_input = step_input or step is not None or bright is not None or coverage_input
        if frame["sun_elevation_degrees"] < NIGHT_SUN_ELEVATION:
            glow_missing = glow_missing or glow is None or not glow["judged"]
            step_missing = step_missing or step is None
            bright_missing = bright_missing or bright is None
            if glow is not None and glow["judged"]:
                glow_measured = True
                glow_max = max(glow_max, float(glow["excess_luma"]))
                chroma_max = max(chroma_max, float(glow["chroma_ratio"]))
                flagged = glow["excess_luma"] > HORIZON_GLOW_LIMIT
                if flagged and glow["chroma_ratio"] <= HORIZON_GLOW_ACHROMATIC_MAX_CHROMA:
                    achromatic += 1
                if flagged and first_flagged is None:
                    first_flagged = index
            if step is not None:
                step_measured = True
                step_max = max(step_max, float(step))
            if bright is not None:
                bright_measured = True
                bright_max = max(bright_max, float(bright))
        water = frame["water_mesh_horizon"]
        water_missing = water_missing or water is None
        if water is not None:
            water_input = True
            water_unaudited = water_unaudited or water["unaudited_chunks"] > 0
            above = max(above, water["above_horizon_triangles"])
            tilted = max(tilted, water["tilted_above_horizon_triangles"])
            vertical = max(vertical, water["near_vertical_triangles"])

    def band_status(measured: bool, missing: bool, maximum: float, limit: float) -> str:
        if measured and maximum > limit:
            return "fail"
        return "unmeasured" if not measured or missing else "pass"

    checks = {}
    if glow_input:
        status = band_status(glow_measured, glow_missing, glow_max, HORIZON_GLOW_LIMIT)
        checks["predawn_glow"] = {
            "measured": None if status == "unmeasured" else glow_max,
            "limit": HORIZON_GLOW_LIMIT, "status": status,
            "achromatic_frames": achromatic,
            "max_chroma_ratio": chroma_max if glow_measured else None,
            "first_flagged_frame": first_flagged}
    if step_input:
        status = band_status(step_measured, step_missing, step_max, HORIZON_ROW_STEP_LIMIT)
        checks["night_horizon_row_step"] = {
            "measured": None if status == "unmeasured" else step_max,
            "limit": HORIZON_ROW_STEP_LIMIT, "status": status,
            "bright_band_max_excess": bright_max if math.isfinite(bright_max) else None}
        status = band_status(bright_measured, bright_missing, bright_max,
                             HORIZON_BRIGHT_BAND_LIMIT)
        checks["night_horizon_bright_band"] = {
            "measured": None if status == "unmeasured" else bright_max,
            "limit": HORIZON_BRIGHT_BAND_LIMIT, "status": status}
    if water_input:
        water_incomplete = water_unaudited or water_missing
        checks["water_above_horizon"] = {
            "measured": None if water_incomplete and tilted <= WATER_TRIANGLE_LIMIT else tilted,
            "limit": WATER_TRIANGLE_LIMIT,
            "status": ("fail" if tilted > WATER_TRIANGLE_LIMIT
                       else "unmeasured" if water_incomplete else "pass"),
            "max_above_horizon_triangles": above}
        checks["water_near_vertical"] = {
            "measured": None if water_incomplete and vertical <= WATER_TRIANGLE_LIMIT else vertical,
            "limit": WATER_TRIANGLE_LIMIT,
            "status": ("fail" if vertical > WATER_TRIANGLE_LIMIT
                       else "unmeasured" if water_incomplete else "pass")}
    return checks


def validate_frame_records(records: list, mode: str, name: str) -> int:
    anomalous = 0
    previous_tick = -1
    for index, frame in enumerate(records):
        context = f"native verdict {name} frame_records[{index}]"
        # Coverage flags cannot be inferred from the downsampled analysis image. Old v1
        # records must be recaptured with the release build, whose version and commit bind
        # every qualifying verdict. Other key mismatches keep the exact-field refusal.
        coverage_flags = ("horizon_band_unsupported", "horizon_band_unjudged")
        if type(frame) is dict:
            missing = [flag for flag in coverage_flags if flag not in frame]
            require(not missing or set(frame) != FRAME_KEYS - set(missing),
                    f"{context} predates {', '.join(missing)}; this verdict comes from an engine "
                    "without horizon band coverage reporting and cannot qualify a release; recapture "
                    "it with the release engine")
        require(type(frame) is dict and set(frame) == FRAME_KEYS,
                f"{context} must contain exactly the engine frame fields")
        tick = frame["simulation_tick"]
        require(type(tick) is int and 0 <= tick <= (1 << 64) - 1,
                f"{context} simulation_tick must be a uint64 integer")
        require(mode != "timelapse" or tick > previous_tick,
                f"{context} simulation_tick must be strictly increasing in timelapse mode")
        previous_tick = tick
        for field, (low, high) in FRAME_NUMBER_BOUNDS.items():
            value = frame[field]
            require(finite_number(value) and low <= value <= high,
                    f"{context} {field} must be a finite number in [{low}, {high}]")
        for field in ("ground_band_luma", "sky_band_luma"):
            luma = frame[field]
            require(luma is None or (finite_number(luma) and 0 <= luma <= 255),
                    f"{context} {field} must be null or a finite number in [0, 255]")
        for field in ("horizon_row_step_excess", "horizon_bright_band_excess"):
            require(frame[field] is None or finite_number(frame[field]),
                    f"{context} {field} must be null or a finite number")
        for flag in coverage_flags:
            require(type(frame[flag]) is bool, f"{context} {flag} must be a boolean")
        require(not (frame["horizon_band_unsupported"] and frame["horizon_band_unjudged"]),
                f"{context} horizon_band_unsupported and horizon_band_unjudged are mutually exclusive")
        require(frame["sun_elevation_degrees"] >= NIGHT_SUN_ELEVATION
                or frame["horizon_band_unsupported"] or frame["horizon_band_unjudged"]
                or any(frame[field] is not None for field in (
                    "horizon_glow", "horizon_row_step_excess", "horizon_bright_band_excess")),
                f"{context} night frame without horizon measurements must set horizon_band_unjudged "
                "unless horizon_band_unsupported")
        require(not frame["horizon_band_unsupported"]
                or (frame["horizon_glow"] is None and frame["horizon_row_step_excess"] is None
                    and frame["horizon_bright_band_excess"] is None),
                f"{context} horizon_band_unsupported frames cannot carry band measurements")
        validate_horizon_glow(frame["horizon_glow"], context)
        validate_water_mesh(frame["water_mesh_horizon"], context)
        health = frame["frame_health"]
        require(type(health) is str and len(health) <= 512,
                f"{context} frame_health must be a string of at most 512 UTF-8 bytes")
        try:
            # The character bound above caps this temporary encoding at 2048 bytes.
            health_bytes = health.encode("utf-8")
        except UnicodeEncodeError as error:
            raise GateError(f"{context} frame_health must be valid UTF-8") from error
        require(len(health_bytes) <= 512,
                f"{context} frame_health must be a string of at most 512 UTF-8 bytes")
        flags = frame["frame_health_flags"]
        require(type(flags) is dict and set(flags) == FRAME_HEALTH_FLAGS
                and all(type(value) is bool for value in flags.values()),
                f"{context} frame_health_flags must contain exactly the engine boolean flags")
        validate_defects(frame, context)
        anomalous += flags["anomalous"]
    return anomalous


def clear_weather(frame: dict) -> bool:
    """Mirror CaptureVerdict's Clear."""
    return (frame["cloud_coverage"] < 0.6 and frame["storm_intensity"] == 0.0
            and frame["rain_intensity"] == 0.0)


def crossing(records: list, first: int, last: int, elevation: float) -> tuple[int, float]:
    # CaptureVerdict's Crossing includes both endpoints and retains its fallback.
    for index in range(first, last):
        left = float(records[index]["sun_elevation_degrees"])
        right = float(records[index + 1]["sun_elevation_degrees"])
        delta = right - left
        if delta != 0.0 and min(left, right) <= elevation <= max(left, right):
            return index, (elevation - left) / delta
    return 0, 0.0


def interpolate(records: list, point: tuple[int, float], field: str) -> float:
    # CaptureVerdict's Interpolate (also used by CrossingWeather and BandRatio).
    index, fraction = point
    left, right = float(records[index][field]), float(records[index + 1][field])
    return left + (right - left) * fraction


def band_ratio(records: list, first: int, last: int, plus2: tuple[int, float],
               minus5: tuple[int, float], field: str) -> float | None:
    """Mirror CaptureVerdict's BandRatio: null unless every passage frame has the band."""
    if any(records[index][field] is None for index in range(first, last + 1)):
        return None

    def sample(point: tuple[int, float]) -> float:
        left, right = records[point[0]][field], records[point[0] + 1][field]
        if left is None or right is None:
            return 0.0
        return float(left) + (float(right) - float(left)) * point[1]

    upper = sample(plus2)
    return 0.0 if upper <= 0.0 else sample(minus5) / upper


def weather_ineligible_reason(records: list, first: int, last: int,
                              plus2: tuple[int, float], minus5: tuple[int, float]) -> str | None:
    # CaptureVerdict's WeatherIneligibleReason checks Clear over the entire
    # passage, then spans over the inclusive crossing segments, not interpolants.
    for index in range(first, last + 1):
        if not clear_weather(records[index]):
            return "cloud coverage >= 0.6 or storm/rain > 0"
    window_first = min(plus2[0], minus5[0])
    window_last = max(plus2[0], minus5[0]) + 1
    for field, reason in (("cloud_coverage", "cloud coverage change exceeds 0.20"),
                          ("weather_intensity", "weather intensity change exceeds 0.20")):
        low, high = 1.0, 0.0
        for index in range(window_first, window_last + 1):
            low = min(low, float(records[index][field]))
            high = max(high, float(records[index][field]))
        if high > low + 0.20:
            return reason
    return None


def recompute_twilight(records: list) -> dict:
    """Mirror CaptureVerdict's Twilight and BandRatio on validated records."""
    minimum, ground_minimum, sky_minimum = 1.0e300, 1.0e300, 1.0e300
    measured, ineligible, ground_available, sky_available = False, False, True, True
    passages = []

    def passage(first: int, last: int) -> None:
        nonlocal minimum, ground_minimum, sky_minimum, measured, ineligible
        nonlocal ground_available, sky_available
        left = records[first]["sun_elevation_degrees"]
        right = records[last]["sun_elevation_degrees"]
        if min(left, right) > -5.0 or max(left, right) < 2.0:
            return
        plus2 = crossing(records, first, last, 2.0)
        minus5 = crossing(records, first, last, -5.0)
        upper = interpolate(records, plus2, "mean_display_luma")
        ratio = 0.0 if upper <= 0.0 else interpolate(records, minus5, "mean_display_luma") / upper
        ground = band_ratio(records, first, last, plus2, minus5, "ground_band_luma")
        sky = band_ratio(records, first, last, plus2, minus5, "sky_band_luma")
        reason = weather_ineligible_reason(records, first, last, plus2, minus5)
        weather_fields = ("cloud_coverage", "weather_intensity", "storm_intensity", "rain_intensity")
        passages.append({
            "direction": "setting" if left > right else "rising",
            "first_frame": first, "last_frame": last, "whole_frame_ratio": ratio,
            "ground_band_ratio": ground, "sky_band_ratio": sky,
            "weather_eligible": reason is None,
            "weather_ineligible_reason": reason,
            "weather_plus2": {field: interpolate(records, plus2, field) for field in weather_fields},
            "weather_minus5": {field: interpolate(records, minus5, field) for field in weather_fields},
        })
        if reason is not None:
            ineligible = True
            return
        measured = True
        minimum = min(minimum, ratio)
        if sky is None:
            sky_available = False
        else:
            sky_minimum = min(sky_minimum, sky)
        if ground is None:
            ground_available = False
        else:
            ground_minimum = min(ground_minimum, ground)

    # As in Twilight, passages share only turning endpoints: all scans and
    # storage together are O(MAX_VERDICT_FRAMES), including flat segments.
    start, direction = 0, 0
    for index in range(1, len(records)):
        delta = (float(records[index]["sun_elevation_degrees"])
                 - float(records[index - 1]["sun_elevation_degrees"]))
        slope = (delta > 0.0) - (delta < 0.0)
        if slope == 0:
            continue
        if direction != 0 and slope != direction:
            passage(start, index - 1)
            start = index - 1
        direction = slope
    if records:
        passage(start, len(records) - 1)
    ground_measured = measured and ground_available
    sky_measured = measured and sky_available
    # Layer order is the engine's: whole_frame, ground_band, sky_band.
    failed_layers = None
    if measured:
        failed_layers = [layer for layer, below in (
            ("whole_frame", minimum < TWILIGHT_LAYER_LIMIT),
            ("ground_band", ground_measured and ground_minimum < TWILIGHT_LAYER_LIMIT),
            ("sky_band", sky_measured and sky_minimum < TWILIGHT_LAYER_LIMIT)) if below]
    return {"measured": minimum if measured else None,
            "status": ("fail" if measured and minimum < TWILIGHT_LIMIT
                       else "unmeasured" if not measured or ineligible else "pass"),
            "weather_eligible": not ineligible if passages else None,
            "ground_band_ratio": ground_minimum if ground_measured else None,
            "ground_band_below_limit": ground_minimum < TWILIGHT_LIMIT if ground_measured else None,
            "sky_band_ratio": sky_minimum if sky_measured else None,
            "sky_band_below_limit": sky_minimum < TWILIGHT_LAYER_LIMIT if sky_measured else None,
            "failed_layers": failed_layers,
            "passages": passages}


def recompute_moon_night(records: list) -> dict:
    """Mirror CaptureVerdict's MoonNight and Clear."""
    minimum, sky_minimum, ground_minimum = 256.0, 256.0, 256.0
    sky_available, ground_available = True, True
    for frame in records:
        if (frame["sun_elevation_degrees"] < NIGHT_SUN_ELEVATION and frame["moon_illumination"] >= 0.9
                and clear_weather(frame)):
            minimum = min(minimum, float(frame["mean_display_luma"]))
            if frame["sky_band_luma"] is None:
                sky_available = False
            else:
                sky_minimum = min(sky_minimum, float(frame["sky_band_luma"]))
            if frame["ground_band_luma"] is None:
                ground_available = False
            else:
                ground_minimum = min(ground_minimum, float(frame["ground_band_luma"]))
    measured = minimum <= 255.0
    return {"measured": minimum if measured else None,
            "status": ("unmeasured" if not measured else "fail" if minimum < MOON_NIGHT_LIMIT
                       else "pass"),
            "sky_band_min_luma": sky_minimum if measured and sky_available else None,
            "ground_band_min_luma": ground_minimum if measured and ground_available else None}


def recompute_churn(records: list) -> dict:
    """Mirror CaptureVerdict's Churn, including its linear percentile arithmetic."""
    measured, failed = {}, False
    # Four sorts of at most MAX_VERDICT_FRAMES-1 rates: O(N log N) time,
    # O(N) temporary storage, once per report rather than per appended frame.
    for field, bound in CHURN_LIMITS.items():
        rates = []
        exceedances = 0
        for index in range(1, len(records)):
            left, right = records[index - 1], records[index]
            delta = float(right[field]) - float(left[field])
            delta = abs(math.remainder(delta, 360.0) if field == "wind_direction_degrees" else delta)
            minutes = float(right["simulation_tick"] - left["simulation_tick"]) / 1800.0
            rate = delta / minutes
            rates.append(rate)
            exceedances += rate > bound
        if not rates:
            measured[field] = None
            continue
        rates.sort()
        position = float(len(rates) - 1) * 0.9
        lower = int(position)
        upper = min(lower + 1, len(rates) - 1)
        percentile = rates[lower] + (rates[upper] - rates[lower]) * (position - float(lower))
        measured[field] = {"p90": percentile, "exceedances": exceedances}
        failed = failed or (percentile > bound and exceedances >= 3)
    return {"measured": measured,
            "status": "unmeasured" if len(records) < 2 else "fail" if failed else "pass"}


def recompute_defect_checks(records: list) -> dict[str, dict]:
    """Mirror CaptureVerdict's DefectCheck over the validated per-frame flags."""
    checks = {}
    for check_id, specks in (("edge_black_wedge", False), ("bright_specks", True)):
        applicable = evaluated = flagged = 0
        for frame in records:
            # Speck scans apply only to dry frames. An applicable frame without analysis
            # pixels was never scanned, so it leaves the check unmeasured, not clean.
            if specks and not frame_is_dry(frame):
                continue
            applicable += 1
            if frame["analysis_width"] <= 0 or frame["analysis_height"] <= 0:
                continue
            evaluated += 1
            flagged += frame["frame_health_flags"][
                "likely_bright_specks" if specks else "likely_edge_black_wedge"]
        # A flagged frame still fails; otherwise every applicable frame must have been scanned.
        unmeasured = evaluated == 0 or (flagged == 0 and evaluated < applicable)
        checks[check_id] = {
            "measured": None if unmeasured else flagged, "limit": 0,
            "status": "unmeasured" if unmeasured else "fail" if flagged else "pass",
            "unscanned": applicable - evaluated if evaluated else None}
    return checks


def matches_recomputed(reported: object, expected: object) -> bool:
    """Match native JSON encoding, allowing decimal rounding of finite doubles."""
    if type(expected) is float:
        # nlohmann JSON dumps nonfinite derived doubles as null. Frame inputs
        # remain finite; a band ratio can overflow when its denominator is tiny.
        if not math.isfinite(expected):
            return reported is None
        return finite_number(reported) and math.isclose(
            reported, expected, rel_tol=FLOAT_TOLERANCE, abs_tol=FLOAT_TOLERANCE)
    if type(reported) is not type(expected):
        return False
    if type(expected) is dict:
        return (reported.keys() == expected.keys()
                and all(matches_recomputed(reported[key], value) for key, value in expected.items()))
    if type(expected) is list:
        return (len(reported) == len(expected)
                and all(matches_recomputed(left, right) for left, right in zip(reported, expected)))
    return reported == expected


def churn_passes(measured: object, limit: object, frames: int, context: str) -> bool:
    require(type(limit) is dict and set(limit) == set(CHURN_LIMITS)
            and all(finite_number(limit[key]) and limit[key] == value
                    for key, value in CHURN_LIMITS.items()),
            f"{context} limit must equal the engine churn limits")
    require(type(measured) is dict and set(measured) == set(CHURN_LIMITS),
            f"{context} measured must contain exactly the engine churn quantities")
    passed = True
    for key, bound in CHURN_LIMITS.items():
        value = measured[key]
        require(type(value) is dict and set(value) == {"p90", "exceedances"},
                f"{context} measured {key} must contain exactly p90 and exceedances")
        percentile, count = value["p90"], value["exceedances"]
        require(finite_number(percentile) and percentile >= 0,
                f"{context} measured {key} p90 must be a finite non-negative number")
        require(type(count) is int and 0 <= count <= frames - 1,
                f"{context} measured {key} exceedances must be an integer in [0, frames-1]")
        passed = passed and not (percentile > bound and count >= 3)
    return passed


def validate_check_values(check: dict, records: list, anomalous: int, name: str) -> None:
    check_id = check["id"]
    context = f"native verdict {name} check {check_id}"
    measured, limit = check["measured"], check["limit"]
    require(type(check["detail"]) is str, f"{context} detail must be a string")
    require(check["status"] == "pass", f"{context} is not 'pass'")
    recompute = {"twilight_cliff": recompute_twilight,
                 "clear_moon_night_underexposed": recompute_moon_night,
                 "weather_churn": recompute_churn}.get(check_id)
    if recompute is not None:
        expected = recompute(records)
        require(expected["status"] == check["status"] == "pass",
                f"{context} status does not match the frame records ({expected['status']})")
        for field, value in expected.items():
            require(matches_recomputed(check[field], value),
                    f"{context} {field} does not match the frame records")
    if check_id in DEFECT_CHECK_IDS:
        expected = recompute_defect_checks(records)[check_id]
        require(expected.pop("unscanned") in (0, None),
                f"{context} has applicable frames without analysis pixels; it is unmeasured")
        require(expected["measured"] is not None, f"{context} has no evaluated frames")
        require(expected["status"] == check["status"] == "pass",
                f"{context} status does not match the frame records ({expected['status']})")
        require(matches_recomputed(measured, expected["measured"])
                and matches_recomputed(limit, expected["limit"]),
                f"{context} measured and limit do not match the frame records")
        require(check["detail"] == "no flagged frames",
                f"{context} detail must be the engine pass detail")
        passed = True
    elif check_id in OPTIONAL_CHECK_EXTRA_KEYS:
        expected = recompute_band_checks(records).get(check_id)
        require(expected is not None,
                f"{context} has no input in the frame records")
        require(expected["status"] == check["status"] == "pass",
                f"{context} status does not match the frame records ({expected['status']})")
        for field, value in expected.items():
            require(matches_recomputed(check[field], value),
                    f"{context} {field} does not match the frame records")
        passed = True
    elif check_id == "weather_churn":
        passed = churn_passes(measured, limit, len(records), context)
    else:
        bound = {"twilight_cliff": TWILIGHT_LIMIT,
                 "clear_moon_night_underexposed": MOON_NIGHT_LIMIT,
                 "frame_health": FRAME_HEALTH_LIMIT}[check_id]
        require(finite_number(limit) and limit == bound,
                f"{context} limit must equal engine limit {bound}")
        require(finite_number(measured), f"{context} measured must be a finite number")
        if check_id == "frame_health":
            require(type(measured) is int and measured >= 0,
                    f"{context} measured must be a non-negative integer")
            require(measured == anomalous, f"{context} measured must equal flagged frame count")
            passed = measured <= limit
        else:
            require(check_id != "clear_moon_night_underexposed" or 0 <= measured <= 255,
                    f"{context} measured must be in [0, 255]")
            passed = measured >= limit
    require(passed, f"{context} measured values do not pass the engine limit")


def validate_verdict_capture_size(records: object, name: str) -> None:
    width, height = NATIVE_VERDICT_CAPTURE_SIZE
    analysis_width, analysis_height = NATIVE_VERDICT_ANALYSIS_SIZE
    require(type(records) is list and bool(records), f"native verdict {name} has no frame_records")
    for index, frame in enumerate(records):
        require(type(frame) is dict, f"native verdict {name} frame_records[{index}] must be an object")
        actual = (frame.get("analysis_width"), frame.get("analysis_height"))
        require(all(type(value) is int for value in actual) and actual == NATIVE_VERDICT_ANALYSIS_SIZE,
                f"native verdict {name} frame_records[{index}] capture size requires "
                f"{width}x{height} (analysis {analysis_width}x{analysis_height}); "
                f"got analysis {actual[0]}x{actual[1]}")


def validate_verdict(data: bytes, name: str, version: str, commits: tuple[str, ...]) -> None:
    """Require one native luminumbra.verdict.v1 report that passed for this release."""
    try:
        report = parse_json(data, VERDICT_LIMIT)
    except GateError as error:
        raise GateError(f"native verdict {name}: {error}") from error
    require(type(report) is dict, f"native verdict {name} must be a JSON object")
    require(set(report) == VERDICT_KEYS, f"native verdict {name} must contain exactly the engine report fields; "
            f"missing: {sorted(VERDICT_KEYS - set(report))}; unknown: {sorted(set(report) - VERDICT_KEYS)}")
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
    require(frames <= MAX_VERDICT_FRAMES, f"native verdict {name} exceeds {MAX_VERDICT_FRAMES} frames")
    mode = report.get("mode")
    require(type(mode) is str and mode in VERDICT_REQUIRED_CHECK_IDS,
            f"native verdict {name} has an unknown mode")
    weather_pin = report.get("weather_pin")
    require(type(weather_pin) is str and weather_pin in ("clear", "none"),
            f"native verdict {name} weather_pin must be clear or none")
    revision = report.get("rules_revision")
    require(type(revision) is int and revision >= 0,
            f"native verdict {name} rules_revision must be a non-negative integer")
    records = report.get("frame_records")
    require(type(records) is list and len(records) == frames,
            f"native verdict {name} frame_records length must equal frames")
    anomalous = validate_frame_records(records, mode, name)
    # Check structure and identity here; authenticity comes from the reviewed
    # commit of the verdict directory.
    checks = report.get("checks")
    require(type(checks) is list, f"native verdict {name} checks must be an array")
    ids = set()
    for check in checks:
        require(type(check) is dict, f"native verdict {name} check must be an object")
        identifier = check.get("id")
        extra = CHECK_EXTRA_KEYS.get(identifier, frozenset()) if type(identifier) is str else frozenset()
        require(set(check) == VERDICT_CHECK_KEYS | extra,
                f"native verdict {name} check {check.get('id')} must contain exactly the engine check fields")
        check_id = check["id"]
        require(type(check_id) is str and bool(check_id),
                f"native verdict {name} check id must be a non-empty string")
        require(check_id not in ids, f"native verdict {name} has duplicate check id {check_id}")
        ids.add(check_id)
        require(check_id in VERDICT_REQUIRED_CHECK_IDS[mode]
                or (mode == "timelapse" and check_id in OPTIONAL_CHECK_EXTRA_KEYS),
                f"native verdict {name} has unknown check id {check_id} for {mode}")
        if check_id == "twilight_cliff":
            require(type(check["weather_pin"]) is str and check["weather_pin"] == weather_pin,
                    f"native verdict {name} check {check_id} weather_pin does not match the frame records report")
        validate_check_values(check, records, anomalous, name)
    if mode == "timelapse":
        optional = recompute_band_checks(records).keys()
        stale = (ids & OPTIONAL_CHECK_EXTRA_KEYS.keys()) ^ optional
        require(not stale, f"native verdict {name} band checks do not match the frame records: "
                           f"{', '.join(sorted(stale))}")
    missing = VERDICT_REQUIRED_CHECK_IDS[mode] - ids
    require(not missing, f"native verdict {name} is missing required checks: {', '.join(sorted(missing))}")
    validate_verdict_capture_size(records, name)


SMOKE_SCHEMA = "luminumbra.smoke.v2"
SMOKE_PLATFORM_KEYS = ("system", "release", "machine")
SMOKE_STEP_IDS = ("boot-menu", "world-and-time-of-day-sweep", "save", "reload")
SMOKE_RESULTS = frozenset({"pass", "crash", "hang", "nonzero-exit", "unhealthy-frames",
                           "unclean-shutdown", "world-mismatch", "missing-artifact", "internal-error"})
# Retained verdict text can double when JSON-escaped; leave room for frame copies.
SMOKE_LIMIT = 4 * VERDICT_LIMIT
SMOKE_EXPECTED_FRAMES = 97
SMOKE_SUN_SPAN = 90
SMOKE_SLACK_MS = 2000
SMOKE_HASH = re.compile(r"[0-9a-f]{64}")
SMOKE_PHASE_SCHEMA = "luminumbra.persistence_runtime_roundtrip_phase.v1"
# Three fields with at most two lookups each, over at most 97 sweep frames.
SMOKE_FRAME_PATHS = (("simulation_tick",), ("sun_elevation_degrees",), ("frame_health_flags", "anomalous"))


def validate_smoke_platform(host: object) -> None:
    require(type(host) is dict and set(host) == set(SMOKE_PLATFORM_KEYS), "smoke platform keys")
    require(host["system"] == "Windows", "smoke platform requires a Windows host")
    require(all(type(value) is str and 0 < len(value) <= 256 and bool(value.strip())
                for value in host.values()), "smoke platform metadata must be nonempty strings up to 256 characters")


def smoke_frames(records: list, verdict_sha256: str = "") -> dict:
    """Compute summaries from observations, shared by producer and consumer."""
    elevations = [frame["sun_elevation_degrees"] for frame in records]
    return {"count": len(records), "unhealthy": sum(frame["anomalous"] for frame in records),
            "sun_elevation_min": min(elevations) if elevations else None,
            "sun_elevation_max": max(elevations) if elevations else None,
            "verdict_sha256": verdict_sha256, "records": records}


def smoke_frame_records(raw: bytes) -> list:
    """Malformed native frame observations remain an unhealthy, empty measurement."""
    try:
        verdict = parse_json(raw, VERDICT_LIMIT)
        source = verdict["frame_records"]
        require(type(source) is list and len(source) <= SMOKE_EXPECTED_FRAMES, "sweep frames bound")
        records = []
        previous = -1
        for frame in source:
            values = []
            for path in SMOKE_FRAME_PATHS:
                value = frame
                for key in path:
                    value = value[key]
                values.append(value)
            tick, sun, anomalous = values
            require(type(tick) is int and previous < tick <= 2**64 - 1 and type(sun) in (int, float)
                    and -90 <= sun <= 90 and math.isfinite(sun) and type(anomalous) is bool,
                    "sweep frame types/order")
            previous = tick
            records.append({"simulation_tick": tick, "sun_elevation_degrees": sun, "anomalous": anomalous})
        return records
    except (ValueError, KeyError, TypeError):
        return []


def smoke_client_version(identity: dict, version: str) -> str:
    """Check the client's real --version-json display string, including untagged builds.

    EngineVersion adds an implicit dev suffix and git metadata before a release tag
    exists. The numeric core and requested prerelease still identify VERSION.
    """
    require(type(identity) is dict and all(type(identity.get(key)) is str
            for key in ("version", "numeric", "git_sha")), "client.version_json identity")
    core = parse_release_version(version).core
    suffix = version[len(core):] or "-dev"
    display = f"{core}{suffix}+{identity['git_sha']}"
    require(identity["numeric"] == core and identity["version"] in (version, display),
            "client.version does not match version")
    return version


def smoke_step_result(record: dict, index: int) -> str:
    step = record["steps"][index]
    evidence = step["evidence"]
    if evidence["internal_error"]:
        return "internal-error"
    if evidence["timed_out"]:
        return "hang"
    code = step["exit_code"]
    if evidence["crash_files"] or (code is not None and (code < 0 or code >= 0x80000000)):
        return "crash"
    if code != 0:
        return "nonzero-exit"
    shutdown = evidence["shutdown"]
    if not shutdown or shutdown != {"schema": "luminumbra.shutdown.v1",
                                   "complete": True, "jobs_drained": True}:
        return "unclean-shutdown"
    if index == 0 and not evidence["menu_captured"]:
        return "missing-artifact"
    if index == 1:
        try:
            raw = evidence["verdict_json"].encode("utf-8")
            verdict = parse_json(raw, VERDICT_LIMIT)
            validate_verdict(raw, "smoke sweep", record["version"], (record["commit"],))
            frames = record["frames"]
            if (verdict["mode"] != "timelapse" or frames["count"] != SMOKE_EXPECTED_FRAMES
                    or frames["unhealthy"] or frames["sun_elevation_min"] is None
                    or frames["sun_elevation_max"] - frames["sun_elevation_min"] < SMOKE_SUN_SPAN):
                return "unhealthy-frames"
        except (GateError, KeyError, TypeError, ValueError):
            return "unhealthy-frames"
    if index in (2, 3):
        artifact = evidence["phase"]
        phase = "save" if index == 2 else "load"
        if (not artifact or artifact["schema"] != SMOKE_PHASE_SCHEMA or artifact["phase"] != phase
                or re.fullmatch(r"[0-9a-f]{16}", artifact["world_hash"]) is None
                or (index == 2 and not artifact["edited_chunk_ids"])):
            return "missing-artifact"
        if index == 3 and artifact["world_hash"] != record["steps"][2]["evidence"]["phase"]["world_hash"]:
            return "world-mismatch"
    return "pass"


def derive_smoke_result(record: dict) -> str:
    for index, step in enumerate(record["steps"]):
        if step["status"] == "skipped":
            return "missing-artifact"
        result = smoke_step_result(record, index)
        if result != "pass":
            return result
    return "pass"


def validate_smoke_record(data: bytes, name: str, version: str, commits: tuple[str, ...]) -> dict:
    """Validate successful or failed observations; callers decide whether pass is required."""
    report = parse_json(data, SMOKE_LIMIT)

    def keys(value, expected, field):
        require(type(value) is dict and set(value) == set(expected.split()),
                f"smoke {name} {field} keys")

    def utf8(value, field):
        try:
            return value.encode("utf-8")
        except UnicodeError as error:
            raise GateError(f"smoke {field} UTF-8") from error

    def integer(value, field, minimum=0):
        require(type(value) is int and value >= minimum, f"smoke {field} integer")

    def number(value, field, minimum=None):
        require(type(value) in (int, float) and abs(value) <= 2**53 and math.isfinite(value)
                and (minimum is None or value >= minimum), f"smoke {field} finite number")

    keys(report, "schema gate version commit platform result failure time_budget_seconds elapsed_ms client steps frames", "record")
    require(report["schema"] == SMOKE_SCHEMA, "smoke schema")
    require(report["gate"] == GATE_IDS[-1], "smoke gate")
    validate_smoke_platform(report["platform"])
    require(report["version"] == version, "smoke version")
    commit = report["commit"]
    require(type(commit) is str and re.fullmatch(r"[0-9a-f]{40}", commit) is not None
            and commit in {item.lower() for item in commits}, "smoke commit does not match qualified commit")
    require(type(report["result"]) is str and report["result"] in SMOKE_RESULTS, "smoke result")
    require(type(report["failure"]) is str and len(report["failure"]) <= 512, "smoke failure")
    number(report["time_budget_seconds"], "time_budget_seconds", 0.001)
    integer(report["elapsed_ms"], "elapsed_ms")
    client = report["client"]
    keys(client, "name sha256 size version numeric git_sha", "client")
    require(all(type(value) is str for key, value in client.items() if key != "size"), "smoke client strings")
    require(bool(client["name"]), "smoke client.name")
    integer(client["size"], "client.size")
    # Initialization may fail or exhaust the budget before hashing an executable.
    if client["sha256"] or report["result"] not in ("internal-error", "hang"):
        require(client["size"] > 0, "smoke client.size")
        require(SMOKE_HASH.fullmatch(client["sha256"]) is not None, "smoke client.sha256")
    else:
        require(not client["version"] and not client["numeric"] and not client["git_sha"],
                "smoke client identity before hash")
    if client["version"] or report["result"] == "pass":
        require(client["version"] == version, "smoke client.version")
        require(client["numeric"] == parse_release_version(version).core, "smoke client.numeric")
        require(VERDICT_SHA.fullmatch(client["git_sha"]) is not None
                and commit.startswith(client["git_sha"]), "smoke client.git_sha")
    frames = report["frames"]
    keys(frames, "count unhealthy sun_elevation_min sun_elevation_max verdict_sha256 records", "frames")
    require(type(frames["records"]) is list and len(frames["records"]) <= SMOKE_EXPECTED_FRAMES,
            "smoke frames.records bound")
    previous = -1
    for frame in frames["records"]:
        keys(frame, "simulation_tick sun_elevation_degrees anomalous", "frames.records")
        integer(frame["simulation_tick"], "frames.simulation_tick")
        require(frame["simulation_tick"] <= 2**64 - 1, "smoke frames.simulation_tick range")
        require(frame["simulation_tick"] > previous, "smoke frames.simulation_tick order")
        previous = frame["simulation_tick"]
        number(frame["sun_elevation_degrees"], "frames.sun_elevation_degrees")
        require(-90 <= frame["sun_elevation_degrees"] <= 90, "smoke frames.sun_elevation_degrees range")
        require(type(frame["anomalous"]) is bool, "smoke frames.anomalous")
    summary = smoke_frames(frames["records"], frames["verdict_sha256"])
    for field in ("count", "unhealthy"):
        integer(frames[field], f"frames.{field}")
        require(frames[field] == summary[field], f"smoke frames.{field} contradicts records")
    for field in ("sun_elevation_min", "sun_elevation_max"):
        if frames[field] is not None:
            number(frames[field], f"frames.{field}")
        require(frames[field] == summary[field], f"smoke frames.{field} contradicts records")
    require(type(frames["verdict_sha256"]) is str, "smoke frames.verdict_sha256")
    steps = report["steps"]
    require(type(steps) is list and len(steps) == 4, "smoke steps must contain four steps")
    failed = False
    durations = 0
    for index, step in enumerate(steps):
        field = f"steps.{SMOKE_STEP_IDS[index]}"
        keys(step, "id status failure exit_code duration_ms timeout_seconds clean_quit evidence", field)
        require(step["id"] == SMOKE_STEP_IDS[index], f"smoke {field} id/order")
        require(type(step["clean_quit"]) is bool, f"smoke {field}.clean_quit")
        number(step["timeout_seconds"], f"{field}.timeout_seconds", 0.001)
        evidence = step["evidence"]
        extra = ("menu_captured version_json" if index == 0 else "verdict_json" if index == 1 else "phase")
        keys(evidence, "shutdown crash_files timed_out internal_error " + extra, f"{field}.evidence")
        require(type(evidence["timed_out"]) is bool and type(evidence["internal_error"]) is str
                and len(evidence["internal_error"]) <= 512, f"smoke {field}.evidence")
        crash_files = evidence["crash_files"]
        require(type(crash_files) is list and len(crash_files) <= 64
                and all(type(item) is str and item for item in crash_files), f"smoke {field}.crash_files")
        shutdown = evidence["shutdown"]
        if shutdown is not None:
            keys(shutdown, "schema complete jobs_drained", f"{field}.shutdown")
            require(type(shutdown["schema"]) is str and type(shutdown["complete"]) is bool
                    and type(shutdown["jobs_drained"]) is bool, f"smoke {field}.shutdown")
        if index == 0:
            require(type(evidence["menu_captured"]) is bool and type(evidence["version_json"]) is str,
                    "smoke boot-menu evidence")
            require(step["status"] != "pass" or bool(evidence["version_json"]),
                    "smoke client.version_json missing")
            if evidence["version_json"] and report["result"] != "internal-error":
                identity = parse_json(utf8(evidence["version_json"], "client.version_json"), RECORD_LIMIT)
                require(type(identity) is dict, "smoke client.version_json")
                require(smoke_client_version(identity, version) == client["version"]
                        and identity["numeric"] == client["numeric"]
                        and identity["git_sha"] == client["git_sha"], "smoke client identity")
        elif index == 1:
            require(type(evidence["verdict_json"]) is str, "smoke sweep.verdict_json")
            raw = utf8(evidence["verdict_json"], "sweep.verdict_json")
            require(frames["verdict_sha256"] == (hashlib.sha256(raw).hexdigest() if raw else ""),
                    "smoke frames.verdict_sha256 contradicts verdict")
            source = smoke_frame_records(raw)
            require(source == frames["records"], "smoke frames.records contradict verdict")
        elif evidence["phase"] is not None:
            artifact = evidence["phase"]
            keys(artifact, "schema phase world_hash" + (" edited_chunk_ids" if index == 2 else ""), f"{field}.phase")
            require(all(type(artifact[key]) is str for key in ("schema", "phase", "world_hash")),
                    f"smoke {field}.world_hash")
            if index == 2:
                ids = artifact["edited_chunk_ids"]
                require(type(ids) is list and len(ids) <= 65536
                        and all(type(item) is str and re.fullmatch(r"[0-9]{1,20}", item) for item in ids),
                        "smoke save.edited_chunk_ids")
        if failed:
            require(step["status"] == "skipped" and step["failure"] == ""
                    and step["exit_code"] is None and step["duration_ms"] is None
                    and not step["clean_quit"], f"smoke {field} skipped")
            require(not evidence["timed_out"] and not evidence["internal_error"]
                    and not crash_files and shutdown is None, f"smoke {field} skipped evidence")
            require((index != 1 or evidence["verdict_json"] == "")
                    and (index not in (2, 3) or evidence["phase"] is None),
                    f"smoke {field} skipped evidence")
            continue
        require(step["status"] in ("pass", "fail"), f"smoke {field}.status")
        require(step["exit_code"] is None or type(step["exit_code"]) is int, f"smoke {field}.exit_code")
        require(step["exit_code"] is not None or evidence["timed_out"] or evidence["internal_error"],
                f"smoke {field}.exit_code missing")
        integer(step["duration_ms"], f"{field}.duration_ms")
        durations += step["duration_ms"]
        actual = smoke_step_result(report, index)
        require(step["failure"] == ("" if actual == "pass" else actual)
                and step["status"] == ("pass" if actual == "pass" else "fail"),
                f"smoke {field}.failure contradicts {actual}")
        clean = step["exit_code"] == 0 and shutdown == {
            "schema": "luminumbra.shutdown.v1", "complete": True, "jobs_drained": True}
        require(step["clean_quit"] == clean, f"smoke {field}.clean_quit")
        if actual == "pass":
            require(step["duration_ms"] <= step["timeout_seconds"] * 1000 + SMOKE_SLACK_MS,
                    f"smoke {field}.duration_ms exceeds timeout_seconds")
        failed = actual != "pass"
    require(durations <= report["elapsed_ms"], "smoke elapsed_ms less than step durations")
    result = derive_smoke_result(report)
    require(report["result"] == result, "smoke result contradicts steps")
    if result == "pass":
        require(report["failure"] == "", "smoke failure must be empty on pass")
        require(report["elapsed_ms"] <= report["time_budget_seconds"] * 1000 + SMOKE_SLACK_MS,
                "smoke elapsed_ms exceeds time_budget_seconds")
    else:
        first = next(step for step in steps if step["status"] == "fail")
        require(first["id"] in report["failure"] and result in report["failure"], "smoke failure must name step and result")
    return report


@contextmanager
def open_regular_file(path: Path):
    """Refuse links/special files; verify and read one descriptor on both platforms."""
    identity = os.lstat(path)
    require(stat.S_ISREG(identity.st_mode), f"file {path.name} must be a regular file")
    flags = (os.O_RDONLY | getattr(os, "O_BINARY", 0) | getattr(os, "O_NONBLOCK", 0)
             | getattr(os, "O_NOFOLLOW", 0))
    descriptor = os.open(path, flags)
    try:
        opened = os.fstat(descriptor)
        require(stat.S_ISREG(opened.st_mode) and os.path.samestat(identity, opened),
                f"file {path.name} identity changed before read")
        # The descriptor is owned here, including when stream construction fails.
        with os.fdopen(descriptor, "rb", closefd=False) as stream:
            yield stream, opened
    finally:
        os.close(descriptor)


def read_verdict_file(root: Path, name: str, directory_fd: int | None) -> bytes:
    path = root / name if directory_fd is None else name
    options = {} if directory_fd is None else {"dir_fd": directory_fd}
    try:
        before = os.lstat(path, **options)
        require(stat.S_ISREG(before.st_mode), f"native verdict {name} must be a regular file")
        # Nonblocking open prevents a swapped FIFO from hanging the reader.
        flags = (os.O_RDONLY | getattr(os, "O_BINARY", 0) | getattr(os, "O_NOFOLLOW", 0)
                 | getattr(os, "O_NONBLOCK", 0))
        with os.fdopen(os.open(path, flags, **options), "rb") as stream:
            opened = os.fstat(stream.fileno())
            require(stat.S_ISREG(opened.st_mode) and os.path.samestat(before, opened)
                    and os.path.samestat(opened, os.lstat(path, **options)),
                    f"native verdict {name} must remain the same regular file")
            # smoke.json retains sweep frame copies, so it gets the larger smoke bound.
            return stream.read((SMOKE_LIMIT if name == "smoke.json" else VERDICT_LIMIT) + 1)
    except OSError as error:
        raise GateError(f"native verdict {name} is unreadable: {error.strerror or error}") from error


def scan_verdict_names(source: object) -> list[str]:
    """List `.json` names in a directory (path or descriptor), stopping one past the file limit."""
    names: list[str] = []
    with os.scandir(source) as entries:
        for entry in entries:
            if entry.name.endswith(".json"):
                names.append(entry.name)
                if len(names) > VERDICT_FILE_LIMIT:
                    break
    return sorted(names)


class VerdictDirectory(Mapping):
    """Non-caching name -> bytes view of one pinned verdict directory.

    Each lookup reads and returns one file, so a caller that drops the bytes before the
    next lookup holds one payload at a time. Call verify_unchanged() once all reads are
    done: it rejects a directory whose identity or set of `.json` names changed meanwhile.
    """

    def __init__(self, root: Path, root_stat: os.stat_result, directory_fd: int | None,
                 names: list[str]) -> None:
        self._root = root
        self._root_stat = root_stat
        self._directory_fd = directory_fd
        self._names = names

    def __getitem__(self, name: str) -> bytes:
        if name not in self._names:
            raise KeyError(name)
        return read_verdict_file(self._root, name, self._directory_fd)

    def __contains__(self, name: object) -> bool:
        return name in self._names

    def __iter__(self):
        return iter(self._names)

    def __len__(self) -> int:
        return len(self._names)

    def verify_unchanged(self) -> None:
        try:
            require(os.path.samestat(self._root_stat, os.lstat(self._root)),
                    f"native verdict directory changed while reading: {self._root}")
            current = scan_verdict_names(self._root if self._directory_fd is None else self._directory_fd)
            require(current == self._names,
                    f"native verdict directory changed while reading: {self._root}: "
                    f"added={sorted(set(current) - set(self._names))}, "
                    f"removed={sorted(set(self._names) - set(current))}")
        except OSError as error:
            raise GateError(f"native verdict directory is unreadable: {self._root}: "
                            f"{error.strerror or error}") from error


@contextmanager
def open_verdict_directory(directory: object):
    """Pin a real directory and yield a VerdictDirectory over its regular `.json` files."""
    require(directory is not None, "native verdict directory is required (--verdicts)")
    root = Path(directory)
    directory_fd = None
    try:
        root_stat = os.lstat(root)
        require(not stat.S_ISLNK(root_stat.st_mode),
                f"native verdict directory must be a real directory, not a symlink: {root}")
        require(stat.S_ISDIR(root_stat.st_mode), f"native verdict directory is not a directory: {root}")
        # POSIX pins listing and opens to one directory. Other platforms retain
        # lstat/fstat identity checks; DirEntry.stat identity is not portable.
        if os.open in os.supports_dir_fd and os.scandir in os.supports_fd:
            directory_fd = os.open(root, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
            require(os.path.samestat(root_stat, os.fstat(directory_fd)),
                    f"native verdict directory changed while opening: {root}")
        names = scan_verdict_names(root if directory_fd is None else directory_fd)
        require(len(names) <= VERDICT_FILE_LIMIT, "native verdict directory has too many files")
        require(bool(names), f"native verdict directory {root} contains no .json verdict files")
    except BaseException as error:
        if directory_fd is not None:
            os.close(directory_fd)
        if isinstance(error, OSError):
            raise GateError(f"native verdict directory is unreadable: {root}: "
                            f"{error.strerror or error}") from error
        raise
    try:
        yield VerdictDirectory(root, root_stat, directory_fd, names)
    finally:
        if directory_fd is not None:
            os.close(directory_fd)


def read_verdict_directory(directory: object) -> dict[str, bytes]:
    """Read only regular files from a real directory, with bounded file contents.

    This holds every payload at once. Callers that can handle one file at a time should use
    open_verdict_directory instead.
    """
    with open_verdict_directory(directory) as view:
        files = {name: view[name] for name in view}
        view.verify_unchanged()
        return files


def validate_verdict_files(files: Mapping[str, bytes], version: str, commits: tuple[str, ...],
                           *, require_smoke: bool = False) -> list[str]:
    """Require capture verdicts; when requiring smoke, commits[0] is the qualified commit.

    Later commits may identify native captures made after the gate-record-only tag
    change. Smoke still qualifies the underlying build and persistence session.
    """
    require(bool(files), "native verdict files contain no .json verdict files")
    require(len(files) <= VERDICT_FILE_LIMIT, "native verdict directory has too many files")
    verdict_count = 0
    smoke_count = 0
    for name in sorted(files):
        data = files[name]
        schema = parse_json(data, SMOKE_LIMIT)
        if type(schema) is dict and schema.get("schema") == SMOKE_SCHEMA:
            require(name == "smoke.json", "smoke record must be named smoke.json")
            smoke = validate_smoke_record(data, name, version, commits[:1] if require_smoke else commits)
            require(smoke["result"] == "pass", "smoke result is not pass")
            smoke_count += 1
        else:
            require(name != "smoke.json", "smoke.json must contain smoke schema")
            validate_verdict(data, name, version, commits)
            verdict_count += 1
    require(verdict_count > 0, "native verdict directory contains no capture verdicts")
    require(not require_smoke or smoke_count == 1, "native verdict directory requires smoke.json")
    return sorted(files)


def validate_native_verdicts(directory: object, version: str, commits: tuple[str, ...],
                             *, require_smoke: bool = False) -> list[str]:
    """Fail closed unless the directory holds capture verdicts that all pass (and smoke, if required)."""
    return validate_verdict_files(read_verdict_directory(directory), version, commits,
                                  require_smoke=require_smoke)


def validate_evidence(evidence: str, qualified: str, gate_id: str) -> None:
    fields = evidence.strip().split()
    require(len(fields) == 2 and fields[0].lower() == qualified.lower(),
            f"evidence must name qualified_commit and a concrete record: {gate_id}")
    location = fields[1]
    require(RESULT_URL.fullmatch(location) is not None,
            f"evidence record location must be a supported HTTPS URL: {gate_id}")


def required_gate_ids(version: str) -> tuple[str, ...]:
    if parse_release_version(version).core.startswith("1."):
        return (*GATE_IDS, DETERMINISM_GATE)
    return GATE_IDS


def validate_determinism(evidence: object, commit: str) -> None:
    from cross_platform_determinism import validate_bundles

    validate_bundles(evidence, commit.lower())


def validate_record(record: object, version: str) -> str:
    required = required_gate_ids(version)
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
    require(type(gates) is list and len(gates) == len(required),
            "record must contain every pre-publication gate")
    for expected, gate in zip(required, gates):
        require(type(gate) is dict and set(gate) == {"id", "status", "evidence"},
                f"invalid gate entry: {expected}")
        require(type(gate["id"]) is str and gate["id"] == expected,
                f"expected gate in order: {expected}")
        require(type(gate["status"]) is str and gate["status"] == "passed",
                f"gate has not passed: {expected}")
        if expected == DETERMINISM_GATE:
            validate_determinism(gate["evidence"], qualified)
            continue
        require(type(gate["evidence"]) is str and bool(gate["evidence"].strip()),
                f"gate lacks evidence: {expected}")
        validate_evidence(gate["evidence"], qualified, expected)
    return qualified.lower()


def validate_record_template(record: object, version: str) -> None:
    """Check the shape of a not-yet-qualified record committed ahead of the release.

    A template names every gate in order with status "pending", no evidence and no
    qualified commit. It never satisfies validate_record, so it cannot publish anything.
    """
    required = required_gate_ids(version)
    require(type(record) is dict and set(record) == {
        "schema_version", "version", "qualified_commit", "gates",
    }, "record must contain exactly schema_version, version, qualified_commit, gates")
    require(type(record["schema_version"]) is int and record["schema_version"] == 1,
            "unsupported schema_version")
    require(record["version"] == version, "record version does not match release version")
    require(record["qualified_commit"] is None, "a template has no qualified_commit yet")
    gates = record["gates"]
    require(type(gates) is list and len(gates) == len(required),
            "record must contain every pre-publication gate")
    for expected, gate in zip(required, gates):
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
    waiting = []
    for context in contexts:
        name, app_id = context
        run = latest.get(context)
        status = latest_statuses.get(name)
        # Hard failures win over missing or pending requirements, regardless of order.
        require(status is None or status["state"] in ("success", "pending"),
                f"latest required commit status is not SUCCESS: {context}")
        pending_run = (run is not None and run["status"] in ("queued", "in_progress")
                       and run.get("conclusion") is None)
        require(run is None or pending_run or (run["status"] == "completed"
                                               and run.get("conclusion") == "success"),
                f"latest required check is not completed SUCCESS: {context}")
        # Status creators do not prove an App binding: pinned contexts need a run.
        if run is None and (app_id is not None or status is None):
            waiting.append(f"missing required check or status: {context}")
        elif pending_run or (status is not None and status["state"] == "pending"):
            waiting.append(f"required check or status is pending: {context}")
    if waiting:
        raise WaitingForCI(f"waiting for CI on {commit.lower()}: " + "; ".join(waiting))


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


def native_evidence_required(version: str) -> bool:
    """Whether a version needs the full Windows release run (owner decision, 2026-12-23).

    Releases before 1.0.0 ship on CI alone. From 1.0.0, candidates included, the gate
    record, the native verdicts and their provenance are mandatory again.
    """
    parse_release_version(version)
    return int(version.split(".", 1)[0]) >= 1


def native_evidence_waived(root: Path, version: str, commit: str) -> bool:
    """A pre-1.0 commit with neither a record nor verdicts. Partial evidence is never waived."""
    if native_evidence_required(version):
        return False
    return not git(root, "ls-tree", "-z", commit, "--", f"docs/release-gates/v{version}.json",
                   f"docs/release-gates/verdicts/v{version}")


def validate_tag_commit(root: Path, commit: str) -> set[str]:
    """Require the checkout to be the tag commit, on main; return main's history."""
    require(SHA.fullmatch(commit) is not None, "tag commit must be a full 40-hex SHA")
    commit = commit.lower()
    # Use a brace-free peel: MSYS2 runtimes brace-expand argv ("HEAD^{commit}" -> "HEAD^commit").
    require(git(root, "rev-parse", "--verify", "HEAD^0").decode().strip() == commit,
            "checkout does not match tag commit")
    history = main_first_parent_history(root)
    require(commit in history, "tag commit must lie on main first-parent history")
    return history


def git_record_bytes(root: Path, commit: str, version: str) -> bytes:
    """Return the exact bytes of the gate record committed at commit."""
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
    return git(root, "cat-file", "blob", blob)


def validate_committed_notes(root: Path, version: str, commit: str) -> None:
    """Validate the committed regular file, never an untracked checkout substitute."""
    from release_notes import BODY_LIMIT, validate_body

    path = f"docs/release-notes-v{version}.md"
    entry = git(root, "ls-tree", "-z", commit, "--", path)
    require(entry.endswith(b"\0") and entry.count(b"\0") == 1,
            f"missing release notes: add {path} to the qualified commit before cutting the tag")
    metadata, name = entry[:-1].split(b"\t", 1)
    fields = metadata.split()
    require(len(fields) == 3 and fields[0] in (b"100644", b"100755")
            and fields[1] == b"blob" and name == path.encode(),
            f"{path} must be a regular committed file")
    blob = fields[2].decode("ascii")
    # UTF-8 uses at most four bytes per character; bound the read before decoding.
    require(int(git(root, "cat-file", "-s", blob)) <= 4 * BODY_LIMIT,
            f"{path}: release notes body exceeds maximum {BODY_LIMIT} characters")
    try:
        validate_body(git(root, "cat-file", "blob", blob))
    except ValueError as error:
        raise GateError(f"{path}: {error}") from error


def validate_git_record(root: Path, version: str, commit: str) -> str:
    """Validate the committed gate record and return its qualified commit."""
    parse_release_version(version)
    history = validate_tag_commit(root, commit)
    commit = commit.lower()
    record_path = f"docs/release-gates/v{version}.json"
    record = parse_json(git_record_bytes(root, commit, version), RECORD_LIMIT)
    qualified = validate_record(record, version)
    require(qualified in history, "qualified_commit must lie on main first-parent history")
    validate_qualified_tree(root, qualified, commit, record_path)
    return qualified


class GhRunner:
    """Runs `gh`. Tests substitute any object whose run(argv) returns (code, stdout, stderr)."""

    def run(self, argv: list[str]) -> tuple[int, str, str]:
        try:
            result = subprocess.run(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                    check=False, timeout=ATTESTATION_TIMEOUT)
        except subprocess.TimeoutExpired:
            return 124, "", "command timed out"
        except OSError as error:
            return 127, "", str(error)
        return (result.returncode, result.stdout.decode("utf-8", errors="replace"),
                result.stderr.decode("utf-8", errors="replace"))


def attestation_command(subject: str, repository: str, workflow: str,
                        commits: tuple[str, ...]) -> list[str]:
    command = ["gh", "attestation", "verify", subject, "--repo", repository,
               "--signer-workflow", f"{repository}/{workflow}",
               "--cert-oidc-issuer", ATTESTATION_ISSUER,
               "--source-ref", ATTESTATION_TRUSTED_REF,
               "--predicate-type", ATTESTATION_PREDICATE, "--format", "json"]
    if len(commits) == 1:
        command += ["--source-digest", commits[0]]
    return command


def same_repository_url(value: object, repository: str, suffix: str) -> bool:
    """GitHub repository names are case-insensitive; the workflow path and ref are not."""
    prefix = f"https://github.com/{repository}"
    return (type(value) is str and len(value) == len(prefix) + len(suffix)
            and value[:len(prefix)].casefold() == prefix.casefold() and value[len(prefix):] == suffix)


def attestation_matches(result: object, digest: str, repository: str, workflow: str,
                        commits: tuple[str, ...]) -> bool:
    """Exact re-check of one `gh attestation verify --format json` result.

    gh already filters on the flags above. This repeats the identity checks in code so a
    gh that ignores or reorders a flag still cannot make an unrelated attestation count.
    """
    try:
        verification = result["verificationResult"]
        statement = verification["statement"]
        certificate = verification["signature"]["certificate"]
        subjects = statement["subject"]
        return (statement["predicateType"] == ATTESTATION_PREDICATE
                and isinstance(subjects, list)
                and any(isinstance(item, dict) and isinstance(item.get("digest"), dict)
                        and item["digest"].get("sha256") == digest for item in subjects)
                and same_repository_url(certificate["buildSignerURI"], repository,
                                        f"/{workflow}@{ATTESTATION_TRUSTED_REF}")
                and same_repository_url(certificate["sourceRepositoryURI"], repository, "")
                and certificate["sourceRepositoryRef"] == ATTESTATION_TRUSTED_REF
                and isinstance(certificate["sourceRepositoryDigest"], str)
                and certificate["sourceRepositoryDigest"].lower() in {item.lower() for item in commits})
    except (KeyError, TypeError):
        return False


def verify_attestation(runner: object, label: str, name: str, data: bytes, workflow: str,
                       repository: str, commits: tuple[str, ...]) -> None:
    """Refuse unless a verified attestation from this repository's workflow covers exactly data."""
    require(ATTESTATION_REPOSITORY.fullmatch(repository) is not None,
            "attestation repository must be OWNER/REPO")
    digest = hashlib.sha256(data).hexdigest()
    with tempfile.TemporaryDirectory(prefix="gate-attest-") as directory:
        subject = Path(directory) / name
        subject.write_bytes(data)
        code, output, error = runner.run(attestation_command(str(subject), repository, workflow, commits))
    detail = " ".join(error.split())[:ATTESTATION_STDERR_LIMIT]
    require(code != 127, f"attestation verifier unavailable (gh not runnable) for {label}: {detail}")
    require(code != 124, f"attestation verification timed out for {label}")
    require(code == 0, f"no verified attestation for {label}: gh exit {code}: {detail}")
    try:
        results = json.loads(output)
    except ValueError:
        results = None
    require(type(results) is list and bool(results), f"attestation verification returned no result for {label}")
    require(any(attestation_matches(result, digest, repository, workflow, commits) for result in results),
            f"attestation for {label} is not from {workflow} on {ATTESTATION_TRUSTED_REF} "
            f"at the qualified commit for these exact bytes")


def verify_native_provenance(record: bytes, version: str, verdict_files: Mapping[str, bytes],
                             tag_commit: str, qualified: str, repository: str,
                             runner: object | None = None) -> list[str]:
    """Require a verified attestation for the gate record and every native verdict file.

    Content checks prove the bytes are well formed; they cannot prove who produced them.
    The attestation proves this repository's records workflow, running on main at the
    qualified commit, wrote exactly these bytes. Smoke (gate 6) names its commit and client
    SHA-256 inside its attested bytes, which validate_smoke_record already ties to the
    qualified commit, so the attestation binds both. A native capture verdict made after the
    record-only tag change may be attested at the tag commit instead.

    Every byte string verified here must be the same bytes the caller content-validated.
    """
    runner = GhRunner() if runner is None else runner
    record_name = f"v{version}.json"
    verify_attestation(runner, f"gate record {record_name}", record_name, record,
                       RECORD_PRODUCERS["record"], repository, (qualified,))
    verified = [record_name]
    for name in sorted(verdict_files):
        data = verdict_files[name]
        report = parse_json(data, SMOKE_LIMIT)
        smoke = type(report) is dict and report.get("schema") == SMOKE_SCHEMA
        commits = (qualified,) if smoke else tuple(dict.fromkeys((qualified, tag_commit.lower())))
        verify_attestation(runner, f"native verdict {name}", name, data,
                           RECORD_PRODUCERS["smoke" if smoke else "verdict"], repository, commits)
        verified.append(name)
    return verified


def validate_native_provenance(root: Path, version: str, tag_commit: str, qualified: str,
                               verdict_files: Mapping[str, bytes], repository: str,
                               runner: object | None = None) -> list[str]:
    """verify_native_provenance for the gate record committed at tag_commit."""
    return verify_native_provenance(git_record_bytes(root, tag_commit, version), version, verdict_files,
                                    tag_commit, qualified, repository, runner)


def main(argv: list[str] | None = None, runner: object | None = None) -> int:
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
    parser.add_argument("--waiting-exit-code", type=int, choices=(1, 3), default=1,
                        help="use 3 to distinguish pending CI from other refusals")
    parser.add_argument("--verdicts",
                        help="directory of passing native verdicts and required smoke.json")
    args = parser.parse_args(argv)
    try:
        repository_endpoint(args.repository, args.repository_id, "rules/branches/main")
        require(args.rules != "-", "rules must be a file; stdin is reserved for check runs")
        require(args.branch != "-", "branch must be a file; stdin is reserved for check runs")
        require(args.statuses != "-", "statuses must be a file; stdin is reserved for check runs")
        validate_tag_commit(args.repo_root, args.tag_commit)
        validate_committed_notes(args.repo_root, args.version, args.tag_commit)
        if native_evidence_waived(args.repo_root, args.version, args.tag_commit.lower()):
            print(f"release gates: v{args.version} has no Windows release run; not required before 1.0.0",
                  file=sys.stderr)
        else:
            qualified = validate_git_record(args.repo_root, args.version, args.tag_commit)
            verdict_files = read_verdict_directory(args.verdicts)
            validate_verdict_files(verdict_files, args.version, (qualified, args.tag_commit), require_smoke=True)
            # Verify provenance for the very bytes just validated; never re-read the directory.
            validate_native_provenance(args.repo_root, args.version, args.tag_commit.lower(), qualified,
                                       verdict_files, args.repository, runner)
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
        return args.waiting_exit_code if isinstance(error, WaitingForCI) else 1
    print("release gates: PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
