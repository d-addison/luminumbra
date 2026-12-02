#!/usr/bin/env python3
"""Refuse draft creation unless qualification syntax and required CI pass."""

from __future__ import annotations

import argparse
import json
import math
import os
from pathlib import Path
import re
import stat
import subprocess
import sys
from typing import Mapping, NamedTuple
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
DEFECT_CHECK_IDS = ("edge_black_wedge", "bright_specks")
VERDICT_REQUIRED_CHECK_IDS = {
    "timelapse": frozenset({"twilight_cliff", "clear_moon_night_underexposed",
                            "weather_churn", "frame_health", *DEFECT_CHECK_IDS}),
    "survey": frozenset({"frame_health", *DEFECT_CHECK_IDS}),
}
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
    "water_above_horizon": frozenset({"max_above_horizon_triangles"}),
    "water_near_vertical": frozenset(),
}
CHECK_EXTRA_KEYS = {"twilight_cliff": TWILIGHT_EXTRA_KEYS,
                    "clear_moon_night_underexposed": MOON_NIGHT_EXTRA_KEYS,
                    **OPTIONAL_CHECK_EXTRA_KEYS}
VERDICT_LIMIT = 16 * 1024 * 1024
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
WATER_TRIANGLE_LIMIT = 0
TWILIGHT_LAYER_LIMIT = 0.40
CHURN_LIMITS = {"wind_strength": 1.0, "wind_direction_degrees": 90.0,
                "cloud_coverage": 0.5, "weather_intensity": 1.0}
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
# Mirror FrameHealth.h's FrameHealthThresholds for the edge-black and bright-speck defects.
EDGE_BLACK_MIN_FRACTION = 2e-5
EDGE_BLACK_MAX_FRACTION = 0.02
EDGE_BLACK_MIN_RING_LUMA = 0.10
SPECK_MIN_LUMA = 0.6
SPECK_FLAG_PER_MEGAPIXEL = 8.0
EDGE_BLACK_KEYS = frozenset({"pixels", "fraction", "bbox", "ring_luma", "touches"})
EDGE_BLACK_TOUCH_KEYS = frozenset({"left", "right", "top", "bottom"})
BRIGHT_SPECK_KEYS = frozenset({"count", "per_megapixel", "brightest_luma", "evaluated"})
INT32_MAX = (1 << 31) - 1
UINT64_MAX = (1 << 64) - 1
HORIZON_GLOW_KEYS = frozenset({"judged", "excess_rgb", "excess_luma", "chroma_ratio",
                               "peak_column_fraction"})
WATER_MESH_KEYS = frozenset({"above_horizon_triangles", "tilted_above_horizon_triangles",
                             "near_vertical_triangles", "triangles", "unaudited_chunks"})
FRAME_KEYS = frozenset(FRAME_NUMBER_BOUNDS) | {
    "simulation_tick", "frame_health", "frame_health_flags", "ground_band_luma",
    "sky_band_luma", "horizon_row_step_excess", "horizon_bright_band_excess",
    "horizon_glow", "water_mesh_horizon", "analysis_width", "analysis_height",
    "edge_black", "bright_specks"}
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


def finite_number(value: object) -> bool:
    """JSON booleans are not numbers; huge integers must also fail closed."""
    try:
        return type(value) in (int, float) and math.isfinite(value)
    except OverflowError:
        return False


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
    """Mirror ValidWater; a produced pass verdict never carries unaudited chunks."""
    if water is None:
        return
    require(type(water) is dict and set(water) == WATER_MESH_KEYS
            and all(type(value) is int and 0 <= value <= (1 << 64) - 1 for value in water.values()),
            f"{context} water_mesh_horizon must be null or contain exactly the engine uint64 counts")
    require(water["tilted_above_horizon_triangles"] <= water["above_horizon_triangles"]
            <= water["triangles"] and water["near_vertical_triangles"] <= water["triangles"],
            f"{context} water_mesh_horizon counts are inconsistent")
    require(water["unaudited_chunks"] == 0,
            f"{context} water_mesh_horizon has unaudited chunks")


