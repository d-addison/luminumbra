#!/usr/bin/env python3
"""Deterministic pixel/manifest gates for native time-lapses (numpy and Pillow).

Usage: timelapse_critique.py analyze FRAMES_DIR [--season] [--strict] [--json OUT]
Light directions describe travel: true sun elevation is asin(-direction.y).
"""
import argparse
from contextlib import contextmanager
import json
import math
import os
from pathlib import Path
import stat
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import frame_defects  # noqa: E402  (single-frame detectors, issue #1873)

T = {
    "leaf_rg_increase_min": 0.20,  # provisional display RGB margin for summer -> autumn
    # Issue #1517: native setting/rising passages give -5/+2 ratios 0.16--0.39.
    "twilight_ratio_min": 0.40,
    "twilight_weather_span_max": 0.20,
    # At 1/96 day there are 7-8 steps across +6..-18. Allow curved fades
    # but reject an isolated cliff, and keep at least 1/5 of the sky luma.
    "twilight_step_multiple": 3.0,
    "civil_ground_sky_min": .20,
    "night_luma_min": 35.0,  # clear full-moon target 35--60; exclude overcast/rain
    "night_sun_max": -18.0,
    "moon_min": 0.9,
    "clear_cloud_max": 0.6,
    "ticks_per_minute": 1800.0,
    # Issue #1514: subsecond captures jump by tenths in wind/intensity.
    # These deliberately generous bounds allow unit changes over minutes,
    # and a quarter turn/minute, but reject frame-to-frame random weather.
    "wind_strength_rate": 1.0,
    "wind_direction_degrees_rate": 90.0,
    "cloud_coverage_rate": 0.5,
    "weather_intensity_rate": 1.0,
    "weather_percentile": 90,
    "weather_min_exceedances": 3,  # a single legitimate front cannot block
}
NATIVE_CHECKS = ("twilight_cliff", "clear_moon_night_underexposed", "weather_churn",
                 "predawn_glow", "night_horizon_row_step", "night_horizon_bright_band",
                 "water_above_horizon", "water_near_vertical", "frame_health", "edge_black_wedge", "bright_specks")
HARD_FLAGS = {"NO_AUTUMN_SHIFT", "NATIVE_TWILIGHT_CLIFF", "TWILIGHT_CLIFF", "CLEAR_MOON_NIGHT_UNDEREXPOSED", "WEATHER_CHURN"}
HARD_FLAGS.update("NATIVE_" + identifier.upper() for identifier in NATIVE_CHECKS)
# Offline pixel detectors (tools/frame_defects.py, issue #1873): the wedge and speck
# detectors mirror the native checks so frames without a verdict.json are still judged;
# the streak, fog-wedge and canopy-shadow detectors have no native twin.
HARD_FLAGS.update(frame_defects.FLAGS)
HARD_FLAGS.update(("MOON_DISC_MISSING", "NIGHT_HORIZON_BAND", "NIGHT_HORIZON_DARK_BAND",
                   "AURORA_STRAIGHT_EDGE"))
HARD_FLAGS.update(("TWILIGHT_GROUND_STEP", "TWILIGHT_DARK_GROUND"))
# render_settings.weather_type values (WeatherType in RenderFrameTypes.h)
WEATHER_NAMES = {0: "none", 1: "rain", 2: "snow", 3: "fog", 4: "storm"}
# --strict also rejects a native check that is not a pass (unmeasured, unjudged, missing
# or unknown status) and any top-level verdict other than "pass".
HARD_FLAGS.update("NATIVE_UNMEASURED_" + identifier.upper() for identifier in NATIVE_CHECKS)
# Checks every complete verdict carries, by capture mode (the engine's required set;
# the band checks after twilight_cliff appear only when their inputs exist). An absent
# mandatory check or a check id outside NATIVE_CHECKS is also a hard flag, so an empty
# or incomplete list cannot qualify as a pass. In a time-lapse verdict the frame records
# also owe the band checks whose input some frame carries (BAND_CHECK_INPUTS); omitting
# one is an absent check too.
DEFECT_CHECKS = ("frame_health", "edge_black_wedge", "bright_specks")
MANDATORY_CHECKS = {
    "timelapse": ("twilight_cliff", "clear_moon_night_underexposed", "weather_churn") + DEFECT_CHECKS,
    "survey": DEFECT_CHECKS,
}
# Frame-record key whose presence (non-null) in any frame obliges the engine to emit these
# checks, mirroring AppendBandChecks in CaptureVerdict.cpp and recompute_band_checks in
# tools/release/validate_release_gates.py. Each entry also specifies its non-null JSON
# types, so strict record validation and check obligations use the same fields.
# Check obligations apply in timelapse mode only; both modes require complete records.
BAND_CHECK_INPUTS = {
    "horizon_glow": (("predawn_glow",), (dict,)),
    "horizon_row_step_excess": (("night_horizon_row_step", "night_horizon_bright_band"), (int, float)),
    "horizon_bright_band_excess": (("night_horizon_row_step", "night_horizon_bright_band"), (int, float)),
    "water_mesh_horizon": (("water_above_horizon", "water_near_vertical"), (dict,)),
}
HARD_FLAGS.update("NATIVE_MISSING_" + identifier.upper()
                  for identifier in MANDATORY_CHECKS["timelapse"] + tuple(
                      check for checks, _ in BAND_CHECK_INPUTS.values() for check in checks))
HARD_FLAGS.add("NATIVE_UNKNOWN_CHECK")
HARD_FLAGS.update(("NATIVE_VERDICT_FAIL", "NATIVE_VERDICT_UNMEASURED", "NATIVE_VERDICT_INVALID"))
# Offline capture bounds: at most 10k frames, 16M pixels/frame, 1MiB/manifest.
MAX_FRAMES = 10000
MAX_PIXELS = 16777216
MAX_MANIFEST_BYTES = 1048576
MAX_DIRECTORY_ENTRIES = 4*MAX_FRAMES


