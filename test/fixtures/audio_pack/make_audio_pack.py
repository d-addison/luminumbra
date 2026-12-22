#!/usr/bin/env python3
"""Generate deterministic synthetic WAV payloads for the public audio pack fixture.

The repository keeps binary audio files out of Git. Tests and local checks run
this helper to materialize tiny 0.05 s, 48 kHz, mono PCM16 sine-tone and
impulse WAV fixtures alongside the checked-in JSON manifests.
"""

from __future__ import annotations

import argparse
import math
import shutil
import struct
import wave
from pathlib import Path
from typing import Sequence


SAMPLE_RATE = 48000
CHANNELS = 1
SAMPLE_WIDTH = 2
DURATION_SECONDS = 0.05
FRAME_COUNT = int(SAMPLE_RATE * DURATION_SECONDS)
MANIFEST_ROOT = Path(__file__).resolve().parent

SYNTHETIC_WAVS: tuple[tuple[str, str, float], ...] = (
    ("samples/ir_clearing.wav", "impulse", 0.0),
    ("samples/tone_440.wav", "sine", 440.0),
    ("samples/tone_wind.wav", "sine", 180.0),
    ("samples/tone_rain.wav", "sine", 620.0),
    ("samples/tone_thunder.wav", "sine", 75.0),
)


def encode_pcm16_wav_bytes(kind: str, frequency_hz: float, *, sample_rate: int = SAMPLE_RATE, frame_count: int = FRAME_COUNT) -> bytes:
    """Build a deterministic mono PCM16 WAV sample buffer in memory."""
    samples: list[int] = []
    if kind == "impulse":
        for index in range(frame_count):
            if index == 0:
                samples.append(24000)
            else:
                decay = math.exp(-index / max(1.0, sample_rate * 0.008))
                samples.append(int(round(4000.0 * decay * math.sin(2.0 * math.pi * 500.0 * index / sample_rate))))
    elif kind == "sine":
        for index in range(frame_count):
            value = 0.25 * math.sin(2.0 * math.pi * frequency_hz * index / sample_rate)
            samples.append(int(round(max(-1.0, min(1.0, value)) * 32767.0)))
    else:
        raise ValueError(f"unsupported synthetic WAV kind '{kind}'")
    return struct.pack(f"<{len(samples)}h", *samples)


def write_wav(path: Path, pcm_bytes: bytes, *, sample_rate: int = SAMPLE_RATE, channels: int = CHANNELS) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    with wave.open(str(path), mode="wb") as stream:
        stream.setnchannels(channels)
        stream.setsampwidth(SAMPLE_WIDTH)
        stream.setframerate(sample_rate)
        stream.writeframes(pcm_bytes)


def materialize_pack(destination: Path) -> Path:
    """Copy the checked-in manifests and write deterministic synthetic WAV files."""
    destination.mkdir(parents=True, exist_ok=True)
    for manifest in sorted(MANIFEST_ROOT.rglob("*.json"), key=lambda item: item.relative_to(MANIFEST_ROOT).as_posix()):
        rel = manifest.relative_to(MANIFEST_ROOT)
        target = destination / rel
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(manifest, target)
    for rel_wav, kind, frequency in SYNTHETIC_WAVS:
        write_wav(destination / rel_wav, encode_pcm16_wav_bytes(kind, frequency))
    return destination


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output_dir", type=Path, help="Directory to populate with the synthetic audio pack")
    args = parser.parse_args(argv)
    materialize_pack(args.output_dir)
    print(f"generated synthetic audio pack: {args.output_dir}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
