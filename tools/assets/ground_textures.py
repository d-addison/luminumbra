#!/usr/bin/env python3
"""Generate Luminumbra's own tiling ground materials. No image is ever read.

Every map comes from seeded noise and drawn shapes on a torus, so each tile wraps
in both directions by construction. All looks share one palette and one finishing
step, so the materials read as the same world where they meet.

    ground_textures.py OUT_DIR                     every candidate at 1024
    ground_textures.py OUT_DIR --look gravel_a --edge 512
    ground_textures.py OUT_DIR --pack build/dev/bin/asset_processor
                                                   the shipped looks, packed into data/textures/ground

Maps per look: albedo (sRGB), normal, roughness, height and occlusion (linear).

Normal convention: the engine samples row zero at v = 0 and adds green to the
world axis that v follows, so green is -d(height)/d(row).

To add a material: write a function that returns a Surface, then list it in LOOKS.
"""
import argparse
import hashlib
import json
import subprocess
from dataclasses import dataclass
from pathlib import Path

import numpy as np
from PIL import Image

LATTICE = 512          # noise frequencies are fixed, so --edge changes only sharpness
OVERSAMPLE = 2         # shapes are drawn at twice the output size, then averaged
ROLES = ("albedo", "normal", "roughness", "height", "occlusion")

# Shared palette, sRGB. Gaps in grass and gravel show the same earth as the soil.
EARTH_DARK, EARTH, EARTH_PALE = (58, 43, 34), (100, 75, 56), (138, 114, 84)
STONES = ((112, 112, 106), (92, 95, 94), (128, 120, 104), (104, 97, 86),
          (134, 134, 126), (84, 87, 90), (122, 106, 88))
STRAW = (150, 130, 78)
LICHEN = (118, 122, 92)


def linear(srgb):
    c = np.asarray(srgb, np.float32) / 255
    return np.where(c <= .04045, c / 12.92, ((c + .055) / 1.055) ** 2.4).astype(np.float32)


def encoded(value):
    c = np.clip(value, 0, 1)
    return np.where(c <= .0031308, c * 12.92, 1.055 * c ** (1 / 2.4) - .055)


def smoothstep(low, high, x):
    t = np.clip((x - low) / (high - low), 0, 1)
    return t * t * (3 - 2 * t)


def mix(a, b, t):
    """Blend colours a and b; t has every axis except the colour one."""
    return a + (b - a) * np.asarray(t, np.float32)[..., None]


@dataclass
class Surface:
    """height in metres; albedo linear RGB; roughness 0..1."""
    height: np.ndarray
    albedo: np.ndarray
    roughness: np.ndarray


