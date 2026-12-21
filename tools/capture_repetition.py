"""Pixel-only repetition measurements for display luma in the range 0 to 255."""

import numpy as np


# Provisional bounds for detailed, near-identical copies in the synthetic controls.
THRESHOLDS = {
    "LUMA_TILE_REPEAT": 0.90,
    "SKY_SILHOUETTE_REPEAT": 0.92,
    "PATCH_REPEAT": 0.995,
}


def periodic_peak(samples):
    """Strongest normalized autocorrelation after a trough, with at least three cycles."""
    length = samples.shape[-1]
    best, period = 0.0, None
    trough = 1.0
    energy = np.sum(samples * samples, axis=0)
    cumulative = np.cumsum(energy)
    for lag in range(1, length // 3 + 1):
        # No circular wrap. Normalize both overlapping regions independently.
        norm = np.sqrt(cumulative[-lag - 1] * (cumulative[-1] - cumulative[lag - 1]))
        if norm == 0:
            continue
        score = np.einsum("ij,ij->", samples[:, :-lag], samples[:, lag:]) / norm
        trough = min(trough, score)
        if lag >= 4 and score - trough >= 0.3 and score > best:
            best, period = score, lag
    return {"correlation": round(min(1.0, float(best)), 6), "lag_px": period}


def luma_tiles(luma):
    """Check both axes at native pixel spacing in a bounded near-ground window."""
    h, w = luma.shape
    left = max(0, (w - 512) // 2)
    ground = luma[max(h // 2, h - 256):, left:left + 512].astype(np.float64)
    # Remove horizontal and vertical bands, including the horizon and lighting ramps.
    ground -= ground.mean(axis=0)
    ground -= ground.mean(axis=1, keepdims=True)
    if ground.std() < 6:
        ground = np.empty((0, 0))
    return {"x": periodic_peak(ground), "y": periodic_peak(ground.T)}


def silhouette(luma):
    """Histogram and periodicity of the strongest sky-to-dark edge in each column."""
    h, w = luma.shape
    left = max(0, (w - 1024) // 2)
    band = luma[h // 20:2 * h // 3, left:left + 1024].astype(np.float32, copy=False)
    if len(band) < 2:
        return None
    drop = band[:-1] - band[1:]
    valid = drop.max(axis=0) >= 16
    heights = drop.argmax(axis=0).astype(np.float64)
    counts, _ = np.histogram(heights[valid], bins=8, range=(0, len(band)))
    profile = np.empty((1, 0))
    if valid.mean() >= 0.6 and heights[valid].std() >= 2:
        heights -= heights[valid].mean()
        heights[~valid] = 0
        profile = heights[None, :]
    return {"height_histogram": counts.tolist(), **periodic_peak(profile)}


def patch_match(luma):
    """Peak zero-mean normalized cross-correlation of disjoint textured patches."""
    size = 16
    h, w = luma.shape
    result = {"count": 0, "correlation": 0.0, "origins_px": []}
    if min(h, w) < size:
        return result
    # Take at most 16 x 16 samples at native resolution. Also center a patch on
    # each tile's strongest horizontal contrast to catch copies off the grid.
    step = size * ((max(h, w) // size + 15) // 16)
    y, x = np.mgrid[0:h-size+1:step, 0:w-size+1:step].reshape(2, -1)
    windows = np.lib.stride_tricks.sliding_window_view(luma, (size, size))
    edges = np.abs(np.diff(windows[y, x].astype(np.float64), axis=2))
    dy, dx = np.unravel_index(edges.reshape(len(y), -1).argmax(axis=1), edges.shape[1:])
    y = np.concatenate((y, np.clip(y + dy - size // 2, 0, h - size)))
    x = np.concatenate((x, np.clip(x + dx - size // 2, 0, w - size)))
    x, y = np.unique(np.stack((x, y)), axis=1)
    patches = windows[y, x].astype(np.float64)
    # Flat sky, single straight edges and isolated specks can correlate perfectly.
    quadrants = patches.reshape(-1, 2, size // 2, 2, size // 2)
    detailed = (quadrants.std(axis=(2, 4)) >= 8).all(axis=(1, 2))
    for axis in (1, 2):
        detailed &= np.abs(np.diff(patches, axis=axis)).mean(axis=(1, 2)) >= 5
    patches = patches[detailed]
    result["count"] = len(patches)
    if len(patches) >= 2:
        x, y = x[detailed], y[detailed]
        vectors = patches.reshape(len(patches), -1)
        vectors -= vectors.mean(axis=1, keepdims=True)
        vectors /= np.linalg.norm(vectors, axis=1, keepdims=True)
        scores = np.einsum("ik,jk->ij", vectors, vectors)
        overlap = ((np.abs(x[:, None] - x) < size) & (np.abs(y[:, None] - y) < size))
        scores[overlap] = -np.inf
        if overlap.all():
            return result
        a, b = np.unravel_index(scores.argmax(), scores.shape)
        result["correlation"] = round(float(np.clip(scores[a, b], -1, 1)), 6)
        result["origins_px"] = [[int(x[i]), int(y[i])] for i in (a, b)]
    return result


def measure(luma, *, sky_visible=True):
    tiles = luma_tiles(luma)
    sky = silhouette(luma) if sky_visible else None
    patches = patch_match(luma)
    scores = {
        "LUMA_TILE_REPEAT": max(axis["correlation"] for axis in tiles.values()),
        "SKY_SILHOUETTE_REPEAT": sky["correlation"] if sky else 0.0,
        "PATCH_REPEAT": patches["correlation"],
    }
    flags = [flag for flag, score in scores.items() if score >= THRESHOLDS[flag]]
    return {"luma_tiles": tiles, "sky_silhouette": sky, "patches": patches}, flags
