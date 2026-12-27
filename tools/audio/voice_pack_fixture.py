#!/usr/bin/env python3
"""A small synthetic voice pack source for the voice pack tests.

Nothing here is real speech or a real language: the clips are tones with noise, and
every name is a placeholder. The tests build their pack from this, so no test
depends on the shipped content.
"""

from __future__ import annotations

import json
import sys
import wave
from pathlib import Path
from typing import Any

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
import voice_loudness  # noqa: E402

RATE = 48000
CHANNELS = ("c0", "c1", "c2")


def tone(seconds: float, seed: int, target_lufs: float = -24.0, peak_limit_dbfs: float | None = None) -> np.ndarray:
    """Tone plus noise whose dual-mono loudness is `target_lufs` (within 0.01 LU)."""
    rng = np.random.default_rng(seed)
    count = int(seconds * RATE)
    time = np.arange(count) / RATE
    wave_form = np.sin(2 * np.pi * (300 + 40 * seed) * time) * np.hanning(count) + 0.05 * rng.standard_normal(count)
    gain = 0.1
    for _ in range(3):
        pcm = np.round(wave_form * gain * 32767).astype("<i2")
        gain *= 10 ** ((target_lufs - voice_loudness.integrated_lufs(pcm)) / 20)
    pcm = np.round(wave_form * gain * 32767).astype("<i2")
    if peak_limit_dbfs is not None:
        scale = 10 ** (peak_limit_dbfs / 20) * 32768 / max(1, int(np.abs(pcm.astype(np.int32)).max()))
        pcm = np.round(pcm * scale).astype("<i2")
    return pcm


def source_line(clip_id: str, voice: str, mask: str | None, seconds: float, overshoot_s: float = 0.0) -> dict[str, Any]:
    """The renderer-side description of one line; `overshoot_s` pushes times past the audio end."""
    end = seconds + overshoot_s
    return {
        "schema": "performed_line.v1", "id": clip_id, "kind": "line", "voice": voice, "mask": mask,
        "feeling": "f0", "level": 0.9, "distance": 2.2, "gain_db": 2.4,
        "subtitle": {"text": f"caption for {clip_id}", "start_s": 0.1, "end_s": round(end - 0.05, 3)},
        "words": [{"index": 0, "beat": 0, "start_s": 0.2, "end_s": 0.3},
                  {"index": 1, "beat": 1, "start_s": 0.4, "end_s": 0.5}],
        "events": [{"source": "s0", "reason": None, "style": None, "start_s": 0.05, "end_s": 0.15},
                   {"source": "s1", "reason": "r", "style": "st0", "start_s": 0.2, "end_s": round(end, 3)}],
        "mouth": {name: [[0.0, 0.0], [0.25, 0.5], [round(end, 3), 0.2]] for name in CHANNELS},
        "contour": {"hop_ms": 10.0,
                    "pitch_st": [round(0.01 * n, 2) for n in range(int(end * 100) + 1)],
                    "loudness_db": [-20.0 - round(0.01 * n, 2) for n in range(int(end * 100) + 1)]},
    }


def write_sources(folder: Path, overshoot_s: float = 0.0, target_lufs: float = -24.0,
                  peak_limit_dbfs: float | None = None) -> list[str]:
    """Three lines over two voices; returns the clip ids."""
    folder.mkdir(parents=True, exist_ok=True)
    plan = (("line_a", "alpha", "m0", 0.8), ("line_b", "alpha", None, 1.3), ("line_c", "beta", None, 0.6))
    for number, (clip_id, voice, mask, seconds) in enumerate(plan):
        pcm = tone(seconds, number + 1, target_lufs, peak_limit_dbfs)
        with wave.open(str(folder / f"{clip_id}.wav"), mode="wb") as handle:
            handle.setnchannels(1)
            handle.setsampwidth(2)
            handle.setframerate(RATE)
            handle.writeframes(pcm.tobytes())
        (folder / f"{clip_id}.json").write_text(
            json.dumps(source_line(clip_id, voice, mask, seconds, overshoot_s)), encoding="utf-8")
    return [item[0] for item in plan]
