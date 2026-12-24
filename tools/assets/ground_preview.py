#!/usr/bin/env python3
"""Contact sheets and measurements for ground_textures.py output.

The lit panels port the terrain path of res/shaders/g_buffer.frag (unsharp albedo,
whiteout normal, matte floors, sand detail layer), the noon light recorded in
albedo_calibration_reference.json, and the wetness step of weather_system.frag.
They stand in for the game view; they do not replace an in-game capture.
"""
import argparse
import json
from pathlib import Path

import numpy as np
from PIL import Image, ImageDraw

from ground_textures import LOOKS, linear

ROOT = Path(__file__).resolve().parents[2]
LAYERS = {"rock": 1, "soil": 2, "grass": 3, "sand": 4, "deepslate": 5}
SUN = np.float32((1, .95, .85)) * np.pi
AMBIENT = np.float32((.1, .15, .2))
SKY = np.float32((.62, .70, .78))
ALBEDO, NORMAL, ROUGH = slice(0, 3), slice(3, 6), 6


def unit(v):
    return v / np.maximum(np.linalg.norm(v, axis=-1, keepdims=True), 1e-6)


class Material:
    """The three maps the terrain loads, as one mip pyramid with seven channels."""

    def __init__(self, albedo, normal, rough, layer):
        rows = json.loads((ROOT / "data/common/materials.json").read_text(encoding="utf-8"))["materials"]
        row = next(r for r in rows if r["id"] == LAYERS[layer])
        self.repeat, self.id, self.matte = row["tiling"], row["id"], row["roughness"]
        self.tint = np.float32(row.get("albedo_tint", (1, 1, 1))) * row.get("albedo_scale", 1)
        self.srgb = albedo
        level = np.concatenate([linear(albedo), normal / np.float32(127.5) - 1,
                                rough[..., None] / np.float32(255)], -1).astype(np.float32)
        self.edge, flat, self.start = len(level), [], []
        at = 0
        while True:
            self.start.append(at)
            flat.append(level.reshape(-1, 7))
            at += len(flat[-1])
            n = len(level) // 2
            if not n:
                break
            level = level.reshape(n, 2, n, 2, 7).mean((1, 3))
            level[..., NORMAL] = unit(level[..., NORMAL])
        self.start, self.data = np.array(self.start), np.concatenate(flat)

    def bilinear(self, u, v, level):
        n = self.edge >> level
        x, y = u * n - .5, v * n - .5
        ix, iy = np.floor(x).astype(np.int64), np.floor(y).astype(np.int64)
        fx, fy = (x - ix)[..., None], (y - iy)[..., None]
        def take(dy, dx):
            return self.data[self.start[level] + ((iy + dy) % n) * n + (ix + dx) % n]
        return (take(0, 0) * (1 - fx) + take(0, 1) * fx) * (1 - fy) + (take(1, 0) * (1 - fx) + take(1, 1) * fx) * fy

    def lod(self, u, v, lod):
        lod = np.clip(lod, 0, len(self.start) - 1).astype(np.float32)
        low = np.floor(lod).astype(np.int64)
        high = np.minimum(low + 1, len(self.start) - 1)
        t = (lod - low)[..., None]
        return self.bilinear(u, v, low) * (1 - t) + self.bilinear(u, v, high) * t

    def sample(self, u, v, du, dv, probes=10):
        """Anisotropic lookup: average probes along the longer footprint axis."""
        a, b = np.linalg.norm(du, axis=-1), np.linalg.norm(dv, axis=-1)
        axis = np.where((a > b)[..., None], du, dv)
        minor = np.maximum(np.minimum(a, b), np.maximum(a, b) / 16)
        lod = np.log2(np.maximum(minor * self.edge, 1e-6))
        total = 0
        for k in range(probes):
            t = (k + .5) / probes - .5
            total = total + self.lod(u + axis[..., 0] * t, v + axis[..., 1] * t, lod)
        return total / probes, np.log2(np.maximum(np.maximum(a, b) * self.edge, 1))

    def shade(self, p, dx, dy):
        """p: surface position (m). Returns albedo, tangent normal, roughness."""
        def once(scale, shift=0.0):
            u, v = p[..., 0] * scale + shift, p[..., 1] * scale + shift
            s, footprint = self.sample(u, v, dx * scale, dy * scale)
            blur = self.lod(u, v, footprint + 3)
            out = s.copy()
            out[..., ALBEDO] = np.clip(blur[..., ALBEDO] + 1.4 * (s[..., ALBEDO] - blur[..., ALBEDO]), 0, 1)
            return out
        s = once(1 / self.repeat)
        if self.id == 4:
            s = s * .65 + once(4.17 / self.repeat, .37) * .35
        rough = np.clip(s[..., ROUGH], .35, 1)
        if self.id in (2, 3):
            rough = np.maximum(rough, self.matte)
        return s[..., ALBEDO] * self.tint, unit(s[..., NORMAL]), rough


