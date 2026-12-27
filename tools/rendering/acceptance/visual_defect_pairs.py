#!/usr/bin/env python3
"""Check paired native visual captures and measure the high-view soil lift."""

import argparse
import contextlib
import json
import math
import os
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "perf"))
from fixture_paths import open_regular, read_text  # noqa: E402


def _manifest(root, aerial, scale_divisor=1):
    m = json.loads(read_text(root, root / "manifest.json", limit=16 * 1024 * 1024))
    live = m["live"]
    if (m["schema"] != "luminumbra.terrain_coverage_capture.v1" or
            m["complete"] is not True or m["enabled"] is not True or
            m["capture_phase"] != "same_rendered_frame_after_postprocessing_before_present_unmeasured" or
            m["matrix_layout"] != "column_major" or
            type(m["render_frame"]) is not int or m["render_frame"] < 0 or
            m["depth_convention"]["direction"] != "reversed" or
            m["depth_convention"]["clear_value"] != 0 or
            m["taau_enabled"] is not False or m["jitter_ndc"] != [0, 0] or
            live["render_uploads_settled"] is not True or
            any(live["streaming"][k] != 0 for k in (
                "generation_pending", "meshing_pending", "terrain_uploads_pending", "water_uploads_pending"))):
        raise ValueError("need complete, settled, non-temporal reversed-Z captures")
    for key in ("view", "gbuffer_projection"):
        if len(m[key]) != 16 or not all(math.isfinite(value) for value in m[key]):
            raise ValueError(f"invalid {key}")
    width, height = m["gbuffer_dimensions"]
    w, h = m["color_dimensions"]
    if (not all(type(n) is int and n > 0 for n in (width, height, w, h)) or
            w * h > 16 * 1024 * 1024 or
            [width, height] != [(n + scale_divisor // 2) // scale_divisor for n in (w, h)]):
        raise ValueError("unexpected G-buffer or display dimensions")
    sources = m["lighting_sources"]
    if aerial:
        opacity = sources["aerial-opacity"]
        if (opacity["status"] != "captured" or opacity["files"] != ["aerial-opacity-0.pfm"] or
                opacity["dimensions"] != [width, height, 1] or opacity["channels"] != 1):
            raise ValueError("missing full-resolution aerial opacity")
    elif sources["aerial"]["status"] != "unavailable" or "aerial-opacity" in sources:
        raise ValueError("second capture must omit aerial perspective")
    return m


def _plane(stack, root, name, magic, width, height):
    """Read the producer's exact PNM/PFM subset, one display row at a time."""
    stream = stack.enter_context(open_regular(root, root / name))
    if (stream.readline(32).strip() != magic or
            list(map(int, stream.readline(64).split())) != [width, height]):
        raise ValueError(f"unexpected plane header in {name}")
    scale = stream.readline(32).strip()
    floating = magic in (b"PF", b"Pf")
    if scale not in ((b"-1.0", b"1.0") if floating else (b"255",)):
        raise ValueError(f"invalid scale in {name}")
    channels = 3 if magic in (b"PF", b"P6") else 1
    pixel = struct.Struct(("<" if scale == b"-1.0" else ">") + ("f" if floating else "B") * channels)
    start = stream.tell()
    stride = width * pixel.size
    if os.fstat(stream.fileno()).st_size != start + height * stride:
        raise ValueError(f"invalid payload size in {name}")

    def row(y):
        stream.seek(start + (height - 1 - y if floating else y) * stride)
        return pixel.iter_unpack(stream.read(stride))

    return row


def _match(a, b, keys):
    for key in keys:
        if a[key] != b[key]:
            raise ValueError(f"mismatched {key}")


def _match_scene(a, b):
    _match(a, b, ("view", "gbuffer_projection", "depth_convention", "gbuffer_dimensions",
                  "color_dimensions", "render_frame", "time_of_day", "weather", "ambient_color",
                  "clouds", "volumetric_quality"))


def canopy(enabled, disabled):
    a, b = (_manifest(root, True, 2) for root in (enabled, disabled))
    _match_scene(a, b)
    for receipt, expected in ((a, 1), (b, 0)):
        if receipt["lighting_uniforms"]["u_caveAmbientOcclusion"] != [expected]:
            raise ValueError("canopy control did not reach the lighting program")
    return dict(half_scale_pair=True, gbuffer_dimensions=a["gbuffer_dimensions"])


def pan(normal, uncull):
    for index in range(145):
        name = f"frame_{index:04d}.manifest.json"
        a, b = (json.loads(read_text(root, root / name, limit=1024 * 1024))
                for root in (normal, uncull))
        _match(a, b, ("camera", "resolution", "simulation_tick", "world_seed"))
        for receipt, expected in ((a, True), (b, False)):
            settings = receipt["render_settings"]
            if (receipt["schema"] != 1 or receipt["status"] != "complete" or
                    settings["terrain_culling"] is not expected or settings["ui_overlay"] is not False):
                raise ValueError(f"{name} is not a complete scene-only culling control")
            preference = settings["live_menu_preview_preference"]
            if type(preference) is not bool or settings["live_menu_preview"] is not preference:
                raise ValueError(f"{name} has ambiguous menu preview metadata")
        _match(a["render_settings"], b["render_settings"],
               ("time_of_day", "render_scale", "isolation_layer_mask", "weather_type",
                "rain_intensity", "snow_intensity", "cloud_coverage", "live_menu_preview_preference"))
    return dict(matched_pan_frames=145, menu_preview_alias="saved_preference")


def _terrain_mode(m):
    # Screen thirds alone can reproduce the lift even in a live-only frame.
    live, far = m["live"], m.get("far")
    if (live.get("submit_observed") is not True or
            not any(row["submitted"] is True for row in live["chunks"])):
        raise ValueError("missing live terrain submission")
    if (not isinstance(far, dict) or
            any(type(far.get(k)) is not int or far[k] <= 0 for k in ("draws", "indices"))):
        raise ValueError("missing far submission")
    uniforms = m["lighting_uniforms"]
    ladder = uniforms["u_farWorldLadder"]
    if type(ladder) is not int:
        raise ValueError("invalid far mode uniform")
    far_sun = uniforms.get("u_farSunEnabled")
    if type(far_sun) is not int or far_sun not in (0, 1) or (ladder == 0 and far_sun != 0):
        raise ValueError("invalid u_farSunEnabled")
    if ladder == 0 and far.get("enabled") is True and far.get("draw_observed") is True:
        wanted, resident = far.get("wanted"), far.get("resident_wanted")
        backlog = ("missing_after_eviction", "stale_after_eviction", "pending")
        if (type(wanted) is not int or wanted <= 0 or
                type(resident) is not int or resident != wanted or
                any(type(far.get(k)) is not int or far[k] != 0 for k in backlog)):
            raise ValueError("unsettled legacy coverage")
        return "legacy"
    water = far.get("submitted_water_indices")
    if (ladder == 1 and far.get("effective_mode") == "ladder" and far["complete"] is True
            and far["submission_occurred"] is True and far["submission_refusal"] == "None"
            and type(water) is int and 0 <= water < far["indices"]):
        # A complete snapshot can still be drawing an older generation.
        if far.get("coverage_settled") is not True:
            raise ValueError("unsettled ladder coverage")
        return "ladder"
    raise ValueError("inconsistent or incomplete far submission")


def compare(full, isolated):
    a, b = _manifest(full, True), _manifest(isolated, False)
    _match_scene(a, b)
    mode = _terrain_mode(a)
    if mode != _terrain_mode(b):
        raise ValueError("mismatched far mode")
    _match(a["lighting_uniforms"], b["lighting_uniforms"], ("u_farSunEnabled",))
    if mode == "ladder":
        _match(a["far"], b["far"], ("bound_cave_policy", "numeric_policy"))
    width, height = a["gbuffer_dimensions"]
    regions = {key: dict(soil=0, matched=0, pairs=0, normal_step=0.0, opacity=0.0,
                         rgb=[0] * 3, no_aerial_rgb=[0] * 3, albedo=[0.0] * 3)
               for key in ("central", "outer")}
    with contextlib.ExitStack() as stack:
        rows = [_plane(stack, root, name, magic, width, height)
                for root in (full, isolated)
                for name, magic in (("material.pgm", b"P5"), ("depth.pfm", b"Pf"), ("albedo.pfm", b"PF"),
                                    ("normal.pfm", b"PF"), ("color.ppm", b"P6"))]
        rows.append(_plane(stack, full, "aerial-opacity-0.pfm", b"Pf", width, height))
        for y in range(height // 2, height):
            previous = None
            for x, samples in enumerate(zip(*(row(y) for row in rows), strict=True)):
                material, (depth,), albedo, normal, rgb, _, _, _, _, bare, (opacity,) = samples
                region = regions["central" if width <= 3 * x < 2 * width else "outer"]
                if material != (2,) or depth == 0:  # Soil and reversed-Z coverage
                    previous = None
                    continue
                region["soil"] += 1
                if samples[:4] != samples[5:9]:
                    previous = None
                    continue
                if not (0 < depth <= 1 and 0 <= opacity <= 1 and all(0 <= v <= 1 for v in albedo)
                        and math.isclose(math.hypot(*normal), 1, abs_tol=0.001)):
                    raise ValueError("invalid soil sample")
                region["matched"] += 1
                region["opacity"] += opacity
                for key, values in (("rgb", rgb), ("no_aerial_rgb", bare), ("albedo", albedo)):
                    for c, value in enumerate(values):
                        region[key][c] += value
                if previous is not None and previous[0] is region:
                    region["normal_step"] += math.dist(previous[1], normal)
                    region["pairs"] += 1
                previous = region, normal
    for region in regions.values():
        count = region["matched"]
        if count < 64 or count * 2 <= region["soil"] or not region["pairs"]:
            raise ValueError("insufficient matched soil in one or both screen regions")
        for key in ("rgb", "no_aerial_rgb", "albedo"):
            region[key] = [v / count for v in region[key]]
        region["normal_step"] /= region["pairs"]
        region["opacity"] /= count

    def delta(key):
        return [o - c for o, c in zip(regions["outer"][key], regions["central"][key])]

    lift, residual = delta("rgb"), delta("no_aerial_rgb")
    # A majority of the display lift must disappear across the paired pixels.
    dominant = (min(lift) > 0 and 2 * sum(map(abs, residual)) < sum(lift) and
                regions["outer"]["opacity"] > regions["central"]["opacity"])
    return dict(far_mode=mode, screen_regions=regions, outer_minus_central=lift,
                albedo_outer_minus_central=delta("albedo"), no_aerial_outer_minus_central=residual,
                aerial_dominant=dominant)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    checks = {"soil": compare, "canopy": canopy, "pan": pan}
    parser.add_argument("check", choices=checks)
    parser.add_argument("full", type=Path)
    parser.add_argument("control", type=Path)
    args = parser.parse_args()
    try:
        result = checks[args.check](args.full.resolve(), args.control.resolve())
    except (OSError, ValueError, TypeError, KeyError, OverflowError, struct.error) as exc:
        parser.error(str(exc))
    print(json.dumps(result, indent=2, allow_nan=False))
    return 1 if args.check == "soil" and not result["aerial_dominant"] else 0


if __name__ == "__main__":
    sys.exit(main())
