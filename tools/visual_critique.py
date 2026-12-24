#!/usr/bin/env python3
"""Automated, objective (non-AI) visual critique of the world-visual-sweep matrix.

Reads the sweep manifest + cell PNGs and extracts per-cell objective image
metrics, then emits hard defect flags + a structured report (JSON + markdown).
This is the NON-AI half of the dual-track critique: deterministic pixel math,
no model judgement. The AI half (neutral describe + adversarial flaw-hunt) is
produced separately by vision passes and merged by `combine` below.

Usage:
  python tools/visual_critique.py analyze <sweep_dir> [--strict]   # objective only
  python tools/visual_critique.py route <forest_dir> [--strict]    # ordered forest stills
  python tools/visual_critique.py combine <sweep_dir> <ai.json>    # merge AI critique
  python tools/visual_critique.py scene <image> [--config scene.json] [--weather W]
         [--time-of-day T] [--plant-materials MASK.pgm] [--json OUT] [--strict]       # one --scene-config capture
  python tools/visual_critique.py scene frame.ppm --config frame.manifest.json --ground-y Y --strict

  --strict : exit non-zero if ANY objective defect flag is raised. This is the
             mode the WorldVisualSweep validator gate runs. Per the
             process rule, a visual-critique BLOCK is discharged ONLY by a
             passing (flag-free) re-run of this gate -- never by reclassifying a
             flagged cell as "tracked debt". So there is intentionally NO
             allowlist: every flag below blocks until the render is fixed.

A "cell" is one (season,tod,angle,weather) frame. The manifest carries the
ground-truth labels + engine-side counters (foliage_draws, particle_draws,
lightning_active, ...). The objective metrics below are computed from pixels so
they are an INDEPENDENT check on the engine counters and on the rendered look.
"""
import sys, os, json, math
import numpy as np
from PIL import Image
from pathlib import Path

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "rendering", "acceptance"))
import capture_repetition  # noqa: E402
import frame_defects  # noqa: E402  (single-frame detectors, issue #1873)
import lighting_baseline  # noqa: E402  (lighting baseline detectors, issue #2459)

# --- objective thresholds -----------------------------------------------------
# Every threshold is pinned by a fixture in tools/test_visual_critique.py. Do
# not retune one without updating its evidence-backed fixture.
T = {
    "triangles_per_visible_instance": 800,
    "plant_saturation_max": 0.65,  # provisional mean HSV saturation on masked bark and leaves
    "black_frac_dead": 0.92,        # >92% near-black => dead/black frame (night dome was once fully unlit)
    "near_black": 14,               # luma <= this counts as "near black"
    "blown_frac_washed": 0.35,      # >35% blown => washed out (noon sand/far-water sheet clipped to white)
    "blown": 250,                   # luma >= this counts as "blown" highlight
    "low_contrast_std": 6.0,        # whole-frame luma std below this => flat/featureless (grey-fog storm)
    "sky_green_speck_frac": 0.0015, # isolated-green sky fraction => firefly speckle (cyan-billboard foliage era)
    "cloud_struct_std_min": 8.0,    # up-storm sky luma std below this => flat overcast (no cloud structure)
    "aurora_dusk_chroma_frac": 0.010, # green/magenta chroma in a dusk sky => aurora leaking out of night
    "foliage_ground_green_min": 0.010, # daytime down-view: ground green-cover floor (foliage must be present)
    "rain_anis_min": 1.15,          # storm: vertical/horizontal gradient ratio floor (rain reads as streaks)
    # --- visual-fidelity floor ------------------------------------------------
    # Terrain micro-contrast is brightness-normalized ground detail: mean |Laplacian| of
    # the ground luma divided by mean ground luma. The raw |Laplacian| metric retained
    # below for telemetry scales with absolute luma, making it unsuitable as a gate across
    # lighting conditions. The normalized metric is light-independent: flat/untextured
    # terrain -> ~0 at any time of day; a detailed surface carries visible relative
    # contrast. The floor is judged only on down-pitched daytime-clear cells because
    # eye-level horizon views legitimately minify distant terrain. Its fixture is pinned
    # by tools/test_visual_critique.py. Calibration on native 3840x1600 down35 clear
    # sweep captures (summer, 13 sweeps, 39 cells) gave healthy ground detail ranges:
    # dawn 0.0692-0.0790, noon 0.0598-0.0611, dusk 0.0545-0.0555 (13 cells each).
    # The old 0.08 floor would reject every healthy cell. Floors 0.04/0.0344/0.04
    # retain at least 1.36x healthy margin. Gaussian blur on real full-size PNGs
    # passes at sigma 1 output pixel and flags at sigma 2 for all three times.
    # No real blurry capture existed: this value is bracketed rather than fitted.
    # Real-capture scores are pinned by tools/test_visual_critique_gate.py.
    "fidelity_relative_detail_min": 0.04,  # |Laplacian|/luma floor (light-independent)
    # Per-time-of-day raking scale on the fidelity floor: overhead noon light casts less
    # micro-shadow than raking dawn/dusk light on the same texture, so noon's bar is lower
    # (sun-elevation awareness; see the LOW_TEXTURE_DETAIL gate). Missing tod -> 1.0.
    "raking_floor_scale": {"dawn": 1.0, "noon": 0.86, "dusk": 1.0},
    "fidelity_luma_floor": 8.0,            # eps for the division; below this a cell is too dark to judge
    "fidelity_detail_min": 8.0,            # RAW |Laplacian| floor — telemetry only now (light-coupled; superseded)
    # Issue #1536: three native sweeps separate straight sky steps from trees:
    # weakest seam supports 16.5% of rows; strongest clean candidate supports
    # 12.9%. Require BOTH persistence and a column/median contrast ratio.
    "seam_column_ratio": 10.0,
    "seam_run_fraction": 0.145,
    "seam_row_ratio": 6.0,
    "seam_row_floor": 1.0,       # summed 8-bit RGB; quantization must not be a step
    "seam_column_floor": 0.01,
    "seam_edge_columns": 4,
    # A seam column must also out-step its own neighbourhood: the mean step over
    # columns 3..8 either side, times this ratio. The glow around a lightning bolt
    # is a broad steep gradient (every neighbour steps alike), not a seam. On the
    # four native sweeps: weakest seam 1.14, strongest clean cell 0.75 (storms <= 0.75).
    "seam_local_window": 8,
    "seam_local_gap": 2,
    "seam_local_ratio": 3.0,
    "sky_band_start": 0.02,
    "sky_band_end": 0.30,
    # Issue #1516: red-dome sweep has >=2 blue-starved thirds in all four
    # dusk level/up clear cells; corrected sweeps have zero starved thirds.
    "dusk_blue_red_min": 0.40,
    "dusk_starved_thirds": 2,
}

# Flags that BLOCK the gate in --strict mode. All objective defect flags are
# blocking by design (no reclassification escape hatch). Listed explicitly so a
# new flag must be consciously added here to gain blocking power, and so the
# fixture test can assert the set is complete.
HARD_FLAGS = {
    "TRIANGLES_PER_VISIBLE_INSTANCE",
    "PLANT_OVERSATURATED",
    "DEAD_BLACK_FRAME",
    "FLAT_DARK_NO_DETAIL",
    "WASHED_OUT",
    "GREEN_SKY_SPECKLE",
    "NIGHT_STORM_TOO_BLACK",
    "CLOUDS_FLAT_NO_STRUCTURE",
    "AURORA_AT_DUSK",
    "FOLIAGE_SPARSE",
    "SKY_VERTICAL_SEAM",
    "DUSK_DOME_NO_BLUE",
}
# Issue #1873 single-frame detectors (tools/frame_defects.py). The last three thresholds
# are provisional until a native recapture confirms them (see that module's docstring).
HARD_FLAGS.update(frame_defects.FLAGS)
HARD_FLAGS.update(capture_repetition.THRESHOLDS)
HARD_FLAGS.update(("CHUNK_LUMA_STEP", "CHUNK_GRASS_STEP"))

