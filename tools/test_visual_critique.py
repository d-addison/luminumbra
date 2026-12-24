#!/usr/bin/env python3
"""Per-flag fixture tests for tools/visual_critique.py ( ).

A gate CI never runs isn't a gate: these fixtures pin every objective flag the
WorldVisualSweep critique can raise, so a threshold edit that silently stops
catching a defect fails here. Most fixtures use synthetic RGB arrays. The plant
checks also exercise the PPM and material mask reader in a temporary directory. Run directly; exits non-zero on any failure.

  python tools/test_visual_critique.py
"""
import json, os, sys
import tempfile
from pathlib import Path
from unittest.mock import mock_open, patch
import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import visual_critique as vc  # noqa: E402

H, W = 90, 120  # small frame; region split is top-third sky / bottom-third ground

def frame(value):
    a = np.empty((H, W, 3), dtype=np.float32)
    a[...] = value
    return a

_failures = []

def check(name, arr, meta, expect_present=(), expect_absent=()):
    res = vc.analyze_array(arr, meta)
    flags = set(res["flags"])
    for f in expect_present:
        if f not in flags:
            _failures.append(f"[{name}] expected flag {f!r} but got {sorted(flags)}")
    for f in expect_absent:
        if f in flags:
            _failures.append(f"[{name}] flag {f!r} should NOT fire but got {sorted(flags)}")
    return res

# Keep the image fixed while changing only the submitted model counts.
def model_row(lods, proxies, triangles):
    return dict(lod_histogram=lods, merged_proxies=proxies,
                visible_instances=sum(lods) + proxies, submitted_triangles=triangles)


detail_flag = "TRIANGLES_PER_VISIBLE_INSTANCE"
empty = model_row([0, 0, 0, 0, 0], 0, 0)
forced = model_row([0, 0, 0, 8192, 0], 0, 8192 * 2400)
tail = model_row([0, 0, 0, 0, 8191], 1, 8192 * 600)
check("forced_lod3", frame(100), {"model_detail": dict(gbuffer=forced, glass=empty)},
      expect_present=[detail_flag])
check("lod4_and_proxy", frame(100), {"model_detail": dict(gbuffer=tail, glass=empty)},
      expect_absent=[detail_flag])

# --- DEAD_BLACK_FRAME: >92% near-black pixels ---
check("dead_black", frame(0), {}, expect_present=["DEAD_BLACK_FRAME"])

# --- FLAT_DARK_NO_DETAIL: 70% black, low std, but not dead (<92% black) ---
a = frame(20.0)                       # luma 20 -> NOT near-black
a[: int(0.7 * H)] = 10.0              # 70% near-black (luma 10), low variance
check("flat_dark", a, {}, expect_present=["FLAT_DARK_NO_DETAIL"],
      expect_absent=["DEAD_BLACK_FRAME"])

# --- WASHED_OUT: >35% blown highlights ---
a = frame(120.0)
a[: int(0.45 * H)] = 255.0            # 45% blown
check("washed_out", a, {}, expect_present=["WASHED_OUT"])

# --- GREEN_SKY_SPECKLE: sparse isolated green specks in the sky band ---
a = frame(20.0)                       # dark neutral background
for i, (y, x) in enumerate([(2, 5), (4, 30), (6, 60), (8, 90), (10, 110),
                            (12, 15), (14, 45), (16, 75), (18, 100), (20, 20)]):
    a[y, x] = (10.0, 220.0, 10.0)     # bright green, local outlier vs neighbors
check("green_speckle", a, {}, expect_present=["GREEN_SKY_SPECKLE"])

# --- CLOUDS_FLAT_NO_STRUCTURE: up-pitched storm, near-zero structure ---
check("clouds_flat", frame(100.0), {"storm": True, "pitched_up": True},
      expect_present=["CLOUDS_FLAT_NO_STRUCTURE"])