class Tile:
    """A square torus of `metres`, sampled on `size` x `size` points."""

    def __init__(self, name, edge, metres):
        self.size, self.metres = edge * OVERSAMPLE, metres
        self.px = self.size / metres              # samples per metre
        self.name = name
        y, x = np.mgrid[0:self.size, 0:self.size].astype(np.float32)
        self.x, self.y = x, y

    def rng(self, tag):
        digest = hashlib.sha256(f"{self.name}/{tag}".encode()).digest()
        return np.random.Generator(np.random.PCG64(int.from_bytes(digest[:8], "little")))

    def noise(self, tag, low, high, beta=1.0, stretch=(1, 1)):
        """Periodic noise, mean 0 and deviation 1, between two frequencies per tile."""
        k = LATTICE
        draw = self.rng(tag).standard_normal((2 * k + 1, k + 1, 2))
        fy, fx = np.arange(-k, k + 1)[:, None], np.arange(k + 1)[None]
        radius = np.hypot(fx * stretch[0], fy * stretch[1])
        weight = np.where((radius >= low) & (radius <= high),
                          np.maximum(radius, 1e-3) ** -(beta + .5), 0)
        n = self.size
        spectrum = np.zeros((n, n // 2 + 1), np.complex64)
        m = min(k, n // 2 - 1)
        spectrum[np.arange(-m, m + 1) % n, :m + 1] = (
            (draw[..., 0] + 1j * draw[..., 1]) * weight)[k - m:k + m + 1, :m + 1]
        field = np.fft.irfft2(spectrum, s=(n, n)).astype(np.float32)
        return (field - field.mean()) / field.std()

    def blur(self, field, metres):
        n = self.size
        fy, fx = np.fft.fftfreq(n)[:, None], np.fft.rfftfreq(n)[None]
        sigma = metres * self.px
        kernel = np.exp(-2 * (np.pi * sigma) ** 2 * (fx * fx + fy * fy))
        return np.fft.irfft2(np.fft.rfft2(field) * kernel, s=(n, n)).astype(np.float32)

    def cells(self, tag, count, warp=0.0, warp_noise=None, stretch=1.0):
        """Warped Voronoi: (cell id, metres to the nearest border, offset x, offset y)."""
        rows = max(1, round(count / stretch))
        rng = self.rng(tag)
        jitter = rng.uniform(.08, .92, (rows, count, 2)).astype(np.float32)
        u, v = self.x / self.size * count, self.y / self.size * rows
        if warp_noise is not None:
            u = u + warp * warp_noise[0]
            v = v + warp * warp_noise[1]
        iu, iv = np.floor(u).astype(np.int32), np.floor(v).astype(np.int32)
        sx, sy = self.metres / count, self.metres / rows
        best = np.full(u.shape, 1e9, np.float32)
        second, ident = best.copy(), np.zeros(u.shape, np.int32)
        ox, oy = np.zeros_like(best), np.zeros_like(best)
        for dv in (-2, -1, 0, 1, 2):
            for du in (-2, -1, 0, 1, 2):
                cu, cv = (iu + du) % count, (iv + dv) % rows
                p = jitter[cv, cu]
                dx = (iu + du + p[..., 0] - u) * sx
                dy = (iv + dv + p[..., 1] - v) * sy
                d = np.hypot(dx, dy)
                near = d < best
                second = np.where(near, best, np.minimum(second, d))
                best = np.where(near, d, best)
                ident = np.where(near, cv * count + cu, ident)
                ox, oy = np.where(near, -dx, ox), np.where(near, -dy, oy)
        return ident, (second - best) / 2, ox, oy

    def facets(self, tag, count, *, tilt, lift, curve, warp=None, stretch=1.0, lean=0.0):
        """Continuous chiselled surface: the highest of many tilted, slightly domed plates.

        Returns (height in cell widths, plate id, how far the top plate stands clear of the next).
        """
        rows = max(1, round(count * stretch))
        rng = self.rng(tag)
        jitter = rng.uniform(0, 1, (rows, count, 2)).astype(np.float32)
        slope = rng.normal(0, tilt, (rows, count, 2)).astype(np.float32)
        slope[..., 1] += lean
        rise = rng.uniform(-lift, lift, (rows, count)).astype(np.float32)
        u, v = self.x / self.size * count, self.y / self.size * rows
        if warp is not None:
            u, v = u + warp[0], v + warp[1]
        iu, iv = np.floor(u).astype(np.int32), np.floor(v).astype(np.int32)
        best = np.full(u.shape, -1e9, np.float32)
        second, ident = best.copy(), np.zeros(u.shape, np.int32)
        for dv in (-2, -1, 0, 1, 2):
            for du in (-2, -1, 0, 1, 2):
                at = ((iv + dv) % rows) * count + (iu + du) % count
                jit, inc = jitter.reshape(-1, 2)[at], slope.reshape(-1, 2)[at]
                dx, dy = u - iu - du - jit[..., 0], v - iv - dv - jit[..., 1]
                z = rise.ravel()[at] + inc[..., 0] * dx + inc[..., 1] * dy - curve * (dx * dx + dy * dy)
                top = z > best
                second = np.where(top, best, np.maximum(second, z))
                best = np.where(top, z, best)
                ident = np.where(top, at, ident)
        return best, ident, best - second


def stones(tile, tag, sizes, height, ident, ink, *, angular, coverage, sink=.25, tall=.55, crowd=.2):
    """Drop stones, largest first, onto `height`. Writes `ident`; returns per-stone rows.

    sizes: list of (radius in metres, count). A stone is a stretched, faceted dome;
    `angular` 0 is river-worn and 1 is freshly broken.
    """
    rng, n = tile.rng(tag), tile.size
    taken = np.zeros((n, n), bool)
    first = ident.max() + 1
    made = 0
    ring = np.linspace(0, 2 * np.pi, 10, endpoint=False)
    for radius_m, count in sizes:
        for _ in range(count):
            if made % 64 == 0 and taken.mean() > coverage:
                break
            cx, cy = rng.uniform(0, n, 2)
            radius = radius_m * tile.px * rng.uniform(.72, 1.3)
            aspect, turn = rng.uniform(.62, .98), rng.uniform(0, np.pi)
            sides = rng.integers(5, 9)
            theta = (np.arange(sides) + rng.uniform(-.32, .32, sides)) * 2 * np.pi / sides
            reach = rng.uniform(.8, 1.08, sides)
            tilt, lift = rng.uniform(-.28, .28, 2), rng.uniform(.75, 1.15)
            wob = rng.uniform(-.09, .09, 2), rng.uniform(0, 6.28, 2)
            px = (cx + np.cos(ring) * radius * .8).astype(int) % n
            py = (cy + np.sin(ring) * radius * .8 * aspect).astype(int) % n
            if taken[int(cy), int(cx)] or taken[py, px].mean() > crowd:
                continue
            reachpx = int(radius * 1.35) + 2
            span = np.arange(-reachpx, reachpx + 1)
            iy, ix = (int(cy) + span) % n, (int(cx) + span) % n
            sx, sy = (span - cx % 1) / radius, ((span - cy % 1) / radius)[:, None]
            c, s = np.cos(turn), np.sin(turn)
            u, v = sx * c + sy * s, (sy * c - sx * s) / aspect
            r, a = np.hypot(u, v), np.arctan2(v, u)
            r = r * (1 + wob[0][0] * np.cos(2 * a + wob[1][0]) + wob[0][1] * np.cos(3 * a + wob[1][1]))
            dome = np.sqrt(np.clip(1 - r ** 2.4, 0, 1))
            facet = np.min([(d - (u * np.cos(t) + v * np.sin(t))) * 2.1 for t, d in zip(theta, reach)], 0)
            flat = np.minimum(np.clip(facet, 0, 1.5), .82 + tilt[0] * u + tilt[1] * v)
            shape = dome * (1 - angular) + np.maximum(flat, 0) * angular
            shape = np.where(shape > .02, shape, 0)
            patch = np.ix_(iy, ix)
            z = ink[int(cy), int(cx)] + radius / tile.px * lift * (tall * (shape + tilt[0] * u * .4) - sink)
            win = (shape > .06) & (z > height[patch])
            height[patch] = np.where(win, z, height[patch])
            ident[patch] = np.where(win, first + made, ident[patch])
            taken[patch] |= shape > .3
            made += 1
    return first, made


def stone_colour(tile, tag, ident, first, count, spread=1.0, bias=None):
    """Per-stone colour from the shared palette, with a soft mottled grain on top."""
    rng = tile.rng(tag)
    palette = linear(STONES)
    pick = palette[rng.choice(len(palette), count, p=bias)]
    pick = mix(palette.mean(0), pick, np.full(count, spread, np.float32))
    pick = pick * rng.uniform(.8, 1.22, (count, 1)).astype(np.float32)
    colour = pick[np.clip(ident - first, 0, count - 1)]
    mottled = tile.noise(tag + "/mottle", 24, 260, .7)
    return colour * (1 + .09 * mottled[..., None])


class Strokes:
    """Curved tapered blades, straws and roots, drawn as depth-sorted points."""

    def __init__(self, tile, height, albedo, roughness):
        self.tile, self.h, self.a, self.r = tile, height.ravel(), albedo.reshape(-1, 3), roughness.ravel()

    def draw(self, x, y, angle, bend, length, width, base_z, rise, colours, tips,
             rough=.8, droop=.6, crease=.35, taper=.8):
        """All positional arguments are arrays with one entry per stroke, in metres."""
        px, n = self.tile.px, self.tile.size
        along = max(8, int(np.max(length) * px * 1.25))
        across = max(3, int(np.max(width) * px * 1.6) | 1)
        t = np.linspace(0, 1, along, dtype=np.float32)
        s = np.linspace(-1, 1, across, dtype=np.float32)
        for lo in range(0, len(x), 1500):
            q = slice(lo, lo + 1500)
            a = angle[q, None] + bend[q, None] * t
            step = length[q, None] / along
            cx = x[q, None] + np.cumsum(np.cos(a) * step, 1)
            cy = y[q, None] + np.cumsum(np.sin(a) * step, 1)
            half = width[q, None] / 2 * np.minimum(1, 6 * t + .45) * (1 - t ** 2.2 * taper)
            wx = cx[..., None] - np.sin(a)[..., None] * half[..., None] * s
            wy = cy[..., None] + np.cos(a)[..., None] * half[..., None] * s
            arc = rise[q, None] * (np.sin(np.pi * np.minimum(t * .78, 1)) * droop + t * (1 - droop))
            z = (base_z[q, None] + arc)[..., None] + np.abs(s) * half[..., None] * crease
            shade = (.72 + .34 * t)[None, :, None] * (1 - .16 * (s > 0))
            colour = mix(colours[q, None], tips[q, None], np.broadcast_to(t ** 1.5, a.shape))
            # floor, not truncation: truncating draws row and column 0 twice
            idx = (np.floor(wy * px).astype(np.int64) % n * n + np.floor(wx * px).astype(np.int64) % n).ravel()
            z = z.ravel()
            seen = np.flatnonzero(z > self.h[idx])
            order = seen[np.argsort(z[seen], kind="stable")]
            who = np.unravel_index(order, wx.shape)
            at = idx[order]
            self.h[at] = z[order]
            self.a[at] = colour[who[0], who[1]] * shade[0, who[1], who[2]][:, None]
            self.r[at] = rough


def earth(tile, tag, dark=.45):
    """The shared soil base used under grass and gravel, and by the soil looks."""
    broad = tile.noise(tag + "/broad", 6, 60, .5)
    fine = tile.noise(tag + "/fine", 40, 420, .45)
    tone = smoothstep(-2.2, 2.2, broad * .4 + fine * .8) - dark + .45
    colour = mix(linear(EARTH_DARK), linear(EARTH), np.clip(tone * 1.5, 0, 1))
    return mix(colour, linear(EARTH_PALE), np.clip(tone * 1.5 - .95, 0, .7)), broad, fine


# --- looks -------------------------------------------------------------------------------

def gravel(tile, *, sizes, angular, coverage, spread, fines, tall=.8):
    colour, broad, fine = earth(tile, "bed")
    height = .004 * broad + .0016 * fine
    ident = np.zeros((tile.size,) * 2, np.int32)
    bed = .004 * tile.noise("bed/roll", 3, 12, .6)
    height += bed
    grit = tile.noise("grit", 90, 500, .2)
    grey = linear((104, 101, 92)) * (1 + .22 * grit[..., None])
    colour = mix(colour, grey, np.full(height.shape, fines, np.float32))
    first, made = stones(tile, "stones", sizes, height, ident, bed, angular=angular, coverage=coverage,
                         tall=tall, crowd=.45)
    on = ident > 0
    pebble = stone_colour(tile, "stone-colour", ident, first, made, spread)
    pebble *= (1 + .10 * tile.noise("dust", 5, 60, .8))[..., None]
    height += on * .0007 * tile.noise("pits", 60, 500, .5)
    albedo = np.where(on[..., None], pebble, colour * .6)
    rough = np.where(on, .74 + .05 * tile.noise("wear", 12, 200, .6), .92)
    return Surface(height, albedo, rough)


def gravel_a(t):
    return gravel(t, angular=.25, coverage=.86, spread=.75, fines=.75, sizes=[
        (.07, 45), (.05, 420), (.034, 2600), (.022, 9000), (.014, 22000), (.009, 26000)])


def gravel_b(t):
    return gravel(t, angular=1., coverage=.88, spread=.55, fines=.8, tall=.8, sizes=[
        (.066, 260), (.046, 2200), (.032, 6500), (.02, 10000), (.013, 22000), (.008, 22000)])


def gravel_c(t):
    return gravel(t, angular=.5, coverage=.44, spread=.8, fines=.4, sizes=[
        (.07, 45), (.045, 200), (.028, 900), (.016, 5000), (.01, 14000)])


def grass(tile, *, tufts, blades, length, width, hues, straw, upright, clover=0):
    colour, broad, fine = earth(tile, "bed", dark=.75)
    height = .006 * broad + .002 * fine
    rough = np.full(height.shape, .93, np.float32)
    albedo = colour * .7
    rng, m = tile.rng("blades"), tile.metres
    pen = Strokes(tile, height, albedo, rough)
    lush = tile.noise("lush", 4, 14, .4)
    warm = tile.noise("warm", 4, 14, .4)

    def at(field, x, y):
        return field[(y * tile.px).astype(int) % tile.size, (x * tile.px).astype(int) % tile.size]

    side = round(tufts ** .5)      # one tuft per jittered grid cell, so no bald gaps
    tufts = side * side
    grid = np.stack(np.meshgrid(np.arange(side), np.arange(side)), -1).reshape(-1, 2)
    centre = (grid + rng.uniform(0, 1, (tufts, 2))) * m / side
    heading = rng.uniform(0, 2 * np.pi, tufts)
    tone = rng.normal(0, 1, tufts)
    low, mid, high = (linear(c) for c in hues)
    for layer, share in ((0, .3), (1, .4), (2, .3)):   # dark undergrowth first, lit tips last
        count = int(blades * share)
        own = rng.integers(0, tufts, count)
        spread = rng.normal(0, .045 + .02 * (2 - layer), (count, 2))
        x, y = (centre[own] + spread).T
        lean = np.arctan2(spread[:, 1], spread[:, 0])
        angle = lean + rng.normal(0, .75, count) + .25 * np.sin(heading[own])
        size = length * rng.uniform(.55, 1.2, count) * (1 + .1 * at(lush, x, y)).clip(.7, 1.3)
        mixv = np.clip(.5 + .16 * at(warm, x, y) + .16 * tone[own] + rng.normal(0, .2, count), 0, 1)
        root = mix(low, mid, mixv.astype(np.float32) * .7)
        tip = mix(mid, high, mixv.astype(np.float32))
        lit = np.float32((.55, .82, 1.08)[layer])
        pen.draw(x, y, angle, rng.normal(0, .45, count), size, width * rng.uniform(.7, 1.25, count),
                 np.full(count, .012 * layer) + rng.uniform(0, .012, count),
                 upright * size * rng.uniform(.5, 1.1, count), root * lit, tip * lit, rough=.84 + .03 * layer, taper=.95)
        if layer == 1 and straw:
            k = straw
            x, y = rng.uniform(0, m, (2, k))
            dry = linear(STRAW) * rng.uniform(.55, 1., (k, 1)).astype(np.float32)
            pen.draw(x, y, rng.uniform(0, 6.28, k), rng.normal(0, .5, k), length * rng.uniform(.5, 1.1, k),
                     np.full(k, width * .7), np.full(k, .02), rng.uniform(.004, .02, k), dry * .8, dry, rough=.9)
    if clover:
        patch = centre[rng.permutation(tufts)[:max(1, clover // 8)]]      # many small sprigs, no large patches
        pos = patch[rng.integers(0, len(patch), clover)] + rng.normal(0, .05, (clover, 2))
        turn, size = rng.uniform(0, 6.28, clover), rng.uniform(.011, .019, clover)
        z = .034 + rng.uniform(0, .018, clover)
        leaf = mix(mid, high, rng.uniform(.15, .75, clover).astype(np.float32)) * np.float32((.82, 1.02, 1.05))
        for k in range(3):
            a = turn + k * 2 * np.pi / 3
            pen.draw(pos[:, 0], pos[:, 1], a, np.zeros(clover), size * 1.5, size * 1.35, z,
                     np.full(clover, .003), leaf * .85, leaf * 1.12, rough=.82, crease=.25, taper=.45)
    return Surface(pen.h.reshape(height.shape), pen.a.reshape(albedo.shape), pen.r.reshape(height.shape))


MEADOW = ((58, 68, 30), (92, 104, 44), (136, 140, 66))


def grass_a(t):
    return grass(t, tufts=1500, blades=48000, length=.085, width=.0085, hues=MEADOW, straw=900, upright=.4)


def grass_b(t):
    return grass(t, tufts=800, blades=26000, length=.13, width=.0125, upright=.42, straw=250,
                 hues=((52, 70, 34), (86, 108, 48), (134, 150, 74)))


def grass_c(t):
    return grass(t, tufts=1300, blades=40000, length=.08, width=.0085, hues=MEADOW, straw=2200, upright=.35, clover=1500)


def soil(tile, *, crumbs, coverage, pebbles, roots, relief, cracks=0):
    colour, broad, fine = earth(tile, "bed")
    height = relief * tile.noise("roll", 3, 14, .8) + .004 * broad + .0022 * fine
    ident = np.zeros(height.shape, np.int32)
    ink = height.copy()
    first, made = stones(tile, "crumbs", crumbs, height, ident, ink, angular=.45, coverage=coverage, sink=.2, tall=.85, crowd=.4)
    on = ident > 0
    rng = tile.rng("crumb-tone")
    tone = rng.uniform(.72, 1.3, max(1, made)).astype(np.float32)[np.clip(ident - first, 0, max(0, made - 1))]
    albedo = mix(colour, colour.mean((0, 1)), .45 * on) * np.where(on, tone, .5)[..., None]
    height += on * .0012 * fine
    rough = np.full(height.shape, .92, np.float32) - .02 * on
    if cracks:
        warp = [tile.noise(f"crack{i}", 3, 30, 1.4) for i in range(2)]
        _, edge, _, _ = tile.cells("plates", cracks, .1, warp)
        gate = smoothstep(-.4, .9, tile.noise("crack-gate", 2, 7, .8))
        cut = (1 - smoothstep(.001, .009, edge)) * gate
        height -= .016 * cut
        albedo *= (1 - .5 * cut)[..., None]
    if pebbles:
        before = ident.copy()
        a, n = stones(tile, "pebbles", pebbles, height, ident, ink, angular=.4, coverage=.2)
        new = ident != before
        dusted = mix(stone_colour(tile, "pebble-colour", ident, a, n, .6), colour, np.full(height.shape, .35, np.float32))
        albedo = np.where(new[..., None], dusted, albedo)
        rough = np.where(new, .8, rough)
    pen = Strokes(tile, height, albedo, rough)
    if roots:
        x, y = rng.uniform(0, tile.metres, (2, roots))
        ground = pen.h[((y * tile.px).astype(int) % tile.size) * tile.size + (x * tile.px).astype(int) % tile.size]
        tint = mix(linear(EARTH_PALE), linear(STRAW), rng.uniform(0, .7, roots).astype(np.float32))
        tint = tint * rng.uniform(.45, .95, (roots, 1)).astype(np.float32)
        pen.draw(x, y, rng.uniform(0, 6.28, roots), rng.normal(0, .9, roots), rng.uniform(.015, .07, roots),
                 rng.uniform(.0035, .008, roots), ground + .003, rng.uniform(.002, .008, roots), tint, tint, rough=.88)
    return Surface(pen.h.reshape(height.shape), pen.a.reshape(albedo.shape), pen.r.reshape(height.shape))


def soil_a(t):
    return soil(t, coverage=.85, relief=.007, roots=420, pebbles=[(.02, 60), (.012, 260)], crumbs=[
        (.036, 60), (.026, 700), (.018, 4000), (.012, 14000), (.008, 24000)])


def soil_b(t):
    return soil(t, coverage=.24, relief=.007, roots=260, cracks=9, pebbles=[(.026, 50), (.015, 260)], crumbs=[
        (.02, 500), (.012, 3500), (.007, 12000)])


def rock(tile, *, scales, bedding, lean, joints, lichen, weather=.5):
    """Broken rock: chiselled plates at several sizes, a few joints, then weathering.

    scales: (plates per tile, relief in cell widths), largest first.
    """
    height, tone, crease = 0, 0, 0
    for level, (count, relief) in enumerate(scales):
        warp = [.10 * tile.noise(f"warp{level}{i}", 2, count * 1.5, 1.2)
                + .022 * tile.noise(f"fray{level}{i}", count * 2, 300, 1.0) for i in range(2)]
        plate, ident, clear = tile.facets(f"plates{level}", count, tilt=.42, lift=.32, curve=.55, warp=warp,
                                          stretch=bedding, lean=lean)
        height = height + plate * relief * tile.metres / count
        shade = tile.rng(f"tone{level}").normal(0, 1, ident.max() + 1).astype(np.float32)[ident]
        tone = tone + shade * (.9, .8, .6)[level]
        crease = np.maximum(crease, (1 - smoothstep(0, .07, clear)) * (.55, .38, .22)[level])
    height = weather * tile.blur(height, .007) + (1 - weather) * height
    grain, pits = tile.noise("grain", 90, 500, .3), tile.noise("pits", 14, 200, .9)
    height += .0007 * grain + .0016 * pits
    if joints:
        warp = [.035 * tile.noise(f"jw{i}", 2, 60, 1.3) for i in range(2)]
        _, edge, _, _ = tile.cells("joints", joints, 1., warp, stretch=1 / bedding)
        gate = smoothstep(-.3, .8, tile.noise("joint-gate", 1, 6, .6))
        cut = (1 - smoothstep(.001, .009, edge)) * gate
        height -= .03 * cut
        crease = np.maximum(crease, cut)
    worn = height - tile.blur(height, .02)
    worn = np.clip(worn / worn.std(), -2, 2)
    wash = tile.noise("wash", 4, 60, .7)
    cool, base, warm = linear((90, 94, 94)), linear((113, 111, 103)), linear((128, 117, 98))
    albedo = mix(cool, base, smoothstep(-2.2, 1.6, wash * .6 + tone * .6))
    albedo = mix(albedo, warm, .4 * smoothstep(0, 2.4, tile.noise("iron", 5, 60, .7)))
    albedo = albedo * (1 + .075 * tone + .05 * pits + .07 * grain + .085 * worn)[..., None]
    albedo = albedo * (1 - .55 * crease)[..., None]
    growth = smoothstep(.9, 1.9, tile.noise("lichen", 7, 260, .6) + .25 * worn) * lichen
    albedo = mix(albedo, linear(LICHEN), growth * .7)
    return Surface(height, albedo, .8 + .03 * pits + .06 * growth + .05 * crease)


def rock_a(t):
    return rock(t, scales=[(5, .34), (15, .30), (46, .24)], bedding=1, lean=0, joints=4, lichen=.5)


def rock_b(t):
    return rock(t, scales=[(4, .20), (10, .18), (34, .16)], bedding=3, lean=.38, joints=3, lichen=.45)


def rock_c(t):
    return rock(t, scales=[(3, .20), (24, .26), (70, .28)], bedding=1.6, lean=.1, joints=0, lichen=.85, weather=.65)


def sand(tile, *, ripples, depth, wander, bits, dimple):
    broad, grain = tile.noise("broad", 2, 14, 1.0), tile.noise("grain", 150, 512, .1)
    mid = tile.noise("mid", 14, 120, .9)
    height = .006 * broad + dimple * mid
    crest = 0
    if ripples:
        # Whole ripples per tile keep the wrap exact; low noise bends and forks them.
        bend = tile.noise("bend", 1, 4, .8) * wander + tile.noise("bend/fine", 5, 16, .8) * wander * .16
        turns = tile.y / tile.size * ripples + tile.x / tile.size + bend
        phase = turns - np.floor(turns)
        crest = np.where(phase < .64, smoothstep(0, .64, phase), 1 - smoothstep(.64, 1., phase))
        fade = .45 + .55 * smoothstep(-1.3, .6, tile.noise("fade", 2, 7, .8))
        height += depth * crest * fade
        crest = (crest - .5) * fade
    tint = mix(linear((186, 150, 98)), linear((214, 182, 128)), smoothstep(-3, 3, mid * .4 + broad * .3 + crest * 1.8))
    albedo = tint * (1 + .07 * grain + .10 * crest)[..., None]
    height += .00035 * grain
    rough = .86 + .03 * mid
    ident = np.zeros(height.shape, np.int32)
    first, made = stones(tile, "bits", bits, height, ident, height.copy(), angular=.35, coverage=.1, sink=.3, tall=.6)
    on = ident > 0
    chips = mix(stone_colour(tile, "bit-colour", ident, first, made, .7) * 1.7, tint, np.full(on.shape, .45, np.float32))
    return Surface(height, np.where(on[..., None], chips, albedo), np.where(on, .78, rough))


def sand_a(t):
    return sand(t, ripples=20, depth=.011, wander=.5, dimple=.0012, bits=[(.012, 14), (.007, 90)])


def sand_b(t):
    return sand(t, ripples=0, depth=0, wander=0, dimple=.0022, bits=[(.016, 18), (.009, 120), (.005, 500)])


def sand_c(t):
    return sand(t, ripples=11, depth=.013, wander=0.24, dimple=.0025, bits=[(.012, 30), (.006, 260)])


@dataclass
class Look:
    build: object
    layer: str          # directory under data/textures/ground
    metres: float       # world repeat, as in data/common/materials.json
    mean: tuple         # target mean linear albedo
    cavity: float       # how much occlusion is painted into albedo (terrain has no AO map)
    note: str
    soften: float = 0   # metres of blur mixed into the normal's height, for blades


ROCK, SOIL, GRASS = (.087, .083, .065), (.110, .063, .039), (.056, .071, .014)
SAND, GRAVEL = (.517, .323, .106), (.135, .134, .113)
LOOKS = {
    "gravel_a": Look(gravel_a, "deepslate", 4.0, GRAVEL, .7, "river-worn pebbles, mixed sizes"),
    "gravel_b": Look(gravel_b, "deepslate", 4.0, GRAVEL, .7, "broken angular stone, tightly packed"),
    "gravel_c": Look(gravel_c, "deepslate", 4.0, GRAVEL, .7, "scattered stones pressed into fine earth"),
    "grass_a": Look(grass_a, "grass", 3.0, GRASS, .75, "short, fine meadow turf", .009),
    "grass_b": Look(grass_b, "grass", 3.0, (.062, .086, .024), .75, "broad painterly tufts, fresher green", .009),
    "grass_c": Look(grass_c, "grass", 3.0, GRASS, .75, "short turf with clover and dry straw", .009),
    "soil_a": Look(soil_a, "soil", 3.0, SOIL, .7, "loose crumbly loam"),
    "soil_b": Look(soil_b, "soil", 3.0, (.106, .065, .041), .7, "packed earth with fine cracks and pebbles"),
    "rock_a": Look(rock_a, "rock", 4.0, ROCK, .6, "jointed blocks with weathered facets"),
    "rock_b": Look(rock_b, "rock", 4.0, ROCK, .6, "level bedded ledges"),
    "rock_c": Look(rock_c, "rock", 4.0, ROCK, .6, "massive rock, finely chipped, more lichen"),
    "sand_a": Look(sand_a, "sand", 2.5, SAND, .5, "soft close wind ripples"),
    "sand_b": Look(sand_b, "sand", 2.5, SAND, .5, "calm beach sand with small shell and stone bits"),
    "sand_c": Look(sand_c, "sand", 2.5, SAND, .5, "wide, broken ripples"),
}

# The looks the game loads, one per terrain layer. src/luminumbra_client/rendering/TerrainLayers.h
# names the packed files; data/common/materials.json carries their measured mean albedo.
SHIPPED = ("rock_a", "soil_a", "grass_b", "sand_a", "gravel_a")
PACKED = {"albedo": "--srgb", "normal": "--normal-map", "roughness": "--linear"}
GROUND = Path(__file__).resolve().parents[2] / "data/textures/ground"


def occlusion(tile, height):
    """Openness from eight horizon directions, stepping outwards on the torus."""
    total = np.zeros_like(height)
    for dy, dx in ((0, 1), (1, 1), (1, 0), (1, -1), (0, -1), (-1, -1), (-1, 0), (-1, 1)):
        rise = np.zeros_like(height)
        for metres in (.006, .012, .024, .048, .096):
            step = max(1, round(metres * tile.px / np.hypot(dx, dy)))
            run = step * np.hypot(dx, dy) / tile.px
            rise = np.maximum(rise, (np.roll(height, (-dy * step, -dx * step), (0, 1)) - height) / run)
        total += rise / np.sqrt(1 + rise * rise)
    return 1 - total / 8


def shrink(field):
    n = field.shape[0] // OVERSAMPLE
    return field.reshape(n, OVERSAMPLE, n, OVERSAMPLE, -1).mean((1, 3)).squeeze()


def generate(name, edge=1024):
    """Return {role: uint8 array} for one look."""
    look = LOOKS[name]
    tile = Tile(name, edge, look.metres)
    surface = look.build(tile)
    height = surface.height.astype(np.float32)
    open_sky = occlusion(tile, height).astype(np.float32)
    albedo = surface.albedo * (1 - look.cavity * (1 - open_sky))[..., None]
    # Painted light: hollows lean cool, raised parts lean warm. The mean is restored below.
    lean = np.clip((open_sky - open_sky.mean()) / (open_sky.std() + 1e-6), -2, 2)[..., None]
    albedo = shrink(albedo * (1 + lean * np.float32((.022, .004, -.028))))
    # The noon calibration depends on the mean, so match it exactly per channel.
    target = np.float32(look.mean)
    for _ in range(6):
        albedo = np.clip(albedo * (target / albedo.mean((0, 1))), 0, .92)
    small, px = shrink(height), edge / look.metres
    relief = shrink(.3 * height + .7 * tile.blur(height, look.soften)) if look.soften else small
    gx = (np.roll(relief, -1, 1) - np.roll(relief, 1, 1)) * px / 2
    gy = (np.roll(relief, -1, 0) - np.roll(relief, 1, 0)) * px / 2
    normal = np.stack([-gx, -gy, np.ones_like(gx)], -1)
    normal /= np.linalg.norm(normal, axis=-1, keepdims=True)
    low, high = np.percentile(small, (.1, 99.9))
    unit = {"albedo": encoded(albedo), "normal": normal * .5 + .5,
            "roughness": np.clip(shrink(surface.roughness), .4, 1),
            "height": np.clip((small - low) / (high - low), 0, 1), "occlusion": shrink(open_sky)}
    return {role: np.rint(np.clip(unit[role], 0, 1) * 255).astype(np.uint8) for role in ROLES}


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--look", action="append", choices=sorted(LOOKS))
    parser.add_argument("--edge", type=int, default=1024)
    parser.add_argument("--pack", type=Path, metavar="ASSET_PROCESSOR",
                        help="generate the shipped looks at 1024 and pack them for the game")
    args = parser.parse_args()
    if args.pack:
        if args.look or args.edge != 1024:
            parser.error("--pack always writes the shipped looks at 1024")
        args.look = SHIPPED
    args.directory.mkdir(parents=True, exist_ok=True)
    for name in args.look or LOOKS:
        digests = {}
        for role, pixels in generate(name, args.edge).items():
            Image.fromarray(pixels).save(args.directory / f"{name}_{role}.png")
            digests[role] = hashlib.sha256(pixels.tobytes()).hexdigest()[:16]
        print(json.dumps({"look": name, "edge": args.edge, "sha256_16": digests}), flush=True)
        if args.pack:
            layer = LOOKS[name].layer
            (GROUND / layer).mkdir(parents=True, exist_ok=True)
            for role, kind in PACKED.items():
                subprocess.run([args.pack, args.directory / f"{name}_{role}.png",
                                GROUND / layer / f"{layer}_{role}_1024.ltex", kind], check=True)


if __name__ == "__main__":
    main()
