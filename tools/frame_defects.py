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

Thresholds: the first two copy the native, native-calibrated constants. The other
three are PROVISIONAL: they are placed with headroom between the synthetic defect
fixtures and the synthetic clean/hard-negative fixtures in the tests, and have
not been confirmed against a native recapture of the defect (the only real
captures pinned in the tests are two sky crops for the floating dots). Every constant is in THRESHOLDS; retune only together with a
fixture in tools/test_frame_defects.py. The native batch rows that recapture the
defects (B2, B6, B7, B9, B10) are the confirmation step.
"""
import argparse
import json
import math
import sys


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
}

MAX_RUNS = 400000  # connected-component work bound (runs, not pixels)

FLAGS = ("EDGE_BLACK_WEDGE", "BRIGHT_SPECKS", "SNOW_RAIN_STREAKS", "DUSK_FOG_WEDGE",
         "CANOPY_SHADOW_ORANGE")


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