def _object_bytes(fields):
    """Compact JSON object bytes: braces, quoted keys, colons and commas."""
    return 2 + sum(len(key) + 3 + size for key, size in fields.items()) + max(0, len(fields)-1)


def _check_bytes(identifier, measured, limit, detail):
    return _object_bytes(dict(id=len(identifier)+2, measured=measured, limit=limit,
                              status=len("unmeasured")+2, detail=detail))


# CaptureVerdict::evaluate() in CaptureVerdict.cpp dumps compact JSON. Count every
# field, including nullable values, using the longest possible representation.
VERDICT_DOUBLE_BYTES = 24  # Shortest round-trip double, including sign/exponent.
VERDICT_TICK_BYTES = 20  # uint64 decimal digits.
VERDICT_COUNT_BYTES = len(str(MAX_FRAMES))
VERDICT_INDEX_BYTES = len(str(MAX_FRAMES-1))
VERDICT_REASON_BYTES = 2 + 6*512  # Quotes and worst-case escaped control bytes.
VERDICT_FLAG_BYTES = _object_bytes({key: len("false") for key in (
    "anomalous", "likely_black_frame", "likely_unlit", "likely_blown",
    "likely_edge_black_wedge", "likely_bright_specks")})
# Analysis coordinates from RGB captures are bounded by MAX_PIXELS. Also cover
# any nonnegative int32 dimensions/coordinates accepted by the native validator.
VERDICT_PIXEL_BYTES = len(str(MAX_PIXELS))
VERDICT_COORDINATE_BYTES = max(VERDICT_PIXEL_BYTES, len(str(2**31-1)))
VERDICT_EDGE_BYTES = _object_bytes(dict(
    pixels=VERDICT_TICK_BYTES, fraction=VERDICT_DOUBLE_BYTES,
    bbox=2+4*VERDICT_COORDINATE_BYTES+3, ring_luma=VERDICT_DOUBLE_BYTES,
    touches=_object_bytes({key: len("false") for key in ('left', 'right', 'top', 'bottom')})))
VERDICT_SPECK_BYTES = _object_bytes(dict(
    count=VERDICT_TICK_BYTES, per_megapixel=VERDICT_DOUBLE_BYTES,
    brightest_luma=VERDICT_DOUBLE_BYTES, evaluated=len("false"),
    precipitation_particles=VERDICT_TICK_BYTES))
# Nine doubles plus tick, reason, six flags, ground double/null and defect metrics.
VERDICT_FRAME_BYTES = _object_bytes({
    **{key: VERDICT_DOUBLE_BYTES for key in (
        "sun_elevation_degrees", "moon_illumination", "cloud_coverage",
        "storm_intensity", "rain_intensity", "wind_strength",
        "wind_direction_degrees", "weather_intensity", "mean_display_luma")},
    "simulation_tick": VERDICT_TICK_BYTES, "frame_health": VERDICT_REASON_BYTES,
    "frame_health_flags": VERDICT_FLAG_BYTES,
    "analysis_width": VERDICT_COORDINATE_BYTES, "analysis_height": VERDICT_COORDINATE_BYTES,
    "edge_black": VERDICT_EDGE_BYTES, "bright_specks": VERDICT_SPECK_BYTES,
    "ground_band_luma": VERDICT_DOUBLE_BYTES,
    "sky_band_luma": VERDICT_DOUBLE_BYTES,
    "horizon_row_step_excess": VERDICT_DOUBLE_BYTES,
    "horizon_bright_band_excess": VERDICT_DOUBLE_BYTES,
    "horizon_band_unsupported": len("false"),
    "horizon_band_unjudged": len("false"),
    "horizon_glow": _object_bytes(dict(judged=5, excess_rgb=2+3*VERDICT_DOUBLE_BYTES+2,
        excess_luma=VERDICT_DOUBLE_BYTES, chroma_ratio=VERDICT_DOUBLE_BYTES,
        peak_column_fraction=VERDICT_DOUBLE_BYTES)),
    "water_mesh_horizon": _object_bytes({key: VERDICT_TICK_BYTES for key in (
        "above_horizon_triangles", "tilted_above_horizon_triangles", "near_vertical_triangles",
        "triangles", "unaudited_chunks")})})
VERDICT_WEATHER_BYTES = _object_bytes({key: VERDICT_DOUBLE_BYTES for key in (
    "cloud_coverage", "weather_intensity", "storm_intensity", "rain_intensity")})
VERDICT_PASSAGE_BYTES = _object_bytes(dict(
    direction=len("setting")+2, first_frame=VERDICT_INDEX_BYTES,
    last_frame=VERDICT_INDEX_BYTES, whole_frame_ratio=VERDICT_DOUBLE_BYTES,
    ground_band_ratio=VERDICT_DOUBLE_BYTES, sky_band_ratio=VERDICT_DOUBLE_BYTES, weather_eligible=len("false"),
    weather_ineligible_reason=2+max(map(len, (
        "cloud coverage >= 0.6 or storm/rain > 0",
        "cloud coverage change exceeds 0.20", "weather intensity change exceeds 0.20"))),
    weather_plus2=VERDICT_WEATHER_BYTES, weather_minus5=VERDICT_WEATHER_BYTES))
# Turning frames are shared, so a zigzag can produce MAX_FRAMES-1 passages.
VERDICT_MAX_PASSAGES = MAX_FRAMES-1
VERDICT_TWILIGHT_BYTES = _check_bytes(
    "twilight_cliff", VERDICT_DOUBLE_BYTES, VERDICT_DOUBLE_BYTES,
    2+max(map(len, ("weather eligibility: one or more passages are ineligible",
                    "minimum luma(-5)/luma(+2) over clear monotonic passages",
                    "no monotonic passage spans both -5 and +2 degrees"))))
VERDICT_TWILIGHT_BYTES += _object_bytes(dict(
    weather_pin=len("clear")+2, weather_eligible=len("false"),
    ground_band_ratio=VERDICT_DOUBLE_BYTES, ground_band_below_limit=len("false"),
    sky_band_ratio=VERDICT_DOUBLE_BYTES, sky_band_below_limit=len("false"),
    failed_layers=len('["whole_frame","ground_band","sky_band"]'),
    passages=2+VERDICT_MAX_PASSAGES*(VERDICT_PASSAGE_BYTES+1)-1))-1
