#!/usr/bin/env python3
"""Refuse CTest results that consume at least 80 percent of their timeout."""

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


def check(lines, timeouts):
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
        if name not in timeouts:
            failures.append(name + ": missing timeout metadata")
            continue
        seconds = float(match["seconds"])
        if not math.isfinite(seconds) or seconds < 0:
            raise ValueError("invalid CTest duration: " + name)
        timeout = timeouts[name]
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


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--log", type=Path, required=True)
    parser.add_argument("--inventory", type=Path, required=True)
    defaults = parser.add_mutually_exclusive_group(required=True)
    defaults.add_argument("--profile", choices=("asan", "gcc", "msvc", "ucrt64"))
    defaults.add_argument("--default-timeout", type=float)
    args = parser.parse_args(argv)
    try:
        default = profile_timeout(args.profile) if args.profile else positive(args.default_timeout)
        with input_text(args.inventory) as stream:
            timeouts = timeout_map(json.load(stream, object_pairs_hook=unique_object), default)
        with input_text(args.log) as stream:
            failures = check(stream, timeouts)
    except (OSError, UnicodeError, ValueError) as error:
        print("ctest_headroom: " + str(error), file=sys.stderr)
        return 1
    for failure in failures:
        print("ctest_headroom: " + failure, file=sys.stderr)
    return int(bool(failures))


if __name__ == "__main__":
    raise SystemExit(main())
