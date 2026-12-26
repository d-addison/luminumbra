"""Step boundaries: from the engine's step markers when present, else inferred from the samples.

Markers (core/StepMarker.h) give each simulation step an exact start, end and thread CPU time.
Without them the only evidence is the gaps in a thread's samples: a paced loop sleeps between
steps, so a gap means "between steps". That is weaker (a step that overruns its slot has no gap)
and every document says which source it used.
"""

from __future__ import annotations

import bisect
import re
from dataclasses import dataclass
from typing import Iterable, Sequence

from .perfscript import Sample


@dataclass
class Step:
    pid: int
    tid: int
    label: str
    index: int
    start_ns: int
    end_ns: int
    cpu_ns: int | None  # None: unknown (inferred steps, or a platform without a thread clock)

    @property
    def wall_ns(self) -> int:
        return self.end_ns - self.start_ns


# A marker line is accepted only when every field is plausible. A line that two writers tore and
# merged (digits of one number from one process, the rest from another) still has eight fields and
# parses as integers, so the shape alone does not catch it; these bounds do. They are far outside
# anything a real step can reach and are deliberately generous, so a real line is never refused.
_LABEL = re.compile(r"[A-Za-z0-9_.:+\-]{1,64}\Z")
MAX_ID = 2 ** 22                     # a pid or tid: Linux's hard ceiling for kernel.pid_max (the header writes 0 elsewhere)
MAX_INDEX = (1 << 62) - 1            # WorldClock::kTickLimit is exclusive
MAX_STEP_WALL_NS = 24 * 3600 * 10 ** 9   # a step longer than a day is a damaged number
CPU_SLACK_NS = 1_000_000             # the thread clock is read just outside the steady clock's window; a real line has been seen 12 % over under load


def _plausible(pid: int, tid: int, label: str, index: int, start: int, end: int, cpu: int) -> bool:
    if not (0 <= pid <= MAX_ID and 0 <= tid <= MAX_ID and 0 <= index <= MAX_INDEX):
        return False
    if not _LABEL.match(label):
        return False
    if start < 0 or end < start or end - start > MAX_STEP_WALL_NS:
        return False
    # CPU time used by one thread inside the step cannot exceed the step's wall time by much (twice
    # it plus 1 ms, because the two clocks are read at slightly different moments); 0 means "no
    # thread clock" and is allowed. A merged number is orders of magnitude off, not 12 % off.
    return 0 <= cpu <= (end - start) * 2 + CPU_SLACK_NS


def read_markers_checked(
    lines: Iterable[str], *, require_newline: bool = False
) -> tuple[list[Step], int]:
    """Return steps and a refusal count. Only file records need a terminator."""
    found: list[Step] = []
    refused = 0
    for raw in lines:
        text = raw.rstrip("\r\n")
        if not text.strip():
            continue
        # A truncated CPU value can still be a plausible number.
        if require_newline and not raw.endswith("\n"):
            refused += 1
            continue
        parts = text.split("\t")
        if len(parts) != 8 or parts[0] != "step":
            refused += 1
            continue
        try:
            pid, tid, index, start, end, cpu = (int(parts[i]) for i in (1, 2, 4, 5, 6, 7))
        except ValueError:
            refused += 1
            continue
        if not _plausible(pid, tid, parts[3], index, start, end, cpu):
            refused += 1
            continue
        found.append(Step(pid, tid, parts[3], index, start, end, cpu if cpu > 0 else None))
    return found, refused


def read_markers(lines: Iterable[str]) -> list[Step]:
    return read_markers_checked(lines)[0]


def read_marker_file_checked(path) -> tuple[list[Step], int]:
    with open(path, "r", encoding="utf-8", errors="replace", newline="") as handle:
        return read_markers_checked(handle, require_newline=True)


def read_marker_file(path) -> list[Step]:
    return read_marker_file_checked(path)[0]


def main_steps(steps: Sequence[Step], pid: int | None = None) -> list[Step]:
    """The steps of the busiest (pid, tid, label) series, ordered by start."""
    groups: dict[tuple[int, int, str], list[Step]] = {}
    for step in steps:
        if pid is None or step.pid == pid:
            groups.setdefault((step.pid, step.tid, step.label), []).append(step)
    if not groups:
        return []
    best = max(groups.values(), key=len)
    # A label that wraps another one on the same thread (a guest's `session_apply_tick` around its
    # `server_tick`) is the step the player sees, so prefer the wider series when it is nearly as
    # frequent.
    own = (best[0].pid, best[0].tid)
    best_wall = sum(step.wall_ns for step in best)
    for key, group in groups.items():
        if (key[0], key[1]) == own and group is not best and len(group) * 2 >= len(best):
            wall = sum(step.wall_ns for step in group)
            if wall > best_wall:
                best, best_wall = group, wall
    return sorted(best, key=lambda step: step.start_ns)