VERDICT_MOON_BYTES = _check_bytes(
    "clear_moon_night_underexposed", VERDICT_DOUBLE_BYTES, VERDICT_DOUBLE_BYTES,
    2+len("minimum display luma: sun < -18, moon >= 0.9, clouds < 0.6, storm/rain == 0"))
VERDICT_MOON_BYTES += _object_bytes(dict(sky_band_min_luma=VERDICT_DOUBLE_BYTES,
    ground_band_min_luma=VERDICT_DOUBLE_BYTES))-1
VERDICT_BAND_CHECK_BYTES = sum(_check_bytes(identifier, VERDICT_DOUBLE_BYTES, VERDICT_DOUBLE_BYTES,
    2+len(detail)) for identifier, detail in (
    ("predawn_glow", "maximum judged horizon glow excess: sun < -18"),
    ("night_horizon_row_step", "maximum judged horizon row step excess: sun < -18"),
    ("night_horizon_bright_band", "maximum judged horizon bright band excess: sun < -18"),
    ("water_above_horizon", "tilted chunk water triangles entirely above the eye plane"),
    ("water_near_vertical", "near-vertical nondegenerate chunk water triangles")))
VERDICT_BAND_CHECK_BYTES += _object_bytes(dict(achromatic_frames=VERDICT_COUNT_BYTES,
    max_chroma_ratio=VERDICT_DOUBLE_BYTES, first_flagged_frame=VERDICT_INDEX_BYTES))-1
VERDICT_BAND_CHECK_BYTES += _object_bytes(dict(bright_band_max_excess=VERDICT_DOUBLE_BYTES))-1
VERDICT_BAND_CHECK_BYTES += _object_bytes(dict(max_above_horizon_triangles=VERDICT_TICK_BYTES))-1
VERDICT_RATE_KEYS = ("wind_strength", "wind_direction_degrees", "cloud_coverage", "weather_intensity")
VERDICT_CHURN_BYTES = _check_bytes(
    "weather_churn", _object_bytes({key: _object_bytes(dict(
        p90=VERDICT_DOUBLE_BYTES, exceedances=VERDICT_INDEX_BYTES)) for key in VERDICT_RATE_KEYS}),
    _object_bytes({key: VERDICT_DOUBLE_BYTES for key in VERDICT_RATE_KEYS}),
    2+len("rates/minute (1800 ticks); fail quantity iff p90 > bound and >= 3 exceedances; direction wraps"))
VERDICT_HEALTH_BYTES = _check_bytes(
    "frame_health", VERDICT_COUNT_BYTES, 1,
    VERDICT_REASON_BYTES+len("first anomalous frame index ")+VERDICT_INDEX_BYTES+len(": "))
VERDICT_REFUSAL_BYTES = _check_bytes("run_complete", len("null"), len("null"), VERDICT_REASON_BYTES)
# DefectCheck uses std::to_string: unit fractions have six decimal places;
# speck rates are finite in [0, 1e6]. Counts are uint64, frame indices < MAX_FRAMES.
VERDICT_DEFECT_PREFIX_BYTES = len("first flagged frame index ")+VERDICT_INDEX_BYTES
VERDICT_EDGE_CHECK_BYTES = _check_bytes(
    "edge_black_wedge", VERDICT_COUNT_BYTES, 1,
    2+VERDICT_DEFECT_PREFIX_BYTES+len(": pixels=")+VERDICT_TICK_BYTES
    +len(", fraction=")+len("0.020000")+len(", ring_luma=")+len("1.000000"))
VERDICT_SPECK_CHECK_BYTES = _check_bytes(
    "bright_specks", VERDICT_COUNT_BYTES, 1,
    2+VERDICT_DEFECT_PREFIX_BYTES+len(": count=")+VERDICT_TICK_BYTES
    +len(", per_megapixel=")+len("1000000.000000"))
# Fixed envelope includes empty array brackets (contents added below), newline,
# 12-byte git SHA, uint32 rules revision and a 512-byte reserve for build version.
VERDICT_TOP_LEVEL_BYTES = 1+_object_bytes(dict(
    schema=len("luminumbra.verdict.v1")+2, engine_version=512+2, git_sha=12+2,
    rules_revision=10, mode=len("timelapse")+2, weather_pin=len("clear")+2,
    frames=VERDICT_COUNT_BYTES, frame_records=2, checks=2, verdict=len("unmeasured")+2))
VERDICT_PRODUCER_BYTES = (VERDICT_TOP_LEVEL_BYTES + MAX_FRAMES*(VERDICT_FRAME_BYTES+1)-1
                          + VERDICT_TWILIGHT_BYTES + VERDICT_MOON_BYTES + VERDICT_CHURN_BYTES
                          + VERDICT_HEALTH_BYTES + VERDICT_REFUSAL_BYTES + VERDICT_BAND_CHECK_BYTES
                          + VERDICT_EDGE_CHECK_BYTES + VERDICT_SPECK_CHECK_BYTES + 11)  # Commas between twelve checks.
