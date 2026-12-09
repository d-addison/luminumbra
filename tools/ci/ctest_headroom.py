#!/usr/bin/env python3
"""Warn on CTest timeout headroom; refuse results consuming at least 80 percent."""

import argparse
import contextlib
import importlib.util
import json
import math
import os
from pathlib import Path
import re
import stat
import sys


RESULT = re.compile(
    r"^(?:\d{4}-\d\d-\d\dT[\d:.]+Z\s+)?\s*(?:\d+/\d+\s+)?"
    r"Test\s+#\d+:\s+(?P<name>\S.*?)\s+\.+\s*"
    r"(?P<status>Passed|\*\*\*Timeout|(?:\*\*\*)?Failed)\s+"
    r"(?P<seconds>\S+)\s+sec\s*$")
RESULT_START = re.compile(r"^(?:\d{4}-\d\d-\d\dT[\d:.]+Z\s+)?\s*(?:\d+/\d+\s+)?Test\s+#\d+:")


@contextlib.contextmanager
def input_text(path):
    # Open before checking, and refuse devices/FIFOs without a blocking read.
    descriptor = os.open(path, os.O_RDONLY | getattr(os, "O_NONBLOCK", 0) | getattr(os, "O_BINARY", 0))
    with os.fdopen(descriptor, encoding="utf-8-sig") as stream:
        if not stat.S_ISREG(os.fstat(stream.fileno()).st_mode):
            raise ValueError("nonregular input file: " + str(path))
        yield stream


@contextlib.contextmanager
def output_text(path):
    # Verify the open handle before truncating; never block on an output FIFO.
    descriptor = os.open(path, os.O_WRONLY | os.O_CREAT | getattr(os, "O_NONBLOCK", 0)
                         | getattr(os, "O_BINARY", 0), 0o666)
    with os.fdopen(descriptor, "w", encoding="utf-8", newline="\n") as stream:
        if not stat.S_ISREG(os.fstat(stream.fileno()).st_mode):
            raise ValueError("nonregular output file: " + str(path))
        stream.truncate(0)
        yield stream


def unique_object(pairs):
    result = {}
    for key, value in pairs:
        if key in result:
            raise ValueError("duplicate JSON key: " + key)
        result[key] = value
    return result


def positive(value):
    if isinstance(value, bool) or not isinstance(value, (int, float)) or value <= 0:
        raise ValueError("timeout must be a finite positive number")
    try:
        finite = math.isfinite(value)
    except OverflowError:
        finite = False
    if not finite:
        raise ValueError("timeout must be a finite positive number")
    return value


def timeout_map(document, default):
    positive(default)
    if not isinstance(document, dict) or not isinstance(document.get("tests"), list) or not document["tests"]:
        raise ValueError("empty or malformed CTest inventory")
    result = {}
    for test in document["tests"]:
        if not isinstance(test, dict) or not isinstance(test.get("name"), str) or not test["name"]:
            raise ValueError("malformed CTest test name")
        name = test["name"]
        if name in result:
            raise ValueError("duplicate CTest test name: " + name)
        properties = test.get("properties", [])
        if not isinstance(properties, list):
            raise ValueError("malformed CTest properties: " + name)
        timeout = default
        seen = set()
        for prop in properties:
            if (not isinstance(prop, dict) or not isinstance(prop.get("name"), str)
                    or "value" not in prop or prop["name"] in seen):
                raise ValueError("malformed or duplicate CTest property: " + name)
            seen.add(prop["name"])
            if prop["name"] == "TIMEOUT":
                timeout = positive(prop["value"])
        result[name] = timeout
    return result


