#!/usr/bin/env python3
"""Check elapsed job time against its existing deadline; never extend timeouts."""

import argparse
import math
from pathlib import Path
import sys
import time

MAX_JOB_TIME_SHARE = 0.8


def check(elapsed_seconds, timeout_minutes):
    for value in (elapsed_seconds, timeout_minutes):
        if isinstance(value, bool) or not isinstance(value, (int, float)) or not math.isfinite(value):
            raise ValueError("job timing must be finite numeric values")
    if elapsed_seconds < 0 or timeout_minutes <= 0:
        raise ValueError("elapsed time must be nonnegative and timeout positive")
    return elapsed_seconds >= timeout_minutes * 60 * MAX_JOB_TIME_SHARE


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--start-file", type=Path, required=True)
    parser.add_argument("--timeout-minutes", type=float, required=True)
    parser.add_argument("--qualification", choices=("true", "false"), required=True)
    args = parser.parse_args(argv)
    try:
        elapsed = time.time() - float(args.start_file.read_text(encoding="utf-8"))
        exceeded = check(elapsed, args.timeout_minutes)
        message = (f"job_headroom: {elapsed:.0f}s / {args.timeout_minutes:g}m; "
                   f"limit {MAX_JOB_TIME_SHARE:.0%}. Shard work to restore headroom.") if exceeded else None
    except (OSError, ValueError) as error:
        message = "job_headroom: " + str(error)
    if message:
        strict = args.qualification == "true"
        print(f"::{'error' if strict else 'warning'}::{message}", file=sys.stderr)
        return int(strict)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