def validate_defects(frame: dict, context: str) -> None:
    """Mirror ValidDefects and the writer's flag derivations for one frame record."""
    width, height = frame["analysis_width"], frame["analysis_height"]
    edge, specks, flags = frame["edge_black"], frame["bright_specks"], frame["frame_health_flags"]
    require(type(width) is int and type(height) is int
            and 0 <= width <= INT32_MAX and 0 <= height <= INT32_MAX,
            f"{context} analysis_width and analysis_height must be non-negative int32 integers")
    require(type(edge) is dict and set(edge) == EDGE_BLACK_KEYS
            and type(edge["touches"]) is dict and set(edge["touches"]) == EDGE_BLACK_TOUCH_KEYS
            and all(type(value) is bool for value in edge["touches"].values()),
            f"{context} edge_black must contain exactly the engine edge fields")
    require(type(specks) is dict and set(specks) == BRIGHT_SPECK_KEYS
            and type(specks["evaluated"]) is bool,
            f"{context} bright_specks must contain exactly the engine speck fields")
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
    evaluated = (frame["weather_intensity"] <= 0 and frame["rain_intensity"] <= 0
                 and frame["storm_intensity"] <= 0)
    require(specks["evaluated"] == evaluated
            and flags["likely_edge_black_wedge"] == (pixels != 0)
            and flags["likely_bright_specks"] == (evaluated and rate >= SPECK_FLAG_PER_MEGAPIXEL),
            f"{context} defect flags do not match the defect measurements")


def validate_frame_records(records: list, mode: str, name: str) -> int:
    anomalous = 0
    previous_tick = -1
    for index, frame in enumerate(records):
        context = f"native verdict {name} frame_records[{index}]"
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
        validate_horizon_glow(frame["horizon_glow"], context)
        validate_water_mesh(frame["water_mesh_horizon"], context)
        require(type(frame["frame_health"]) is str and len(frame["frame_health"]) <= 512,
                f"{context} frame_health must be a string of at most 512 characters")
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
    # CaptureVerdict's Interpolate (also used by CrossingWeather and GroundRatio).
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
    """Mirror CaptureVerdict's Twilight and GroundRatio on validated records."""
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


def recompute_band_checks(records: list) -> dict[str, dict]:
    """Mirror CaptureVerdict's AppendBandChecks; a check exists only if a frame carries its input."""
    glow_input = step_input = water_input = False
    glow_measured = step_measured = False
    glow_max = step_max = bright_max = -math.inf
    chroma_max = 0.0
    achromatic = 0
    first_flagged = None
    above = tilted = vertical = 0
    for index, frame in enumerate(records):
        glow = frame["horizon_glow"]
        step = frame["horizon_row_step_excess"]
        glow_input = glow_input or glow is not None
        step_input = step_input or step is not None
        if frame["sun_elevation_degrees"] < NIGHT_SUN_ELEVATION:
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
                if frame["horizon_bright_band_excess"] is not None:
                    bright_max = max(bright_max, float(frame["horizon_bright_band_excess"]))
        water = frame["water_mesh_horizon"]
        if water is not None:
            water_input = True
            above = max(above, water["above_horizon_triangles"])
            tilted = max(tilted, water["tilted_above_horizon_triangles"])
            vertical = max(vertical, water["near_vertical_triangles"])
    checks = {}
    if glow_input:
        checks["predawn_glow"] = {
            "measured": glow_max if glow_measured else None, "limit": HORIZON_GLOW_LIMIT,
            "status": ("unmeasured" if not glow_measured
                       else "fail" if glow_max > HORIZON_GLOW_LIMIT else "pass"),
            "achromatic_frames": achromatic,
            "max_chroma_ratio": chroma_max if glow_measured else None,
            "first_flagged_frame": first_flagged}
    if step_input:
        checks["night_horizon_row_step"] = {
            "measured": step_max if step_measured else None, "limit": HORIZON_ROW_STEP_LIMIT,
            "status": ("unmeasured" if not step_measured
                       else "fail" if step_max > HORIZON_ROW_STEP_LIMIT else "pass"),
            "bright_band_max_excess": bright_max if math.isfinite(bright_max) else None}
    if water_input:
        checks["water_above_horizon"] = {
            "measured": tilted, "limit": WATER_TRIANGLE_LIMIT,
            "status": "fail" if tilted > WATER_TRIANGLE_LIMIT else "pass",
            "max_above_horizon_triangles": above}
        checks["water_near_vertical"] = {
            "measured": vertical, "limit": WATER_TRIANGLE_LIMIT,
            "status": "fail" if vertical > WATER_TRIANGLE_LIMIT else "pass"}
    return checks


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
        evaluated = flagged = 0
        for frame in records:
            if specks and not frame["bright_specks"]["evaluated"]:
                continue
            evaluated += 1
            flagged += frame["frame_health_flags"][
                "likely_bright_specks" if specks else "likely_edge_black_wedge"]
        checks[check_id] = {
            "measured": flagged if evaluated else None, "limit": 0,
            "status": "unmeasured" if not evaluated else "fail" if flagged else "pass"}
    return checks