# --- AURORA_AT_DUSK: green-dominant chroma in a dusk sky ---
a = frame(80.0)
a[: H // 3] = (50.0, 130.0, 60.0)     # green curtain in the sky band
check("aurora_dusk", a, {"tod": "dusk"}, expect_present=["AURORA_AT_DUSK"])

# --- FOLIAGE_SPARSE: NEUTRAL noon down-view with no green ground cover ---
a = frame(110.0)
a[2 * H // 3:] = (130.0, 110.0, 100.0)  # brown/grey ground, not green
check("foliage_sparse_noon", a,
      {"daytime": True, "pitched_down": True, "storm": False, "tod": "noon"},
      expect_present=["FOLIAGE_SPARSE"])

# --- FOLIAGE_SPARSE must NOT false-fire under warm RAKING dusk light ---
# Present foliage reads orange (r>g) and dim under low warm sun, so the green-
# cover heuristic measures ~0 cover even though grass IS there. The detector must
# only assert on the neutral noon cell, never warm dusk/dawn. (Regression guard
# for the  update the baseline: the dusk cell flagged a present-foliage false positive.)
a = frame(70.0)
a[2 * H // 3:] = (95.0, 55.0, 35.0)     # warm, dim, orange-lit grass (g << r)
check("foliage_sparse_dusk_no_false_positive", a,
      {"daytime": True, "pitched_down": True, "storm": False, "tod": "dusk"},
      expect_absent=["FOLIAGE_SPARSE"])

# --- NIGHT_STORM_TOO_BLACK: storm night, >85% black, low contrast ---
a = frame(18.0)
a[: int(0.9 * H)] = 0.0               # 90% black
check("night_storm_black", a, {"storm": True, "tod": "night"},
      expect_present=["NIGHT_STORM_TOO_BLACK"], expect_absent=["DEAD_BLACK_FRAME"])

# --- rain anisotropy metric must be computed for storm horizon cells ---
a = frame(60.0)
a[::2] = 120.0                        # horizontal banding -> vertical gradient
res = vc.analyze_array(a, {"storm": True})
if "rain_vh_anisotropy" not in res["metrics"]:
    _failures.append("[rain_anis] storm horizon cell missing rain_vh_anisotropy metric")

# --- LOW_TEXTURE_DETAIL: daytime clear terrain view with flat/untextured ground ---
# (visual-fidelity  visual-fidelity floor). Solid green ground -> ~zero high-freq detail.
a = frame(110.0)
a[2 * H // 3:] = (95.0, 135.0, 80.0)  # SOLID green ground (low-fi, no surface detail)
check("low_texture_detail", a,
      {"daytime": True, "pitched_down": True, "storm": False, "angle": "down35"},
      expect_present=["LOW_TEXTURE_DETAIL"])

# --- a TEXTURED ground clears the fidelity floor (no flag) ---
a = frame(110.0)
g = np.full((H - 2 * H // 3, W, 3), (95.0, 135.0, 80.0), dtype=np.float32)
g[::2] += 45.0                        # high-frequency surface detail -> above the floor
a[2 * H // 3:] = g
check("textured_ground_ok", a,
      {"daytime": True, "pitched_down": True, "storm": False, "angle": "down35"},
      expect_absent=["LOW_TEXTURE_DETAIL"])

# --- fidelity floor does NOT judge pitched-up sky views or water cells ---
a = frame(110.0)
a[2 * H // 3:] = (95.0, 135.0, 80.0)  # flat, but it's a sky/up view -> not a terrain test
check("up_view_no_fidelity", a,
      {"daytime": True, "pitched_up": True, "storm": False, "angle": "up25"},
      expect_absent=["LOW_TEXTURE_DETAIL"])

# --- brightness INDEPENDENCE (the 2026-06-16 fix): dim-but-textured terrain PASSES the
#     normalized floor even though its RAW |Laplacian| is below the old absolute floor.
#     The old light-coupled metric would have spuriously flagged this dusk-dim terrain. ---
a = frame(45.0)
g = np.full((H - 2 * H // 3, W, 3), (38.0, 52.0, 33.0), dtype=np.float32)  # dim (~dusk) base
g[::2] += 3.0                         # faint but real surface texture
a[2 * H // 3:] = g
res = check("dim_textured_ok", a,
            {"daytime": True, "pitched_down": True, "storm": False, "angle": "down35"},
            expect_absent=["LOW_TEXTURE_DETAIL"])
if res["metrics"]["ground_detail_energy"] >= vc.T["fidelity_detail_min"]:
    _failures.append("[dim_textured] fixture must have RAW detail below the old absolute "
                     "floor (else it doesn't prove the brightness-coupling fix)")

# --- the fidelity floor judges ONLY down-pitched cells: an eye-level horizon vista with
#     flat ground is NOT flagged (distant terrain legitimately minifies — low detail is
#     correct there, not a defect). ---
a = frame(110.0)
a[2 * H // 3:] = (95.0, 135.0, 80.0)  # flat ground, eye-level vista (no pitch flags)
check("eye_level_vista_no_fidelity", a,
      {"daytime": True, "storm": False, "angle": "yaw000"},
      expect_absent=["LOW_TEXTURE_DETAIL"])

# --- sun-elevation (raking) awareness: a modestly-textured ground that PASSES at noon
#     (overhead light -> lower achievable micro-shadow -> scaled floor) would FAIL at
#     dawn (raking light -> full floor). Same texture, different bar by sun elevation. ---
def _modest_ground(texture_step=4.0):
    a = frame(110.0)
    g = np.full((H - 2 * H // 3, W, 3), (95.0, 135.0, 80.0), dtype=np.float32)
    g[::2] += texture_step
    a[2 * H // 3:] = g
    return a
# The original 4-unit texture (~0.064) now clears all calibrated floors. Keep
# that input pinned, and use 2.3 units (~0.037) to test the narrower raking gap.
for tod in ("dawn", "noon", "dusk"):
    check(f"modest_ground_{tod}", _modest_ground(),
          {"daytime": True, "pitched_down": True, "angle": "down35", "tod": tod},
          expect_absent=["LOW_TEXTURE_DETAIL"])
raking_ground = _modest_ground(2.3)
res = check("noon_raking_ok", raking_ground,
            {"daytime": True, "pitched_down": True, "storm": False, "angle": "down35", "tod": "noon"},
            expect_absent=["LOW_TEXTURE_DETAIL"])
rd = res["metrics"]["ground_relative_detail"]
noon_floor = vc.T["fidelity_relative_detail_min"] * vc.T["raking_floor_scale"]["noon"]
if not (noon_floor < rd < vc.T["fidelity_relative_detail_min"]):
    _failures.append(f"[noon_raking] fixture rel_detail {rd:.4f} must sit between noon floor "
                     f"({noon_floor}) and the full floor "
                     f"({vc.T['fidelity_relative_detail_min']}) to prove the raking scale")
check("dawn_raking_flag", raking_ground,
      {"daytime": True, "pitched_down": True, "storm": False, "angle": "down35", "tod": "dawn"},
      expect_present=["LOW_TEXTURE_DETAIL"])

terrain_meta = {"daytime": True, "pitched_down": True, "storm": False,
                "angle": "down35", "tod": "noon"}

def _gaussian_blur(plane, sigma):
    """Separable Gaussian with replicated edges; no optional image library.

    Each of two passes visits at most 6*sigma+1 taps per input pixel. Fixtures
    use sigma <=10 and planes of 1600x640 pixels.
    """
    radius = int(3*sigma)
    weights = np.exp(-np.arange(-radius, radius+1, dtype=np.float64)**2/(2*sigma*sigma))
    weights /= weights.sum()
    for axis in (0, 1):
        padding = [(0, 0), (0, 0)]
        padding[axis] = (radius, radius)
        padded = np.pad(plane, padding, mode="edge")
        blurred = np.zeros_like(plane)
        for offset, weight in enumerate(weights):
            section = [slice(None), slice(None)]
            section[axis] = slice(offset, offset+plane.shape[axis])
            blurred += weight*padded[tuple(section)]
        plane = blurred
    return plane


# Native-height texture, not enlarged low-resolution pixels: fine seeded noise
# rides over a broad terrain slope. At 90px the broad shape dominates and even
# lost texture passes; at 400px the healthy signal is >=3x the sigma-4 blur.
native_height, native_width = 1600, 640
y, x = np.indices((native_height, native_width), dtype=np.float32)
noise = np.random.default_rng(1521).normal(size=(native_height, native_width)).astype(np.float32)
relief = (16*_gaussian_blur(noise, 1) + 14*np.sin(2*np.pi*x/130)
          + 10*np.sin(2*np.pi*y/170) + 8*y/native_height)
# Gaussian filtering is linear and preserves the constant base. Apply the
# full-resolution blur before cropping ground, then light the same surface.
surfaces = (relief, _gaussian_blur(relief, 4), _gaussian_blur(relief, 10))
for tod, brightness, contrast in (("dawn", 0.65, 1.0), ("noon", 1.0, 0.86),
                                  ("dusk", 0.40, 0.78)):
    scores = []
    meta = dict(terrain_meta, tod=tod)
    for variant, surface in zip(("healthy", "blur4", "blur10"), surfaces):
        lit = brightness*(120 + contrast*surface)
        native_frame = np.repeat(lit[..., None], 3, axis=2)
        assert 0 < native_frame.min() < native_frame.max() < 255
        result = check(f"native_{tod}_{variant}", native_frame, meta,
                       expect_absent=["LOW_TEXTURE_DETAIL"] if variant == "healthy" else (),
                       expect_present=["LOW_TEXTURE_DETAIL"] if variant != "healthy" else ())
        scores.append(result["metrics"]["ground_relative_detail"])
        # The same blurred dusk input escapes the recalibrated floor if the
        # reference regresses to 90px, demonstrating shape/texture confusion.
        if tod == "dusk" and variant == "blur4":
            with patch.object(vc, "DETAIL_REFERENCE_HEIGHT", 90):
                check("coarse_reference_misses_blur", native_frame, meta,
                      expect_absent=["LOW_TEXTURE_DETAIL"])
    floor = vc.T["fidelity_relative_detail_min"] * vc.T["raking_floor_scale"][tod]
    assert scores[0] >= 1.25*floor, (tod, scores, floor)
    assert scores[0] >= 3*scores[1], (tod, scores)
    print(f"native fixture {tod}: healthy={scores[0]:.6f} "
          f"blur4={scores[1]:.6f} blur10={scores[2]:.6f} floor={floor:.4f}")

# Native 3840x1600 down35 clear measurements at the 400px reference. Every
# healthy cell must clear its floor by >=25%; both lost-texture variants fail.
assert vc.DETAIL_REFERENCE_HEIGHT == 400
assert np.isclose(vc.T["raking_floor_scale"]["noon"], 0.060/0.070, rtol=0.01)
for tod, healthy, blur4, blur10 in (("dawn", 0.070, 0.014, 0.005),
                                   ("noon", 0.060, 0.011, 0.003),
                                   ("dusk", 0.055, 0.014, 0.006)):
    floor = vc.T["fidelity_relative_detail_min"] * vc.T["raking_floor_scale"][tod]
    assert healthy >= 1.25*floor, (tod, healthy, floor)
    assert max(blur4, blur10) < floor, (tod, blur4, blur10, floor)

# --- physical texture detail is invariant under capture resolution ---
R = vc.DETAIL_REFERENCE_HEIGHT
# Align the ground-third crop across captures; remainder-box coverage is below.
aligned_height = R - R % 3
reference = np.full((aligned_height, W, 3), 110.0, dtype=np.float32)
reference[2*aligned_height//3:] = (95.0, 135.0, 80.0)
reference[2*aligned_height//3::2] += 4.0
reference_result = check("detail_reference", reference, terrain_meta,
                         expect_absent=["LOW_TEXTURE_DETAIL"])
enlarged = np.repeat(np.repeat(reference, 3, axis=0), 3, axis=1)
enlarged_result = check("detail_three_times", enlarged, terrain_meta,
                        expect_absent=["LOW_TEXTURE_DETAIL"])
reference_detail = reference_result["metrics"]["ground_relative_detail"]
enlarged_detail = enlarged_result["metrics"]["ground_relative_detail"]
if not np.isclose(reference_detail, enlarged_detail, rtol=0.10, atol=0):
    _failures.append(f"[detail_resolution] 1x {reference_detail:.6f} vs 3x {enlarged_detail:.6f}")
native_ground = vc.luma(vc.region(enlarged, "ground"))
assert enlarged_result["metrics"]["ground_detail_energy"] == vc.detail_energy(native_ground)
assert enlarged_result["metrics"]["ground_luma"] == float(native_ground.mean())

# Factor boundaries use the full image height. Below-reference inputs retain
# their native Laplacian; incomplete boxes include their actual edge samples.
plane = np.arange(35, dtype=np.float32).reshape(5, 7)**2
for height in (1, H, 3*H, R - 1, R, R + R//2 - 1):
    assert vc.reference_detail_energy(plane, height) == vc.detail_energy(plane)
for height, factor in ((R + R//2, 2), (3*R, 3)):
    boxes = np.array([[plane[y:y+factor, x:x+factor].mean(dtype=np.float64)
                       for x in range(0, plane.shape[1], factor)]
                      for y in range(0, plane.shape[0], factor)])
    assert np.isclose(vc.reference_detail_energy(plane, height), vc.detail_energy(boxes))
for shape in ((0, 7), (7, 0), (2, 7), (7, 2), (3, 3)):
    for height in (R, 3*R):
        assert vc.reference_detail_energy(np.zeros(shape), height) == 0

# Heavy separable box blur of a deterministic texture, then the same physical
# surface at 3840x2394. Nonzero residual detail must stay below the floor at both
# sizes, rather than a resolution correction promoting a genuinely blurry view.
blurry = np.full((H, 160, 3), (95.0, 135.0, 80.0), dtype=np.float32)
texture = np.random.default_rng(1521).uniform(-30, 30, (H//3, 160)).astype(np.float32)
for axis in (0, 1, 0, 1):
    texture = sum(np.roll(texture, offset, axis=axis) for offset in range(-4, 5)) / 9
blurry[2*H//3:] += texture[..., None]
blurry_reference = check("blurry_reference", blurry, terrain_meta,
                          expect_present=["LOW_TEXTURE_DETAIL"])
# Keep the original 90px blurred input above, then compare physical texture at
# the calibrated reference and 6x capture size (both use the same sample scale).
blurry = np.full((aligned_height, 640, 3), (95.0, 135.0, 80.0), dtype=np.float32)
texture = np.random.default_rng(1521).uniform(-30, 30, (aligned_height//3, 640)).astype(np.float32)
for axis in (0, 1, 0, 1):
    texture = sum(np.roll(texture, offset, axis=axis) for offset in range(-4, 5)) / 9
blurry[2*aligned_height//3:] += texture[..., None]
blurry_reference = check("blurry_calibrated_reference", blurry, terrain_meta,
                          expect_present=["LOW_TEXTURE_DETAIL"])
blurry_4k = check("blurry_4k", np.repeat(np.repeat(blurry, 6, axis=0), 6, axis=1),
                  terrain_meta, expect_present=["LOW_TEXTURE_DETAIL"])
blur_detail = blurry_reference["metrics"]["ground_relative_detail"]
if not (blur_detail > 0 and np.isclose(
        blur_detail, blurry_4k["metrics"]["ground_relative_detail"], rtol=0.10, atol=0)):
    _failures.append("[blurry_resolution] nonzero blurred detail must agree within 10%")

# --- CLEAN frame: a normal lit daytime scene raises NO blocking flags ---
a = frame(90.0)
a[: H // 3] = (120.0, 150.0, 210.0)   # blue sky
g = np.full((H - 2 * H // 3, W, 3), (80.0, 140.0, 70.0), dtype=np.float32)
g[::2] += 40.0                        # textured green ground -> clears the fidelity floor
a[2 * H // 3:] = g
res = check("clean", a, {"daytime": True, "pitched_down": True, "angle": "down35"},
            expect_absent=list(vc.HARD_FLAGS) + list(vc.FIDELITY_FLAGS))

# --- straight sky steps persist at one column; silhouettes do not ---
meta = {"angle": "yaw120", "tod": "noon", "weather": "clear"}
a = frame((90, 130, 180))
a[:, W//2:] += 20
res = check("sky_seam", a, meta, expect_present=["SKY_VERTICAL_SEAM"])
assert res["metrics"]["sky_seam_column"] == W//2
assert res["metrics"]["sky_seam_run_fraction"] == 1.0
assert res["metrics"]["sky_seam_column_ratio"] > vc.T["seam_column_ratio"]
check("up_seam", a, dict(meta, angle="up25", pitched_up=True),
      expect_present=["SKY_VERTICAL_SEAM"])
for extra in ({"angle": "down35"}, {"pitched_down": True},
              {"angle": "water"}, {"water_aimed": True}, {"angle": "unknown"}):
    check("excluded_view", a, dict(meta, **extra), expect_absent=["SKY_VERTICAL_SEAM"])
for column in (0, 1, 2, 3, W-4, W-3, W-2, W-1):
    a = frame((90, 130, 180))
    a[:, column] = (160, 190, 230)
    check("edge_column", a, meta, expect_absent=["SKY_VERTICAL_SEAM"])
a = frame((90, 130, 180)) + np.linspace(0, 50, W)[None, :, None]
check("smooth_sky", a, meta, expect_absent=["SKY_VERTICAL_SEAM"])
# Lightning glow: a broad, steep brightness bump; every column near the peak steps alike.
glow = 160*np.exp(-((np.arange(W) - W/2)/6.0)**2)
a = frame((90, 100, 110)) + glow[None, :, None]
check("lightning_glow", a, dict(meta, weather="storm"), expect_absent=["SKY_VERTICAL_SEAM"])
a[:, W//2 + 30:] += 20
check("seam_beside_glow", a, dict(meta, weather="storm"), expect_present=["SKY_VERTICAL_SEAM"])
a = frame((90, 130, 180))
for y in range(H):
    x = 15 + (y*3) % 80
    a[y, x:x+8] = (20, 55, 15)
check("tree_silhouette", a, meta, expect_absent=["SKY_VERTICAL_SEAM"])
for shape in ((1, 12, 3), (10, 8, 3)):
    assert vc.sky_step_metrics(np.zeros(shape))["sky_seam_score"] == 0

# --- blue starvation across the dome, rather than a warm sunward third ---
meta = {"angle": "up25", "tod": "dusk", "weather": "clear"}
a = frame((180, 60, 10))
res = check("red_dome", a, meta, expect_present=["DUSK_DOME_NO_BLUE"])
assert res["metrics"]["dusk_blue_starved_thirds"] == 3
a[:, W//3:2*W//3] = (120, 70, 80)
check("two_starved_thirds", a, meta, expect_present=["DUSK_DOME_NO_BLUE"])
a[:, 2*W//3:] = (90, 100, 130)
check("warm_sun_blue_dome", a, meta, expect_absent=["DUSK_DOME_NO_BLUE"])
a = frame((180, 60, 10))
for extra in ({"angle": "down35"}, {"pitched_down": True}, {"angle": "water"},
              {"tod": "noon"}, {"weather": "storm"}, {"storm": True}, {"weather": None}):
    check("excluded_dome", a, dict(meta, **extra), expect_absent=["DUSK_DOME_NO_BLUE"])

# Native audit gates and matching pixel measurements use display levels after 4x reduction.
hh, ww = 1600, 3840
meta = dict(angle='yaw120', tod='night', storm=True, cloud_coverage=.9)
for jump in (0., 2.):
    row_values = 40. + .2*np.arange(hh//4) + jump*(np.arange(hh//4) >= 180)
    a = np.broadcast_to(np.repeat(row_values, 4)[:, None, None], (hh, ww, 3))
    result = check('horizon_ramp', a, meta,
                   expect_present=['HORIZON_ROW_STEP'] if jump else [],
                   expect_absent=[] if jump else ['HORIZON_ROW_STEP'])
    assert (result['metrics']['horizon_row_step_excess_pixel'] > .75) == bool(jump)
a = np.full((hh, ww, 3), 40., dtype=np.float32)
check('flat_deck', a, meta, expect_absent=['HORIZON_ROW_STEP', 'HORIZON_BRIGHT_BAND'])
a[768:800] += 12
check('bright_deck_band', a, meta, expect_present=['HORIZON_BRIGHT_BAND'])
for jump in (0., 6.):
    columns = 40 + 3*np.sin(np.arange(ww//4)*.01) + jump*(np.arange(ww//4) >= 480)
    a = np.broadcast_to(np.repeat(columns, 4)[None, :, None], (hh, ww, 3))
    clear = dict(angle='up25', tod='night', storm=False, cloud_coverage=.2)
    check('aurora_panel', a, clear,
          expect_present=['AURORA_PANEL_STEPS'] if jump else [],
          expect_absent=[] if jump else ['AURORA_PANEL_STEPS'])
a = np.full((400, 960, 3), 40., dtype=np.float32)
a[:, 480:] += 1.5
check('aurora_exact_bound', a, clear, expect_absent=['AURORA_PANEL_STEPS'])
a = frame(50)
for key, value, flag, extra in (
    ('deck_low_aniso', .39, 'SKY_DECK_STREAKS_NATIVE', {}),
    ('deck_high_cv', .079, 'SKY_DECK_FLAT_NATIVE', {}),
    ('horizon_row_step_excess', 1.75, 'HORIZON_ROW_STEP', {}),
    ('horizon_bright_band_excess', 12., 'HORIZON_BRIGHT_BAND', {}),
    ('aurora_column_step_excess', 5.5, 'AURORA_PANEL_STEPS', dict(storm=False, cloud_coverage=.2))):
    native = dict(meta, deck_judged=True, **extra)
    native[key] = value
    result = check('native_red', a, native, expect_present=[flag])
    assert result['metrics'][key+'_native'] == value
    native[key] = {'deck_low_aniso': .38, 'deck_high_cv': .08,
                   'horizon_row_step_excess': .75, 'horizon_bright_band_excess': 10.,
                   'aurora_column_step_excess': 1.}[key]
    check('native_exact_bound', a, native, expect_absent=[flag])
    for tod in ('dawn', 'dusk', 'noon'):
        check('clear_excluded', a, dict(native, tod=tod, storm=False, cloud_coverage=.2),
              expect_absent=[flag])

# --- issue #1873 single-frame detectors are wired into every sweep cell ---
# (the detectors themselves are pinned in tools/test_frame_defects.py; these fixtures
# prove analyze_array routes cell labels into them and that clean cells stay clean)
import test_frame_defects as tfd  # noqa: E402
dusk_cell = {"tod": "dusk", "weather": "clear", "angle": "yaw000", "season": "summer"}
noon_cell = {"tod": "noon", "weather": "clear", "angle": "yaw000", "season": "summer"}
check("sweep_edge_wedge", tfd.with_edge_wedge(tfd.clean_scene()), noon_cell,
      expect_present=["EDGE_BLACK_WEDGE"])
check("sweep_floating_dots", tfd.with_specks(tfd.clean_scene()), noon_cell,
      expect_present=["BRIGHT_SPECKS"])
check("sweep_floating_dots_storm", tfd.with_specks(tfd.clean_scene()),
      dict(noon_cell, weather="storm", storm=True), expect_absent=["BRIGHT_SPECKS"])
check("sweep_dusk_fog_wedge", tfd.with_fog_wedge(tfd.fog_scene()), dusk_cell,
      expect_present=["DUSK_FOG_WEDGE"])
check("sweep_noon_fog_wedge_is_out_of_scope", tfd.with_fog_wedge(tfd.fog_scene()), noon_cell,
      expect_absent=["DUSK_FOG_WEDGE"])
check("sweep_canopy_shadow", tfd.shaded_scene((72, 44, 20)), noon_cell,
      expect_present=["CANOPY_SHADOW_ORANGE"])
check("sweep_canopy_shadow_dusk_is_out_of_scope", tfd.shaded_scene((72, 44, 20)), dusk_cell,
      expect_absent=["CANOPY_SHADOW_ORANGE"])
for name, cell in (("noon", noon_cell), ("dusk", dusk_cell)):
    check("sweep_clean_" + name, tfd.clean_scene(), cell,
          expect_absent=sorted(tfd.fd.FLAGS))
json.dumps(vc.analyze_array(tfd.with_fog_wedge(tfd.fog_scene()), dusk_cell)["metrics"])  # JSON-serialisable

# The plant gate sees the mask alone, even against more saturated grass.
with tempfile.TemporaryDirectory() as directory:
    path = Path(directory) / 'frame_0059.ppm'
    path.with_suffix('.grow.pgm').write_bytes(
        b'P5\n12 10\n255\n' + bytes([201])*20 + bytes([202])*4 + bytes([3])*96)
    def plant_scene(leaf, grass):
        path.write_bytes(b'P6\n12 10\n255\n' + bytes(leaf)*20 + bytes((80, 70, 60))*4 + bytes(grass)*96)
        return vc.analyze_scene(path)
    neon, sage = (5, 240, 10), (88, 126, 76)
    assert 'PLANT_OVERSATURATED' in plant_scene(neon, sage)['flags']
    clean = plant_scene(sage, neon)
    assert 'PLANT_OVERSATURATED' not in clean['flags']
    assert clean['metrics']['plant_pixels'] == 24
    # With four bark pixels at 0.25 saturation, the leaf limit is 0.73.
    assert 'PLANT_OVERSATURATED' in plant_scene((26, 100, 26), sage)['flags']
    assert 'PLANT_OVERSATURATED' not in plant_scene((28, 100, 28), sage)['flags']

# A moon is expected only where the camera projects it above the horizon.
# Noon is time zero. At midnight and neutral tilt the moon is at (0,1,-.2).
night = dict(tod="night", weather="clear", time_of_day=.5, cloud_coverage=0.,
             camera=dict(yaw=-90., pitch=78.69, fov=60.))
a = frame((25, 32, 64))
a[H//2, W//2] = 240  # a lone star cannot stand in for the disc
check("missing_moon", a, night, expect_present=["MOON_DISC_MISSING"])
check("offscreen_moon", a, dict(night, camera=dict(yaw=-90., pitch=0., fov=45.)),
      expect_absent=["MOON_DISC_MISSING"])
check("overcast_moon", a, dict(night, cloud_coverage=.9), expect_absent=["MOON_DISC_MISSING"])
a[40:50, :] = 220
check("bright_stripe", a, night, expect_present=["MOON_DISC_MISSING"])
yy, xx = np.indices((H, W))
a = frame((25, 32, 64))
a[(xx-60)**2 + (yy-45)**2 <= 4**2] = (224, 222, 211)
check("compact_moon", a, night, expect_absent=["MOON_DISC_MISSING"])

# Native manifests provide seasonal tilt. A neutral-season projection would
# miss this moon, even though it is centred in the captured frame.
def critique_scene(a, config):
    with patch.object(vc, "load", return_value=a), patch("builtins.open", mock_open(read_data=json.dumps(config))):
        return vc.analyze_scene("capture.ppm", "capture.json")


manifest = dict(camera=dict(forward=[0., .8, -.6], vertical_fov_degrees=60),
                render_settings=dict(weather_type=0, time_of_day=.5, cloud_coverage=.2,
                                     sun_direction_x=0., sun_direction_y=.8, sun_direction_z=-.6))
assert critique_scene(a, manifest)["metrics"]["moon_disc_pixels"] == 49
assert "MOON_DISC_MISSING" in critique_scene(frame(30), manifest)["flags"]

level = dict(tod="night", weather="clear", angle="yaw120")
a = frame((46, 63, 118))
a[42:] -= 32
check("night_band", a, level, expect_present=["NIGHT_HORIZON_BAND"])
# A steep ramp without any isolated step (the old detector misses this).
ramp = np.full((360, 480, 3), 104., dtype=np.float32)
ramp -= np.clip((np.arange(360)-155)*4, 0, 68)[:, None, None]
check("steep_night", ramp, dict(level, camera=dict(yaw=0, pitch=0, fov=45)),
      expect_present=["NIGHT_HORIZON_BAND"], expect_absent=["HORIZON_ROW_STEP"])
a = frame((46, 63, 118)) - np.clip((yy-30)*2, 0, 32)[..., None]
check("soft_night", a, level, expect_absent=["NIGHT_HORIZON_BAND"])

# Row lumas of the v0.3.3-rc.1 native midnight frame, zenith side first: a sky at
# 78-96 falls to 32 at the skyline (issue #2640). The fixed sky pales toward it.
for name, above, present in (("moonlit_dark_band", (93, 95, 96, 93, 80, 62, 42, 32), True),
                             ("moonlit_even_sky", (68, 70, 71, 73, 74, 75, 76, 77), False)):
    a = frame((25, 28, 33))
    # The first eight degrees above a level horizon.
    rows = np.arange(H//2)
    tall = .2 * H / (2*np.tan(np.radians(22.5)))
    light = np.interp(rows, H/2 - tall + tall*np.arange(8)/7, above)
    a[:H//2] = np.clip(light[:, None, None] * np.array((.78, 1., 1.6)), 0, 255)
    a[H//2-6:H//2, ::3] = (12, 14, 12)  # trees on the skyline do not count
    check(name, a, level, **{"expect_present" if present else "expect_absent":
                             ["NIGHT_HORIZON_DARK_BAND"]})
# A ridge across the whole horizon leaves nothing to judge.
a[H//4:H//2] = (25, 28, 33)
assert vc.night_horizon_deficit(a, H/2, 45) is None
# Thin green grass at the horizon and the frame border are not aurora edges.
a = frame((12, 19, 45))
a[42:48] = (30, 90, 15)
a[4:33, 32:94] = (30, 114, 100)
check("aurora_rectangle", a, level, expect_present=["AURORA_STRAIGHT_EDGE"])
check("storm_excludes_aurora", a, dict(level, storm=True), expect_absent=["AURORA_STRAIGHT_EDGE"])


def soft_curtain(distance):
    weight = np.clip(distance, 0, 1)[..., None]
    return (12, 19, 45) + weight*weight*(3-2*weight) * np.array((18, 95, 55))


# Both masks are feathered enough to pass the existing seam and step rules.
y, x = np.indices((180, 240))
soft = soft_curtain(np.minimum(28-abs(y-36), 62-abs(x-126))/18)
check("aurora_soft_rectangle", soft, level, expect_present=["AURORA_STRAIGHT_EDGE"],
      expect_absent=["AURORA_PANEL_STEPS", "SKY_VERTICAL_SEAM", "HORIZON_ROW_STEP"])
curved = soft_curtain(1-((x-y-56)/30)**2-((y-37)/32)**2)
check("slanted_curtain", curved, level, expect_absent=["AURORA_STRAIGHT_EDGE", "SKY_VERTICAL_SEAM"])

storm_scene = dict(weather="storm", tod="dusk", storm=True)
a = frame((62, 65, 72))
a[H//2:] = (97, 92, 64)
check("olive_fog", a, storm_scene, expect_present=["STORM_FOG_TINT"])
assert "STORM_FOG_TINT" in critique_scene(a, dict(weather=dict(type="storm", intensity=1),
                                                  time_of_day=.24, clouds=dict(coverage=.9)))["flags"]
check("warm_clear", a, level, expect_absent=["STORM_FOG_TINT"])
a[H//2:] = (92, 90, 80)  # olive even below the general chroma ceiling
check("subtle_olive", a, storm_scene, expect_present=["STORM_FOG_TINT"])
a[H//2:] = (80, 86, 115)
check("saturated_fog", a, storm_scene, expect_present=["STORM_FOG_TINT"])
a[H//2:] = (64, 68, 73)
check("grey_fog", a, storm_scene, expect_absent=["STORM_FOG_TINT"])
a[(xx-50)**2 + (yy-68)**2 <= 12**2] = (40, 78, 33)
for tod in ("noon", "dusk"):
    check("disc_card", a, dict(storm_scene, tod=tod), expect_present=["SHRUB_DISC"],
          expect_absent=["STORM_FOG_TINT"])
a = frame((64, 68, 73))
a[(xx-50)**2 + 3*(yy-68)**2 <= 12**2] = (40, 78, 33)
a[56:80, 75:99] = (40, 78, 33)
check("leaf_and_square", a, storm_scene, expect_absent=["SHRUB_DISC"])
def check_chunk_edges():
    # Downward 90-degree pinhole at y=32. Each 16 m cell projects to 64 px.
    # The camera is over negative world coordinates, 4 m off a grid crossing.
    view = np.array([[1, 0, 0, 12], [0, 0, -1, -16], [0, 1, 0, -32], [0, 0, 0, 1]])
    projection = np.array([[1, 0, 0, 0], [0, 1, 0, 0], [0, 0, 0, .1], [0, 0, -1, 0]])
    meta = {"camera": {"matrix_order": "column_major", "position": [-12, 32, -16],
                       "view": view.T.flatten().tolist(), "projection": projection.T.flatten().tolist()},
            "ground_y": 0}
    light, grass = "CHUNK_LUMA_STEP", "CHUNK_GRASS_STEP"
    clean = np.full((256, 256, 3), 80., dtype=np.float32)
    patch = clean.copy()
    patch[64:128, 48:112] = 115
    result = check("chunk_luma", patch, meta, [light], [grass])
    assert abs(result["metrics"]["chunk_edges"]["luma"]["step"] - 35) < .001
    # Equal luminance, changed green coverage. Roll both axes off-grid as a control.
    patch[64:128, 48:112] = (40, (80 - .2848*40)/.7152, 40)
    result = check("chunk_grass", patch, meta, [grass], [light])
    assert result["metrics"]["chunk_edges"]["grass"]["step"] == 1
    check("chunk_off_grid", np.roll(patch, (23, 18), axis=(0, 1)), meta, [], [grass, light])
    noise = np.random.default_rng(2643).normal(0, 5, clean.shape)
    check("chunk_textured", clean + noise, meta, [], [grass, light])
    check("chunk_no_plane", patch, {"camera": meta["camera"]}, [], [grass, light])


check_chunk_edges()

# --- TINT_REGRESSION & NIGHT_READABILITY_FLOOR (issue #2459) ---
base_neutral = frame((112.0, 114.0, 116.0))
check("tint_regression_baseline_clean", base_neutral, {"baseline_rgb": base_neutral},
      expect_absent=["TINT_REGRESSION"])
shifted_tint = np.clip(base_neutral + np.array((14.0, -5.0, -9.0), dtype=np.float32), 0, 255)
check("tint_regression_seeded_shift", shifted_tint, {"baseline_rgb": base_neutral},
      expect_present=["TINT_REGRESSION"])
check("tint_regression_approved_exempt", shifted_tint,
      {"baseline_rgb": base_neutral, "approved_tint_scene": True},
      expect_absent=["TINT_REGRESSION"])

readable_night = frame((18.0, 21.0, 28.0))
readable_night[20:65, 30:90] = (34.0, 38.0, 48.0)
readable_night[38:46, 56:64] = (180.0, 145.0, 90.0)
check("night_readability_baseline_ok", readable_night, {"require_night_readability": True},
      expect_absent=["NIGHT_READABILITY_FLOOR"])
darkened_night = np.clip(readable_night * 0.25, 0, 255)
check("night_readability_darkened_fail", darkened_night, {"require_night_readability": True},
      expect_present=["NIGHT_READABILITY_FLOOR"])

# --- the blocking-flag registry must cover every flag these fixtures raise ---
raised = {"PLANT_OVERSATURATED", "DEAD_BLACK_FRAME", "FLAT_DARK_NO_DETAIL", "WASHED_OUT", "GREEN_SKY_SPECKLE",
          "CLOUDS_FLAT_NO_STRUCTURE", "AURORA_AT_DUSK", "FOLIAGE_SPARSE",
          "NIGHT_STORM_TOO_BLACK", "SKY_VERTICAL_SEAM", "DUSK_DOME_NO_BLUE",
          "SKY_DECK_STREAKS_NATIVE", "SKY_DECK_FLAT_NATIVE", "HORIZON_ROW_STEP",
          "HORIZON_BRIGHT_BAND", "AURORA_PANEL_STEPS",
          "CHUNK_LUMA_STEP", "CHUNK_GRASS_STEP"} | set(tfd.fd.FLAGS)
raised.update({"MOON_DISC_MISSING", "NIGHT_HORIZON_BAND", "NIGHT_HORIZON_DARK_BAND", "AURORA_STRAIGHT_EDGE",
               "STORM_FOG_TINT", "SHRUB_DISC"})
raised.update({"LUMA_TILE_REPEAT", "SKY_SILHOUETTE_REPEAT", "PATCH_REPEAT"})
raised.update({"TINT_REGRESSION", "NIGHT_READABILITY_FLOOR"})
raised.add(detail_flag)
assert raised == vc.HARD_FLAGS
missing = raised - vc.HARD_FLAGS
if missing:
    _failures.append(f"HARD_FLAGS is missing blocking flags: {sorted(missing)}")

# --- the fidelity-floor flag must be registered in FIDELITY_FLAGS (blocking) ---
if "LOW_TEXTURE_DETAIL" not in vc.FIDELITY_FLAGS:
    _failures.append("FIDELITY_FLAGS is missing LOW_TEXTURE_DETAIL")

if _failures:
    print("VISUAL CRITIQUE FIXTURE FAILURES:")
    for f in _failures:
        print("  - " + f)
    sys.exit(1)
print("visual_critique fixtures passed: all objective flags pinned, clean frame clean.")