VERDICT_SAFETY_PERCENT = 25  # Allow serialization growth beyond the counted schema.
VERDICT_MIB = 1024*1024
MAX_VERDICT_BYTES = ((VERDICT_PRODUCER_BYTES*(100+VERDICT_SAFETY_PERCENT)
                      + 100*VERDICT_MIB-1)//(100*VERDICT_MIB))*VERDICT_MIB


def number(mapping, key, low=None, high=None):
    value = mapping[key]
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        raise ValueError(f"{key}: expected a finite number")
    if not math.isfinite(value) or (low is not None and value < low) or (high is not None and value > high):
        raise ValueError(f"{key}: out of range")
    return value


def analyze_frame(a, manifest, plant_metrics=None, *, showcase_view=None):
    """Pure numpy core; reject incomplete/invalid metadata rather than pass it."""
    import numpy as np

    a = np.asarray(a)
    if a.ndim != 3 or a.shape[2] != 3 or min(a.shape[:2]) < 1 or a.shape[0]*a.shape[1] > MAX_PIXELS:
        raise ValueError("expected nonempty HxWx3 RGB within the pixel bound")
    if a.dtype.kind not in "uif" or not np.isfinite(a).all() or a.min() < 0 or a.max() > 255:
        raise ValueError("RGB values must be finite and within 0..255")
    settings = manifest["render_settings"]
    tick = number(manifest, "simulation_tick", 0)
    if tick != int(tick):
        raise ValueError("simulation_tick must be integral")
    direction = [number(settings, f"sun_direction_{axis}", -1, 1) for axis in "xyz"]
    if not math.isclose(sum(v*v for v in direction), 1.0, abs_tol=0.01):
        raise ValueError("sun direction must be a unit vector")
    out = {"simulation_tick": tick,
           "sun_elevation": math.degrees(math.asin(-direction[1]))}
    for key in ("cloud_coverage", "wind_strength", "weather_intensity", "moon_illumination",
                "storm_intensity", "rain_intensity"):
        out[key] = number(settings, key, 0, 1)
    out["weather_type"] = number(settings, "weather_type", 0)
    # Older manifests only reported intensities. New ones can distinguish
    # lingering rain/snow particles from floating dots after the weather clears.
    particles = settings.get("precipitation_particles", 0)
    if type(particles) is not int or particles < 0:
        raise ValueError("precipitation_particles must be a nonnegative integer")
    wx = number(settings, "wind_direction_x", -1, 1)
    wz = number(settings, "wind_direction_z", -1, 1)
    if math.hypot(wx, wz) < 1e-6:
        raise ValueError("wind direction must be nonzero")
    out["wind_direction_degrees"] = math.degrees(math.atan2(wz, wx))
    # float64 arithmetic avoids uint8 overflow and frame-size-dependent sums.
    plane = 0.2126*a[..., 0] + 0.7152*a[..., 1] + 0.0722*a[..., 2]
    out["mean_luma"] = float(plane.mean())
    out["ground_luma"] = float(plane[-max(1, int(len(a)*0.40)):].mean())
    out["top_luma"] = float(plane[:max(1, int(len(a)*0.30))].mean())
    out["sky_luma"] = out["top_luma"]
    clear_moon = (out["sun_elevation"] < T["night_sun_max"]
                  and out["moon_illumination"] >= T["moon_min"]
                  and out["cloud_coverage"] < T["clear_cloud_max"]
                  and out["storm_intensity"] == 0 and out["rain_intensity"] == 0)
    out["flags"] = (["CLEAR_MOON_NIGHT_UNDEREXPOSED"]
                    if clear_moon and out["mean_luma"] < T["night_luma_min"] else [])
    moon_camera = settings.get("timelapse_camera") == "moon"
    if showcase_view is not None:
        from visual_critique import showcase_metrics

        if showcase_view == "moon" and not moon_camera:
            raise ValueError("missing --timelapse-moon camera tag")
        if showcase_view != "moon" and moon_camera:
            raise ValueError(f"{showcase_view} has an unexpected --timelapse-moon camera tag")
        if settings.get("time_of_day") != 0.5:
            raise ValueError(f"{showcase_view} requires midnight (time_of_day 0.5)")
        if not clear_moon or out["weather_type"] != 0:
            raise ValueError(f"{showcase_view} requires a clear moonlit night")
        camera = manifest["camera"]
        front = camera["forward"]
        if (not 0 < number(camera, "vertical_fov_degrees") < 180 or len(front) != 3
                or not math.isclose(math.hypot(*front), 1.0, abs_tol=0.01)):
            raise ValueError("invalid showcase camera")
        # Use the actual sightline for the horizon and the seasonal moon. The
        # aurora mask subtracts channels, so promote the RGB8 input first.
        meta = dict(tod="night", camera=camera, sun_travel=direction)
        metrics, flags = showcase_metrics(a.astype(np.float32, copy=False), meta)
        if not moon_camera:
            for key in ("night_horizon_step", "night_horizon_deficit", "aurora_edge_pixels"):
                if metrics.get(key) is None:
                    raise ValueError(f"{showcase_view} requires a measurable horizon ({key})")
        out.update(metrics)
        out["flags"].extend(flags)
        if moon_camera and metrics["moon_disc_pixels"] is None:
            out["flags"].append("MOON_DISC_MISSING")
    elif moon_camera:
        from visual_critique import moon_disc

        # As in visual_critique, native sun travel points toward the opposite
        # moon, including seasonal tilt. This view promises a visible disc, so
        # a projection outside the image (None) must also fail.
        camera = manifest.get("camera", {})
        if camera and not 0 < number(camera, "vertical_fov_degrees") < 180:
            raise ValueError("invalid moon camera field of view")
        pixels = moon_disc(a, camera, np.asarray(direction) / np.linalg.norm(direction))
        out["moon_disc_pixels"] = pixels
        if not pixels:
            out["flags"].append("MOON_DISC_MISSING")
    # Offline twins of the native frame checks plus the streak/shadow detectors. Snow draws
    # rain-style streaks only when rain_intensity is 0, so "snow" is passed only then.
    precipitation = out["rain_intensity"] > 0 or out["storm_intensity"] > 0
    weather = WEATHER_NAMES.get(int(out["weather_type"]), "none")
    if weather == "snow" and precipitation:
        weather = "storm" if out["storm_intensity"] > 0 else "rain"
    found = frame_defects.analyze_frame_defects(
        a, weather=weather,
        dry=out["weather_intensity"] <= 0 and not precipitation and particles == 0,
        sun_elevation=out["sun_elevation"])
    out["flags"].extend(found["flags"])
    wedge = found["metrics"]["edge_black_wedge"]
    out["edge_black_bbox"] = wedge["bbox"]
    specks = found["metrics"].get("bright_specks")
    out["bright_speck_per_megapixel"] = specks["per_megapixel"] if specks else None
    streaks = found["metrics"].get("snow_streaks")
    out["snow_streaks_per_megapixel"] = streaks["per_megapixel"] if streaks else None
    out["dusk_fog_wedge"] = found["metrics"].get("dusk_fog_wedge")
    out["canopy_shadow"] = found["metrics"].get("canopy_shadow")
    if plant_metrics is not None:
        out.update(plant_metrics)
    return out


def twilight_crossings(frames):
    """Interpolate each monotonic passage through BOTH +2 and -5 degrees.

    Reversals share their turning frame; incomplete passages never join across
    a day/night reversal. Equal-elevation adjacent frames add no slope. All
    interpolated series select the first containing segment in capture order.
    """
    import numpy as np

    elevations = np.array([f["sun_elevation"] for f in frames])
    start, previous = 0, 0
    passages = []

    def passage(first, last, direction):
        subset = frames[first:last+1]
        if (not direction or min(elevations[first], elevations[last]) > -5
                or max(elevations[first], elevations[last]) < 2):
            return

        def crossing(elevation):
            # Match Crossing()/Interpolate() in src/luminumbra_client/rendering/CaptureVerdict.cpp:
            # every series uses the first containing segment in capture order.
            for index in range(first, last):
                left, right = frames[index], frames[index+1]
                delta = right["sun_elevation"] - left["sun_elevation"]
                if delta and min(left["sun_elevation"], right["sun_elevation"]) <= elevation <= max(left["sun_elevation"], right["sun_elevation"]):
                    fraction = (elevation - left["sun_elevation"])/delta
                    values = {key: left[key] + (right[key] - left[key])*fraction
                              for key in ("mean_luma", "ground_luma", "sky_luma", "cloud_coverage",
                                          "weather_intensity", "storm_intensity", "rain_intensity")}
                    return index, values
            raise ValueError("twilight crossing has no containing segment")

        plus_index, weather_plus2 = crossing(2)
        minus_index, weather_minus5 = crossing(-5)
        high, low = weather_plus2.pop("mean_luma"), weather_minus5.pop("mean_luma")
        sky_high = weather_plus2.pop("sky_luma")
        sky_low = weather_minus5.pop("sky_luma")
        ground_high = weather_plus2.pop("ground_luma")
        ground_low = weather_minus5.pop("ground_luma")
        window = frames[min(plus_index, minus_index):max(plus_index, minus_index)+2]
        reason = None
        if any(f["cloud_coverage"] >= T["clear_cloud_max"] or f["storm_intensity"] > 0
               or f["rain_intensity"] > 0 for f in subset):
            reason = "cloud coverage >= 0.6 or storm/rain > 0"
        elif max(f["cloud_coverage"] for f in window) > min(f["cloud_coverage"] for f in window) + T["twilight_weather_span_max"]:
            reason = "cloud coverage change exceeds 0.20"
        elif max(f["weather_intensity"] for f in window) > min(f["weather_intensity"] for f in window) + T["twilight_weather_span_max"]:
            reason = "weather intensity change exceeds 0.20"
        passages.append({"direction": "setting" if direction < 0 else "rising",
                         "first_frame": first, "last_frame": last,
                         "luma_minus5": low, "luma_plus2": high,
                         "ratio": low/high if high > 0 else 0.0,
                         "ground_luma_minus5": ground_low, "ground_luma_plus2": ground_high,
                         "sky_ratio": sky_low/sky_high if sky_high > 0 else 0.0,
                         "ground_ratio": ground_low/ground_high if ground_high > 0 else 0.0,
                         "weather_plus2": weather_plus2, "weather_minus5": weather_minus5,
                         "weather_eligible": reason is None, "weather_reason": reason})

    for i in range(1, len(frames)):
        direction = int(np.sign(elevations[i] - elevations[i-1]))
        if direction and previous and direction != previous:
            passage(start, i-1, previous)
            start = i-1
        if direction:
            previous = direction
    passage(start, len(frames)-1, previous)
    return passages


def twilight_continuity(frames):
    """Judge clear fixed-daystep runs independently in each direction.

    Captures do not record daystep. In the shallow arc around the horizon,
    equal clock steps give nearly equal elevation steps even with seasonal
    tilt. Reject missing frames, holds and irregular sweeps before comparing
    absolute changes in the bottom 40% against their median.
    """
    from statistics import median

    passages = []
    first = None

    def measure(start, end):
        if start is None or end - start < 4:
            return
        run = frames[start:end+1]
        cadence = [abs(a["sun_elevation"] - b["sun_elevation"]) for a, b in zip(run, run[1:])]
        if max(cadence) > 1.10 * min(cadence):
            return
        if any(f["cloud_coverage"] >= T["clear_cloud_max"] or f["rain_intensity"]
               or f["storm_intensity"] for f in run):
            return
        for key in ("cloud_coverage", "weather_intensity"):
            if max(f[key] for f in run) - min(f[key] for f in run) > T["twilight_weather_span_max"]:
                return
        steps = [abs(a["ground_luma"] - b["ground_luma"]) for a, b in zip(run, run[1:])]
        # Allow float32 direction roundoff at the two inclusive boundaries.
        ratios = [f["ground_luma"]/f["sky_luma"] for f in run
                  if -6.0001 <= f["sun_elevation"] <= .0001 and f["sky_luma"] > 0]
        typical, worst = median(steps), max(steps)
        flags = []
        if worst > T["twilight_step_multiple"] * typical:
            flags.append("TWILIGHT_GROUND_STEP")
        if ratios and min(ratios) < T["civil_ground_sky_min"]:
            flags.append("TWILIGHT_DARK_GROUND")
        passages.append(dict(first_frame=start, last_frame=end, median_step=typical,
                             max_step=worst, step_frame=start+1+steps.index(worst),
                             min_ground_sky=min(ratios, default=None), flags=flags))

    previous = 0
    for index, (a, b) in enumerate(zip(frames, frames[1:])):
        left, right = a["sun_elevation"], b["sun_elevation"]
        delta = right - left
        inside = delta != 0 and max(left, right) > -18 and min(left, right) < 6
        if not inside or delta * previous < 0:
            measure(first, index)
            first = None
        if inside and first is None:
            first = index
        previous = delta
    measure(first, len(frames)-1)
    return passages


def summarize(frames):
    """Summarize validated frame metrics in capture order; O(frame count)."""
    import numpy as np

    if not frames or len(frames) > MAX_FRAMES:
        raise ValueError("expected 1..10000 frames")
    crossings = twilight_crossings(frames)
    rates = {key: [] for key in ("wind_strength", "wind_direction_degrees", "cloud_coverage", "weather_intensity")}
    largest_drop = 0.0
    for before, after in zip(frames, frames[1:]):
        ticks = after["simulation_tick"] - before["simulation_tick"]
        if ticks <= 0:
            raise ValueError("simulation_tick must strictly increase in capture order")
        minutes = ticks/T["ticks_per_minute"]
        for key, values in rates.items():
            delta = abs(after[key] - before[key])
            if key == "wind_direction_degrees":
                delta = abs((after[key] - before[key] + 180) % 360 - 180)
            values.append(delta/minutes)
        e0, e1 = before["sun_elevation"], after["sun_elevation"]
        # A segment's linear interpolation has the same slope on any clipped
        # sub-span. Any overlap with (-18, 6) therefore uses the full-segment
        # slope; its sign makes a drop toward lower sun positive in both rising
        # and setting sequences.
        if e0 != e1 and max(e0, e1) > -18 and min(e0, e1) < 6:
            slope = (after["mean_luma"] - before["mean_luma"])/(e1-e0)
            largest_drop = max(largest_drop, slope)
    weather = {}
    for key, values in rates.items():
        bound = T[key + "_rate"]
        count = sum(value > bound for value in values)
        p90 = float(np.percentile(values, T["weather_percentile"])) if values else 0.0
        weather[key] = {"p90_per_minute": p90, "bound": bound, "exceedances": count,
                        "churn": p90 > bound and count >= T["weather_min_exceedances"]}
    flags = sorted({flag for frame in frames for flag in frame["flags"]})
    continuity = twilight_continuity(frames)
    flags.extend(sorted({flag for run in continuity for flag in run["flags"]}))
    if any(c["weather_eligible"] and c["ratio"] < T["twilight_ratio_min"] for c in crossings):
        flags.append("TWILIGHT_CLIFF")
    if any(not c["weather_eligible"] and c["ratio"] < T["twilight_ratio_min"] for c in crossings):
        flags.append("TWILIGHT_WEATHER_INELIGIBLE")
    if any(value["churn"] for value in weather.values()):
        flags.append("WEATHER_CHURN")
    layers = [("whole_frame", "ratio"), ("ground_band", "ground_ratio"), ("sky_band", "sky_ratio")]
    failed_layers = [name for name, key in layers if any(c["weather_eligible"] and
                     c[key] < T["twilight_ratio_min"] for c in crossings)]
    night = [f for f in frames if f["sun_elevation"] < T["night_sun_max"] and
             f["moon_illumination"] >= T["moon_min"] and f["cloud_coverage"] < T["clear_cloud_max"]
             and f["storm_intensity"] == 0 and f["rain_intensity"] == 0]
    return {"twilight_failed_layers": failed_layers,
            "twilight_continuity": continuity,
            "night_luma_min": {name: min((f[key] for f in night), default=None) for name, key in
                               (("whole_frame", "mean_luma"), ("ground_band", "ground_luma"), ("sky_band", "sky_luma"))},
            "n_frames": len(frames), "frames": frames, "twilight_crossings": crossings,
            "twilight_weather_eligible": all(c["weather_eligible"] for c in crossings) if crossings else None,
            "ground_ratio_min": min((c["ground_ratio"] for c in crossings if c["weather_eligible"]), default=None),
            "largest_twilight_drop_per_degree": largest_drop,
            "weather_rates": weather, "flags": sorted(flags)}


def analyze_frames(pairs, *, showcase_view=None):
    """Keep only the scalar metrics for each frame, including optional plant measurements."""
    frames = []
    for pair in pairs:
        if len(frames) >= MAX_FRAMES:
            raise ValueError("too many frames")
        frames.append(analyze_frame(*pair, showcase_view=showcase_view))
    report = summarize(frames)
    if "leaf_rg" in frames[0] or "leaf_rg" in frames[-1]:
        if len(frames) < 2 or not all("leaf_rg" in f for f in (frames[0], frames[-1])):
            raise ValueError("season requires two masked endpoints")
        delta = frames[-1]["leaf_rg"] - frames[0]["leaf_rg"]
        report["leaf_rg_increase"] = delta
        if delta < T["leaf_rg_increase_min"]:
            report["flags"].append("NO_AUTUMN_SHIFT")
    return report


@contextmanager
def regular_file(path):
    """Open once, verify that same descriptor; refuse pipes without blocking."""
    descriptor = os.open(path, os.O_RDONLY | getattr(os, "O_NONBLOCK", 0) | getattr(os, "O_BINARY", 0))
    with os.fdopen(descriptor, "rb") as stream:
        if not stat.S_ISREG(os.fstat(stream.fileno()).st_mode):
            raise ValueError(f"not a regular capture file: {path.name}")
        yield stream


def load_pairs(directory, season=False):
    import numpy as np
    from PIL import Image

    # Bound ALL directory entries visited (including unrelated files). Pair
    # manifests and images before analysis so an orphan cannot silently pass.
    images, manifests = {}, set()
    with os.scandir(directory) as entries:
        for index, entry in enumerate(entries):
            if index >= MAX_DIRECTORY_ENTRIES:
                raise ValueError("too many directory entries")
            name = entry.name
            if not name.startswith("frame_"):
                continue
            if name.endswith(".season.pgm"):
                season = True
                continue
            if name.endswith(".ppm"):
                stem = name[:-4]
                images[stem] = directory/name
            elif name.endswith(".manifest.json"):
                stem = name[:-14]
                manifests.add(stem)
            else:
                continue
            if not stem[6:].isdigit():
                raise ValueError("frame names must have numeric indices")
            if len(images) > MAX_FRAMES or len(manifests) > MAX_FRAMES:
                raise ValueError("too many frames")
    if images.keys() != manifests:
        raise ValueError("each frame must have both an image and a manifest")
    # Numeric ordering supports both padded and unpadded capture indices.
    ordered = sorted(images, key=lambda stem: int(stem[6:]))
    if len({int(stem[6:]) for stem in ordered}) != len(ordered):
        raise ValueError("duplicate frame index")
    for stem in ordered:
        path = images[stem]
        with regular_file(path.with_suffix(".manifest.json")) as stream:
            data = stream.read(MAX_MANIFEST_BYTES + 1)
            if len(data) > MAX_MANIFEST_BYTES:
                raise ValueError("manifest exceeds byte bound")
            manifest = json.loads(data)
        with regular_file(path) as stream, Image.open(stream) as im:
            if im.width < 1 or im.height < 1 or im.width*im.height > MAX_PIXELS:
                raise ValueError("capture exceeds pixel bound")
            a = np.asarray(im.convert("RGB"))
        if season and stem in (ordered[0], ordered[-1]):
            with regular_file(path.with_suffix(".season.pgm")) as stream:
                metrics = frame_defects.measure_plants(stream, a)
            if metrics["leaf_rg"] is None:
                raise ValueError("season endpoint has no measurable procgen leaves")
            yield a, manifest, metrics
        else:
            yield a, manifest


def md(report):
    lines = [f"# Time-lapse critique — {report['n_frames']} frames", "",
             "Flags: " + (", ".join(report["flags"]) or "none"), "",
             "| Passage | Luma +2 | Luma -5 | Ratio | Ground ratio | Sky ratio | Weather eligible |",
             "|---|---:|---:|---:|---:|---:|---|"]
    for crossing in report["twilight_crossings"]:
        lines.append(f"| {crossing['direction']} | {crossing['luma_plus2']:.2f} | "
                     f"{crossing['luma_minus5']:.2f} | {crossing['ratio']:.3f} | "
                     f"{crossing['ground_ratio']:.3f} | {crossing['sky_ratio']:.3f} | {crossing['weather_eligible']} |")
    if report["twilight_continuity"]:
        lines += ["", "| Frames | Largest ground step | At frame | Median step | Min ground/sky (0 to −6°) |",
                  "|---|---:|---:|---:|---:|"]
        for run in report["twilight_continuity"]:
            ratio = run["min_ground_sky"]
            minimum = "unmeasured" if ratio is None else f"{ratio:.3f}"
            lines.append(f"| {run['first_frame']}–{run['last_frame']} | {run['max_step']:.2f} | "
                         f"{run['step_frame']} | {run['median_step']:.2f} | {minimum} |")
    lines += ["", f"Largest twilight drop/degree: {report['largest_twilight_drop_per_degree']:.3f}", "",
              "| Weather metric | p90/minute | Bound |", "|---|---:|---:|"]
    for key, value in report["weather_rates"].items():
        lines.append(f"| {key} | {value['p90_per_minute']:.3f} | {value['bound']:.3f} |")
    lines += ["", "Twilight failed layers: " + (", ".join(report["twilight_failed_layers"]) or "none"),
              "", "| Night layer | Minimum luma |", "|---|---:|"]
    for layer, minimum in report["night_luma_min"].items():
        lines.append(f"| {layer} | {minimum if minimum is not None else 'unmeasured'} |")
    if "leaf_rg_increase" in report:
        lines.append("")
        lines.append(f"Leaf R/G increase: {report['leaf_rg_increase']:.3f} "
                     f"(minimum {T['leaf_rg_increase_min']:.2f})")
    return "\n".join(lines)


# Either coverage flag owes all three horizon checks, including when no helper judged.
UNSUPPORTED_BAND_INPUTS = frozenset(("horizon_glow", "horizon_row_step_excess",
                                    "horizon_bright_band_excess"))


# Boolean frame-record flags that owe band checks; the producer always writes true or false.
BAND_COVERAGE_FLAGS = ("horizon_band_unsupported", "horizon_band_unjudged")


def owed_band_checks(records):
    """Band checks that the frame records oblige a time-lapse verdict to carry."""
    coverage_input = any(record.get("horizon_band_unsupported") is True
                         or record.get("horizon_band_unjudged") is True for record in records)
    return tuple(dict.fromkeys(check for key, (checks, _) in BAND_CHECK_INPUTS.items()
                               if any(record.get(key) is not None for record in records)
                               or (coverage_input and key in UNSUPPORTED_BAND_INPUTS) for check in checks))


def validate_native_frame_records(frames, records):
    """Require enough typed inputs to derive every conditional band-check obligation."""
    if type(frames) is not int or not 1 <= frames <= MAX_FRAMES:
        raise ValueError(f"native verdict frames must be an integer in [1, {MAX_FRAMES}]")
    if not isinstance(records, list) or len(records) != frames:
        raise ValueError("native verdict frame_records must be an array with length equal to frames")
    # At most MAX_FRAMES records, with a fixed number of band inputs per record.
    for index, record in enumerate(records):
        context = f"native verdict frame_records[{index}]"
        if not isinstance(record, dict):
            raise ValueError(f"{context} must be an object")
        for key, (_, types) in BAND_CHECK_INPUTS.items():
            if key not in record:
                raise ValueError(f"{context} missing field {key}")
            value = record[key]
            try:
                valid = (value is None or (type(value) in types
                         and (type(value) not in (int, float) or math.isfinite(value))))
            except OverflowError:
                valid = False
            if not valid:
                expected = "an object" if types == (dict,) else "a finite number"
                raise ValueError(f"{context} {key} must be null or {expected}")
        # The producer always writes both coverage flags, never both true; a record without one
        # could owe no band checks and still pass, so strict requires both (release gates agree).
        for key in BAND_COVERAGE_FLAGS:
            if key not in record:
                raise ValueError(f"{context} missing field {key}")
        if all(record[key] is True for key in BAND_COVERAGE_FLAGS):
            raise ValueError(f"{context} horizon_band_unsupported and horizon_band_unjudged are mutually exclusive")


def validate_capture_records(records, frames):
    """Bind the existing native metrics to this capture, in capture order."""
    if len(records) != len(frames):
        raise ValueError("native verdict frame count differs from analyzed capture")
    fields = (("sun_elevation_degrees", "sun_elevation"),
              ("mean_display_luma", "mean_luma"),
              ("moon_illumination", "moon_illumination"))
    # At most MAX_FRAMES records and three scalar comparisons per record. Compare
    # equivalent float/double calculations with absolute tolerances: sun direction
    # is serialized as float, and asin loses precision near the zenith/nadir.
    # Weather fields have different raw/overlay meanings in manifests and native
    # records; use the agreed lighting and RGB8 image metrics for capture matching.
    for index, (record, frame) in enumerate(zip(records, frames)):
        context = f"native verdict frame_records[{index}] differs from analyzed capture"
        tick = record.get("simulation_tick")
        if type(tick) is not int or tick != frame["simulation_tick"]:
            raise ValueError(f"{context}: simulation_tick")
        for native_key, capture_key in fields:
            value = record.get(native_key)
            if type(value) not in (int, float):
                raise ValueError(f"{context}: {native_key} must be a finite number")
            try:
                delta = value - frame[capture_key]
                tolerance = 0.02 if native_key == "sun_elevation_degrees" else 0.0001
                matches = math.isfinite(value) and abs(delta) <= tolerance
            except OverflowError:
                matches = False
            if not matches:
                raise ValueError(f"{context}: {native_key}")


def read_native_verdict(path, strict=False, capture_frames=None):
    with regular_file(path) as stream:
        data = stream.read(MAX_VERDICT_BYTES + 1)
    if len(data) > MAX_VERDICT_BYTES:
        raise ValueError("native verdict exceeds byte bound")
    native = json.loads(data)
    if not isinstance(native, dict) or native.get("schema") != "luminumbra.verdict.v1":
        raise ValueError("expected native schema luminumbra.verdict.v1")
    checks = native.get("checks", [])
    if not isinstance(checks, list) or any(not isinstance(check, dict) for check in checks):
        raise ValueError("native verdict checks must be objects in an array")
    records = native.get("frame_records")
    if strict:
        validate_native_frame_records(native.get("frames"), records)
    elif records is not None and (not isinstance(records, list)
                                or any(not isinstance(record, dict) for record in records)):
        raise ValueError("native verdict frame_records must be objects in an array")
    # Coverage flags gate which band checks are owed, so only real booleans are accepted: a
    # truthy non-boolean such as 1 would otherwise be ignored and let strict omit the checks.
    if any(key in record and not isinstance(record[key], bool)
           for record in records or () for key in BAND_COVERAGE_FLAGS):
        raise ValueError("native verdict horizon band coverage flags must be booleans")
    if strict and capture_frames is not None:
        validate_capture_records(records, capture_frames)
    twilight = next((check for check in checks if check.get("id") == "twilight_cliff"), {})
    known = {}
    for check in checks:
        identifier = check.get("id")
        if identifier in NATIVE_CHECKS:
            if identifier in known:
                raise ValueError("duplicate native check id")
            known[identifier] = check
    flags = []
    for identifier, check in known.items():
        status = check.get("status")
        if status == "fail":
            flags.append("NATIVE_" + identifier.upper())
        elif status != "pass":
            flags.append("NATIVE_UNMEASURED_" + identifier.upper())
    # Any mode but "survey" is held to the full time-lapse set, so a malformed mode fails closed.
    survey = native.get("mode") == "survey"
    mandatory = MANDATORY_CHECKS["survey" if survey else "timelapse"]
    owed = () if survey else owed_band_checks(records or ())
    flags.extend("NATIVE_MISSING_" + identifier.upper() for identifier in mandatory + owed
                 if identifier not in known)
    if any(check.get("id") not in NATIVE_CHECKS for check in checks):
        flags.append("NATIVE_UNKNOWN_CHECK")
    verdict = native.get("verdict")
    if verdict != "pass":
        flags.append("NATIVE_VERDICT_" + (verdict.upper() if verdict in ("fail", "unmeasured") else "INVALID"))
    return {"checks": known or None,
            "flags": flags or None,
            "failed_layers": twilight.get("failed_layers"),
            "verdict": verdict, "weather_pin": native.get("weather_pin"),
            "twilight_status": twilight.get("status"), "twilight_measured": twilight.get("measured"),
            "ground_band_ratio": twilight.get("ground_band_ratio"),
            "weather_eligible": twilight.get("weather_eligible")}


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=["analyze"])
    parser.add_argument("frames_dir", type=Path)
    parser.add_argument("--season", action="store_true",
                        help="require first and last frame_*.season.pgm material masks")
    parser.add_argument("--strict", action="store_true")
    parser.add_argument("--json", type=Path)
    parser.add_argument("--verdict", type=Path)
    args = parser.parse_args(argv)
    try:
        report = analyze_frames(load_pairs(args.frames_dir, args.season))
        if args.verdict:
            report["native_verdict"] = read_native_verdict(args.verdict, strict=args.strict,
                                                         capture_frames=report["frames"])
            report["flags"] = sorted(set(report["flags"]) | set(report["native_verdict"]["flags"] or []))
        payload = json.dumps(report, indent=2, allow_nan=False) + "\n"
        if args.json:
            args.json.write_text(payload, encoding="utf-8")
    except (OSError, ValueError, KeyError, TypeError, OverflowError, RecursionError) as error:
        print(f"Time-lapse critique error: {error}", file=sys.stderr)
        return 2
    print(md(report))
    return int(args.strict and bool(HARD_FLAGS.intersection(report["flags"])))


if __name__ == "__main__":
    sys.exit(main())