def matches_recomputed(reported: object, expected: object) -> bool:
    """Match the engine's JSON types exactly, except finite floating measurements."""
    if type(expected) is float:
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
            require(measured == anomalous, f"{context} measured must equal anomalous frame count")
            passed = measured <= limit
        else:
            require(check_id != "clear_moon_night_underexposed" or 0 <= measured <= 255,
                    f"{context} measured must be in [0, 255]")
            passed = measured >= limit
    require(passed, f"{context} measured values do not pass the engine limit")


def validate_verdict(data: bytes, name: str, version: str, commits: tuple[str, ...]) -> None:
    """Require one native luminumbra.verdict.v1 report that passed for this release."""
    try:
        report = parse_json(data, VERDICT_LIMIT)
    except GateError as error:
        raise GateError(f"native verdict {name}: {error}") from error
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
            return stream.read(VERDICT_LIMIT + 1)
    except OSError as error:
        raise GateError(f"native verdict {name} is unreadable: {error.strerror or error}") from error


def read_verdict_directory(directory: object) -> dict[str, bytes]:
    """Read only regular files from a real directory, with bounded file contents."""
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
        listing = []
        with os.scandir(root if directory_fd is None else directory_fd) as entries:
            for entry in entries:
                if entry.name.endswith(".json"):
                    listing.append(entry.name)
                    require(len(listing) <= VERDICT_FILE_LIMIT, "native verdict directory has too many files")
        require(bool(listing), f"native verdict directory {root} contains no .json verdict files")
        files = {name: read_verdict_file(root, name, directory_fd) for name in sorted(listing)}
        require(os.path.samestat(root_stat, os.lstat(root)),
                f"native verdict directory changed while reading: {root}")
        return files
    except OSError as error:
        raise GateError(f"native verdict directory is unreadable: {root}: {error.strerror or error}") from error
    finally:
        if directory_fd is not None:
            os.close(directory_fd)


def validate_verdict_files(files: Mapping[str, bytes], version: str, commits: tuple[str, ...]) -> list[str]:
    require(bool(files), "native verdict files contain no .json verdict files")
    require(len(files) <= VERDICT_FILE_LIMIT, "native verdict directory has too many files")
    for name in sorted(files):
        validate_verdict(files[name], name, version, commits)
    return sorted(files)


def validate_native_verdicts(directory: object, version: str, commits: tuple[str, ...]) -> list[str]:
    """Fail closed unless the directory holds at least one .json file and all of them pass."""
    return validate_verdict_files(read_verdict_directory(directory), version, commits)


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
