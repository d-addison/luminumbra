"""Parse `perf script` text into samples.

The expected recipe is
    perf script --no-inline --show-lost-events -F comm,pid,tid,time,period,ip,sym,dso
which prints one header line per sample and one indented line per stack frame, leaf first:

    server-devel   87735/87735   656708.495654:    4000000
    \t    565497006216 void ns::f(int) (/path/to/binary)
"""

from __future__ import annotations

import re
from dataclasses import dataclass, field
from typing import Iterable, Iterator

from .names import short_name

HEADER = re.compile(r"^(?P<comm>.+?)\s+(?P<pid>\d+)/(?P<tid>\d+)\s+(?P<time>\d+\.\d+):\s*"
                    r"(?P<period>\d+)?\s*$")
LOST = re.compile(r"^(?P<comm>.+?)\s+(?P<pid>\d+)/(?P<tid>\d+)\s+(?P<time>\d+\.\d+):\s+"
                  r"PERF_RECORD_LOST lost (?P<count>\d+)")
# Entry frames every thread of every program has; they only add height to the graph.
BOILERPLATE = ("_start", "__libc_start_main", "__libc_start_call_main")
FRAME = re.compile(r"^\s+(?P<ip>[0-9a-fA-F]+)\s+(?P<rest>.*)$")


@dataclass
class Sample:
    time_ns: int
    pid: int
    tid: int
    comm: str
    period_ns: int
    # Leaf first, as perf prints it: (short name, library file).
    stack: list[tuple[str, str]] = field(default_factory=list)


@dataclass
class Parsed:
    samples: list[Sample] = field(default_factory=list)
    lost: int = 0
    lines: int = 0
    malformed: int = 0


def _seconds_to_ns(text: str) -> int:
    whole, _, fraction = text.partition(".")
    return int(whole) * 1_000_000_000 + int((fraction + "000000000")[:9])


def _frame(rest: str) -> tuple[str, str]:
    rest = rest.rstrip()
    symbol, dso = rest, ""
    if rest.endswith(")"):
        cut = rest.rfind(" (")
        if cut >= 0:
            symbol, dso = rest[:cut], rest[cut + 2:-1]
    return short_name(symbol), dso


def parse(lines: Iterable[str], default_period_ns: int = 0) -> Parsed:
    """Parse the text. Frames of a sample that has no recognisable header are counted, not guessed."""
    result = Parsed()
    current: Sample | None = None
    for raw in lines:
        result.lines += 1
        line = raw.rstrip("\n")
        if not line.strip():
            continue
        if not line[0].isspace():
            lost = LOST.match(line)
            if lost:
                result.lost += int(lost.group("count"))
                current = None
                continue
            header = HEADER.match(line)
            if not header:
                result.malformed += 1
                current = None
                continue
            current = Sample(_seconds_to_ns(header.group("time")),
                             int(header.group("pid")), int(header.group("tid")),
                             header.group("comm").strip(),
                             int(header.group("period") or default_period_ns))
            result.samples.append(current)
        elif current is not None:
            frame = FRAME.match(line)
            if frame:
                entry = _frame(frame.group("rest"))
                if not entry[0].startswith(BOILERPLATE):
                    current.stack.append(entry)
            else:
                result.malformed += 1
    return result


def parse_file(path, default_period_ns: int = 0) -> Parsed:
    with open(path, "r", encoding="utf-8", errors="replace") as handle:
        return parse(handle, default_period_ns)


def lost_fraction(parsed: Parsed) -> float:
    total = len(parsed.samples) + parsed.lost
    return parsed.lost / total if total else 0.0


def iter_roots_first(sample: Sample) -> Iterator[tuple[str, str]]:
    return reversed(sample.stack)


def without(parsed: Parsed, functions: Iterable[str]) -> tuple[Parsed, int]:
    """The samples whose stack does not contain any of `functions` (short names), and how many were dropped.

    Used to look past a known dominant cost: `profile.py report --exclude NAME` answers "and what
    is the rest of the time spent on?" without a second recording.
    """
    wanted = set(functions)
    kept = [sample for sample in parsed.samples if not any(frame[0] in wanted for frame in sample.stack)]
    result = Parsed()
    result.samples = kept
    result.lost = parsed.lost
    result.malformed = parsed.malformed
    result.lines = parsed.lines
    return result, len(parsed.samples) - len(kept)
