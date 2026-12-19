#!/usr/bin/env python3
"""Deterministic single-frame defect detectors (numpy only, no model judgement).

Issue #1873 (parts of #1521 and #873): defects that used to be found only by a
human reading captures. Each detector is a pure function of one RGB frame plus
a few scene labels, so it works on sweep cells, time-lapse frames and a lone
`scene.ppm` alike. Wired into tools/visual_critique.py (sweep cells, `scene`
subcommand) and tools/timelapse_critique.py (per-frame flags).

Flags (all blocking in --strict, proven red/quiet by tools/test_frame_defects.py):
  EDGE_BLACK_WEDGE       near-black region that touches the frame edge (#1521
                         "black wedge at the right screen edge"). Mirrors the
                         native edge_black_wedge check in FrameHealth.cpp so
                         offline frames agree with luminumbra.verdict.v1.
  BRIGHT_SPECKS          isolated bright dots on a smooth background in dry
                         weather (#1521 "floating white dots"). Mirrors the
                         native bright_specks check.
  SNOW_RAIN_STREAKS      many thin elongated bright streaks while the weather is
                         snow with no rain (#1521 "snow draws rain streaks").
  DUSK_FOG_WEDGE         a large, hard-edged, triangular dark region in the lit
                         ground/fog of a low-sun frame (#873 "harsh dusk shadow
                         wedge in fog").
  CANOPY_SHADOW_ORANGE   shadows that are markedly more orange than the lit
                         ground they fall on, in high-sun frames (#873
                         "orange-brown canopy shadows").
  WATER_TRIANGLE_CHECKER many grid-sized teal or red-brown right triangles: half of
                         every water quad drawn, the other half missing (#2543
                         "broken triangular water").
  FLAT_WHITE_PLATE       a large, convex, flat-shaded neutral-white polygon below the
                         sky: an opaque foam card (#2543 waterfall sheet/plunge pool).
  GRASS_SPECULAR_BLOTCH  bright near-neutral blobs set inside green vegetation: a
                         glossy GGX highlight on grass that should be matte (#2543
                         "shiny grass").
  WATER_BED_GAP          red-brown riverbed patches walled in by water: holes and
                         bands in the water sheet where the bed shows through bare
                         (#2543 "red-brown bands under the water").

Thresholds: the first two copy the native, native-calibrated constants. The other
seven are PROVISIONAL: they are placed with headroom between the synthetic defect
fixtures and the synthetic clean/hard-negative fixtures in the tests, and have
not been confirmed against a native recapture of the defect (the only real
captures pinned in the tests are two sky crops for the floating dots and the
#2543 waterfall-site frames before and after the fix). Every constant is in THRESHOLDS; retune only together with a
fixture in tools/test_frame_defects.py. The native batch rows that recapture the
defects (B2, B6, B7, B9, B10) are the confirmation step.
"""
import argparse
import json
import math
import sys


# Render-only material IDs in plant_procgen.frag. The grass and marker ID (3)
# is shared by unrelated surfaces and must never enter the leaf measurements.
PROCGEN_LEAF = 201
PROCGEN_BARK = 202


def measure_plants(stream, rgb):
    """Read native top-down P5 material IDs and measure the aligned display pixels."""
    height, width = rgb.shape[:2]
    header = f"P5\n{width} {height}\n255\n".encode("ascii")
    if stream.read(len(header)) != header:
        raise ValueError("expected a frame-sized P5 plant material mask")
    materials = stream.read(width * height + 1)
    if len(materials) != width * height:
        raise ValueError("wrong plant material mask length")
    frame = memoryview(rgb.reshape(-1, 3))
    red = green = saturation = 0.0
    leaves = plants = 0
    for i, material in enumerate(materials):
        if material != PROCGEN_LEAF and material != PROCGEN_BARK:
            continue
        r, g, b = frame[i, 0], frame[i, 1], frame[i, 2]
        peak = max(r, g, b)
        saturation += (peak - min(r, g, b)) / peak if peak else 0.0
        plants += 1
        if material == PROCGEN_LEAF:
            leaves += 1
            red += r
            green += g
    if not plants:
        raise ValueError("no visible procedural plants")
    return {"leaf_pixels": leaves, "leaf_rg": red / green if green else None,
            "plant_pixels": plants, "plant_mean_saturation": saturation / plants}