def infer_steps(samples: Sequence[Sample], gap_factor: float = 1.6) -> list[Step]:
    """Busy runs of the busiest thread: samples closer together than gap_factor sampling periods."""
    by_thread: dict[int, list[Sample]] = {}
    for sample in samples:
        by_thread.setdefault(sample.tid, []).append(sample)
    if not by_thread:
        return []
    tid = max(by_thread, key=lambda key: len(by_thread[key]))
    series = sorted(by_thread[tid], key=lambda sample: sample.time_ns)
    period = max((sample.period_ns for sample in series), default=0)
    if period <= 0 and len(series) > 1:
        gaps = sorted(b.time_ns - a.time_ns for a, b in zip(series, series[1:]))
        period = gaps[len(gaps) // 2]
    limit = int(period * gap_factor)
    runs: list[Step] = []
    first = last = series[0]
    for sample in series[1:]:
        if sample.time_ns - last.time_ns > limit:
            runs.append(Step(first.pid, tid, "busy-run", len(runs) + 1, first.time_ns,
                             last.time_ns + period, None))
            first = sample
        last = sample
    runs.append(Step(first.pid, tid, "busy-run", len(runs) + 1, first.time_ns,
                     last.time_ns + period, None))
    return runs


class Assigner:
    """Finds the step a sample falls in (same thread, start <= time <= end)."""

    def __init__(self, steps: Sequence[Step]):
        self._by_thread: dict[int, tuple[list[int], list[Step]]] = {}
        grouped: dict[int, list[Step]] = {}
        for step in steps:
            grouped.setdefault(step.tid, []).append(step)
        for tid, items in grouped.items():
            items.sort(key=lambda step: step.start_ns)
            self._by_thread[tid] = ([step.start_ns for step in items], items)

    def find(self, sample: Sample) -> Step | None:
        entry = self._by_thread.get(sample.tid)
        if not entry:
            return None
        starts, items = entry
        at = bisect.bisect_right(starts, sample.time_ns) - 1
        if at >= 0 and sample.time_ns <= items[at].end_ns:
            return items[at]
        return None


MIN_SLOW_FOR_PERIOD = 3   # two gaps at least; with few gaps the report says how few (a hint, not a finding)


def period_of(indices: Sequence[int]) -> dict | None:
    """If the slow steps recur at one spacing, say so: {"every": N, "agreement": fraction}."""
    ordered = sorted(indices)
    gaps = [b - a for a, b in zip(ordered, ordered[1:]) if b > a]
    if len(ordered) < MIN_SLOW_FOR_PERIOD or len(gaps) < 2:
        return None
    counts: dict[int, int] = {}
    for gap in gaps:
        counts[gap] = counts.get(gap, 0) + 1
    gap, hits = max(counts.items(), key=lambda item: (item[1], -item[0]))
    agreement = hits / len(gaps)
    if gap < 2 or agreement < 0.7:   # gap 1 = neighbouring steps: one slow stretch, not a hitch that comes back
        return None
    return {"every": gap, "agreement": round(agreement, 3), "observed_gaps": len(gaps), "method": "gaps"}


def period_of_steps(slow: Sequence["Step"]) -> dict | None:
    """`period_of` for steps in time order. A run that restarts its step numbering (a second pass of
    the same world) does not make a gap; only increasing indices do.

    Gaps are fragile when a few unrelated slow steps are mixed in (each one breaks two gaps), so a
    second method asks "do most slow steps share one remainder of the index modulo P?" and the better
    of the two answers is kept. Both need 70 % agreement.
    """
    ordered = sorted(slow, key=lambda step: step.start_ns)
    if len(ordered) < MIN_SLOW_FOR_PERIOD:
        return None   # a handful of slow steps agree by chance
    gaps = [b.index - a.index for a, b in zip(ordered, ordered[1:]) if b.index > a.index]
    if len(gaps) < 2:
        return None
    counts: dict[int, int] = {}
    for gap in gaps:
        counts[gap] = counts.get(gap, 0) + 1
    gap, hits = max(counts.items(), key=lambda item: (item[1], -item[0]))
    # Neighbouring steps (gap 1) are one slow stretch, not a hitch that comes back; no period is reported for them.
    best = {"every": gap, "agreement": hits / len(gaps) if gap > 1 else 0.0, "observed_gaps": len(gaps), "method": "gaps"}
    residue = _period_by_residue(ordered)
    if residue and residue["agreement"] > best["agreement"]:
        best = residue
    if best["agreement"] < 0.7:
        return None
    best["agreement"] = round(best["agreement"], 3)
    return best


def _period_by_residue(ordered: Sequence["Step"], longest: int = 64) -> dict | None:
    """The largest P from 4 to `longest` for which at least 70 % of the slow steps have the same index modulo P (needs 10 slow steps, so that chance agreement is rare)."""
    indices = [step.index for step in ordered]
    if len(indices) < 10:
        return None
    span = max(indices) - min(indices)
    found = None
    for period in range(4, longest + 1):
        if span < 3 * period:
            break
        tally: dict[int, int] = {}
        for index in indices:
            tally[index % period] = tally.get(index % period, 0) + 1
        agreement = max(tally.values()) / len(indices)
        if agreement >= 0.7:
            found = {"every": period, "agreement": agreement, "observed_gaps": len(indices) - 1, "method": "phase"}
    return found


def describe_pattern(pattern: dict, unit: str) -> str:
    """The recurring-hitch clause of the text reports: the spacing, what agreed, and how few observations it rests on."""
    if pattern.get("method") == "phase":
        basis = f"{100 * pattern['agreement']:.0f} % of the {pattern.get('observed_gaps', 0) + 1} slow {unit} fall on the same position of a {pattern['every']}-{unit[:-1]} cycle"
    else:
        basis = f"{100 * pattern['agreement']:.0f} % of {pattern.get('observed_gaps', '?')} gaps agree"
    if pattern.get("observed_gaps", 99) < 5:
        basis += "; only a few observations, a hint and not a finding"
    return f"recur every {pattern['every']} {unit} ({basis})"