def check(lines, timeouts, timings=None):
    failures = []
    count = 0
    for line in lines:
        match = RESULT.fullmatch(line.rstrip("\r\n"))
        if match is None:
            if RESULT_START.match(line) and re.search(r"\.+\s*(?:Passed|(?:\*\*\*)?Failed|\*\*\*Timeout)\b", line):
                raise ValueError("partial or malformed CTest result line")
            continue
        count += 1
        name, status = match["name"], match["status"]
        seconds = float(match["seconds"])
        if not math.isfinite(seconds) or seconds < 0:
            raise ValueError("invalid CTest duration: " + name)
        if seconds == 0:
            seconds = 0.0  # Canonicalize signed zero for byte-stable JSON.
        timeout = timeouts.get(name)
        ratio = seconds / timeout if timeout is not None else None
        if ratio is not None and not math.isfinite(ratio):
            raise ValueError("nonfinite CTest duration ratio: " + name)
        if timings is not None:
            # At most one record per parsed result line in the regular log file.
            # Missing metadata remains explicit in the diagnostic JSON as null.
            timings.append(dict(name=name, status=status, seconds=seconds, timeout=timeout, ratio=ratio))
        if timeout is None:
            failures.append(name + ": missing timeout metadata")
            continue
        if status == "***Timeout" or seconds >= timeout * 0.8:
            failures.append(f"{name}: {seconds:.2f}s / {timeout:g}s ({seconds / timeout:.1%}) {status}")
    if not count:
        raise ValueError("no CTest result lines")
    return failures


def profile_timeout(profile):
    # Share the runner's profile definition, including its fallback --timeout.
    loader = importlib.util.spec_from_file_location("ctest_shards", Path(__file__).with_name("ctest_shards.py"))
    module = importlib.util.module_from_spec(loader)
    loader.loader.exec_module(module)
    return module.PROFILES[profile][2]


def warning_ratio(value):
    message = "--warn-ratio must be finite, greater than 0, and less than 0.8"
    try:
        ratio = float(value)
    except ValueError as error:
        raise ValueError(message) from error
    if not math.isfinite(ratio) or not 0 < ratio < 0.8:
        raise ValueError(message)
    return ratio


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--log", type=Path, required=True)
    parser.add_argument("--inventory", type=Path, required=True)
    defaults = parser.add_mutually_exclusive_group(required=True)
    defaults.add_argument("--profile", choices=("asan", "gcc", "msvc", "ucrt64"))
    defaults.add_argument("--default-timeout", type=float)
    parser.add_argument("--warn-ratio", default=0.6,
                        help="warn at this fraction of timeout (default: 0.6; must be > 0 and < 0.8)")
    parser.add_argument("--timings-json", type=Path, help="write sorted timing records, including on refusal")
    args = parser.parse_args(argv)
    try:
        warn_ratio = warning_ratio(args.warn_ratio)
    except ValueError as error:
        print("ctest_headroom: " + str(error), file=sys.stderr)
        return 1
    timings, failures = [], []
    refused = False
    try:
        default = profile_timeout(args.profile) if args.profile else positive(args.default_timeout)
        with input_text(args.inventory) as stream:
            timeouts = timeout_map(json.load(stream, object_pairs_hook=unique_object), default)
        with input_text(args.log) as stream:
            failures = check(stream, timeouts, timings)
    except (OSError, UnicodeError, ValueError) as error:
        print("ctest_headroom: " + str(error), file=sys.stderr)
        refused = True
    if args.timings_json is not None:
        try:
            # Ties have the same metadata and ratio; sort keys and LF keep bytes
            # identical across log order, Windows, and POSIX.
            timings.sort(key=lambda entry: (entry["name"], entry["status"], entry["seconds"]))
            with output_text(args.timings_json) as stream:
                json.dump(timings, stream, indent=2, sort_keys=True, allow_nan=False)
                stream.write("\n")
        except (OSError, UnicodeError, ValueError) as error:
            print("ctest_headroom: " + str(error), file=sys.stderr)
            refused = True
    for entry in timings:
        seconds, timeout = entry["seconds"], entry["timeout"]
        if timeout is not None and warn_ratio <= entry["ratio"] and seconds < timeout * 0.8:
            message = (f"ctest_headroom: WARN {entry['name']}: {seconds:.2f}s / {timeout:g}s "
                       f"({entry['ratio']:.1%})")
            print(message)
            if os.environ.get("GITHUB_ACTIONS") == "true":
                escaped = message.replace("%", "%25").replace("\r", "%0D").replace("\n", "%0A")
                print("::warning::" + escaped)
    for failure in failures:
        print("ctest_headroom: " + failure, file=sys.stderr)
    return int(refused or bool(failures))


if __name__ == "__main__":
    raise SystemExit(main())