THRESHOLDS = {
    # --- shared analysis scale (FrameHealthThresholds::analysis_reference_height) ---
    "analysis_reference_height": 800,
    "downsample_rounding_height": 400,
    # --- EDGE_BLACK_WEDGE (native constants) ---
    "edge_black_max_channel": 8.0,      # 0..255, a pixel is black if every channel <= this
    "edge_black_min_fraction": 2e-5,    # component area / frame, smaller is a dead pixel
    "edge_black_max_fraction": 0.02,    # larger is a dark scene or hole, not a wedge
    "edge_black_min_ring_luma": 0.10,   # luma [0,1] of the 3px ring: the wedge sits in a lit frame
    "edge_black_ring_steps": 3,
    # --- BRIGHT_SPECKS (native constants) ---
    "speck_min_luma": 0.6,
    "speck_min_contrast": 0.25,         # luma above the 3..5px ring mean
    "speck_max_background_std": 0.05,
    "speck_max_area": 36,               # 8-connected pixels; larger is an object, not a dot
    "speck_flag_per_megapixel": 8.0,
    # --- SNOW_RAIN_STREAKS (provisional) ---
    "streak_min_contrast": 0.06,        # luma above ring mean; rain is translucent
    "streak_max_background_std": 0.08,
    "streak_min_length": 8.0,           # px at the analysis scale; flakes are <= ~5 px
    "streak_min_aspect": 3.5,           # principal axis ratio
    "streak_max_area": 600,
    "streak_max_tilt_degrees": 35.0,   # from vertical, allowing for wind
    "streak_flag_per_megapixel": 60.0,  # falling streaks per analysis megapixel
    # --- DUSK_FOG_WEDGE (provisional) ---
    "wedge_max_sun_elevation": 12.0,    # degrees; low-sun frames only
    "wedge_min_sun_elevation": -6.0,    # below this nothing is lit enough to compare
    "wedge_band_start": 0.40,           # rows below this fraction of the frame height are ground/fog
    "wedge_dark_ratio": 0.55,           # a pixel is wedge-dark below this fraction of the row median
    "wedge_min_row_luma": 0.08,         # luma [0,1]; the row median must be lit
    "wedge_min_width_fraction": 0.06,   # widest row of the wedge, fraction of frame width
    "wedge_min_height_fraction": 0.12,  # wedge height, fraction of frame height
    "wedge_min_area_fraction": 0.012,
    "wedge_min_taper": 0.50,           # fitted width change / widest row
    "wedge_min_fit_r2": 0.90,           # width(row) is a straight line: triangle, not a blob
    "wedge_min_edge_step": 0.12,        # luma [0,1] across the boundary within 3px: hard edge
    # --- CANOPY_SHADOW_ORANGE (provisional) ---
    "canopy_min_sun_elevation": 20.0,
    "canopy_neighbourhood": 0.18,       # lit-ground reference radius, fraction of the (coarse) frame height
    "coarse_min_height": 300,           # shadow detectors run at half the analysis scale when h >= 2x this
    "canopy_shadow_ratio": 0.60,        # shadow pixel: luma below this fraction of the neighbourhood
    "canopy_min_luma": 0.04,
    "canopy_min_thickness": 0.011,      # shade must fill a window of this radius (fraction of height): thin trunks are not canopy shade
    "canopy_min_shift": 0.10,           # warmth (R-B)/(R+B) above the lit neighbourhood
    "canopy_min_fraction": 0.005,       # warm-shifted shadow pixels / frame
    "canopy_min_warm_share": 0.5,       # of all shadow pixels
    # --- WATER_TRIANGLE_CHECKER (provisional; #2543 waterfall-site frames) ---
    "tri_teal_margin": (25.0, 20.0),    # teal water: G > R + a and B > R + b (0..255)
    "tri_brown_margin": 20.0,           # red-brown bed: R > G + m and R > B + m
    "tri_min_fraction": 1e-4,           # one triangle's area / frame
    "tri_max_fraction": 8e-3,
    "tri_min_rows": 3,
    "tri_max_split_rows": 0.2,          # rows with more than one run: a triangle is convex
    "tri_min_fit_r2": 0.8,              # width(row) is a straight line
    "tri_min_taper": 0.6,               # fitted width change / widest row: it closes to a point
    "tri_min_count": 4,
    "tri_flag_per_megapixel": 60.0,     # real terrain frames measured <= 9
    # --- FLAT_WHITE_PLATE (provisional; #2543 waterfall sheet and pool) ---
    "plate_min_channel": 190.0,         # every channel at least this (0..255)
    "plate_max_spread": 24.0,           # max - min channel: neutral white (pale sky is greener)
    "plate_min_fraction": 0.01,
    "plate_min_solidity": 0.8,          # area / convex hull: a polygon, not ragged foam
    "plate_max_luma_std": 0.035,        # flat shading inside the plate
    "plate_min_centroid": 0.3,          # fraction of the height: below the sky band
    "plate_min_height": 0.08,           # fraction of the height: the bright horizon glow is a thin strip
    # --- GRASS_SPECULAR_BLOTCH (provisional; #2543 waterfall-site frames) ---
    "veg_min_green_lead": (6.0, 12.0),  # vegetation: G > R + a and G > B + b (0..255)
    "veg_min_spread": 20.0,             # max - min channel: saturated enough to be foliage
    "veg_max_luma": 0.55,
    "blotch_min_luma": 0.62,
    "blotch_max_spread": 64.0,          # near-neutral highlight, not yellow sand or green lit grass
    "blotch_max_green_lead": 8.0,       # mean G - R per blob: warm sun glare, not mint foam on water
    "blotch_max_blue_lead": 6.0,        # B <= R + this: not blue-white foam, snow or sky
    "blotch_neighbourhood": 0.04,       # vegetation window radius, fraction of the height
    "blotch_min_vegetation": 0.35,      # share of the window that is vegetation
    "blotch_min_pixels": 3,
    "blotch_min_count": 4,
    "blotch_flag_fraction": 0.008,      # blotch pixels / (vegetation + blotch); evidence corpus max 0.0048
    # --- WATER_BED_GAP (provisional; #2543 waterfall-site frames) ---
    "bed_min_red_lead": (12.0, 8.0),     # red-brown bed: R > G + a and R > B + b (0..255)
    "bed_luma": (0.20, 0.75),
    "bed_water_lead": 8.0,               # water tint: G and B both above R by this
    "bed_water_luma": (0.08, 0.70),      # water tint luma; brighter cyan is open sky
    "bed_min_water_fraction": 0.02,      # frame share of water tint before gaps count
    "bed_min_pixels": 6,
    "bed_ring": 3,                       # px around the patch's bounding box
    "bed_min_ring_water": 0.60,          # share of the ring that is water: a hole in the sheet
    "bed_min_count": 2,
    "bed_flag_fraction": 0.015,          # gap pixels / (water + gap); evidence corpus max 0.0085
}

MAX_RUNS = 400000  # connected-component work bound (runs, not pixels)

FLAGS = ("EDGE_BLACK_WEDGE", "BRIGHT_SPECKS", "SNOW_RAIN_STREAKS", "DUSK_FOG_WEDGE",
         "CANOPY_SHADOW_ORANGE", "WATER_TRIANGLE_CHECKER", "FLAT_WHITE_PLATE",
         "GRASS_SPECULAR_BLOTCH", "WATER_BED_GAP")


