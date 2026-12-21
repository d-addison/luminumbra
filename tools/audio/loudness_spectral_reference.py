#!/usr/bin/env python3
"""Generate or verify the offline audio loudness and spectral reference fixture.

Mirrors the pure C++20 DSP pipeline in
src/luminumbra_client/audio/OfflineAudioRegression.cpp bit-for-bit using IEEE-754
double and float32 operations so reference fixtures can be verified offline
without hardware audio devices. Overwriting an existing fixture is refused
unless both --confirm-reviewed and a non-empty --reason are supplied.
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass, replace
import json
import math
from pathlib import Path
import struct
import subprocess
import sys
from typing import Sequence

SCHEMA = "luminumbra.audio.loudness_spectral_reference.v1"
SAMPLE_RATE = 48000
CHANNELS = 2
SCENARIO_DURATION_SECONDS = 2.4
SCENARIO_FRAMES = int(SCENARIO_DURATION_SECONDS * SAMPLE_RATE)
FIXED_SEED = 0x4C554D415544494F
REVERB_DELAY_MS = 90.0
REVERB_DELAY_FRAMES = int(REVERB_DELAY_MS * SAMPLE_RATE / 1000.0)
REVERB_MAX_FEEDBACK = 0.85
REVERB_DECAY_HALF = 1.2

WIND_REF_SPEED_MPS = 12.0
WIND_FLOOR = 0.04
REVERB_WET_BOOST = 0.25
REVERB_DECAY_BOOST = 0.60
SPEED_OF_SOUND_MPS = 343.0
THUNDER_REF_DISTANCE_M = 600.0

LOUDNESS_BLOCK_FRAMES = 19200
LOUDNESS_HOP_FRAMES = 4800
ABSOLUTE_GATE_LUFS = -70.0
INTEGRATED_RELATIVE_GATE_LU = -10.0
LRA_RELATIVE_GATE_LU = -20.0
LOW_BAND_CUTOFF_HZ = 250.0
HIGH_BAND_CUTOFF_HZ = 4000.0
MIN_ENERGY_FLOOR = 1.0e-12
MIN_PEAK_FLOOR = 1.0e-6
MIN_LOUDNESS_FLOOR_LUFS = -120.0

MASK64 = 0xFFFFFFFFFFFFFFFF
BUTTERWORTH_Q = 0.7071067811865476

DEFAULT_TOLERANCES = {
    "integrated_lufs": 0.25,
    "short_term_lra_lu": 0.25,
    "band_low_db": 0.25,
    "band_mid_db": 0.25,
    "band_high_db": 0.25,
    "sample_peak_dbfs": 0.25,
}

METRIC_KEYS = tuple(DEFAULT_TOLERANCES.keys())
NEGATIVE_CONTROL_DELTAS = {
    "reverb_wet": {"scenario": "cave", "delta": 0.25},
    "bus_gain": {"scenario": "open", "delta": -0.25},
    "filter_cutoff_hz": {"scenario": "indoor", "delta": 2700.0},
}


def f32(value: float) -> float:
    return struct.unpack("<f", struct.pack("<f", value))[0]


def clamp(value: float, low: float, high: float) -> float:
    return low if value < low else (high if value > high else value)


def clamp01(value: float) -> float:
    return clamp(value, 0.0, 1.0)


class SplitMix64:
    def __init__(self, seed: int) -> None:
        self._state = seed & MASK64

    def next_u64(self) -> int:
        self._state = (self._state + 0x9E3779B97F4A7C15) & MASK64
        z = self._state
        z = ((z ^ (z >> 30)) * 0xBF58476D1CE4E5B9) & MASK64
        z = ((z ^ (z >> 27)) * 0x94D049BB133111EB) & MASK64
        return (z ^ (z >> 31)) & MASK64

    def next_signed_unit(self) -> float:
        bits = self.next_u64() >> 11
        return (float(bits) * (1.0 / 9007199254740992.0)) * 2.0 - 1.0


@dataclass(frozen=True)
class BiquadCoeffs:
    b0: float
    b1: float
    b2: float
    a1: float
    a2: float


class BiquadState:
    __slots__ = ("z1", "z2")

    def __init__(self) -> None:
        self.z1 = 0.0
        self.z2 = 0.0

    def process(self, sample: float, c: BiquadCoeffs) -> float:
        out = c.b0 * sample + self.z1
        self.z1 = c.b1 * sample - c.a1 * out + self.z2
        self.z2 = c.b2 * sample - c.a2 * out
        return out


class PinkNoiseState:
    __slots__ = ("b0", "b1", "b2")

    def __init__(self) -> None:
        self.b0 = 0.0
        self.b1 = 0.0
        self.b2 = 0.0

    def next(self, white: float) -> float:
        self.b0 = 0.99765 * self.b0 + white * 0.0990460
        self.b1 = 0.96300 * self.b1 + white * 0.2965164
        self.b2 = 0.57000 * self.b2 + white * 1.0526913
        return (self.b0 + self.b1 + self.b2 + white * 0.1848) * 0.22


def make_low_pass(cutoff_hz: float, sample_rate: float) -> BiquadCoeffs:
    clamped = clamp(cutoff_hz, 20.0, 0.45 * sample_rate)
    omega = 2.0 * math.pi * clamped / sample_rate
    cs = math.cos(omega)
    sn = math.sin(omega)
    alpha = sn / (2.0 * BUTTERWORTH_Q)
    a0 = 1.0 + alpha
    b0 = (1.0 - cs) * 0.5 / a0
    return BiquadCoeffs(b0, (1.0 - cs) / a0, b0, (-2.0 * cs) / a0, (1.0 - alpha) / a0)


def make_high_pass(cutoff_hz: float, sample_rate: float) -> BiquadCoeffs:
    clamped = clamp(cutoff_hz, 20.0, 0.45 * sample_rate)
    omega = 2.0 * math.pi * clamped / sample_rate
    cs = math.cos(omega)
    sn = math.sin(omega)
    alpha = sn / (2.0 * BUTTERWORTH_Q)
    a0 = 1.0 + alpha
    b0 = (1.0 + cs) * 0.5 / a0
    return BiquadCoeffs(b0, -(1.0 + cs) / a0, b0, (-2.0 * cs) / a0, (1.0 - alpha) / a0)


K_WEIGHT_PRE = BiquadCoeffs(
    1.53512485958697,
    -2.69169618940638,
    1.19839281085285,
    -1.69065929318241,
    0.73248077421585,
)
K_WEIGHT_RLB = BiquadCoeffs(1.0, -2.0, 1.0, -1.99004745483398, 0.99007225036621)


@dataclass(frozen=True)
class ScenarioParams:
    name: str
    seed_salt: int
    distance_label: str = ""
    reverb_wet: float = 0.1
    reverb_dry: float = 0.9
    reverb_decay: float = 0.3
    ambient_volume: float = 1.0
    wind_start_mps: float = 0.0
    wind_end_mps: float = 0.0
    precip_start: float = 0.0
    precip_end: float = 0.0
    storm_start: float = 0.0
    storm_end: float = 0.0
    apply_weather_reverb_shift: bool = False
    enclosed_no_wind: bool = False
    bed_level: float = 0.18
    cave_resonance_level: float = 0.0
    forest_harmonic_level: float = 0.0
    indoor_hum_level: float = 0.0
    filter_cutoff_hz: float = 6500.0
    ambient_bus_gain: float = 1.0
    events_bus_gain: float = 1.0
    sfx_bus_gain: float = 1.0
    master_gain: float = 1.0
    has_thunder: bool = False
    thunder_magnitude: float = 1.0
    thunder_distance_m: float = 0.0
    thunder_onset_seconds: float = 0.20
    thunder_active_seconds: float = 0.65


def compute_thunder_cue_gain(magnitude: float, distance_m: float) -> float:
    if math.isnan(magnitude) or math.isnan(distance_m):
        return 0.0
    return f32(f32(clamp01(magnitude)) / f32(1.0 + f32(max(distance_m, 0.0) / THUNDER_REF_DISTANCE_M)))


def compute_flash_to_bang_seconds(distance_m: float) -> float:
    if math.isnan(distance_m) or distance_m <= 0.0:
        return 0.0
    return f32(f32(distance_m) / f32(SPEED_OF_SOUND_MPS))


def default_scenarios() -> list[ScenarioParams]:
    def thunder(label: str, salt: int, distance_m: float, cutoff_hz: float) -> ScenarioParams:
        return ScenarioParams(
            name="thunder_three_distances",
            distance_label=label,
            seed_salt=salt,
            reverb_wet=0.15,
            reverb_dry=0.85,
            reverb_decay=0.45,
            ambient_volume=1.0,
            wind_start_mps=3.0,
            wind_end_mps=3.0,
            precip_start=0.20,
            precip_end=0.20,
            storm_start=0.20,
            storm_end=0.20,
            apply_weather_reverb_shift=True,
            bed_level=0.06,
            filter_cutoff_hz=cutoff_hz,
            has_thunder=True,
            thunder_magnitude=1.0,
            thunder_distance_m=distance_m,
            thunder_onset_seconds=0.20,
            thunder_active_seconds=0.65,
        )

    return [
        ScenarioParams(
            name="cave",
            seed_salt=101,
            reverb_wet=0.60,
            reverb_dry=0.40,
            reverb_decay=2.50,
            ambient_volume=1.20,
            enclosed_no_wind=True,
            bed_level=0.16,
            cave_resonance_level=0.12,
            filter_cutoff_hz=1400.0,
        ),
        ScenarioParams(
            name="forest",
            seed_salt=202,
            reverb_wet=0.20,
            reverb_dry=0.80,
            reverb_decay=0.80,
            ambient_volume=1.00,
            wind_start_mps=3.5,
            wind_end_mps=3.5,
            bed_level=0.16,
            forest_harmonic_level=0.08,
            filter_cutoff_hz=3200.0,
        ),
        ScenarioParams(
            name="open",
            seed_salt=303,
            reverb_wet=0.10,
            reverb_dry=0.90,
            reverb_decay=0.30,
            ambient_volume=1.00,
            wind_start_mps=2.0,
            wind_end_mps=2.0,
            bed_level=0.18,
            filter_cutoff_hz=6500.0,
        ),
        ScenarioParams(
            name="indoor",
            seed_salt=404,
            reverb_wet=0.30,
            reverb_dry=0.70,
            reverb_decay=1.00,
            ambient_volume=1.00,
            wind_start_mps=3.0,
            wind_end_mps=3.0,
            precip_start=0.15,
            precip_end=0.15,
            bed_level=0.14,
            indoor_hum_level=0.07,
            filter_cutoff_hz=900.0,
        ),
        ScenarioParams(
            name="rain_to_storm",
            seed_salt=505,
            reverb_wet=0.10,
            reverb_dry=0.90,
            reverb_decay=0.30,
            ambient_volume=1.00,
            wind_start_mps=0.6,
            wind_end_mps=11.0,
            precip_start=0.0,
            precip_end=0.85,
            storm_start=0.0,
            storm_end=0.95,
            apply_weather_reverb_shift=True,
            bed_level=0.04,
            filter_cutoff_hz=5200.0,
        ),
        thunder("near", 601, 50.0, 4800.0),
        thunder("mid", 602, 600.0, 1800.0),
        thunder("far", 603, 1800.0, 700.0),
    ]


def _reverb_proxy_from_params(wet: float, dry: float, decay_s: float) -> tuple[float, float, float]:
    w = f32(clamp01(wet))
    d = f32(clamp01(dry))
    decay = f32(max(0.0, decay_s))
    fb = f32(min(REVERB_MAX_FEEDBACK, f32(decay / f32(decay + f32(REVERB_DECAY_HALF)))))
    return (w, d, fb)


def _step_reverb(inp: float, echo: float, wet: float, dry: float, feedback: float) -> tuple[float, float]:
    out = f32(f32(inp * dry) + f32(echo * wet))
    next_echo = f32(inp + f32(echo * feedback))
    return (out, next_echo)


def _energy_to_lufs(mean_square_sum: float) -> float:
    if mean_square_sum <= MIN_ENERGY_FLOOR:
        return MIN_LOUDNESS_FLOOR_LUFS
    return -0.691 + 10.0 * math.log10(mean_square_sum)


def _energy_to_db(mean_square: float) -> float:
    return 10.0 * math.log10(max(mean_square, MIN_ENERGY_FLOOR))


def _percentile_linear(sorted_values: Sequence[float], fraction: float) -> float:
    if not sorted_values:
        return MIN_LOUDNESS_FLOOR_LUFS
    if len(sorted_values) == 1:
        return sorted_values[0]
    pos = clamp01(fraction) * float(len(sorted_values) - 1)
    lo = int(math.floor(pos))
    hi = min(lo + 1, len(sorted_values) - 1)
    weight = pos - float(lo)
    return sorted_values[lo] + (sorted_values[hi] - sorted_values[lo]) * weight


def render_and_analyze(params: ScenarioParams) -> dict[str, float]:
    sr = float(SAMPLE_RATE)
    env_lp_c = make_low_pass(params.filter_cutoff_hz, sr)
    wind_lp_c = make_low_pass(520.0, sr)
    rumble_lp_c = make_low_pass(220.0, sr)

    low_lp_c = make_low_pass(LOW_BAND_CUTOFF_HZ, sr)
    mid_hp_c = make_high_pass(LOW_BAND_CUTOFF_HZ, sr)
    mid_lp_c = make_low_pass(HIGH_BAND_CUTOFF_HZ, sr)
    high_hp_c = make_high_pass(HIGH_BAND_CUTOFF_HZ, sr)

    bed_rng = [SplitMix64(FIXED_SEED ^ (params.seed_salt * 1009 + 1 + ch)) for ch in range(CHANNELS)]
    wind_rng = [SplitMix64(FIXED_SEED ^ (params.seed_salt * 2017 + 11 + ch)) for ch in range(CHANNELS)]
    rain_rng = [SplitMix64(FIXED_SEED ^ (params.seed_salt * 3001 + 21 + ch)) for ch in range(CHANNELS)]
    crack_rng = [SplitMix64(FIXED_SEED ^ (params.seed_salt * 4003 + 31 + ch)) for ch in range(CHANNELS)]
    rumble_rng = [SplitMix64(FIXED_SEED ^ (params.seed_salt * 5009 + 41 + ch)) for ch in range(CHANNELS)]

    pink = [PinkNoiseState() for _ in range(CHANNELS)]
    env_lp_amb = [BiquadState() for _ in range(CHANNELS)]
    env_lp_th = [BiquadState() for _ in range(CHANNELS)]
    wind_lp = [BiquadState() for _ in range(CHANNELS)]
    rumble_lp = [BiquadState() for _ in range(CHANNELS)]
    k_pre = [BiquadState() for _ in range(CHANNELS)]
    k_rlb = [BiquadState() for _ in range(CHANNELS)]
    low_lp = [BiquadState() for _ in range(CHANNELS)]
    mid_hp = [BiquadState() for _ in range(CHANNELS)]
    mid_lp = [BiquadState() for _ in range(CHANNELS)]
    high_hp = [BiquadState() for _ in range(CHANNELS)]

    echo_l = [0.0] * REVERB_DELAY_FRAMES
    echo_r = [0.0] * REVERB_DELAY_FRAMES
    reverb_cursor = 0

    duck01 = 0.0
    active_events = 0
    attack = f32(0.05)
    release = f32(0.80)
    floor_gain = f32(0.50)
    frame_dt = f32(1.0 / sr)
    inv_attack = f32(frame_dt / attack)
    inv_release = f32(frame_dt / release)

    cue_gain = compute_thunder_cue_gain(params.thunder_magnitude, params.thunder_distance_m) if params.has_thunder else 0.0
    onset_frame = int(max(0.0, params.thunder_onset_seconds) * sr)
    end_frame = onset_frame + int(max(0.0, params.thunder_active_seconds) * sr)

    wind_start = f32(params.wind_start_mps)
    wind_end = f32(params.wind_end_mps)
    precip_start = f32(params.precip_start)
    precip_end = f32(params.precip_end)
    storm_start = f32(params.storm_start)
    storm_end = f32(params.storm_end)
    base_wet = f32(params.reverb_wet)
    base_dry = f32(params.reverb_dry)
    base_decay = f32(params.reverb_decay)
    ambient_volume = float(f32(params.ambient_volume))
    bed_level = float(f32(params.bed_level))
    cave_level = float(f32(params.cave_resonance_level))
    forest_level = float(f32(params.forest_harmonic_level))
    indoor_level = float(f32(params.indoor_hum_level))
    amb_bus_gain = f32(params.ambient_bus_gain)
    ev_bus_gain = float(f32(params.events_bus_gain))
    sfx_bus_gain = float(f32(params.sfx_bus_gain))
    master_gain = float(f32(params.master_gain))
    cue_gain_d = float(cue_gain)
    two_pi = 2.0 * math.pi
    onset_s = float(f32(params.thunder_onset_seconds))
    inv_frames_m1 = 1.0 / float(SCENARIO_FRAMES - 1)
    inv_sr = 1.0 / sr

    k_prefix = [0.0] * (SCENARIO_FRAMES + 1)
    low_sum = 0.0
    mid_sum = 0.0
    high_sum = 0.0
    max_abs = 0.0

    for frame in range(SCENARIO_FRAMES):
        if params.has_thunder:
            if frame == onset_frame:
                active_events += 1
            if frame == end_frame and active_events > 0:
                active_events -= 1
            if active_events > 0:
                duck01 = f32(min(1.0, f32(duck01 + inv_attack)))
            else:
                duck01 = f32(max(0.0, f32(duck01 - inv_release)))

        frac = float(frame) * inv_frames_m1
        frac_f = f32(frac)
        time_s = float(frame) * inv_sr
        wind_speed = f32(wind_start + f32(f32(wind_end - wind_start) * frac_f))
        precip = f32(clamp01(f32(precip_start + f32(f32(precip_end - precip_start) * frac_f))))
        storm = f32(clamp01(f32(storm_start + f32(f32(storm_end - storm_start) * frac_f))))
        wind01 = f32(clamp01(f32(wind_speed / f32(WIND_REF_SPEED_MPS))))
        wind_vol = 0.0 if params.enclosed_no_wind else max(f32(WIND_FLOOR), wind01)
        rain_vol = max(precip, storm)

        wet = base_wet
        dry = base_dry
        decay = base_decay
        if params.apply_weather_reverb_shift:
            wet = f32(clamp01(f32(wet + f32(rain_vol * f32(REVERB_WET_BOOST)))))
            dry = f32(clamp01(f32(dry - f32(rain_vol * f32(REVERB_WET_BOOST)))))
            decay = f32(max(0.0, f32(decay + f32(rain_vol * f32(REVERB_DECAY_BOOST)))))
        p_wet, p_dry, p_fb = _reverb_proxy_from_params(wet, dry, decay)

        duck_gain = f32(1.0 - f32(duck01 * f32(1.0 - floor_gain)))
        ambient_gain = float(f32(amb_bus_gain * duck_gain))

        k_frame_sum = 0.0
        for ch in range(CHANNELS):
            ch_phase = 0.0 if ch == 0 else 0.7
            bed = pink[ch].next(bed_rng[ch].next_signed_unit()) * bed_level
            if cave_level > 0.0:
                drip = 0.6 * math.sin(two_pi * 92.0 * time_s + ch_phase) + 0.4 * math.sin(two_pi * 184.0 * time_s + ch_phase)
                bed += drip * cave_level
            if forest_level > 0.0:
                env = 0.5 + 0.5 * math.sin(two_pi * 1.4 * time_s + ch_phase)
                bed += math.sin(two_pi * 620.0 * time_s + ch_phase) * env * forest_level
            if indoor_level > 0.0:
                bed += math.sin(two_pi * 60.0 * time_s + ch_phase) * indoor_level
            wind_sig = wind_lp[ch].process(wind_rng[ch].next_signed_unit(), wind_lp_c) * float(wind_vol) * 0.35
            rain_sig = rain_rng[ch].next_signed_unit() * float(rain_vol) * 0.32
            amb_raw = (bed + wind_sig + rain_sig) * ambient_volume
            amb_filt = env_lp_amb[ch].process(amb_raw, env_lp_c)
            amb_bus = f32(amb_filt * ambient_gain)

            echo_buf = echo_l if ch == 0 else echo_r
            reverbed, next_echo = _step_reverb(amb_bus, echo_buf[reverb_cursor], p_wet, p_dry, p_fb)
            echo_buf[reverb_cursor] = next_echo

            thunder_raw = 0.0
            if params.has_thunder:
                dt = time_s - onset_s
                if dt >= 0.0:
                    th_phase = 0.0 if ch == 0 else 0.4
                    crack = math.exp(-dt / 0.06) * crack_rng[ch].next_signed_unit() * 0.55
                    r_tone = math.sin(two_pi * 58.0 * dt + th_phase) * 0.65
                    r_noise = rumble_lp[ch].process(rumble_rng[ch].next_signed_unit(), rumble_lp_c) * 0.35
                    thunder_raw = (crack + math.exp(-dt / 0.55) * (r_tone + r_noise)) * cue_gain_d * 0.70

            thunder_filt = env_lp_th[ch].process(thunder_raw, env_lp_c)
            mixed = (float(reverbed) + thunder_filt * ev_bus_gain) * sfx_bus_gain * master_gain
            sample = float(f32(clamp(mixed, -4.0, 4.0)))

            abs_s = abs(sample)
            if abs_s > max_abs:
                max_abs = abs_s

            kw = k_rlb[ch].process(k_pre[ch].process(sample, K_WEIGHT_PRE), K_WEIGHT_RLB)
            k_frame_sum += kw * kw

            low = low_lp[ch].process(sample, low_lp_c)
            mid = mid_lp[ch].process(mid_hp[ch].process(sample, mid_hp_c), mid_lp_c)
            high = high_hp[ch].process(sample, high_hp_c)
            low_sum += low * low
            mid_sum += mid * mid
            high_sum += high * high

        k_prefix[frame + 1] = k_prefix[frame] + k_frame_sum
        reverb_cursor = (reverb_cursor + 1) % REVERB_DELAY_FRAMES

    block_count = (SCENARIO_FRAMES - LOUDNESS_BLOCK_FRAMES) // LOUDNESS_HOP_FRAMES + 1
    blocks = [
        (k_prefix[i * LOUDNESS_HOP_FRAMES + LOUDNESS_BLOCK_FRAMES] - k_prefix[i * LOUDNESS_HOP_FRAMES])
        / float(LOUDNESS_BLOCK_FRAMES)
        for i in range(block_count)
    ]

    abs_blocks = [e for e in blocks if _energy_to_lufs(e) > ABSOLUTE_GATE_LUFS]
    if not abs_blocks:
        integrated = MIN_LOUDNESS_FLOOR_LUFS
        lra = 0.0
    else:
        abs_mean_lufs = _energy_to_lufs(sum(abs_blocks) / float(len(abs_blocks)))
        rel_gate_i = abs_mean_lufs + INTEGRATED_RELATIVE_GATE_LU
        rel_blocks = [e for e in blocks if _energy_to_lufs(e) > rel_gate_i]
        integrated = _energy_to_lufs(sum(rel_blocks) / float(len(rel_blocks))) if rel_blocks else MIN_LOUDNESS_FLOOR_LUFS

        rel_gate_lra = abs_mean_lufs + LRA_RELATIVE_GATE_LU
        gated_lufs = sorted(
            _energy_to_lufs(e)
            for e in blocks
            if _energy_to_lufs(e) > ABSOLUTE_GATE_LUFS and _energy_to_lufs(e) > rel_gate_lra
        )
        lra = (
            _percentile_linear(gated_lufs, 0.95) - _percentile_linear(gated_lufs, 0.10)
            if len(gated_lufs) >= 2
            else 0.0
        )

    sample_count = float(SCENARIO_FRAMES * CHANNELS)
    return {
        "integrated_lufs": round(integrated, 4),
        "short_term_lra_lu": round(lra, 4),
        "band_low_db": round(_energy_to_db(low_sum / sample_count), 4),
        "band_mid_db": round(_energy_to_db(mid_sum / sample_count), 4),
        "band_high_db": round(_energy_to_db(high_sum / sample_count), 4),
        "sample_peak_dbfs": round(20.0 * math.log10(max(max_abs, MIN_PEAK_FLOOR)), 4),
    }


def build_reference_document(review_reason: str = "initial committed baseline") -> dict[str, object]:
    scenarios: dict[str, object] = {}
    thunder_distances: dict[str, object] = {}
    for params in default_scenarios():
        metrics = render_and_analyze(params)
        if params.name == "thunder_three_distances":
            thunder_distances[params.distance_label] = {
                "distance_m": params.thunder_distance_m,
                "filter_cutoff_hz": params.filter_cutoff_hz,
                "cue_gain": round(compute_thunder_cue_gain(params.thunder_magnitude, params.thunder_distance_m), 6),
                "flash_to_bang_s": round(compute_flash_to_bang_seconds(params.thunder_distance_m), 6),
                "metrics": metrics,
            }
        else:
            scenarios[params.name] = {
                "reverb_wet": params.reverb_wet,
                "reverb_dry": params.reverb_dry,
                "reverb_decay_s": params.reverb_decay,
                "filter_cutoff_hz": params.filter_cutoff_hz,
                "ambient_bus_gain": params.ambient_bus_gain,
                "sfx_bus_gain": params.sfx_bus_gain,
                "metrics": metrics,
            }

    scenarios["thunder_three_distances"] = {"distances": thunder_distances}
    return {
        "schema": SCHEMA,
        "review_reason": review_reason,
        "sample_rate_hz": SAMPLE_RATE,
        "channels": CHANNELS,
        "duration_seconds": SCENARIO_DURATION_SECONDS,
        "fixed_seed": f"0x{FIXED_SEED:016X}",
        "methodology": {
            "loudness": "ITU-R BS.1770-4 K-weighting at 48 kHz with 400 ms / 100 ms sliding blocks, -70 LUFS absolute gate, -10 LU relative gate.",
            "lra": "P95 - P10 of gated 400 ms block loudness (-70 LUFS absolute gate, -20 LU relative gate).",
            "spectral_bands": "2nd-order Butterworth crossover: low (<250 Hz), mid (250-4000 Hz), high (>4000 Hz) mean-square dBFS.",
            "peak": "Sample peak max(|s|) in dBFS across stereo output.",
        },
        "tolerances": dict(DEFAULT_TOLERANCES),
        "negative_control_deltas": NEGATIVE_CONTROL_DELTAS,
        "scenarios": scenarios,
    }


def evaluate_negative_controls(reference: dict[str, object]) -> dict[str, dict[str, float]]:
    scenarios = default_scenarios()
    by_name = {s.name: s for s in scenarios if not s.distance_label}
    tolerances = reference["tolerances"]
    ref_scenarios = reference["scenarios"]

    perturbed = {
        "reverb_wet": replace(by_name["cave"], reverb_wet=by_name["cave"].reverb_wet + 0.25),
        "bus_gain": replace(by_name["open"], sfx_bus_gain=by_name["open"].sfx_bus_gain - 0.25),
        "filter_cutoff_hz": replace(
            by_name["indoor"], filter_cutoff_hz=by_name["indoor"].filter_cutoff_hz + 2700.0
        ),
    }

    report: dict[str, dict[str, float]] = {}
    for control_name, params in perturbed.items():
        actual = render_and_analyze(params)
        expected = ref_scenarios[params.name]["metrics"]
        max_ratio = 0.0
        deltas: dict[str, float] = {}
        for key in METRIC_KEYS:
            diff = actual[key] - expected[key]
            deltas[key] = round(diff, 4)
            ratio = abs(diff) / float(tolerances[key])
            if ratio > max_ratio:
                max_ratio = ratio
        deltas["max_tolerance_ratio"] = round(max_ratio, 4)
        report[control_name] = deltas
    return report


def diff_documents(old_doc: dict[str, object], new_doc: dict[str, object]) -> list[str]:
    lines: list[str] = []
    old_scenarios = old_doc.get("scenarios", {})
    new_scenarios = new_doc.get("scenarios", {})
    for name, entry in new_scenarios.items():
        if name == "thunder_three_distances":
            old_dists = old_scenarios.get(name, {}).get("distances", {})
            for label, sub in entry.get("distances", {}).items():
                old_m = old_dists.get(label, {}).get("metrics", {})
                new_m = sub.get("metrics", {})
                for key in METRIC_KEYS:
                    old_v = float(old_m.get(key, 0.0))
                    new_v = float(new_m.get(key, 0.0))
                    if abs(new_v - old_v) > 1.0e-6:
                        lines.append(f"{name}.{label}.{key}: {old_v:.4f} -> {new_v:.4f} ({new_v - old_v:+.4f})")
        else:
            old_m = old_scenarios.get(name, {}).get("metrics", {})
            new_m = entry.get("metrics", {})
            for key in METRIC_KEYS:
                old_v = float(old_m.get(key, 0.0))
                new_v = float(new_m.get(key, 0.0))
                if abs(new_v - old_v) > 1.0e-6:
                    lines.append(f"{name}.{key}: {old_v:.4f} -> {new_v:.4f} ({new_v - old_v:+.4f})")
    return lines


def write_reference_file(
    output_path: Path,
    *,
    confirm_reviewed: bool,
    reason: str,
    binary: Path | None = None,
) -> int:
    if output_path.exists() and (not confirm_reviewed or not reason.strip()):
        print(
            "Refusing to overwrite existing reference fixture without "
            "--confirm-reviewed and a non-empty --reason.",
            file=sys.stderr,
        )
        return 2

    if binary is not None:
        command = [str(binary), "--write-reference", str(output_path)]
        if confirm_reviewed:
            command.append("--confirm-reviewed")
        if reason.strip():
            command.extend(["--reason", reason.strip()])
        return subprocess.run(command, check=False).returncode

    new_doc = build_reference_document(review_reason=reason.strip() or "initial committed baseline")
    if output_path.exists():
        old_doc = json.loads(output_path.read_text(encoding="utf-8"))
        for line in diff_documents(old_doc, new_doc):
            print(line)

    output_path.parent.mkdir(parents=True, exist_ok=True)
    output_path.write_text(json.dumps(new_doc, indent=2) + "\n", encoding="utf-8")
    return 0


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--confirm-reviewed", action="store_true")
    parser.add_argument("--reason", default="")
    parser.add_argument("--binary", type=Path, default=None)
    parser.add_argument("--print-negative-controls", action="store_true")
    args = parser.parse_args(argv)

    status = write_reference_file(
        args.output,
        confirm_reviewed=args.confirm_reviewed,
        reason=args.reason,
        binary=args.binary,
    )
    if status != 0:
        return status
    if args.print_negative_controls:
        doc = json.loads(args.output.read_text(encoding="utf-8"))
        print(json.dumps(evaluate_negative_controls(doc), indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
