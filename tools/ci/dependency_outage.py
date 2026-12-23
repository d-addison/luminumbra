#!/usr/bin/env python3
"""Classify a failed dependency log without suppressing its exit status."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import sys


SIGNATURES = {
    "image": r"CI image pull failed for ghcr\.io/",
    "apt": r"Failed to fetch\s+\S+.*?\b(?:403|404|5\d\d)\b|Temporary failure resolving",
    "pip": r"\b(?:NewConnectionError|ConnectionError|HTTPError)\b|Could not fetch URL.*connection",
    "pacman": r"failed (?:retrieving file|to retrieve some files|to download)|error:.*download library error",
    "git": r"Could not resolve host|RPC failed",
}


def classify(log):
    for source, pattern in SIGNATURES.items():
        if re.search(pattern, log, re.IGNORECASE):
            return source
    return None


def report(source):
    message = f"external dependency outage ({source}), not a code failure"
    print(message, file=sys.stderr)
    if summary := os.environ.get("GITHUB_STEP_SUMMARY"):
        try:
            with open(summary, "a", encoding="utf-8") as stream:
                print(message, file=stream)
        except OSError as error:
            print(error, file=sys.stderr)


def run(command):
    """Stream output and use the same source priority as a complete log scan."""
    matches = set()
    with subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                          text=True, encoding="utf-8", errors="replace") as process:
        for line in process.stdout:
            print(line, end="", flush=True)
            if source := classify(line):
                matches.add(source)
    if process.returncode:
        if matches:
            report(next(source for source in SIGNATURES if source in matches))
        raise subprocess.CalledProcessError(process.returncode, command)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    args = parser.parse_args()
    if source := classify(args.log.read_text(encoding="utf-8", errors="replace")):
        report(source)
    sys.exit(1)