# Visual-FIDELITY-FLOOR flags (owner principle: minimum realistic fidelity at the
# Battlefield 4/ / Frostbite level — don't ship flat/low-fi visuals). Distinct
# from the DEFECT flags above: those catch BROKEN renders, these catch renders that
# work but fall below the beauty floor. They BLOCK in --strict exactly like the
# defect flags, so the critique enforces the floor; a fidelity BLOCK is discharged
# only by raising the visuals (e.g. texturing the far/near terrain), never by
# reclassification. (These are expected to fire on the current sub-floor visuals —
# that is the point: the gate now objectively reflects "the visuals are not there
# yet" and drives the work.)
FIDELITY_FLAGS = {
    "LOW_TEXTURE_DETAIL",
}

# At 400px reference height, native 3840x1600 clear down35 captures score
# dawn/noon/dusk 0.070/0.060/0.055; sigma-4 blur scores 0.014/0.011/0.021.
# This scale separates texture from broad terrain shape. Smaller frames stay native.
DETAIL_REFERENCE_HEIGHT = 400

# SkyDeckMetrics.h issue #1519 native calibration; keep these bounds in sync.
SKY_DECK_MAX_LOW_ANISOTROPY = 0.38
SKY_DECK_MIN_HIGH_CONTRAST = 0.08
SKY_DECK_MIN_CLOUD_COVERAGE = 0.75
# SkyBandMetrics.h provisional issue #1547 audit bounds, pending native confirmation.
SKY_BAND_CLEAR_CLOUD_COVERAGE_MAX = 0.6
HORIZON_ROW_STEP_MAX_EXCESS = 0.75
HORIZON_BRIGHT_BAND_MAX_EXCESS = 10.0
AURORA_STEP_MAX_EXCESS = 1.0
HORIZON_STEP_SLACK = 0.25  # render_smoke_test WorstSingleRowStepExcess
AURORA_STEP_SLACK = 0.5
SKY_BAND_MIN_DIMENSION = 8  # SkyBandMetrics.h input minimum
SKY_BAND_DOWNSAMPLE = 4  # SkyBandMetrics.h 4x box filter
HORIZON_BAND_TOP_FRACTION = 0.20  # SkyBandMetrics.h issue #1547 framing
HORIZON_BRIGHT_BAND_ROWS = 8  # SkyBandMetrics.h issue #1547 framing
AURORA_BAND_TOP_PERCENT = 2  # SkyBandMetrics.h existing seam framing
AURORA_BAND_BOTTOM_PERCENT = 30  # SkyBandMetrics.h existing seam framing
SKY_STEP_NEIGHBOUR_RADIUS = 2  # render_smoke_test WorstSingleRowStepExcess
SKY_BAND_MAX_DIMENSION = 4096  # SkyBandMetrics.h bounded RGB8 contract
HARD_FLAGS.update({"SKY_DECK_STREAKS_NATIVE", "SKY_DECK_FLAT_NATIVE", "HORIZON_ROW_STEP",
                   "HORIZON_BRIGHT_BAND", "AURORA_PANEL_STEPS"})


# Showcase bounds are in RGB8 display levels. Provisional until the native
# recapture. Use the same camera and weather for the two sides of a comparison.
HARD_FLAGS.update({"MOON_DISC_MISSING", "NIGHT_HORIZON_BAND", "NIGHT_HORIZON_DARK_BAND",
                   "AURORA_STRAIGHT_EDGE",
                   "STORM_FOG_TINT", "SHRUB_DISC"})
HARD_FLAGS.update({lighting_baseline.TINT_REGRESSION_FLAG,
                   lighting_baseline.NIGHT_READABILITY_FLAG})


def moon_disc(a, camera, toward):
    """Compact bright component at the projected moon. None means out of view."""
    if toward[1] <= 0 or not camera:
        return None
    if "forward" in camera:
        front = np.asarray(camera["forward"], dtype=float)
        fov = camera.get("vertical_fov_degrees", 45)
    elif "yaw" in camera and "pitch" in camera:
        yaw, pitch = map(math.radians, (camera["yaw"], camera["pitch"]))
        front = np.array([math.cos(yaw)*math.cos(pitch), math.sin(pitch),
                          math.sin(yaw)*math.cos(pitch)])
        fov = camera.get("fov", 45)
    else:
        return None
    right = np.cross(front, (0, 1, 0))
    depth = np.dot(toward, front)
    if depth <= 0 or np.linalg.norm(right) < 1e-6:
        return None
    right /= np.linalg.norm(right)
    h, w = a.shape[:2]
    scale = h / (2 * math.tan(math.radians(fov)/2) * depth)
    x = w/2 + scale * np.dot(toward, right)
    y = h/2 - scale * np.dot(toward, np.cross(right, front))
    # The shader's soft limb starts at dot=.996. Search to twice that
    # angular radius, allowing off-axis perspective stretching.
    radius = max(2., .09*scale)
    if not (0 <= x < w and 0 <= y < h):
        return None
    left, top = max(0, int(x-2*radius)), max(0, int(y-2*radius))
    roi = luma(a[top:math.ceil(y+2*radius), left:math.ceil(x+2*radius)])
    blobs, _ = frame_defects.components(roi >= 190, True, max(6, int(.15*radius**2)))
    for c in blobs:
        dx = left + (c["x0"]+c["x1"]+1)/2 - x
        dy = top + (c["y0"]+c["y1"]+1)/2 - y
        bw, bh = c["x1"]-c["x0"]+1, c["y1"]-c["y0"]+1
        if (math.hypot(dx, dy) <= .6*radius and max(bw, bh) <= 2.8*radius
                and min(bw, bh) >= .4*max(bw, bh) and c["pixels"] >= .5*bw*bh):
            return c["pixels"]
    return 0


def night_horizon_step(a, horizon, fov):
    """Median column change over ~.005 radians, including multi-row ramps."""
    h = len(a)
    focal = h / (2*math.tan(math.radians(fov)/2))
    stride = max(1, round(.005*focal))
    end = int(horizon)
    band = luma(a[max(0, end-round(.11*focal)):end])
    if not 0 < end <= h or len(band) <= stride:
        return None
    # Only a coherent step across most columns counts. A jagged treeline
    # moves between columns and isolated stars have negligible support.
    steps = np.median(band[:-stride] - band[stride:], axis=1)
    return float(np.abs(steps).max() * .005*focal/stride)


def night_horizon_deficit(a, horizon, fov):
    """How much darker the sky is at the horizon than up to 12 degrees above it.

    None means too little open sky. Night sky is blue; terrain and trees are not."""
    h = len(a)
    focal = h / (2*math.tan(math.radians(fov)/2))
    end = int(horizon - .01*focal)
    top = max(0, int(horizon - .21*focal))
    if not 0 < end < h or end - top < .06*focal:
        return None
    band = a[top:end].astype(np.float32)
    open_sky = band[..., 2] - band[..., 0] >= 12
    light = luma(band)
    rows = np.array([np.median(light[y, open_sky[y]]) if open_sky[y].mean() >= .1 else np.nan
                     for y in range(len(band))])
    low = rows[-max(1, round(.015*focal)):]
    if np.isnan(low).all():
        return None
    return float(np.nanmax(rows) - np.nanmedian(low))