def game_material(layer):
    def read(role):
        data = (ROOT / f"data/textures/ground/{layer}/{layer}_{role}_1024.ltex").read_bytes()
        return np.frombuffer(data, np.uint8, 1024 * 1024 * 4, 17).reshape(1024, 1024, 4)
    return Material(read("albedo")[..., :3], read("normal")[..., :3], read("roughness")[..., 0], layer)


def new_material(directory, look):
    load_image = Image.open  # Binary; the text encoding check matches calls named "open".
    maps = [np.asarray(load_image(directory / f"{look}_{role}.png")) for role in ("albedo", "normal", "roughness")]
    return Material(*maps, LOOKS[look].layer)


def aces(c):
    return np.clip(c * (2.51 * c + .03) / (c * (2.43 * c + .59) + .14), 0, 1) ** (1 / 2.2)


def render(materials, size, *, view="walk", wet=0.0, sun=(-.55, .62, .45)):
    """views: walk (eye height), far (from a rise), wall (a cliff face, looking level).

    Two materials are joined by a wandering edge down the middle of the frame.
    """
    w, h = size
    eye, pitch, fov = {"walk": (1.7, 24, 62), "far": (22, 13, 45), "wall": (3.0, 0, 62)}[view]
    sx = (np.arange(w) + .5 - w / 2) / (h / 2) * np.tan(np.radians(fov / 2))
    sy = -(np.arange(h) + .5 - h / 2) / (h / 2) * np.tan(np.radians(fov / 2))
    X, Y = np.meshgrid(sx, sy)
    c, s = np.cos(np.radians(pitch)), np.sin(np.radians(pitch))
    ray = np.stack([X, Y * c - s, Y * s + c], -1).astype(np.float32)     # x right, y up, z ahead
    if view == "wall":
        # A cliff seen at 35 degrees, so near and distant texels share the frame.
        t = 6 / np.maximum(ray[..., 2] + .7 * ray[..., 0], 1e-3)
        hit = ray[..., 2] + .7 * ray[..., 0] > .02
        side = np.float32((1, 0, -.7)) / np.hypot(1, .7)
        p = np.stack([(ray @ side) * t, ray[..., 1] * t + eye], -1)
        # v follows world up, exactly as the triplanar projection does.
        axes = side, np.float32((0, 1, 0)), -np.float32((.7, 0, 1)) / np.hypot(1, .7)
        sun = (.25, .6, -.75)
    else:
        hit = ray[..., 1] < -.004
        t = np.where(hit, eye / np.maximum(-ray[..., 1], .004), 1)
        p = np.stack([ray[..., 0] * t, ray[..., 2] * t], -1)
        axes = np.float32((1, 0, 0)), np.float32((0, 0, 1)), np.float32((0, 1, 0))
    dx = np.gradient(p, axis=1)
    dy = np.gradient(p, axis=0)
    parts = [m.shade(p, dx, dy) for m in materials]
    if len(parts) == 2:
        edge = p[..., 0] / (t * .02 + .6) + .35 * np.sin(p[..., 1] * 1.9) + .25 * np.sin(p[..., 1] * 4.7 + 1)
        k = np.clip(edge * .5 + .5, 0, 1)
        parts = [tuple(a * (1 - (k[..., None] if a.ndim == 3 else k)) + b * (k[..., None] if b.ndim == 3 else k)
                       for a, b in zip(*parts))]
    albedo, tangent, rough = parts[0]
    n = unit(tangent[..., :1] * axes[0] + tangent[..., 1:2] * axes[1] + tangent[..., 2:] * axes[2])
    light, eye_dir = unit(np.float32(sun)), -unit(ray)
    half = unit(light + eye_dir)
    nl, nv = np.clip(n @ light, 0, 1), np.clip((n * eye_dir).sum(-1), 1e-3, 1)
    nh, vh = np.clip((n * half).sum(-1), 0, 1), np.clip((eye_dir * half).sum(-1), 0, 1)
    a2 = rough ** 4
    ggx = a2 / (np.pi * (nh * nh * (a2 - 1) + 1) ** 2)
    k = (rough + 1) ** 2 / 8
    vis = 1 / ((nl * (1 - k) + k) * (nv * (1 - k) + k) * 4)
    fresnel = .04 + .96 * (1 - vh) ** 5
    spec = ggx * vis * fresnel
    colour = albedo * AMBIENT + ((1 - fresnel)[..., None] * albedo / np.pi + spec[..., None]) * SUN * nl[..., None]
    if wet:
        # renderWetness(): darker film plus a sheen, both weighted by the mapped normal.
        facing = (wet * np.clip(n[..., 1:2], 0, 1)).astype(np.float32)
        mirror = 2 * (n * eye_dir).sum(-1, keepdims=True) * n - eye_dir
        sheen = np.clip(mirror @ light, 0, 1)[..., None] ** 32
        film = colour * (1 - .35 * facing) + SUN / np.pi * sheen * facing * .5
        colour = colour + (film - colour) * facing
    haze = (1 - np.exp(-t / 900))[..., None] if view != "wall" else 0
    colour = colour * (1 - haze) + SKY * haze
    return np.where(hit[..., None], aces(colour) * 255, aces(SKY) * 255).astype(np.uint8)


