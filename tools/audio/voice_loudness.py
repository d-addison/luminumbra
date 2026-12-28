#!/usr/bin/env python3
"""Loudness of a mono clip as the engine measures it.

Mirrors Luminumbra::Client::Audio::KWeightingFilter, WindowLoudness and
IntegratedLoudness in src/luminumbra_client/audio/LoudnessMeter.h (ITU-R BS.1770-4
at 48 kHz: 400 ms blocks, 100 ms hop, absolute gate -70 LUFS, relative gate
-10 LU; a clip shorter than one block counts as padded with silence).

A voice clip is mono. The pack reads it as the same signal on both channels of a
stereo pair (power counted twice, as for a centred source), which is how the -24 LUFS
target is meant. The engine's own clip store reads a mono clip on one channel, so it
reports 10 * log10(2) = 3.0103 LU lower than the value stored in a pack.
"""

from __future__ import annotations

import math
from typing import Sequence

import numpy as np

SAMPLE_RATE = 48000
BLOCK_FRAMES = 19200
HOP_FRAMES = 4800
SILENCE_LUFS = -120.0


def _power_to_lufs(power: float) -> float:
    return -0.691 + 10.0 * math.log10(power) if power > 1e-12 else SILENCE_LUFS


def k_weighted_power_prefix(samples: Sequence[float]) -> list[float]:
    """Running sum of the squared K-weighted signal; element i is the sum over the first i samples."""
    z0 = z1 = z2 = z3 = 0.0
    total = 0.0
    prefix = [0.0]
    append = prefix.append
    for x in samples:
        shelf = 1.53512485958697 * x + z0
        z0 = -2.69169618940638 * x + 1.69065929318241 * shelf + z1
        z1 = 1.19839281085285 * x - 0.73248077421585 * shelf
        y = shelf + z2
        z2 = -2.0 * shelf + 1.99004745483398 * y + z3
        z3 = shelf - 0.99007225036621 * y
        total += y * y
        append(total)
    return prefix


def integrated_lufs(pcm: np.ndarray) -> float:
    """Gated programme loudness of mono int16 samples, read as dual mono."""
    if pcm.size == 0:
        return SILENCE_LUFS
    prefix = k_weighted_power_prefix((pcm.astype(np.float64) / 32768.0).tolist())
    frames = pcm.size
    prefix = [2.0 * value for value in prefix]
    if frames <= BLOCK_FRAMES:
        blocks = [_power_to_lufs(prefix[-1] / BLOCK_FRAMES)]
    else:
        blocks = [_power_to_lufs((prefix[start + BLOCK_FRAMES] - prefix[start]) / BLOCK_FRAMES)
                  for start in range(0, frames - BLOCK_FRAMES + 1, HOP_FRAMES)]

    def gated(gate: float) -> float:
        kept = [10.0 ** ((value + 0.691) / 10.0) for value in blocks if value > gate]
        return _power_to_lufs(sum(kept) / len(kept)) if kept else SILENCE_LUFS

    ungated = gated(-70.0)
    return SILENCE_LUFS if ungated <= SILENCE_LUFS else gated(ungated - 10.0)


def sample_peak_dbfs(pcm: np.ndarray) -> float:
    peak = int(np.abs(pcm.astype(np.int32)).max()) if pcm.size else 0
    return 20.0 * math.log10(peak / 32768.0) if peak else SILENCE_LUFS
