#!/usr/bin/env python3
"""Fits a voice mask's runtime filter from pairs of renderings of the same words (slice 9 of #3055).

A mask can be played two ways (docs/audio-voice-packs.md): as its own rendered clips, or as the base
rendering run through the engine's runtime filter. The filter has three numbers, stated per voice and
mask in voices.json under `mask_filters`:

  pitch_ratio  playback rate: slows and darkens together, like a slower tape
  lowpass_hz   cutoff of the engine's one-pole low-pass (20000 = open)
  gain_db      level offset

Those numbers are fitted here, not typed: give pairs of (base, masked) mono 48 kHz 16 bit WAV files
of the same words with the same acting. The fit is
  pitch_ratio = total base frames / total masked frames,
  then the cutoff and gain that bring the resampled base's third-octave spectrum closest to the
  masked one's (least squares in dB, one-pole magnitude as the engine's filter has it).
`verify` then runs the emulation (resample, one-pole magnitude, gain) on each base clip and compares it
with its masked partner: duration within 5 % and spectral centroid within 15 %. Only numpy is used.

  voice_mask_fit.py --voice ID --mask ID --pair base.wav masked.wav [--pair ...] [--into voices.json]
Exit 0: fitted and verified; 1: the filter does not reproduce the masked clips within tolerance (or the
numbers are outside the allowed ranges); 2: bad input.
"""
from __future__ import annotations

import argparse
import json
import math
import sys
from pathlib import Path
from typing import Any

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
import voice_export  # noqa: E402
import voice_pack  # noqa: E402

SAMPLE_RATE = voice_pack.SAMPLE_RATE
DURATION_TOLERANCE = 0.05
CENTROID_TOLERANCE = 0.15
MAX_PAIRS = 256
MAX_FRAMES = 60 * SAMPLE_RATE
FRAME = 2048
BAND_LOW_HZ, BAND_HIGH_HZ = 100.0, 16000.0
BANDS_PER_OCTAVE = 3
BAND_FLOOR_DB = 60.0  # bands this far under the loudest are noise: not fitted
CANDIDATES = 400  # cutoffs tried, log spaced, plus "open"


class FitError(Exception):
    pass


def one_pole_power(freqs: np.ndarray, cutoff_hz: float) -> np.ndarray:
    """|H|^2 of the engine's one-pole low-pass (SoundSynth.h OnePoleStep) at `cutoff_hz`."""
    if cutoff_hz >= voice_pack.FILTER_LOWPASS_HZ[1]:
        return np.ones_like(freqs)
    keep = math.exp(-2.0 * math.pi * cutoff_hz / SAMPLE_RATE)
    step = 1.0 - keep
    omega = 2.0 * math.pi * freqs / SAMPLE_RATE
    return step * step / (1.0 - 2.0 * keep * np.cos(omega) + keep * keep)


def unit_float(samples: np.ndarray) -> np.ndarray:
    """16 bit PCM as floats in -1..1; float input is taken as already so."""
    return samples.astype(np.float64) / 32768.0 if samples.dtype.kind == "i" else samples.astype(np.float64)


def resample(samples: np.ndarray, ratio: float) -> np.ndarray:
    """Plays `samples` at `ratio` times the speed (linear interpolation); returns floats in -1..1."""
    count = max(1, int(len(samples) / ratio))
    return np.interp(np.arange(count) * ratio, np.arange(len(samples)), unit_float(samples))


