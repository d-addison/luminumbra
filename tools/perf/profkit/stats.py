"""Small statistics helpers (stdlib only)."""

from __future__ import annotations

import math
import random
import statistics
from typing import Sequence


def percentile(values: Sequence[float], fraction: float) -> float:
    """Nearest rank over the sorted values; the convention of docs/performance.md."""
    if not values:
        return 0.0
    ordered = sorted(values)
    rank = max(1, math.ceil(fraction * len(ordered)))
    return float(ordered[min(rank, len(ordered)) - 1])


def median(values: Sequence[float]) -> float:
    return float(statistics.median(values)) if values else 0.0


def mad(values: Sequence[float]) -> float:
    """Median absolute deviation, scaled to match a standard deviation for normal data."""
    if not values:
        return 0.0
    centre = median(values)
    return 1.4826 * median([abs(value - centre) for value in values])


def distribution(values: Sequence[float]) -> dict[str, float]:
    return {"count": len(values), "p50": percentile(values, 0.50), "p95": percentile(values, 0.95),
            "p99": percentile(values, 0.99), "max": float(max(values)) if values else 0.0,
            "mean": float(statistics.fmean(values)) if values else 0.0}


def sign_test_p(positive: int, negative: int) -> float:
    """Two-sided exact sign test; ties are dropped by the caller."""
    n = positive + negative
    if n == 0:
        return 1.0
    k = min(positive, negative)
    tail = sum(math.comb(n, i) for i in range(k + 1)) / 2 ** n
    return min(1.0, 2 * tail)


def bootstrap_interval(values: Sequence[float], level: float = 0.95, rounds: int = 4000,
                       seed: int = 1) -> tuple[float, float]:
    """Percentile bootstrap of the median. Seeded, so the same data gives the same interval."""
    if not values:
        return (0.0, 0.0)
    rng = random.Random(seed)
    n = len(values)
    centres = sorted(median([values[rng.randrange(n)] for _ in range(n)]) for _ in range(rounds))
    low = centres[int(((1 - level) / 2) * rounds)]
    high = centres[min(rounds - 1, int((1 - (1 - level) / 2) * rounds))]
    return (low, high)