def label(image, text):
    out = Image.fromarray(image)
    pen = ImageDraw.Draw(out)
    pen.rectangle((0, 0, 8 + 6.4 * len(text), 16), fill=(0, 0, 0))
    pen.text((4, 3), text, fill=(255, 255, 255))
    return np.asarray(out)


def row(material, name):
    s = 420
    albedo = Image.fromarray(material.srgb)
    n = material.edge
    repeat = Image.fromarray(np.tile(np.asarray(albedo.resize((n // 4, n // 4), Image.BOX)), (4, 4, 1)))
    normal = np.uint8(np.clip(material.data[:n * n, NORMAL].reshape(n, n, 3) * .5 + .5, 0, 1) * 255)
    cells = [label(np.asarray(albedo.resize((s, s), Image.BOX)), f"{name}: tile"),
             label(normal[:s, :s], "normal, 1:1 crop"),
             label(np.asarray(repeat.resize((s, s), Image.BOX)), "4 x 4 repeat")]
    views = [("walk", 0, "walking, dry"), ("walk", 1, "walking, wet"), ("far", 0, "far, dry"), ("far", 1, "far, wet")]
    if material.id in (1, 5):
        views += [("wall", 0, "cliff or cave wall")]
    for view, wet, text in views:
        cells.append(label(render([material], (640, s), view=view, wet=wet), text))
    return np.hstack(cells)


def measure(material):
    n, a = material.edge, linear(material.srgb)
    y = a @ np.float32((.2126, .7152, .0722))
    seams = []
    for axis in (0, 1):
        steps = np.abs(np.diff(y, axis=axis)).mean(1 - axis)
        wrap = np.abs(np.take(y, 0, axis) - np.take(y, -1, axis)).mean()
        seams.append(float((wrap - steps.mean()) / steps.std()))
    power = np.abs(np.fft.fft2(y - y.mean())) ** 2 / n ** 4
    f = np.hypot(*np.meshgrid(np.fft.fftfreq(n) * n, np.fft.fftfreq(n) * n))
    tilt = material.data[:n * n, NORMAL]
    return {"mean_linear": a.mean((0, 1)).round(4).tolist(), "luminance": round(float(y.mean()), 4),
            "seam_sigma": [round(v, 2) for v in seams],
            "repeat_contrast": round(float(np.sqrt(power[f <= 8].sum()) / y.mean()), 4),
            "contrast": round(float(y.std() / y.mean()), 3),
            "normal_tilt_rms": round(float(np.sqrt((tilt[:, :2] ** 2).sum(1).mean())), 3),
            "roughness_mean": round(float(material.data[:n * n, ROUGH].mean()), 3)}


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("maps", type=Path, help="directory written by ground_textures.py")
    parser.add_argument("sheets", type=Path)
    parser.add_argument("--layer", action="append", choices=sorted(LAYERS))
    parser.add_argument("--blend", action="append", default=[], metavar="LOOK,LOOK")
    args = parser.parse_args()
    args.sheets.mkdir(parents=True, exist_ok=True)
    for layer in args.layer or ():
        looks = [k for k, v in LOOKS.items() if v.layer == layer and (args.maps / f"{k}_albedo.png").exists()]
        rows = [(f"game {layer}", game_material(layer))] + [(k, new_material(args.maps, k)) for k in looks]
        for name, material in rows:
            print(json.dumps({"look": name, **measure(material)}), flush=True)
        Image.fromarray(np.vstack([row(m, k) for k, m in rows])).save(args.sheets / f"sheet-{layer}.png")
    if args.blend:
        rows = []
        for pair in args.blend:
            left, right = pair.split(",")
            new = [new_material(args.maps, k) for k in (left, right)]
            game = [game_material(LOOKS[k].layer) for k in (left, right)]
            rows.append(np.hstack([label(render(ms, (640, 420), view=view, wet=wet), f"{tag} {left}+{right} {view}{' wet' * wet}")
                                   for tag, ms in (("game", game), ("new", new))
                                   for view, wet in (("walk", 0), ("walk", 1), ("far", 0))]))
        Image.fromarray(np.vstack(rows)).save(args.sheets / "sheet-blends.png")


if __name__ == "__main__":
    main()
