#!/usr/bin/env python3
"""Validate cache evidence before comparing runtime boot captures."""

import argparse
import json
import math
import os
from pathlib import Path
import stat
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from gl_renderer import require_hardware_gl_renderer


CAPTURE_SCHEMA = "luminumbra.runtime_boot.v3"
COMPARISON_SCHEMA = "luminumbra.runtime_boot_comparison.v1"
CACHE_FIELDS = (
    "state", "reason", "formats", "hits", "misses", "rejects", "stores",
    "skip_zero_length", "skip_too_large", "skip_short_write",
    "skip_unlisted_format", "skip_write_failed", "skip_exception",
)
PERCENTILES = ("p50", "p95", "p99")
# Bound both the initial file size and the actual read if the file grows.
MAX_CAPTURE_BYTES = 16 * 1024 * 1024


def load_capture(directory):
    """Open once, verify the descriptor, then read at most 16 MiB plus one byte."""
    path = Path(directory) / "runtime_boot.json"
    flags = os.O_RDONLY | getattr(os, "O_BINARY", 0) | getattr(os, "O_NONBLOCK", 0)
    descriptor = os.open(path, flags)
    try:
        metadata = os.fstat(descriptor)
        if not stat.S_ISREG(metadata.st_mode):
            raise ValueError("runtime_boot.json must be a regular file")
        if metadata.st_size > MAX_CAPTURE_BYTES:
            raise ValueError("runtime_boot.json exceeds 16 MiB")
        stream = os.fdopen(descriptor, "rb")
        descriptor = None
        with stream:
            payload = stream.read(MAX_CAPTURE_BYTES + 1)
    finally:
        if descriptor is not None:
            os.close(descriptor)
    if len(payload) > MAX_CAPTURE_BYTES:
        raise ValueError("runtime_boot.json exceeds 16 MiB")
    capture = json.loads(payload)
    if not isinstance(capture, dict):
        raise ValueError("capture must be a JSON object")
    schema = capture.get("schema")
    if schema == "luminumbra.runtime_boot.v1":
        raise ValueError("schema v1 predates shader cache recording")
    if schema == "luminumbra.runtime_boot.v2":
        raise ValueError("schema v2 predates gl_renderer recording")
    if schema != CAPTURE_SCHEMA:
        raise ValueError(f"schema must be {CAPTURE_SCHEMA}")
    renderer = require_hardware_gl_renderer(capture)
    cache = capture.get("shader_cache")
    if not isinstance(cache, dict):
        raise ValueError("missing or malformed shader_cache object")
    for field in CACHE_FIELDS:
        if field not in cache:
            raise ValueError(f"shader_cache missing field {field}")
        value = cache[field]
        if field == "state":
            if value not in ("enabled", "disabled", "unprobed"):
                raise ValueError("shader_cache.state must be enabled, disabled or unprobed")
        elif field == "reason":
            if not isinstance(value, str):
                raise ValueError("shader_cache.reason must be a string")
        elif type(value) is not int or value < 0:
            raise ValueError(f"shader_cache.{field} must be a non-negative integer")
    timings = capture.get("frame_time_ms")
    if not isinstance(timings, dict):
        raise ValueError("missing or malformed frame_time_ms object")
    for field in PERCENTILES:
        value = timings.get(field)
        if (type(value) not in (int, float) or value < 0 or value > sys.float_info.max
                or not math.isfinite(value)):
            raise ValueError(f"frame_time_ms.{field} must be a finite non-negative number")
    return {
        "gl_renderer": renderer,
        "shader_cache": {field: cache[field] for field in CACHE_FIELDS},
        "frame_time_ms": {field: timings[field] for field in PERCENTILES},
    }


def evaluate(captures):
    refusals = []
    for role, capture in captures.items():
        cache = capture["shader_cache"]
        details = (f"shader cache state={cache['state']} reason={cache['reason']} "
                   f"formats={cache['formats']}")
        code = None
        reason = None
        if role == "warm":
            if cache["state"] != "enabled":
                code = "warm_cache_inactive"
                reason = (f"warm capture: {details}; nothing was cached, "
                          "so this is not a warm run")
            elif cache["hits"] == 0:
                code = "warm_no_hits"
                reason = f"warm capture: {details} hits=0; no cached programs were loaded"
        elif role == "fill" and cache["stores"] == 0:
            code = "fill_no_stores"
            reason = f"fill capture: {details} stores=0; no programs were stored"
        if code is not None:
            refusals.append({"role": role, "code": code, "reason": reason})
    verdict = {
        "schema": COMPARISON_SCHEMA,
        "verdict": "refused" if refusals else "pass",
        "refusals": refusals,
        "captures": captures,
    }
    if not refusals and "cold" in captures and "warm" in captures:
        ratios = {}
        for field in PERCENTILES:
            cold = captures["cold"]["frame_time_ms"][field]
            warm = captures["warm"]["frame_time_ms"][field]
            ratio = cold / warm if warm else None
            ratios[field] = round(ratio, 4) if ratio is not None and math.isfinite(ratio) else None
        verdict["comparison"] = ratios
    return verdict


def human_line(message):
    # JSON strings may contain line breaks or escaped surrogate code points.
    return " ".join(message.splitlines()).encode("ascii", errors="backslashreplace").decode("ascii")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    for role in ("cold", "fill", "warm"):
        parser.add_argument(f"--{role}", metavar="DIR")
    parser.add_argument("--json", action="store_true", dest="as_json")
    args = parser.parse_args(argv)
    if all(getattr(args, role) is None for role in ("cold", "fill", "warm")):
        parser.error("at least one of --cold, --fill or --warm is required")
    captures = {}
    for role in ("cold", "fill", "warm"):
        directory = getattr(args, role)
        if directory is None:
            continue
        try:
            captures[role] = load_capture(directory)
        except (OSError, ValueError, OverflowError, RecursionError) as error:
            print(human_line(f"{role} capture: {error}"), file=sys.stderr)
            return 2
    verdict = evaluate(captures)
    if args.as_json:
        print(json.dumps(verdict, allow_nan=False))
    else:
        for role, capture in captures.items():
            cache = capture["shader_cache"]
            timings = capture["frame_time_ms"]
            print(human_line(f"{role}: state={cache['state']} reason={cache['reason']} "
                             f"formats={cache['formats']} hits={cache['hits']} "
                             f"stores={cache['stores']} frame_time_ms={timings}"))
        for refusal in verdict["refusals"]:
            print(human_line("REFUSED: " + refusal["reason"]))
        if not verdict["refusals"]:
            print("OK")
    return 1 if verdict["refusals"] else 0


if __name__ == "__main__":
    sys.exit(main())