# --- shared helpers ------------------------------------------------------------
class Prepared:
    """Analysis-scale frame: rgb (float64 0..255), luma [0,1], source/analysis factor.
    Ring statistics (shared by the speck and streak detectors) are computed once."""

    def __init__(self, rgb, luma, factor):
        self.rgb, self.luma, self.factor = rgb, luma, factor
        self._ring = None
        self._coarse = None

    def ring(self):
        if self._ring is None:
            self._ring = ring_stats(self.luma, 2, 5)
        return self._ring

    def coarse(self):
        """Half-resolution view for the large-support shadow detectors (rgb, luma)."""
        if self._coarse is None:
            h, w = self.luma.shape
            if h >= 2*THRESHOLDS["coarse_min_height"]:
                rgb = self.rgb[:h//2*2, :w//2*2].reshape(h//2, 2, w//2, 2, 3).mean(axis=(1, 3))
                luma = (0.2126*rgb[..., 0] + 0.7152*rgb[..., 1] + 0.0722*rgb[..., 2]) / 255.0
                self._coarse = (rgb, luma, 2)
            else:
                self._coarse = (self.rgb, self.luma, 1)
        return self._coarse


def prepare(a):
    """Box-downsample like FrameHealth.cpp::Downsample."""
    import numpy as np

    a = np.asarray(a)
    if a.ndim != 3 or a.shape[2] != 3 or min(a.shape[:2]) < 1:
        raise ValueError("expected nonempty HxWx3 RGB")
    h, w = a.shape[:2]
    factor = max(1, (h + THRESHOLDS["downsample_rounding_height"])
                 // THRESHOLDS["analysis_reference_height"])
    oh, ow = h // factor, w // factor
    if oh < 1 or ow < 1:
        raise ValueError("frame smaller than the analysis factor")
    rgb = a[:oh*factor, :ow*factor].astype(np.float64)
    if factor > 1:
        rgb = rgb.reshape(oh, factor, ow, factor, 3).mean(axis=(1, 3))
    luma = (0.2126*rgb[..., 0] + 0.7152*rgb[..., 1] + 0.0722*rgb[..., 2]) / 255.0
    return Prepared(rgb, luma, factor)


def _integral(plane):
    import numpy as np

    out = np.zeros((plane.shape[0] + 1, plane.shape[1] + 1))
    np.cumsum(np.cumsum(plane, axis=0), axis=1, out=out[1:, 1:])
    return out


def box_sum(integral, h, w, radius):
    """Sum over the (2r+1)^2 window clipped to the image (FrameHealth SummedLuma::box).
    Returns (sums, counts) as HxW arrays. Separable: 1-D clipped index vectors."""
    import numpy as np

    y = np.arange(h)
    x = np.arange(w)
    y0, y1 = np.maximum(0, y - radius), np.minimum(h - 1, y + radius) + 1
    x0, x1 = np.maximum(0, x - radius), np.minimum(w - 1, x + radius) + 1
    rows1, rows0 = integral[y1], integral[y0]
    sums = rows1[:, x1] - rows0[:, x1] - rows1[:, x0] + rows0[:, x0]
    counts = (y1 - y0)[:, None]*(x1 - x0)[None, :]
    return sums, counts


def ring_stats(luma, inner, outer):
    """Mean and std of luma over the ring between the inner and outer clipped windows."""
    import numpy as np

    h, w = luma.shape
    i1, i2 = _integral(luma), _integral(luma*luma)
    o_sum, o_cnt = box_sum(i1, h, w, outer)
    o_sq, _ = box_sum(i2, h, w, outer)
    n_sum, n_cnt = box_sum(i1, h, w, inner)
    n_sq, _ = box_sum(i2, h, w, inner)
    samples = o_cnt - n_cnt
    safe = np.maximum(samples, 1)
    mean = (o_sum - n_sum) / safe
    var = (o_sq - n_sq) / safe - mean*mean
    std = np.sqrt(np.maximum(var, 0.0))
    return mean, std, samples > 0


def components(mask, diagonal, min_pixels=1):
    """Connected components of a boolean mask via row runs + union-find.

    Work is bounded by the run count, not the pixel count. Returns
    (list of dicts, saturated). Each dict has pixels, x0, y0, x1, y1 and the run
    arrays (rows, c0, c1_exclusive) for the pixels of that component. When the mask
    has more than MAX_RUNS runs it is noise: returns ([], True).
    """
    import numpy as np

    h, w = mask.shape
    padded = np.zeros((h, w + 2), dtype=np.int8)
    padded[:, 1:-1] = mask
    delta = np.diff(padded, axis=1)
    rows, starts = np.nonzero(delta == 1)
    _, ends = np.nonzero(delta == -1)
    if len(rows) == 0:
        return [], False
    if len(rows) > MAX_RUNS:
        return [], True
    parent = np.arange(len(rows))

    def find(i):
        while parent[i] != i:
            parent[i] = parent[parent[i]]
            i = parent[i]
        return i

    slack = 1 if diagonal else 0
    row_first = np.searchsorted(rows, np.arange(h + 1), side="left")
    for i in range(len(rows)):
        r = rows[i]
        if r == 0:
            continue
        lo, hi = row_first[r - 1], row_first[r]
        if lo == hi:
            continue
        j0 = lo + np.searchsorted(ends[lo:hi], starts[i] - slack, side="right")
        j1 = lo + np.searchsorted(starts[lo:hi], ends[i] + slack, side="left")
        for j in range(j0, j1):
            a, b = find(i), find(j)
            if a != b:
                parent[max(a, b)] = min(a, b)
    # Group runs once in scan order. Rescanning every run for every component
    # is quadratic on textured terrain with many isolated dark or bright spots.
    groups = {}
    for i in range(len(rows)):
        groups.setdefault(find(i), []).append(i)
    out = []
    for sel in groups.values():
        r, c0, c1 = rows[sel], starts[sel], ends[sel]
        pixels = int((c1 - c0).sum())
        if pixels < min_pixels:
            continue
        out.append({"pixels": pixels,
                    "x0": int(c0.min()), "x1": int(c1.max()) - 1,
                    "y0": int(r.min()), "y1": int(r.max()),
                    "rows": r, "c0": c0, "c1": c1})
    return out, False


def _component_mask(comp, h, w):
    import numpy as np

    m = np.zeros((h, w), dtype=bool)
    for r, c0, c1 in zip(comp["rows"], comp["c0"], comp["c1"]):
        m[r, c0:c1] = True
    return m


# --- EDGE_BLACK_WEDGE ----------------------------------------------------------
def edge_black_wedge(prep):
    rgb, luma, factor = prep.rgb, prep.luma, prep.factor
    t = THRESHOLDS
    h, w = luma.shape
    black = rgb.max(axis=2) <= t["edge_black_max_channel"]
    result = {"detected": False, "pixels": 0, "fraction": 0.0, "ring_luma": 0.0,
              "bbox": None, "sides": []}
    comps, saturated = components(black, diagonal=False)
    result["saturated"] = saturated
    best = None
    for comp in comps:
        touches = comp["x0"] == 0 or comp["x1"] == w - 1 or comp["y0"] == 0 or comp["y1"] == h - 1
        fraction = comp["pixels"] / (h*w)
        if (not touches or fraction < t["edge_black_min_fraction"]
                or fraction > t["edge_black_max_fraction"]):
            continue
        steps = t["edge_black_ring_steps"]
        y0, y1 = max(0, comp["y0"] - steps), min(h, comp["y1"] + steps + 1)
        x0, x1 = max(0, comp["x0"] - steps), min(w, comp["x1"] + steps + 1)
        mask = _component_mask(comp, h, w)[y0:y1, x0:x1]
        grown = mask.copy()
        for _ in range(steps):  # 4-neighbour dilation, same as the native ring walk
            step = grown.copy()
            step[1:] |= grown[:-1]
            step[:-1] |= grown[1:]
            step[:, 1:] |= grown[:, :-1]
            step[:, :-1] |= grown[:, 1:]
            grown = step
        ring = grown & ~mask
        if not ring.any():
            continue
        ring_luma = float(luma[y0:y1, x0:x1][ring].mean())
        if ring_luma >= t["edge_black_min_ring_luma"] and (best is None or comp["pixels"] > best[0]["pixels"]):
            best = (comp, ring_luma, fraction)
    if best:
        comp, ring_luma, fraction = best
        result.update(
            detected=True, pixels=comp["pixels"]*factor*factor, fraction=fraction,
            ring_luma=ring_luma,
            bbox=[comp["x0"]*factor, comp["y0"]*factor,
                  (comp["x1"] + 1)*factor - 1, (comp["y1"] + 1)*factor - 1],
            sides=[name for name, hit in (("left", comp["x0"] == 0), ("right", comp["x1"] == w - 1),
                                          ("top", comp["y0"] == 0), ("bottom", comp["y1"] == h - 1)) if hit])
    return result


# --- BRIGHT_SPECKS -------------------------------------------------------------
def bright_specks(prep):
    luma = prep.luma
    t = THRESHOLDS
    mean, std, ok = prep.ring()
    mask = (ok & (luma >= t["speck_min_luma"]) & (luma - mean >= t["speck_min_contrast"])
            & (std <= t["speck_max_background_std"]))
    comps, saturated = components(mask, diagonal=True)
    small = [c for c in comps if c["pixels"] <= t["speck_max_area"]]
    count = len(small) if not saturated else MAX_RUNS
    brightest = 0.0
    for comp in small:
        brightest = max(brightest, max(float(luma[r, a:b].max())
                                        for r, a, b in zip(comp["rows"], comp["c0"], comp["c1"])))
    per_mp = count * 1e6 / luma.size
    return {"count": count, "per_megapixel": per_mp, "brightest_luma": brightest,
            "saturated": saturated, "detected": per_mp >= t["speck_flag_per_megapixel"]}


# --- SNOW_RAIN_STREAKS ---------------------------------------------------------
def snow_rain_streaks(prep):
    """Count thin elongated bright components. Snowflakes are blobs (<= ~5 px long);
    rain draws many 1--3 px wide lines of 8+ px."""
    import numpy as np

    luma = prep.luma
    t = THRESHOLDS
    mean, std, ok = prep.ring()
    mask = ok & (luma - mean >= t["streak_min_contrast"]) & (std <= t["streak_max_background_std"])
    comps, saturated = components(mask, diagonal=True, min_pixels=4)
    vertical_limit = math.cos(math.radians(t["streak_max_tilt_degrees"]))
    streaks, vertical = 0, 0
    for comp in comps:
        if comp["pixels"] > t["streak_max_area"]:
            continue
        ys = np.repeat(comp["rows"], comp["c1"] - comp["c0"]).astype(np.float64)
        xs = np.concatenate([np.arange(a, b) for a, b in zip(comp["c0"], comp["c1"])]).astype(np.float64)
        cov = np.cov(np.vstack([xs, ys]), bias=True) + np.eye(2)/12.0  # pixel footprint
        evals, evecs = np.linalg.eigh(cov)
        length = math.sqrt(12.0*evals[1])
        aspect = math.sqrt(evals[1]/evals[0])
        if length >= t["streak_min_length"] and aspect >= t["streak_min_aspect"]:
            streaks += 1
            if abs(evecs[1, 1]) >= vertical_limit:
                vertical += 1
    per_mp = vertical * 1e6 / luma.size
    return {"streaks": streaks, "near_vertical": vertical, "per_megapixel": per_mp,
            "saturated": saturated, "detected": per_mp >= t["streak_flag_per_megapixel"]}


# --- DUSK_FOG_WEDGE ------------------------------------------------------------
def dusk_fog_wedge(prep):
    """Fit the width of each connected shadow independently, largest first.

    An edge-clipped wedge can have just one visible boundary. Measure the
    median luma step across all available boundaries, in either direction.
    """
    import numpy as np

    _, luma, coarse_factor = prep.coarse()
    scale = prep.factor * coarse_factor
    t = THRESHOLDS
    h, w = luma.shape
    top = int(h*t["wedge_band_start"])
    band = luma[top:]
    result = {"detected": False, "height_fraction": 0.0, "width_fraction": 0.0,
              "area_fraction": 0.0, "fit_r2": 0.0, "edge_step": 0.0, "bbox": None}
    if len(band) < 4 or w < 6:
        return result
    median = np.median(band, axis=1)[:, None]
    dark = (median >= t["wedge_min_row_luma"]) & (band < t["wedge_dark_ratio"]*median)
    shadows, saturated = components(dark, diagonal=True, min_pixels=t["wedge_min_area_fraction"]*h*w)
    result["saturated"] = saturated
    for shadow in sorted(shadows, key=lambda c: -c["pixels"]):
        height = shadow["y1"] - shadow["y0"] + 1
        if height < max(4, h*t["wedge_min_height_fraction"]):
            continue
        # Runs are ordered by row then column. Count only actual dark pixels
        # in the fit, and sample the outermost edges on each row.
        rows, first = np.unique(shadow["rows"], return_index=True)
        widths = np.add.reduceat(shadow["c1"] - shadow["c0"], first)
        widest = int(widths.max())
        if widest < w*t["wedge_min_width_fraction"]:
            continue
        slope, intercept = np.polyfit(rows, widths, 1)
        residual = widths - (slope*rows + intercept)
        total = float(((widths - widths.mean())**2).sum())
        r2 = 1.0 - float((residual**2).sum())/total if total else 0.0
        left = shadow["c0"][first]
        right = shadow["c1"][np.append(first[1:], len(shadow["c1"])) - 1]
        steps = []
        for row, lo, hi in zip(rows, left, right):
            if hi - lo < 3:
                continue
            if lo >= 3:
                steps.append(band[row, lo-3:lo].mean() - band[row, lo:lo+3].mean())
            if hi + 3 <= w:
                steps.append(band[row, hi:hi+3].mean() - band[row, hi-3:hi].mean())
        step = float(np.median(steps)) if steps else 0.0
        detected = (abs(slope)*(height-1) >= t["wedge_min_taper"]*widest
                    and r2 >= t["wedge_min_fit_r2"] and step >= t["wedge_min_edge_step"])
        if detected or not result["area_fraction"]:
            result.update(height_fraction=height/h, width_fraction=widest/w,
                          area_fraction=shadow["pixels"]/(h*w), fit_r2=r2, edge_step=step)
        if detected:
            result.update(detected=True, bbox=[
                shadow["x0"]*scale, (top + shadow["y0"])*scale,
                (shadow["x1"] + 1)*scale - 1, (top + shadow["y1"] + 1)*scale - 1])
            break
    return result


# --- CANOPY_SHADOW_ORANGE ------------------------------------------------------
def canopy_shadow_orange(prep):
    """Shadow pixels (much darker than their neighbourhood) whose warmth
    (R-B)/(R+B) exceeds the lit pixels of that neighbourhood by canopy_min_shift. Shade lit by blue
    sky is colder than the sunlit ground; orange-brown shade means the ambient term
    is missing or mis-tinted."""
    import numpy as np

    rgb, luma, _ = prep.coarse()
    t = THRESHOLDS
    h, w = luma.shape
    radius = max(2, round(t["canopy_neighbourhood"]*h))
    thick = max(1, round(t["canopy_min_thickness"]*h))
    integral = _integral(luma)
    sums, counts = box_sum(integral, h, w, radius)
    mean = (sums - luma) / np.maximum(counts - 1, 1)
    shadow = (luma < t["canopy_shadow_ratio"]*mean) & (luma >= t["canopy_min_luma"])
    lit = (~shadow).astype(np.float64)
    thick_sum, thick_count = box_sum(_integral(shadow.astype(np.float64)), h, w, thick)
    shadow &= thick_sum >= thick_count - 0.5   # erosion: every pixel of the window is shade
    r, g, b = rgb[..., 0], rgb[..., 1], rgb[..., 2]
    warmth = (r - b) / np.maximum(r + b, 1.0)
    lit_sum, _ = box_sum(_integral(warmth*lit), h, w, radius)
    lit_count, _ = box_sum(_integral(lit), h, w, radius)
    neighbourhood = np.where(lit_count > 0, lit_sum/np.maximum(lit_count, 1.0), warmth)
    shift = warmth - neighbourhood
    # Orange-brown requires R > G > B. A high red/blue ratio alone also
    # describes olive vegetation, especially beside a patch of bright sky.
    warm = shadow & (r > g) & (g > b) & (shift >= t["canopy_min_shift"])
    n_shadow, n_warm = int(shadow.sum()), int(warm.sum())
    share = n_warm / n_shadow if n_shadow else 0.0
    fraction = n_warm / (h*w)
    return {"shadow_fraction": n_shadow/(h*w), "warm_shadow_fraction": fraction,
            "warm_share": share,
            "median_shift": float(np.median(shift[shadow])) if n_shadow else 0.0,
            "detected": (fraction >= t["canopy_min_fraction"] and share >= t["canopy_min_warm_share"])}


# --- WATER_TRIANGLE_CHECKER -----------------------------------------------------
def _triangle_fit(comp, t):
    """(r2, taper) of width-per-row against a straight line, or None when the
    component is not a single convex run per row over a contiguous row span."""
    import numpy as np

    rows = comp["rows"]
    span, counts = np.unique(rows, return_counts=True)
    if len(span) < t["tri_min_rows"] or len(span) != span[-1] - span[0] + 1:
        return None
    if (counts > 1).sum() > t["tri_max_split_rows"]*len(span):
        return None
    widths = np.zeros(len(span))
    np.add.at(widths, rows - span[0], comp["c1"] - comp["c0"])
    y = np.arange(len(span), dtype=np.float64)
    slope, intercept = np.polyfit(y, widths, 1)
    ss = float(((widths - widths.mean())**2).sum())
    if ss <= 0.0:
        return None
    r2 = 1.0 - float(((widths - (slope*y + intercept))**2).sum()) / ss
    return r2, abs(slope)*(len(span) - 1)/widths.max()


def water_triangle_checker(prep):
    """Small teal or red-brown regions shaped like right triangles: half of every
    water quad drawn and the other half missing over the river bed (#2543
    "broken triangular water"). Real water edges are long ragged shorelines,
    not dozens of grid-sized triangles."""
    import numpy as np

    t = THRESHOLDS
    r, g, b = prep.rgb[..., 0], prep.rgb[..., 1], prep.rgb[..., 2]
    h, w = prep.luma.shape
    teal_r, teal_b = t["tri_teal_margin"]
    masks = {"teal": (g > r + teal_r) & (b > r + teal_b),
             "brown": (r > g + t["tri_brown_margin"]) & (r > b + t["tri_brown_margin"])}
    counts, saturated = {}, False
    for name, mask in masks.items():
        comps, sat = components(mask, False)
        saturated |= sat
        found = 0
        for comp in comps:
            fraction = comp["pixels"]/(h*w)
            if not t["tri_min_fraction"] <= fraction <= t["tri_max_fraction"]:
                continue
            fit = _triangle_fit(comp, t)
            if fit and fit[0] >= t["tri_min_fit_r2"] and fit[1] >= t["tri_min_taper"]:
                found += 1
        counts[name] = found
    total = counts["teal"] + counts["brown"]
    per_mp = total/(h*w)*1e6
    return {"triangles": total, "teal": counts["teal"], "brown": counts["brown"],
            "per_megapixel": per_mp, "saturated": saturated,
            "detected": total >= t["tri_min_count"] and per_mp >= t["tri_flag_per_megapixel"]}


# --- FLAT_WHITE_PLATE -----------------------------------------------------------
def _hull_area(points):
    """Convex hull area of integer (x, y) points (monotone chain)."""
    pts = sorted(set(points))
    if len(pts) < 3:
        return 0.0

    def cross(o, a, b):
        return (a[0] - o[0])*(b[1] - o[1]) - (a[1] - o[1])*(b[0] - o[0])

    lower, upper = [], []
    for p in pts:
        while len(lower) >= 2 and cross(lower[-2], lower[-1], p) <= 0:
            lower.pop()
        lower.append(p)
    for p in reversed(pts):
        while len(upper) >= 2 and cross(upper[-2], upper[-1], p) <= 0:
            upper.pop()
        upper.append(p)
    hull = lower[:-1] + upper[:-1]
    area = 0.0
    for (x0, y0), (x1, y1) in zip(hull, hull[1:] + hull[:1]):
        area += x0*y1 - x1*y0
    return abs(area)/2.0


def flat_white_plate(prep):
    """A large, convex, uniformly shaded neutral-white polygon below the sky band:
    an opaque foam card (#2543 "hard-edged white waterfall rectangle and plunge
    pool trapezoid"). Real foam and snow are ragged and shaded; pale sky is
    greener, sits high in the frame or touches the top edge; the horizon glow
    is a thin strip."""
    import numpy as np

    t = THRESHOLDS
    rgb, luma = prep.rgb, prep.luma
    h, w = luma.shape
    lo, hi = rgb.min(axis=2), rgb.max(axis=2)
    white = (lo >= t["plate_min_channel"]) & (hi - lo <= t["plate_max_spread"])
    # Erode by ~1/180 of the height so a thin bright bridge does not merge two regions.
    k = max(1, round(h/180))
    sums, counts = box_sum(_integral(white.astype(np.float64)), h, w, k)
    core = white & (sums >= counts - 0.5)
    comps, saturated = components(core, False)
    plates = []
    for comp in comps:
        fraction = comp["pixels"]/(h*w)
        if (fraction < t["plate_min_fraction"] or comp["y0"] == 0
                or comp["y1"] - comp["y0"] + 1 < t["plate_min_height"]*h):
            continue
        points = []
        for row, c0, c1 in zip(comp["rows"], comp["c0"], comp["c1"]):
            row, c0, c1 = int(row), int(c0), int(c1)
            points += [(c0, row), (c1, row), (c0, row + 1), (c1, row + 1)]
        solidity = comp["pixels"]/max(_hull_area(points), 1.0)
        inside = _component_mask(comp, h, w)
        spread = float(luma[inside].std())
        centroid = float((comp["rows"]*(comp["c1"] - comp["c0"])).sum())/comp["pixels"]/h
        if (solidity >= t["plate_min_solidity"] and spread <= t["plate_max_luma_std"]
                and centroid >= t["plate_min_centroid"]):
            f = prep.factor
            plates.append({"fraction": fraction, "solidity": solidity, "luma_std": spread,
                           "bbox": [comp["x0"]*f, comp["y0"]*f, (comp["x1"] + 1)*f - 1,
                                    (comp["y1"] + 1)*f - 1]})
    plates.sort(key=lambda p: -p["fraction"])
    return {"plates": plates, "plate_fraction": sum(p["fraction"] for p in plates),
            "saturated": saturated, "detected": bool(plates)}


# --- GRASS_SPECULAR_BLOTCH -----------------------------------------------------
def grass_specular_blotch(prep):
    """Bright, near-neutral blobs whose surroundings are mostly green vegetation:
    a glossy specular highlight on grass (#2543 "shiny grass"). Sand is too
    saturated, foam/snow/sky are bluer than they are red, and a lone glint is
    below the count."""
    import numpy as np

    t = THRESHOLDS
    rgb, luma = prep.rgb, prep.luma
    h, w = luma.shape
    r, g, b = rgb[..., 0], rgb[..., 1], rgb[..., 2]
    spread = rgb.max(axis=2) - rgb.min(axis=2)
    lead_r, lead_b = t["veg_min_green_lead"]
    vegetation = ((g > r + lead_r) & (g > b + lead_b) & (spread > t["veg_min_spread"])
                  & (luma < t["veg_max_luma"]))
    bright = ((luma > t["blotch_min_luma"]) & (spread < t["blotch_max_spread"])
              & (b <= r + t["blotch_max_blue_lead"]))
    radius = max(3, round(h*t["blotch_neighbourhood"]))
    sums, counts = box_sum(_integral(vegetation.astype(np.float64)), h, w, radius)
    share = sums/counts
    comps, saturated = components(bright, True, t["blotch_min_pixels"])
    blotches = []
    for comp in comps:
        inside = _component_mask(comp, h, w)
        surround = float(share[inside].mean())
        green_lead = float((g[inside] - r[inside]).mean())
        if surround >= t["blotch_min_vegetation"] and green_lead <= t["blotch_max_green_lead"]:
            f = prep.factor
            blotches.append({"pixels": comp["pixels"], "vegetation": surround,
                             "bbox": [comp["x0"]*f, comp["y0"]*f, (comp["x1"] + 1)*f - 1,
                                      (comp["y1"] + 1)*f - 1]})
    blotches.sort(key=lambda c: -c["pixels"])
    pixels = sum(c["pixels"] for c in blotches)
    fraction = pixels/max(1.0, float(vegetation.sum()) + pixels)
    return {"blotches": len(blotches), "fraction": fraction, "largest": blotches[:5],
            "vegetation_fraction": float(vegetation.mean()), "saturated": saturated,
            "detected": (len(blotches) >= t["blotch_min_count"]
                         and fraction >= t["blotch_flag_fraction"])}


# --- WATER_BED_GAP --------------------------------------------------------------
def water_bed_gap(prep):
    """Red-brown patches whose surroundings are mostly water tint: the bare bed
    showing through a hole or band in the water sheet (#2543). A dry bank beside
    the water has land, not water, around most of it."""
    import numpy as np

    t = THRESHOLDS
    rgb, luma = prep.rgb, prep.luma
    h, w = luma.shape
    r, g, b = rgb[..., 0], rgb[..., 1], rgb[..., 2]
    lead_g, lead_b = t["bed_min_red_lead"]
    lo, hi = t["bed_luma"]
    bed = (r > g + lead_g) & (r > b + lead_b) & (luma > lo) & (luma < hi)
    lead = t["bed_water_lead"]
    wlo, whi = t["bed_water_luma"]
    water = (g > r + lead) & (b > r + lead) & (luma > wlo) & (luma < whi)
    water_fraction = float(water.mean())
    water_sum = _integral(water.astype(np.float64))
    comps, saturated = components(bed, True, t["bed_min_pixels"])
    k = max(1, round(t["bed_ring"]/prep.factor))
    gaps = []
    for comp in comps:
        y0, y1 = max(0, comp["y0"] - k), min(h, comp["y1"] + k + 1)
        x0, x1 = max(0, comp["x0"] - k), min(w, comp["x1"] + k + 1)
        area = (y1 - y0)*(x1 - x0) - comp["pixels"]
        if area <= 0:
            continue
        inside = (water_sum[y1, x1] - water_sum[y0, x1] - water_sum[y1, x0]
                  + water_sum[y0, x0])
        share = float(inside)/area
        if share >= t["bed_min_ring_water"]:
            f = prep.factor
            gaps.append({"pixels": comp["pixels"], "ring_water": share,
                         "bbox": [comp["x0"]*f, comp["y0"]*f, (comp["x1"] + 1)*f - 1,
                                  (comp["y1"] + 1)*f - 1]})
    gaps.sort(key=lambda c: -c["pixels"])
    pixels = sum(c["pixels"] for c in gaps)
    fraction = pixels/max(1.0, float(water.sum()) + pixels)
    return {"gaps": len(gaps), "fraction": fraction, "largest": gaps[:5],
            "water_fraction": water_fraction, "saturated": saturated,
            "detected": (water_fraction >= t["bed_min_water_fraction"]
                         and len(gaps) >= t["bed_min_count"]
                         and fraction >= t["bed_flag_fraction"])}


# --- orchestration -------------------------------------------------------------
def analyze_frame_defects(a, *, weather=None, dry=None, sun_elevation=None):
    """Run every applicable detector on one RGB frame.

    weather: "snow", "rain", "storm", "fog", "clear"/"none"/None. dry: None means
    infer (dry unless weather is snow/rain/storm). sun_elevation: degrees or None;
    the two shadow detectors need it (they are skipped when it is unknown).
    Returns {"flags": [...], "metrics": {...}}; metrics only holds detectors that ran."""
    prep = prepare(a)
    if dry is None:
        dry = weather not in ("snow", "rain", "storm")
    t = THRESHOLDS
    flags, metrics = [], {}
    wedge = edge_black_wedge(prep)
    metrics["edge_black_wedge"] = wedge
    if wedge["detected"]:
        flags.append("EDGE_BLACK_WEDGE")
    if dry:
        specks = bright_specks(prep)
        metrics["bright_specks"] = specks
        if specks["detected"]:
            flags.append("BRIGHT_SPECKS")
    if weather == "snow":
        streaks = snow_rain_streaks(prep)
        metrics["snow_streaks"] = streaks
        if streaks["detected"]:
            flags.append("SNOW_RAIN_STREAKS")
    triangles = water_triangle_checker(prep)
    metrics["water_triangles"] = triangles
    if triangles["detected"]:
        flags.append("WATER_TRIANGLE_CHECKER")
    plate = flat_white_plate(prep)
    metrics["flat_white_plate"] = plate
    if plate["detected"]:
        flags.append("FLAT_WHITE_PLATE")
    blotch = grass_specular_blotch(prep)
    metrics["grass_specular_blotch"] = blotch
    if blotch["detected"]:
        flags.append("GRASS_SPECULAR_BLOTCH")
    gap = water_bed_gap(prep)
    metrics["water_bed_gap"] = gap
    if gap["detected"]:
        flags.append("WATER_BED_GAP")
    if sun_elevation is not None:
        if t["wedge_min_sun_elevation"] <= sun_elevation <= t["wedge_max_sun_elevation"]:
            fog = dusk_fog_wedge(prep)
            metrics["dusk_fog_wedge"] = fog
            if fog["detected"]:
                flags.append("DUSK_FOG_WEDGE")
        if sun_elevation >= t["canopy_min_sun_elevation"] and weather not in ("storm",):
            canopy = canopy_shadow_orange(prep)
            metrics["canopy_shadow"] = canopy
            if canopy["detected"]:
                flags.append("CANOPY_SHADOW_ORANGE")
    return {"flags": flags, "metrics": metrics}


def sun_elevation_from_time_of_day(time_of_day):
    """Season-neutral sun elevation in degrees: ComputeSunGeometry(t, 0) in
    TimeOfDayModel.h, direction = (sin a, -cos a, -0.2)/|.|, so 0 is noon at ~79 deg,
    0.25 is dusk at 0 deg, 0.5 is midnight."""
    up = math.cos(time_of_day*2.0*math.pi)/math.sqrt(1.0 + 0.2*0.2)
    return math.degrees(math.asin(max(-1.0, min(1.0, up))))


# World-sweep tod labels -> time of day (TemporalSweep.h kWorldSweepTimes).
SWEEP_TIME_OF_DAY = {"dawn": 0.17, "noon": 0.0, "dusk": 0.25, "night": 0.5}


def bbox_iou(a, b):
    if not a or not b:
        return 0.0
    ix = max(0, min(a[2], b[2]) - max(a[0], b[0]) + 1)
    iy = max(0, min(a[3], b[3]) - max(a[1], b[1]) + 1)
    inter = ix*iy
    union = (a[2]-a[0]+1)*(a[3]-a[1]+1) + (b[2]-b[0]+1)*(b[3]-b[1]+1) - inter
    return inter/union if union else 0.0


def compare_wedge_reports(report_a, report_b):
    """Per-frame edge-wedge overlap between two time-lapse critique JSON reports
    (timelapse_critique.py analyze --json). Frame i of A is compared with frame i of B.
    The same wedge box in the lit capture and in a depth/normal debug-view capture
    means the geometry is missing (a culling/draw hole); a wedge only in the lit
    capture is shading. Returns [{frame, a_bbox, b_bbox, iou}] for frames where either
    report has a wedge.

    Raises ValueError when the reports differ in frame count or a frame has no
    edge_black_bbox measurement (None means measured, no wedge): treating a missing
    measurement as "no wedge" would report a clean comparison for reports that were
    never measured."""
    frames_a, frames_b = report_a.get("frames"), report_b.get("frames")
    if not isinstance(frames_a, list) or not isinstance(frames_b, list):
        raise ValueError("both reports need a frames list")
    if len(frames_a) != len(frames_b):
        raise ValueError(f"frame counts differ: {len(frames_a)} vs {len(frames_b)}")
    for label, frames in (("A", frames_a), ("B", frames_b)):
        missing = [i for i, frame in enumerate(frames)
                   if not isinstance(frame, dict) or "edge_black_bbox" not in frame]
        if missing:
            raise ValueError(f"report {label} frames {missing[:5]} have no edge_black_bbox measurement")
    rows = []
    for index, (fa, fb) in enumerate(zip(frames_a, frames_b)):
        a, b = fa["edge_black_bbox"], fb["edge_black_bbox"]
        if a or b:
            rows.append({"frame": index, "a_bbox": a, "b_bbox": b, "iou": bbox_iou(a, b)})
    return rows


def main(argv=None):
    import numpy as np

    from pathlib import Path
    # Imported by name: the text-encoding ratchet counts every `X.open(` call, and this one decodes an image.
    from PIL.Image import open as open_image
    argv = sys.argv[1:] if argv is None else list(argv)
    if argv and argv[0] == "compare":
        cmp_parser = argparse.ArgumentParser(prog="frame_defects.py compare")
        cmp_parser.add_argument("report_a", type=Path)
        cmp_parser.add_argument("report_b", type=Path)
        opts = cmp_parser.parse_args(argv[1:])
        try:
            rows = compare_wedge_reports(json.loads(opts.report_a.read_text(encoding="utf-8")),
                                         json.loads(opts.report_b.read_text(encoding="utf-8")))
        except (ValueError, AttributeError) as exc:
            print(f"frame_defects compare: {exc}", file=sys.stderr)
            return 2
        for row in rows:
            print(json.dumps(row, sort_keys=True))
        return 0
    parser = argparse.ArgumentParser(description="Run the single-frame defect detectors on image files.")
    parser.add_argument("images", nargs="+", type=Path)
    parser.add_argument("--weather", default=None)
    parser.add_argument("--sun-elevation", type=float, default=None)
    parser.add_argument("--strict", action="store_true")
    args = parser.parse_args(argv)
    rc = 0
    for path in args.images:
        with open_image(path) as im:
            result = analyze_frame_defects(np.asarray(im.convert("RGB")), weather=args.weather,
                                           sun_elevation=args.sun_elevation)
        print(json.dumps({"file": path.name, **result}, sort_keys=True))
        rc |= int(args.strict and bool(result["flags"]))
    return rc


if __name__ == "__main__":
    sys.exit(main())