def aurora_straight_edge(sky):
    """Longest uninterrupted horizontal or vertical boundary in the teal mask."""
    r, g, b = sky.transpose(2, 0, 1)
    mask = (g-r >= 24) & (g >= b-6) & (b-r >= 10)
    longest = 0
    for plane in (mask, mask.T):
        edge = plane[1:] != plane[:-1]
        if edge.size:
            # Distances since the last non-edge, without counting image borders.
            x = np.arange(1, edge.shape[1]+1, dtype=np.int32)
            last = np.maximum.accumulate(np.where(edge, 0, x), axis=1)
            longest = max(longest, int((x-last).max()))
    return longest


def storm_fog_hue(ground):
    """Estimate the veil from smooth lower-scene tiles, excluding green cover."""
    h, w = ground.shape[:2]
    size = max(4, h//24)
    if min(h, w) < size:
        return None
    tiles = ground[:h//size*size, :w//size*size].reshape(h//size, size, w//size, size, 3)
    # Reject textured soil, near-black shadow, highlights and green objects.
    rgb = tiles.mean(axis=(1, 3))
    r, g, b = rgb.transpose(2, 0, 1)
    smooth = tiles.std(axis=(1, 3)).max(axis=-1) <= 6
    fog = smooth & (g >= 28) & (g <= 230) & (g-r <= np.maximum(8, .5*(g-b)))
    if fog.sum() < max(4, .1*fog.size):
        return None
    r, g, b = rgb[fog].T
    chroma = rgb[fog].max(axis=1) - rgb[fog].min(axis=1)
    # Yellow-brown through yellow-green (35..90 degrees). Ignore neutral
    # quantization noise, where hue alone is unstable.
    olive = (chroma >= 8) & (g-b >= .58*chroma) & (r-b >= .5*chroma)
    return {"chroma": float(np.percentile(chroma, 75)), "olive_fraction": float(olive.mean())}


def shrub_disc_iou(ground):
    """Best overlap of a complete green silhouette with its equal-area disc."""
    r, g, b = ground.transpose(2, 0, 1)
    mask = (g > r+8) & (g > b+8) & (g > 35)
    blobs, _ = frame_defects.components(mask, True, min_pixels=80)
    best = 0.
    for c in blobs:
        if (min(c["x0"], c["y0"]) == 0 or c["x1"]+1 == mask.shape[1]
                or c["y1"]+1 == mask.shape[0]):
            continue
        y, left, right = c["rows"], c["c0"], c["c1"]
        area = c["pixels"]
        cx = np.dot(right-left, left+right-1)/(2*area)
        cy = np.dot(right-left, y)/area
        # Intersect horizontal runs analytically. No per-blob frame allocations.
        radius2 = area/math.pi
        half = np.sqrt(np.maximum(0, radius2 - (y-cy)**2))
        lengths = np.minimum(right, np.floor(cx+half)+1) - np.maximum(left, np.ceil(cx-half))
        overlap = np.maximum(0, lengths[half > 0]).sum()
        best = max(best, float(overlap/(2*area-overlap)))
    return best


def showcase_metrics(a, m):
    metrics, flags = {}, []
    h = len(a)
    if m.get("storm") or m.get("weather") == "storm":
        if not m.get("pitched_up") and m.get("angle") != "water":
            # Keep native resolution. A distant card can be only ten pixels
            # wide even in a large capture.
            ground = a[h//2:]
            fog = metrics["storm_fog"] = storm_fog_hue(ground)
            if fog and (fog["chroma"] > 18 or fog["olive_fraction"] > .1):
                flags.append("STORM_FOG_TINT")
            metrics["shrub_disc_iou"] = shrub_disc_iou(ground)
            if metrics["shrub_disc_iou"] >= .90:
                flags.append("SHRUB_DISC")
        return metrics, flags
    if (m.get("tod") != "night" or m.get("weather") not in (None, "clear", "none")
            or m.get("cloud_coverage", 0) >= SKY_BAND_CLEAR_CLOUD_COVERAGE_MAX
            or m.get("angle") == "water"):
        return metrics, flags
    camera = m.get("camera", {})
    fov = camera.get("vertical_fov_degrees", camera.get("fov", 45 if camera else 75))
    if not 0 < fov < 180:
        raise ValueError("invalid camera field of view")
    pitch = math.radians(camera.get("pitch", 25 if m.get("pitched_up") else 0))
    if "forward" in camera:
        pitch = math.asin(np.clip(camera["forward"][1], -1, 1))
    horizon = h/2 * (1 + math.tan(pitch)/math.tan(math.radians(fov)/2))
    if not m.get("pitched_down") and horizon > 0:
        sky = a[:min(h, int(horizon))]
        edge = metrics["aurora_edge_pixels"] = aurora_straight_edge(sky)
        if edge >= max(14, .18*h):
            flags.append("AURORA_STRAIGHT_EDGE")
        step = metrics["night_horizon_step"] = night_horizon_step(a, horizon, fov)
        if step is not None and step > 6:
            flags.append("NIGHT_HORIZON_BAND")
        deficit = metrics["night_horizon_deficit"] = night_horizon_deficit(a, horizon, fov)
        # Mirrors HORIZON_BRIGHT_BAND: the skyline may be brighter, never a dark strip.
        if deficit is not None and deficit > HORIZON_BRIGHT_BAND_MAX_EXCESS:
            flags.append("NIGHT_HORIZON_DARK_BAND")
    if camera:
        # The moon is opposite the sun. Native manifests record the actual
        # sun travel direction, including seasonal tilt. Scene recipes without
        # a manifest use the season-neutral ComputeSunGeometry convention.
        if "sun_travel" in m:
            toward = np.asarray(m["sun_travel"])
        else:
            angle = 2*math.pi*float(m.get("time_of_day", .5))
            toward = np.array((math.sin(angle), -math.cos(angle), -.2))
        pixels = metrics["moon_disc_pixels"] = moon_disc(a, camera, toward/np.linalg.norm(toward))
        if pixels == 0:
            flags.append("MOON_DISC_MISSING")
    return metrics, flags


def isolated_step(values, slack):
    steps = np.abs(np.diff(values))
    if not len(steps):
        return None, None
    # At most 1023 steps, five neighbours per candidate, no quadratic scratch.
    excess = []
    for i, value in enumerate(steps):
        neighbours = [steps[j] for j in range(max(0, i-SKY_STEP_NEIGHBOUR_RADIUS), min(len(steps), i+SKY_STEP_NEIGHBOUR_RADIUS+1)) if j != i]
        excess.append(float(value) - (2*max(neighbours, default=0) + slack))
    index = int(np.argmax(excess))
    return excess[index], (index+1)/len(values)


def capture_band_metrics(a, m):
    """Native 4x box reduction, top-counted rows, plus manifest measurements."""
    metrics, flags = {}, set()
    h, w = a.shape[:2]
    angle, tod = m.get("angle"), m.get("tod")
    level = angle in ("yaw120", "yaw240")
    coverage = m.get("cloud_coverage", 0.0)
    coverage = coverage if isinstance(coverage, (int, float)) and math.isfinite(coverage) else 0.0
    deck = bool(m.get("storm")) and coverage >= SKY_DECK_MIN_CLOUD_COVERAGE and angle in ("yaw120", "yaw240", "up25")
    horizon = level and (tod == "night" or m.get("storm") or coverage >= SKY_DECK_MIN_CLOUD_COVERAGE)
    bright = horizon and coverage >= SKY_DECK_MIN_CLOUD_COVERAGE
    aurora = tod == "night" and not m.get("storm") and coverage < SKY_BAND_CLEAR_CLOUD_COVERAGE_MAX and angle in ("yaw120", "yaw240", "up25")
    rules = (("deck_low_aniso", "SKY_DECK_STREAKS_NATIVE", SKY_DECK_MAX_LOW_ANISOTROPY, deck and level and m.get("deck_judged"), False),
             ("deck_high_cv", "SKY_DECK_FLAT_NATIVE", SKY_DECK_MIN_HIGH_CONTRAST, deck and m.get("deck_judged"), True),
             ("horizon_row_step_excess", "HORIZON_ROW_STEP", HORIZON_ROW_STEP_MAX_EXCESS, horizon, False),
             ("horizon_bright_band_excess", "HORIZON_BRIGHT_BAND", HORIZON_BRIGHT_BAND_MAX_EXCESS, bright, False),
             ("aurora_column_step_excess", "AURORA_PANEL_STEPS", AURORA_STEP_MAX_EXCESS, aurora, False))
    for key, flag, bound, eligible, below in rules:
        value = m.get(key)
        metrics[key+"_native"] = value
        if eligible and isinstance(value, (int, float)) and not isinstance(value, bool) and math.isfinite(value):
            if (value < bound if below else value > bound):
                flags.add(flag)
    metrics["aurora_worst_column_fraction_native"] = m.get("aurora_worst_column_fraction")
    for key in ("horizon_row_step_excess", "horizon_bright_band_excess", "aurora_column_step_excess", "aurora_worst_column_fraction"):
        metrics[key+"_pixel"] = None
    if (not horizon and not aurora) or min(h, w) < SKY_BAND_MIN_DIMENSION or max(h, w) > SKY_BAND_MAX_DIMENSION:
        return metrics, flags
    rows, columns = h//SKY_BAND_DOWNSAMPLE, w//SKY_BAND_DOWNSAMPLE
    # At most 4096^2 source pixels and 1024^2 reduced samples. Widen the
    # reduction accumulator without making a full-frame float64 copy.
    reduced = a[:rows*SKY_BAND_DOWNSAMPLE, :columns*SKY_BAND_DOWNSAMPLE].reshape(rows, SKY_BAND_DOWNSAMPLE, columns, SKY_BAND_DOWNSAMPLE, 3).mean(axis=(1, 3), dtype=np.float64)
    plane = luma(reduced)
    if horizon:
        begin, end = int((0.5*h-HORIZON_BAND_TOP_FRACTION*h)/SKY_BAND_DOWNSAMPLE), int(0.5*h/SKY_BAND_DOWNSAMPLE)
        if end-begin >= 2:
            values = np.median(plane[begin:end], axis=1)
            step, _ = isolated_step(values, HORIZON_STEP_SLACK)
            band = float(values[-HORIZON_BRIGHT_BAND_ROWS:].max() - np.median(values[:len(values)//2]))
            metrics["horizon_row_step_excess_pixel"] = step
            if bright:
                metrics["horizon_bright_band_excess_pixel"] = band
            if step > HORIZON_ROW_STEP_MAX_EXCESS:
                flags.add("HORIZON_ROW_STEP")
            if bright and band > HORIZON_BRIGHT_BAND_MAX_EXCESS:
                flags.add("HORIZON_BRIGHT_BAND")
    if aurora:
        begin, end = rows*AURORA_BAND_TOP_PERCENT//100, rows*AURORA_BAND_BOTTOM_PERCENT//100
        if end > begin:
            step, position = isolated_step(plane[begin:end].mean(axis=0), AURORA_STEP_SLACK)
            metrics["aurora_column_step_excess_pixel"] = step
            metrics["aurora_worst_column_fraction_pixel"] = position
            if step > AURORA_STEP_MAX_EXCESS:
                flags.add("AURORA_PANEL_STEPS")
    return metrics, flags


def luma(a):  # a: HxWx3 uint8
    return (0.2126*a[...,0] + 0.7152*a[...,1] + 0.0722*a[...,2])

def detail_energy(L):
    """High-frequency surface detail of a luma plane: mean abs discrete Laplacian
    (4-neighbour). Flat/untextured surfaces -> near 0; textured surfaces (real
    terrain micro-detail, normal-mapped relief) -> markedly higher. This is the
    objective proxy for the visual-fidelity  texture-fidelity floor."""
    if L.shape[0] < 3 or L.shape[1] < 3:
        return 0.0
    lap = np.abs(4.0*L[1:-1, 1:-1] - L[:-2, 1:-1] - L[2:, 1:-1] - L[1:-1, :-2] - L[1:-1, 2:])
    return float(lap.mean())

def reference_detail_energy(L, image_height):
    """Ground Laplacian after integer box reduction to the reference scale.

    Choose the factor from the full capture height, not the ground-third height.
    Partial edge boxes average their actual pixels, retaining the whole region.
    Work and temporary storage are bounded by the input ground pixels.
    """
    factor = max(1, (image_height + DETAIL_REFERENCE_HEIGHT//2) // DETAIL_REFERENCE_HEIGHT)
    if factor == 1:
        return detail_energy(L)
    if L.shape[0] < 3 or L.shape[1] < 3:
        return 0.0
    rows = np.arange(0, L.shape[0], factor)
    cols = np.arange(0, L.shape[1], factor)
    reduced = np.add.reduceat(np.add.reduceat(L, cols, axis=1), rows, axis=0)
    row_sizes = np.minimum(factor, L.shape[0] - rows)
    col_sizes = np.minimum(factor, L.shape[1] - cols)
    reduced = reduced / row_sizes[:, None] / col_sizes[None, :]
    return detail_energy(reduced)

def load(p):
    return np.asarray(Image.open(p).convert("RGB"), dtype=np.float32)

def region(a, part):
    h = a.shape[0]
    if part == "sky":    return a[: h//3]
    if part == "ground": return a[2*h//3 :]
    return a

def isolated_green_mask(a):
    """green-dominant pixels that are LOCAL outliers (firefly specks), not a green field."""
    r, g, b = a[...,0], a[...,1], a[...,2]
    green = (g > r + 28) & (g > b + 28) & (g > 70)
    # local-outlier: brighter than a 5px-shifted neighborhood average on all sides
    L = luma(a)
    nb = np.zeros_like(L)
    for dy, dx in ((5,0),(-5,0),(0,5),(0,-5)):
        nb += np.roll(L, (dy,dx), (0,1))
    nb /= 4.0
    outlier = L > nb + 30
    return green & outlier

def sky_step_metrics(a):
    """Score a fixed column's row support in the 2--30% band.

    Run fraction is the fraction of band rows supporting that same column,
    allowing cloud/tree occlusion. Curved tree silhouettes spread their support
    across columns. Work and temporary storage are bounded by the band pixels.
    Column names identify the pixel on the right of the step.
    """
    h, w = a.shape[:2]
    band = a[int(h*T["sky_band_start"]):int(h*T["sky_band_end"])]
    edge = T["seam_edge_columns"]
    if not len(band) or w <= 2*edge + 1:
        return {"sky_seam_column": None, "sky_seam_run_fraction": 0.0,
                "sky_seam_column_ratio": 0.0, "sky_seam_score": 0.0}
    full = np.abs(np.diff(band, axis=1)).sum(axis=2)
    steps = full[:, edge:-edge]
    means = steps.mean(axis=0)
    ratios = means / max(float(np.median(means)), T["seam_column_floor"])
    row_floor = np.maximum(np.median(steps, axis=1), T["seam_row_floor"])
    sums = np.concatenate([np.zeros((len(full), 1)), np.cumsum(full, axis=1, dtype=np.float64)], axis=1)
    index = np.arange(full.shape[1])

    def window(radius):
        lo = np.clip(index - radius, 0, full.shape[1])
        hi = np.clip(index + radius + 1, 0, full.shape[1])
        return sums[:, hi] - sums[:, lo], hi - lo
    outer, outer_n = window(T["seam_local_window"])
    inner, inner_n = window(T["seam_local_gap"])
    local = (outer - inner) / np.maximum(outer_n - inner_n, 1)
    threshold = np.maximum(T["seam_row_ratio"]*row_floor[:, None],
                           T["seam_local_ratio"]*local[:, edge:-edge])
    runs = (steps > threshold).mean(axis=0)
    scores = np.minimum(ratios/T["seam_column_ratio"], runs/T["seam_run_fraction"])
    i = int(np.argmax(scores))
    return {"sky_seam_column": i + edge + 1,
            "sky_seam_run_fraction": float(runs[i]),
            "sky_seam_column_ratio": float(ratios[i]),
            "sky_seam_score": float(scores[i])}

def chunk_edge_metrics(a, camera, ground_y):
    """Project nearby 16 m borders onto a known, locally flat ground plane.

    Compare paired three-pixel strips on each projected edge with randomly
    offset parallel lines in the same columns. Use the capture manifest's
    unjittered matrices. A camera alone cannot resolve ground elevation.
    """
    if not isinstance(camera, dict) or camera.get("matrix_order") != "column_major":
        raise ValueError("chunk borders require column-major capture matrices")
    convention = "right_handed_reversed_z_zero_to_one_unjittered"
    if camera.get("projection_convention", convention) != convention:
        raise ValueError("unsupported capture projection")
    try:
        view, projection = (np.asarray(camera[key], dtype=float).reshape(4, 4).T
                            for key in ("view", "projection"))
        eye = np.asarray(camera["position"], dtype=float)
    except (KeyError, TypeError, ValueError) as error:
        raise ValueError("invalid capture camera") from error
    vp = projection @ view
    if not (np.isfinite(vp).all() and eye.shape == (3,) and np.isfinite(eye).all()
            and math.isfinite(ground_y)):
        raise ValueError("invalid capture camera or ground height")
    height, width = a.shape[:2]
    rng = np.random.default_rng(2643)
    borders, controls = [], []
    # Ten chunks across the near field, 128 paired samples per edge. Trim
    # intersections and omit foreshortened or mostly offscreen segments.
    i, j = np.indices((10, 10)).reshape(2, -1) - 5
    t = np.linspace(.06, .94, 128)
    for axis in (0, 2):
        for trial in range(9):
            offset = 0 if not trial else rng.uniform(.25, .75, (len(i), 1))
            world = np.ones((len(i), len(t), 4))
            world[..., 1] = ground_y
            world[..., axis] = (np.floor(eye[axis]/16) + i[:, None] + offset)*16
            world[..., 2-axis] = (np.floor(eye[2-axis]/16) + j[:, None] + t)*16
            clip = world @ vp.T
            w = clip[..., 3]
            valid = (w > 0) & (clip[..., 2] >= 0) & (clip[..., 2] <= w)
            xy = clip[..., :2] / np.where(valid, w, 1)[..., None]
            xy = (xy * [1, -1] + 1) * [width/2, height/2]
            valid &= ((xy >= 3) & (xy < [width-3, height-3])).all(axis=-1)
            for line, mask in zip(xy, valid):
                segment = line[mask]
                if len(segment) < 32:
                    continue
                dx, dy = segment[-1] - segment[0]
                length = math.hypot(dx, dy)
                if length < 24:
                    continue
                normal = np.array([-dy, dx])/length
                strips = segment[:, None, :] + np.outer([-.5, -1.5, -2.5, .5, 1.5, 2.5], normal)
                x, y = strips.astype(int).T
                rgb = a[y, x].astype(float)
                r, g, b = rgb.transpose(2, 0, 1)
                green = (g > r+8) & (g > b+8) & (g > 50)
                steps = [abs(p[:3].mean() - p[3:].mean()) for p in (luma(rgb), green)]
                (controls if trial else borders).append(steps)
    metrics = dict(borders=len(borders), controls=len(controls))
    flags = []
    if borders and len(controls) >= 8:
        for index, (key, margin) in enumerate((("luma", 8.), ("grass", .15))):
            step = max(pair[index] for pair in borders)
            background = np.percentile(np.asarray(controls)[:, index], 95)
            bound = max(margin, 2 * background)
            metrics[key] = dict(step=float(step), background_p95=float(background), bound=float(bound))
            if step > bound:
                flags.append("CHUNK_" + key.upper() + "_STEP")
    return metrics, flags


def analyze_cell(path, m):
    """Thin wrapper: load the PNG and run the pure-numpy core. Kept so callers
    that have a file path do not need to touch Pillow themselves; the fixture
    tests call analyze_array directly with synthetic arrays (numpy only)."""
    res = analyze_array(load(path), m)
    res["file"] = os.path.basename(path)
    return res

def model_detail_excess(detail):
    """Recompute the camera pass verdict from counts, independent of display rounding."""
    excess = []
    for name in ("gbuffer", "glass"):
        row = detail[name]
        histogram = row["lod_histogram"]
        proxies = row["merged_proxies"]
        visible = row["visible_instances"]
        triangles = row["submitted_triangles"]
        if (not isinstance(histogram, list) or len(histogram) != 5
                or any(type(n) is not int or n < 0 for n in (*histogram, proxies, visible, triangles))
                or sum(histogram) + proxies != visible):
            raise ValueError(f"Invalid model detail counts for {name}")
        if triangles > T["triangles_per_visible_instance"] * visible:
            excess.append(name)
    return excess


def analyze_array(a, m):
    """Pure-numpy objective critique of one cell. `a` is an HxWx3 float32 RGB
    array (0..255); `m` is the manifest cell dict (labels + engine counters).
    Returns {file,label,metrics,engine,flags}. No file I/O -> directly testable."""
    a = np.asarray(a, dtype=np.float32)
    L = luma(a)
    h, w = L.shape
    n = h*w
    sat = (a.max(-1) - a.min(-1))  # crude saturation (0..255)
    flags = []
    metrics = {
        "mean_luma": float(L.mean()),
        "std_luma": float(L.std()),
        "p1_luma": float(np.percentile(L,1)),
        "p99_luma": float(np.percentile(L,99)),
        "black_frac": float((L <= T["near_black"]).mean()),
        "blown_frac": float((L >= T["blown"]).mean()),
        "mean_sat": float(sat.mean()),
        "sky_luma": float(luma(region(a,"sky")).mean()),
        "ground_luma": float(luma(region(a,"ground")).mean()),
        "ground_detail_energy": detail_energy(luma(region(a,"ground"))),
    }
    # Legacy sweeps and standalone images may predate submission telemetry.
    if "model_detail" in m:
        excess = model_detail_excess(m["model_detail"])
        metrics["model_detail_over_budget"] = excess
        if excess:
            flags.append("TRIANGLES_PER_VISIBLE_INSTANCE")
    band_metrics, band_flags = capture_band_metrics(a, m)
    metrics.update(band_metrics)
    flags.extend(sorted(band_flags))
    scene_metrics, scene_flags = showcase_metrics(a, m)
    metrics.update(scene_metrics)
    flags.extend(scene_flags)
    if "ground_y" in m:
        metrics["chunk_edges"], edges = chunk_edge_metrics(a, m.get("camera"), m["ground_y"])
        flags.extend(edges)
    if m.get("baseline_rgb") is not None:
        tint_bounds = m.get("tint_bounds") or {}
        tint = lighting_baseline.detect_tint_regression(
            a,
            m["baseline_rgb"],
            approved=bool(m.get("approved_tint_scene", False)),
            **tint_bounds,
        )
        metrics["tint_regression"] = tint
        if tint["flag"]:
            flags.append(tint["flag"])
    if m.get("require_night_readability"):
        night_bounds = m.get("night_readability_bounds") or {}
        readability = lighting_baseline.measure_night_readability(a, **night_bounds)
        metrics["night_readability"] = readability
        if readability["flag"]:
            flags.append(readability["flag"])
    # Brightness-normalized micro-contrast: |Laplacian| / mean-luma is light-independent,
    # so the SAME texture scores identically at noon and dusk (the raw |Laplacian| above
    # scales with luma and spuriously fails dim-but-textured terrain). This is the metric
    # the visual-fidelity floor judges on. Measure its Laplacian at a fixed
    # capture scale so enlarged pixels do not dilute detail. Raw telemetry above
    # and the brightness denominator retain their original full-resolution values.
    metrics["ground_relative_detail"] = (
        reference_detail_energy(region(L, "ground"), h)
        / max(metrics["ground_luma"], T["fidelity_luma_floor"]))
    # --- universal flags ---
    if metrics["black_frac"] > T["black_frac_dead"]:
        flags.append("DEAD_BLACK_FRAME")
    if metrics["std_luma"] < T["low_contrast_std"] and metrics["black_frac"] > 0.5:
        flags.append("FLAT_DARK_NO_DETAIL")
    if metrics["blown_frac"] > T["blown_frac_washed"]:
        flags.append("WASHED_OUT")

    # --- green-firefly speckle (the old cyan-billboard foliage bug) ---
    # The "sky" region is the TOP THIRD of the frame, which is only actually sky for
    # level / upward views. In a DOWN-pitched view (e.g. down35) the top third is
    # terrain + foliage, so green tree canopies there are legitimate ground content,
    # NOT sky fireflies. Only run the sky-firefly check where the top third is sky.
    sky = region(a, "sky")
    sky_specks = isolated_green_mask(sky)
    speck_frac = float(sky_specks.mean())
    metrics["sky_green_speck_frac"] = speck_frac
    _is_down_view = str(m.get("angle", "")).startswith("down")
    # Fireflies (the cyan-billboard bug) are SPARSE green dots on a non-green sky. A
    # legitimate AURORA is a connected green FIELD that fills much of the night sky.
    # Distinguish them: if a large fraction of the sky is green-ish, it's an aurora
    # (the night-aurora-presence gate WANTS that) -> not firefly speckle.
    _sr, _sg, _sb = sky[..., 0], sky[..., 1], sky[..., 2]
    green_field_frac = float((((_sg > _sr + 15) & (_sg > _sb + 15)).mean()))
    metrics["sky_green_field_frac"] = green_field_frac
    if (speck_frac > T["sky_green_speck_frac"] and not _is_down_view
            and green_field_frac < 0.06):
        flags.append("GREEN_SKY_SPECKLE")

    storm = bool(m.get("storm"))
    daytime = bool(m.get("daytime"))
    tod = m.get("tod"); angle = m.get("angle")

    sky_visible = not (_is_down_view or m.get("pitched_down") or angle == "water"
                       or m.get("water_aimed"))
    metrics["repetition"], repeats = capture_repetition.measure(L, sky_visible=sky_visible)
    flags.extend(repeats)
    sky_view = sky_visible and (str(angle).startswith(("yaw", "up")) or m.get("pitched_up"))
    if sky_view:
        metrics.update(sky_step_metrics(a))
        if metrics["sky_seam_score"] > 1.0:
            flags.append("SKY_VERTICAL_SEAM")
        if tod == "dusk" and m.get("weather") == "clear" and not storm:
            band = a[int(h*T["sky_band_start"]):int(h*T["sky_band_end"])]
            if len(band) and w >= 3:
                rgb = np.array([third.mean(axis=(0, 1), dtype=np.float64)
                                for third in np.array_split(band, 3, axis=1)])
                ratios = rgb[:, 2] / np.maximum(rgb[:, 0], 1.0)
                starved = int(np.count_nonzero(rgb[:, 2] < T["dusk_blue_red_min"]*rgb[:, 0]))
                metrics["dusk_blue_red_thirds"] = ratios.tolist()
                metrics["dusk_blue_starved_thirds"] = starved
                if starved >= T["dusk_starved_thirds"]:
                    flags.append("DUSK_DOME_NO_BLUE")

    # --- VISUAL-FIDELITY FLOOR: terrain micro-contrast (visual-fidelity  realism) ---
    # Judge ONLY on DOWN-PITCHED daytime-clear cells: those frame NEAR terrain (where
    # micro-detail is the honest signal). Eye-level horizon vistas legitimately minify
    # distant terrain (low detail is correct there, not a defect); pitched-up sky views
    # and water cells put no near terrain in the ground third. The metric is the
    # BRIGHTNESS-NORMALIZED micro-contrast so dim dusk terrain is not penalized for being
    # dark (the raw |Laplacian| floor conflated texture with light level).
    # Sun-elevation (RAKING) awareness: flat OVERHEAD light (noon) casts far less micro-
    # shadow than RAKING low-sun light (dawn/dusk) on the SAME textured surface.
    # Native 3840x1600 clear down35 captures at the 400px reference score
    # dawn/noon/dusk 0.070/0.060/0.055: noon/dawn is ~0.86. Floors of
    # 0.040/0.0344/0.040 leave >=25% healthy margin while rejecting sigma-4 blur
    # (0.014/0.011/0.021) and sigma-10 blur (0.005/0.003/0.008).
    # Pinned by tools/test_visual_critique.py.
    if daytime and not storm and bool(m.get("pitched_down")) and angle != "water":
        floor = T["fidelity_relative_detail_min"] * T["raking_floor_scale"].get(tod, 1.0)
        if metrics["ground_relative_detail"] < floor:
            flags.append("LOW_TEXTURE_DETAIL")

    # --- night-storm legibility: dark but must have SOME structure/contrast ---
    if storm and tod == "night":
        if metrics["black_frac"] > 0.85 and metrics["std_luma"] < 7.0:
            flags.append("NIGHT_STORM_TOO_BLACK")

    # --- cloud structure in up-view storm ---
    if storm and m.get("pitched_up"):
        if metrics["std_luma"] < T["cloud_struct_std_min"]:
            flags.append("CLOUDS_FLAT_NO_STRUCTURE")

    # --- aurora-at-dusk: green/magenta chroma in a dusk sky ---
    if tod == "dusk":
        r,g,bl = sky[...,0], sky[...,1], sky[...,2]
        aurora = ((g > r+20)&(g > bl+10)) | ((r>g+25)&(bl>g+25))  # green curtain or magenta
        af = float(aurora.mean())
        metrics["dusk_sky_chroma_frac"] = af
        if af > T["aurora_dusk_chroma_frac"]:
            flags.append("AURORA_AT_DUSK")

    # --- foliage ground cover in daytime down-view ---
    # The green-cover heuristic ((g>r+8)&(g>bl+8)&(g>50)) only detects foliage
    # reliably under NEUTRAL, BRIGHT daylight. Under warm RAKING light (dawn/dusk)
    # healthy grass reads orange (r>g) and dim (g<50), so the test yields FALSE
    # NEGATIVES — the foliage is present, just warm-lit (measured: noon cover ~0.58
    # vs dusk ~0.008 for the SAME scatter). Foliage placement is time-of-day-
    # invariant, so assert presence on the canonical neutral NOON cell only — the
    # same noon-as-reference principle the LOW_TEXTURE_DETAIL raking scale uses.
    # cover is still recorded for every cell as telemetry. Pinned by
    # tools/test_visual_critique.py (noon asserts; warm dusk does not false-fire).
    if daytime and m.get("pitched_down") and not storm:
        gr = region(a,"ground"); r,g,bl = gr[...,0], gr[...,1], gr[...,2]
        cover = float(((g > r+8)&(g > bl+8)&(g>50)).mean())
        metrics["ground_green_cover_frac"] = cover
        if tod == "noon" and cover < T["foliage_ground_green_min"]:
            flags.append("FOLIAGE_SPARSE")

    # --- rain streak anisotropy in storm horizon cells ---
    if storm and not m.get("pitched_up"):
        gy = np.abs(np.diff(L, axis=0)).mean()
        gx = np.abs(np.diff(L, axis=1)).mean()
        anis = float(gy / (gx + 1e-6))
        metrics["rain_vh_anisotropy"] = anis

    # --- single-frame defect detectors (issue #1873): edge wedge, floating dots, dusk fog
    # wedge, orange canopy shadows. The sweep has no snow cells; snow streaks run via `scene`.
    sweep_tod = frame_defects.SWEEP_TIME_OF_DAY.get(tod)
    sun_elevation = (frame_defects.sun_elevation_from_time_of_day(sweep_tod)
                     if sweep_tod is not None and tod != "night" else None)
    found = frame_defects.analyze_frame_defects(
        a, weather=("storm" if storm else m.get("weather")), sun_elevation=sun_elevation)
    metrics["frame_defects"] = found["metrics"]
    flags.extend(found["flags"])

    return {"file": (os.path.basename(m["file"]) if m.get("file") else None),
            "label": {k: m.get(k) for k in
            ("season","tod","angle","weather","feature")}, "metrics": metrics,
            "engine": {k: m.get(k) for k in ("model_detail","foliage_draws","particle_draws",
            "lightning_active","cloud_coverage","water_like_ratio","mean_luminance")},
            "flags": flags}

def analyze(sweep_dir):
    with open(os.path.join(sweep_dir, "world-visual-sweep-manifest.json"), encoding="utf-8") as source:
        man = json.load(source)
    cells = man.get("cells") if isinstance(man, dict) else man
    png_dir = os.path.join(sweep_dir, "sweep", "png")
    out = []
    missing = []
    for m in cells:
        f = os.path.basename(m["file"]).replace(".ppm",".png")
        p = os.path.join(png_dir, f)
        try:
            out.append(analyze_cell(p, m))
        except FileNotFoundError:
            missing.append(f)
    return capture_report(sweep_dir, len(cells), missing, out)


def analyze_route(directory):
    """Check one run of the pinned forest route, including the return to ground."""
    pins = Path(__file__).parent / "rendering/acceptance/world_content_routes.v1.json"
    config = json.loads(pins.read_text(encoding="utf-8"))
    route = config["routes"]["forest"]
    out, missing = [], []
    for index, endpoint in enumerate(route["endpoints"]):
        scene = Path(directory) / str(index) / "scene.json"
        image = scene.with_name("original.ppm")
        if not scene.is_file() or not image.is_file():
            missing.extend(f"{index}/{p.name}" for p in (scene, image) if not p.is_file())
            continue
        settings = json.loads(scene.read_text(encoding="utf-8"))
        pose, weather = endpoint["pose"], endpoint["weather"]
        camera = config["poses"][pose]
        if (not isinstance(settings, dict) or settings.get("camera") != camera
                or settings.get("weather") != config["weather"][weather]
                or settings.get("time_of_day") != route["time_of_day"]):
            raise ValueError(f"{scene} does not match the forest route")
        meta = dict(camera=camera, angle=pose, weather=weather, daytime=True, feature="forest",
                    time_of_day=route["time_of_day"])
        cell = analyze_cell(image, meta)
        cell["file"] = f"{index}/{image.name}"
        out.append(cell)
    return capture_report(directory, len(route["endpoints"]), missing, out)


def capture_report(sweep_dir, expected, missing, out):
    rep = {"sweep_dir": str(sweep_dir), "n_expected": expected, "missing": missing,
           "n_cells": len(out), "cells": out}
    rep["defects"] = [{"file": c["file"], "label": c["label"], "flags": c["flags"]}
                      for c in out if c["flags"]]
    rep["flag_counts"] = {}
    for c in out:
        for fl in c["flags"]:
            rep["flag_counts"][fl] = rep["flag_counts"].get(fl,0)+1
    return rep

def md(rep):
    lines = [f"# Objective visual critique — {rep['n_cells']} cells",
             "", f"**Defect cells: {len(rep['defects'])} / {rep['n_cells']}**", ""]
    if rep["n_cells"] == 0:
        lines += ["No capture cells were analysed.", ""]
    missing = rep.get("missing", [])
    if missing:
        lines += [f"## Missing images ({len(missing)})"]
        lines += [f"- `{name}`" for name in missing]
        lines.append("")
    if rep["flag_counts"]:
        lines.append("## Flag tally")
        for k,v in sorted(rep["flag_counts"].items(), key=lambda x:-x[1]):
            lines.append(f"- `{k}` × {v}")
    else:
        lines.append("No objective defect flags raised.")
    lines.append("\n## Defect cells")
    for d in rep["defects"]:
        lab = d["label"]; lines.append(f"- **{lab['season']}/{lab['tod']}/{lab['angle']}/{lab['weather']}** "
                                       f"({d['file']}): {', '.join(d['flags'])}")
    return "\n".join(lines)

def combine(sweep_dir, ai_json):
    """Merge the objective track with an AI-critique JSON keyed by cell file.
    The AI json is {"<file.png>": {"notes": [...], "critical": bool}, ...} as
    emitted by the vision describe + adversarial flaw-hunt passes. A cell is
    HIGH CONFIDENCE when an objective flag AND an AI note land on the same cell."""
    obj = analyze(sweep_dir)
    ai = json.load(open(ai_json, encoding="utf-8")) if (ai_json and os.path.exists(ai_json)) else {}
    high = []
    for c in obj["cells"]:
        ac = ai.get(c["file"]) or {}
        ai_notes = ac.get("notes") or []
        if c["flags"] and ai_notes:
            high.append({"file": c["file"], "label": c["label"],
                         "objective_flags": c["flags"], "ai_notes": ai_notes})
    return {"objective": obj, "ai": ai, "high_confidence": high}

def analyze_scene(image_path, config=None, weather=None, time_of_day=None, plant_materials=None,
                  ground_y=None, baseline=None, approve_tint_shift=False,
                  require_night_readability=False):
    """Single-frame critique of one --scene-config capture (scene.ppm/png).

    `config` is the scene.json the capture was made from ({"time_of_day": t,
    "weather": {"type": "snow", "intensity": 0.8}}); explicit weather/time_of_day
    override it. Runs the issue #1873 single-frame detectors with the scene's
    weather (snow streaks need weather "snow"; floating dots need dry weather) and
    the sun elevation implied by the time of day. Returns {file, weather,
    time_of_day, sun_elevation, flags, metrics}."""
    conf = {}
    if config:
        with open(config, encoding="utf-8") as source:
            conf = json.load(source)
    settings = conf.get("render_settings", {})
    if weather is None:
        raw = conf.get("weather")
        weather = raw.get("type") if isinstance(raw, dict) else raw
        if "weather_type" in settings:
            types = ("none", "rain", "snow", "fog", "storm")
            index = settings["weather_type"]
            if not isinstance(index, int) or not 0 <= index < len(types):
                raise ValueError("invalid manifest weather_type")
            weather = types[index]
    if time_of_day is None:
        time_of_day = settings.get("time_of_day", conf.get("time_of_day"))
    if weather in ("none", "clear", ""):
        weather = None
    sun_elevation = (frame_defects.sun_elevation_from_time_of_day(float(time_of_day))
                     if time_of_day is not None else None)
    meta = dict(weather=weather, time_of_day=time_of_day, camera=conf.get("camera", {}),
                cloud_coverage=settings.get("cloud_coverage", conf.get("clouds", {}).get("coverage", 0)))
    if all("sun_direction_"+axis in settings for axis in "xyz"):
        meta["sun_travel"] = [settings["sun_direction_"+axis] for axis in "xyz"]
        sun_elevation = math.degrees(math.asin(np.clip(-meta["sun_travel"][1], -1., 1.)))
    if sun_elevation is not None and sun_elevation < -18:
        meta["tod"] = "night"
    pixels = load(image_path)
    found = frame_defects.analyze_frame_defects(pixels, weather=weather, sun_elevation=sun_elevation)
    found["metrics"]["repetition"], repeats = capture_repetition.measure(luma(pixels))
    found["flags"].extend(repeats)
    metrics, flags = showcase_metrics(pixels, meta)
    found["metrics"].update(metrics)
    found["flags"].extend(flags)
    if plant_materials is None:
        sides = (Path(image_path).with_suffix(ext) for ext in (".grow.pgm", ".season.pgm"))
        plant_materials = next((p for p in sides if p.is_file()), None)
    if plant_materials is not None:
        with open(plant_materials, "rb") as stream:
            metrics = frame_defects.measure_plants(stream, pixels)
        found["metrics"].update(metrics)
        if metrics["plant_mean_saturation"] > T["plant_saturation_max"]:
            found["flags"].append("PLANT_OVERSATURATED")
    if ground_y is not None:
        metrics, flags = chunk_edge_metrics(pixels, conf.get("camera", {}), ground_y)
        if "luma" not in metrics:
            raise ValueError("insufficient projected ground strips")
        found["metrics"]["chunk_edges"] = metrics
        found["flags"].extend(flags)
    if baseline is not None:
        tint = lighting_baseline.detect_tint_regression(
            pixels, load(baseline), approved=bool(approve_tint_shift)
        )
        found["metrics"]["tint_regression"] = tint
        if tint["flag"]:
            found["flags"].append(tint["flag"])
    moon = settings.get("moon_illumination", conf.get("moon"))
    moonless = (moon is not None and float(moon) <= lighting_baseline.DEFAULT_NIGHT_READABILITY_BOUNDS["moonless_max_moon_illumination"])
    authored_emission = bool(conf.get("authored_emission", False))
    if require_night_readability or (meta.get("tod") == "night" and moonless and authored_emission):
        readability = lighting_baseline.measure_night_readability(pixels)
        found["metrics"]["night_readability"] = readability
        if readability["flag"]:
            found["flags"].append(readability["flag"])
    return {"file": os.path.basename(image_path), "weather": weather,
            "time_of_day": time_of_day, "sun_elevation": sun_elevation,
            "flags": found["flags"], "metrics": found["metrics"]}

def _scene_main(args, strict):
    import argparse
    parser = argparse.ArgumentParser(prog="visual_critique.py scene")
    parser.add_argument("image")
    parser.add_argument("--config", help="Scene config or capture manifest (includes seasonal sun direction)")
    parser.add_argument("--plant-materials", help="require this frame's P5 material mask")
    parser.add_argument("--weather")
    parser.add_argument("--ground-y", type=float, help="world height of a flat patch, requires capture manifest")
    parser.add_argument("--baseline", help="Reference baseline image for tint-regression detection")
    parser.add_argument("--approve-tint-shift", action="store_true",
                        help="Exempt an explicitly approved scene from tint-regression blocking")
    parser.add_argument("--require-night-readability", action="store_true",
                        help="Enforce moonless-night readability luminance floor on this scene")
    parser.add_argument("--time-of-day",
                        type=lambda value: frame_defects.SWEEP_TIME_OF_DAY["dusk"] if value == "dusk" else float(value),
                        help="Solar time as a day fraction, or dusk (0.25)")
    parser.add_argument("--json")
    opts = parser.parse_args(args)
    try:
        rep = analyze_scene(opts.image, opts.config, opts.weather, opts.time_of_day,
                            plant_materials=opts.plant_materials, ground_y=opts.ground_y,
                            baseline=opts.baseline, approve_tint_shift=opts.approve_tint_shift,
                            require_night_readability=opts.require_night_readability)
    except (OSError, ValueError) as error:
        print(f"scene critique error: {error}", file=sys.stderr)
        sys.exit(2)
    if opts.json:
        with open(opts.json, "w", encoding="utf-8") as out:
            json.dump(rep, out, indent=1)
    print(f"scene {rep['file']} weather={rep['weather']} sun_elevation={rep['sun_elevation']}: "
          + (", ".join(rep["flags"]) or "no defect flags"))
    if strict and set(rep["flags"]) & (HARD_FLAGS | FIDELITY_FLAGS):
        print("GATE FAIL (--strict): " + ", ".join(rep["flags"]), file=sys.stderr)
        sys.exit(1)
    sys.exit(0)

def _strict_exit(rep):
    """Exit 1 for missing captures, empty sweeps or blocking objective flags.
    Blocking = DEFECT flags (broken renders) + FIDELITY flags (sub-threshold visuals)."""
    missing = rep.get("missing", [])
    if missing or rep["n_cells"] == 0:
        print(f"GATE FAIL (--strict): {len(missing)} missing image(s); "
              f"{rep['n_cells']} capture cell(s) analysed.", file=sys.stderr)
        sys.exit(1)
    blocking = HARD_FLAGS | FIDELITY_FLAGS
    hard = {fl: n for fl, n in rep["flag_counts"].items() if fl in blocking}
    if hard:
        tally = ", ".join(f"{k}x{v}" for k, v in sorted(hard.items(), key=lambda x: -x[1]))
        fid = ", ".join(f"{k}x{v}" for k, v in sorted(hard.items(), key=lambda x: -x[1])
                        if k in FIDELITY_FLAGS)
        print(f"\nGATE FAIL (--strict): {sum(hard.values())} blocking flag(s) across "
              f"{len(rep['defects'])} cell(s): {tally}", file=sys.stderr)
        if fid:
            print(f"  (visual-fidelity-floor flags: {fid} — raise the visuals to the "
                  f"visual-fidelity  floor to clear)", file=sys.stderr)
        sys.exit(1)
    print("\nGATE PASS (--strict): no blocking objective/fidelity flags.")
    sys.exit(0)

if __name__ == "__main__":
    args = sys.argv[1:]
    strict = "--strict" in args
    args = [a for a in args if a != "--strict"]
    cmd = args[0] if args else "analyze"
    if cmd == "scene":
        _scene_main(args[1:], strict)
    elif cmd == "combine":
        sd = args[1]
        ai_json = args[2] if len(args) > 2 else None
        rep = combine(sd, ai_json)
        json.dump(rep, open(os.path.join(sd, "combined-critique.json"), "w", encoding="utf-8"), indent=1)
        print(f"combined critique: {len(rep['high_confidence'])} high-confidence cell(s) "
              f"(objective flag AND AI note); wrote {os.path.join(sd, 'combined-critique.json')}")
    else:  # analyze or route
        if cmd == "route":
            if len(args) != 2:
                sys.exit("usage: visual_critique.py route <forest_dir> [--strict]")
            sd = args[1]
            try:
                rep = analyze_route(sd)
            except (OSError, ValueError) as error:
                print(f"route critique error: {error}", file=sys.stderr)
                sys.exit(2)
        else:
            sd = args[1] if len(args) > 1 else "."
            rep = analyze(sd)
        json.dump(rep, open(os.path.join(sd, "objective-critique.json"), "w", encoding="utf-8"), indent=1)
        open(os.path.join(sd, "objective-critique.md"), "w", encoding="utf-8").write(md(rep))
        print(md(rep))
        if strict:
            _strict_exit(rep)