def power_spectrum(samples: np.ndarray) -> np.ndarray:
    """Mean power per bin of Hann windowed frames of FRAME samples, hop FRAME/2, in bounded memory."""
    x = unit_float(samples)
    if len(x) < FRAME:
        x = np.pad(x, (0, FRAME - len(x)))
    window = np.hanning(FRAME)
    starts = np.arange(0, len(x) - FRAME + 1, FRAME // 2)
    total = np.zeros(FRAME // 2 + 1)
    for first in range(0, len(starts), 128):
        batch = starts[first:first + 128]
        frames = np.stack([x[s:s + FRAME] for s in batch]) * window
        total += (np.abs(np.fft.rfft(frames, axis=1)) ** 2).sum(axis=0)
    return total / len(starts)


def _freqs() -> np.ndarray:
    return np.fft.rfftfreq(FRAME, 1.0 / SAMPLE_RATE)


def centroid_hz(power: np.ndarray) -> float:
    freqs = _freqs()
    keep = freqs >= 50.0
    return float((freqs[keep] * power[keep]).sum() / max(power[keep].sum(), 1e-30))


def _bands() -> tuple[np.ndarray, np.ndarray]:
    count = int(round(math.log2(BAND_HIGH_HZ / BAND_LOW_HZ) * BANDS_PER_OCTAVE))
    edges = BAND_LOW_HZ * 2.0 ** (np.arange(count + 1) / BANDS_PER_OCTAVE)
    centres = np.sqrt(edges[:-1] * edges[1:])
    return edges, centres


def band_db(power: np.ndarray) -> np.ndarray:
    edges, _ = _bands()
    freqs = _freqs()
    out = np.empty(len(edges) - 1)
    for i in range(len(out)):
        inside = (freqs >= edges[i]) & (freqs < edges[i + 1])
        out[i] = 10.0 * math.log10(power[inside].sum() + 1e-30)
    return out


def _check_pairs(pairs: list[tuple[np.ndarray, np.ndarray]]) -> None:
    if not 1 <= len(pairs) <= MAX_PAIRS:
        raise FitError(f"need 1..{MAX_PAIRS} pairs")
    for base, masked in pairs:
        if not 0 < len(base) <= MAX_FRAMES or not 0 < len(masked) <= MAX_FRAMES:
            raise FitError(f"each clip must be 1..{MAX_FRAMES} frames")


def fit_mask_filter(pairs: list[tuple[np.ndarray, np.ndarray]]) -> dict[str, float]:
    """The three numbers that make the base clips of `pairs` sound like their masked partners."""
    _check_pairs(pairs)
    ratio = sum(len(b) for b, _ in pairs) / sum(len(m) for _, m in pairs)
    base_power = sum(power_spectrum(resample(b, ratio)) for b, _ in pairs)
    masked_power = sum(power_spectrum(m) for _, m in pairs)
    base_db, masked_db = band_db(base_power), band_db(masked_power)
    _, centres = _bands()
    use = base_db > base_db.max() - BAND_FLOOR_DB
    if use.sum() < 4:
        raise FitError("the base clips have too few bands above the noise floor to fit")
    wanted = (masked_db - base_db)[use]
    best: tuple[float, float, float] | None = None
    for cutoff in list(np.geomspace(voice_pack.FILTER_LOWPASS_HZ[0], voice_pack.FILTER_LOWPASS_HZ[1], CANDIDATES)):
        shape = 10.0 * np.log10(one_pole_power(centres[use], float(cutoff)))
        gain = float(np.mean(wanted - shape))
        cost = float(np.sum((wanted - shape - gain) ** 2))
        if best is None or cost < best[0] - 1e-9:
            best = (cost, float(cutoff), gain)
    assert best is not None
    _, cutoff, gain = best
    return {"pitch_ratio": round(ratio, 4), "lowpass_hz": round(cutoff, 1), "gain_db": round(gain, 2)}


def verify_mask_filter(pairs: list[tuple[np.ndarray, np.ndarray]], filt: dict[str, float]) -> list[str]:
    """What is wrong with `filt` on `pairs`: ranges, then duration and spectral centroid per pair."""
    _check_pairs(pairs)
    problems = []
    for name, (low, high) in (("pitch_ratio", voice_pack.FILTER_PITCH_RATIO),
                              ("lowpass_hz", voice_pack.FILTER_LOWPASS_HZ),
                              ("gain_db", voice_pack.FILTER_GAIN_DB)):
        if not low <= filt[name] <= high:
            problems.append(f"{name} {filt[name]} is outside {low}..{high}")
    freqs = _freqs()
    for number, (base, masked) in enumerate(pairs):
        played = resample(base, filt["pitch_ratio"])
        duration_error = abs(len(played) - len(masked)) / len(masked)
        if duration_error > DURATION_TOLERANCE:
            problems.append(f"pair {number}: duration is {duration_error:.1%} off (limit {DURATION_TOLERANCE:.0%})")
        emulated = power_spectrum(played) * one_pole_power(freqs, filt["lowpass_hz"])
        wanted = centroid_hz(power_spectrum(masked))
        centroid_error = abs(centroid_hz(emulated) - wanted) / wanted
        if centroid_error > CENTROID_TOLERANCE:
            problems.append(f"pair {number}: spectral centroid is {centroid_error:.1%} off (limit {CENTROID_TOLERANCE:.0%})")
    return problems


def _merge_into(path: Path, voice: str, mask: str, filt: dict[str, float]) -> None:
    document = voice_pack.load_json(path)
    for entry in document.get("voices", []):
        if isinstance(entry, dict) and entry.get("id") == voice:
            if mask not in entry.get("masks", []):
                raise FitError(f"voice {voice!r} does not declare mask {mask!r}")
            entry.setdefault("mask_filters", {})[mask] = filt
            break
    else:
        raise FitError(f"{path.name} has no voice {voice!r}")
    findings = voice_pack.validate_voice_set(document)
    if findings:
        raise FitError("; ".join(str(f) for f in findings))
    path.write_text(json.dumps(document, indent=2) + "\n", encoding="utf-8")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--voice", required=True)
    parser.add_argument("--mask", required=True)
    parser.add_argument("--pair", nargs=2, action="append", required=True, metavar=("BASE_WAV", "MASKED_WAV"))
    parser.add_argument("--into", type=Path, help="voices.json to write the fitted numbers into")
    args = parser.parse_args(argv)
    try:
        pairs = [(voice_export.read_wav(Path(b)), voice_export.read_wav(Path(m))) for b, m in args.pair]
        filt = fit_mask_filter(pairs)
        problems = verify_mask_filter(pairs, filt)
        print(json.dumps({"voice": args.voice, "mask": args.mask, "filter": filt}))
        for problem in problems:
            print(f"problem: {problem}", file=sys.stderr)
        if problems:
            return 1
        if args.into is not None:
            _merge_into(args.into, args.voice, args.mask, filt)
    except (FitError, voice_export.ExportError, OSError, ValueError) as error:
        print(f"error: {error}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
