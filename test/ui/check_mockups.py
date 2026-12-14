"""Check rendered UI geometry, palette and computed skins, including generated controls."""
import argparse
from itertools import combinations
import json
import re
import struct
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
MOCKUPS = ROOT / "build/debug/test-artifacts/ui/mockups"
ROLES = "ink muted accent highlight paper panel field hover rule rail inverse".split()
VIEWS = ("main_menu world_selection world_creation settings_graphics settings_accessibility "
         "pause hud developer main_menu-800x600 main_menu-2560x1440").split()


MATRIX = ("main_menu world_selection world_creation preview progress overwrite delete "
          "settings_display settings_graphics settings_audio settings_controls "
          "settings_accessibility pause hud gallery photo_mode verdict codex toast error "
          "loading developer").split()
SIZES = ((800, 600), (1280, 720), (1920, 1080), (2560, 1440))
PANELS = set(("folio library creation-panel preview-section settings-panel pause-panel "
              "gallery-container verdict-panel codex-panel modal notification photo-readout "
              "hud-corner hud-objective hud-tutorial hud-farming").split())
ANCHORS = {
    "main_menu": "new_world_btn", "world_selection": "load_selected_btn",
    "world_creation": "world_name", "preview": "customize_body", "progress": "progress_bar",
    "overwrite": "confirm_overwrite_btn", "delete": "confirm_delete_preset_btn",
    "hud": "farm_inv", "pause": "resume_btn", "gallery": "gallery_grid",
    "photo_mode": "ro_ev", "verdict": "verdict_note", "codex": "codex_list",
    "error": "notification_text", "toast": "notification_text",
    **{f"settings_{page}": f"page_{page}" for page in
       ("display", "graphics", "audio", "controls", "accessibility")},
}


def luminance(rgb):
    def channel(pair):
        c = int(pair, 16) / 255
        return c / 12.92 if c <= 0.04045 else ((c + 0.055) / 1.055) ** 2.4
    return sum(channel(rgb[i:i+2]) * weight
               for i, weight in zip((1, 3, 5), (0.2126, 0.7152, 0.0722)))


def check_profile(path, report):
    profile = json.loads(path.read_text(encoding="utf-8")) if path.exists() else {}
    themes = profile.get("themes", {})
    if (profile.get("schema_version") != 1 or profile.get("theme_id") != "C"
            or set(themes) != set("ABC")):
        report("tokens", "expected schema 1, default C and A/B/C")
    for stylesheet in (ROOT / "data/ui").glob("*.rcss"):
        css = stylesheet.read_text(encoding="utf-8")
        for role in ROLES:
            css = re.sub(r"\$" + role + r"(?:[a-f0-9]{2})?\b", "", css)
        if "$" in css:
            report("tokens", f"unresolved role in {stylesheet.name}")
    for name in "ABC":
        colors = themes.get(name, {})
        missing = [k for k in ROLES if not re.fullmatch("#[0-9a-fA-F]{6}", colors.get(k, ""))]
        if missing:
            report("tokens", f"{name} missing {missing}")
            report("contrast", f"{name} cannot establish text/background contrast")
            continue
        pairs = [(fg, bg) for fg in ("ink", "muted", "accent", "highlight")
                 for bg in ("paper", "panel", "field", "hover")]
        pairs.extend([("inverse", "accent"), ("inverse", "highlight")])
        for fg, bg in pairs:
            dark, light = sorted(luminance(colors[role]) for role in (fg, bg))
            ratio = (light + 0.05) / (dark + 0.05)
            if ratio < 4.5:
                report("contrast", f"{name} {fg}/{bg} {ratio:.2f}:1")


def blend(foreground, background):
    alpha = foreground[3] / 255
    return [a * alpha + b * (1 - alpha) for a, b in zip(foreground, background)]


def check_contrast(fg, bg, label, report):
    def light(color):
        return luminance("#" + "".join(f"{round(c):02x}" for c in color[:3]))
    dark, bright = sorted((light(bg), light(blend(fg, bg))))
    ratio = (bright + 0.05) / (dark + 0.05)
    if ratio < 4.5:
        report("contrast", f"{label!r} over composite {ratio:.2f}:1")


def check_layout(data, theme, report, matrix=False):
    width, height = data["width"], data["height"]
    nodes = data["rml_elements"]
    screen = data["screen"]

    def inside(r, name, scroll=False, clip=None):
        left, right, top, bottom = 0, width, 0, height
        if clip:
            left, right = max(left, clip["x"]), min(right, clip["x"] + clip["w"])
            top, bottom = max(top, clip["y"]), min(bottom, clip["y"] + clip["h"])
        if (r["x"] < left - 2 or r["x"] + r["w"] > right + 2 or
                (not scroll and (r["y"] < top - 2 or r["y"] + r["h"] > bottom + 2))):
            report("overflow", f"{name} at {r} clip {clip}")

    if screen in ("developer", "loading"):
        if data.get("imgui_frame_height", 0) < 28:
            report("target", "ImGui control height below 28 px")
        if data.get("imgui_skin") != theme:
            report("skin", "ImGui palette or typeface missing")
        titles = set()
        for window in data["imgui_windows"]:
            if window["visible"] and window["title"] != "Debug##Default":
                inside(window["rect"], window["title"])
                titles.add(window["title"])
        if ("Loading" if screen == "loading" else "Developer console") not in titles:
            report("coverage", "missing ImGui window")
        if matrix:
            if not data.get("imgui_panel"):
                report("contrast", "missing ImGui composite")
                return
            for role in ("panel", "hover", "active"):
                bg = blend(data["imgui_" + role], [255] * 3)
                for label in ("text", "muted"):
                    check_contrast(data["imgui_" + label], bg, label, report)
            if data["imgui_font_size"] != 16 * data["text_scale"]:
                report("skin", "incorrect developer type scale")
        return

    def ancestors(node):
        while node["parent"] is not None:
            node = nodes[node["parent"]]
            yield node

    ids = {n["id"]: n for n in nodes if n["id"]}
    if matrix:
        if screen not in ANCHORS:
            report("coverage", f"unknown screen {screen}")
            return
        if not any(n["tag"] == "#text" and n["text"].strip() for n in nodes):
            report("coverage", "missing visible text")
        if ANCHORS[screen] not in ids:
            report("coverage", f"missing {ANCHORS[screen]}")
        if screen == "settings_accessibility":
            for control in ("setting_theme_id", "setting_text_scale", "setting_reduced_motion"):
                if not ids.get(control, {}).get("interactive"):
                    report("skin", f"missing {control}")
        if screen in ("verdict", "codex") and not any(
                "rating" in n["classes"].split() for n in nodes if n["tag"] == "img"):
            report("skin", "missing rating icons")

    def overlaps(a, b):
        return all(min(a[d] + a[k], b[d] + b[k]) - max(a[d], b[d]) > 2
                   for d, k in (("x", "w"), ("y", "h")))

    panels = []
    controls = []
    for item in nodes:
        r, tag = item["rect"], item["tag"]
        ident = item["id"] or item.get("classes") or tag
        if matrix and PANELS.intersection(item["classes"].split()):
            inside(r, ident)
            # Dialogs and toasts intentionally appear over the originating page.
            if not {"modal", "notification"}.intersection(item["classes"].split()):
                panels.append(item)
        if item.get("interactive") or tag in ("input", "button", "select", "textarea", "a"):
            inside(r, ident, item.get("scroll_y"), item["clip"])
            if min(r["w"], r["h"]) < 27.99:
                report("target", f"{ident} {r['w']} x {r['h']}")
            if item.get("skin") != theme:
                report("skin", ident)
            if item.get("scroll_width", 0) > item.get("content_width", 0) + 2:
                report("overflow", f"{ident} horizontal scroll")
            controls.append(item)
        if tag != "#text" or not item["text"].strip():
            continue
        text = item["text"]
        parents = list(ancestors(item))
        if screen in ("main_menu", "error") and parents[0]["tag"] == "h1":
            if min(r["x"], width - r["x"] - item.get("advance", 0)) < width * 0.04:
                report("overflow", f"title intrudes into margin at {r['x']}")
        if any(metric not in item for metric in ("advance", "ascent", "descent")):
            report("metrics", f"missing measured bounds for {text!r}")
            continue
        lines = item.get("lines") or [item["advance"]]
        bounds = dict(x=r["x"], y=r["y"] - item["ascent"], w=max(lines),
                      h=item["ascent"] + item["descent"] +
                      (len(lines) - 1) * item.get("line_height", 0))
        inside(bounds, repr(text), item.get("scroll_y"), item["clip"])
        if matrix:
            parent = parents[0]
            roles = parent["classes"].split()
            cell = {"readout-label", "readout-value", "stepper-value", "knob-value", "param-value"}
            knob = (parent["tag"] == "label" and len(parents) > 1 and
                    {"knob-row", "param-row"}.intersection(parents[1]["classes"].split()))
            if knob or parent["tag"] in ("h1", "button") or cell.intersection(roles):
                box = parent["rect"]
                if bounds["x"] < box["x"] - 2 or bounds["x"] + bounds["w"] > box["x"] + box["w"] + 2:
                    report("overflow", f"{text!r} extends beyond its column")
            if cell.intersection(roles) and len(lines) != 1:
                report("overflow", f"{text!r} wraps inside a readout")
            # The brightest possible scene, including any mote, behind the
            # nested surfaces. Opaque selected controls replace the backdrop.
            bg = [255] * 3
            for parent in reversed(parents):
                bg = blend(parent["bg"], bg)
            check_contrast(item["fg"], bg, text, report)
            if any(c in text for c in "★☆"):
                report("skin", f"Lora has no glyph for {text!r}")
    for a, b in combinations(controls, 2):
        if a["parent"] != b["parent"]:
            continue
        x, y = a["rect"], b["rect"]
        if overlaps(x, y):
            report("overflow", f"overlapping controls {a['id']} and {b['id']}")
    for a, b in combinations(panels, 2):
        if overlaps(a["rect"], b["rect"]):
            report("overflow", f"overlapping panels {a['classes']} and {b['classes']}")
    expected = (ROOT / "VERSION").read_text(encoding="utf-8").strip()
    for node in nodes:
        if (node["tag"] == "#text" and re.fullmatch(r"v\d+\..+", node["text"])
                and node["text"] != "v" + expected):
            report("version", f"stale label {node['text']}")
    if screen in ("main_menu", "hud", "error") or "version_label" in ids:
        labels = [n["text"] for n in nodes if n["id"] == "version_label"]
        if labels != [expected]:
            report("version", f"expected {expected}, got {labels}")


def required_views(matrix):
    if matrix:
        for w, h in SIZES:
            for group, scale in (("default", 1), ("large", 1.5)):
                for screen in MATRIX:
                    yield f"{group}/{w}x{h}/{screen}", (w, h), screen, scale
    else:
        for theme in "ABC":
            for view in VIEWS:
                size = ((800, 600) if view.endswith("-800x600") else
                        (2560, 1440) if view.endswith("-2560x1440") else (1280, 720))
                yield f"{theme}/{view}", size, view.split("-")[0], 1


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("root", type=Path, nargs="?")
    parser.add_argument("--theme-c", action="store_true")
    parser.add_argument("--profile", type=Path, default=ROOT / "data/ui/themes.json")
    parser.add_argument("--sheets", action="store_true")
    args = parser.parse_args()
    errors = {}
    current = "profile"

    def report(category, message):
        errors.setdefault(category, []).append(f"{current} {message}")

    check_profile(args.profile, report)
    root = args.root or (MOCKUPS.parent / "theme-c" if args.theme_c else MOCKUPS)
    if args.sheets:
        sheets = ([root.parent / f"theme-c-{name}.png" for name in ("sheet", "sizes")]
                  if args.theme_c else [root / f"{t}-sheet.png" for t in "ABC"])
        for sheet in sheets:
            if not sheet.is_file():
                report("coverage", f"missing {sheet.name}")
        if args.theme_c and (root.parent / "theme-c-before").is_dir():
            for screen in MATRIX:
                if not (root.parent / "theme-c-pairs" / f"{screen}.png").is_file():
                    report("coverage", f"missing before/after pair for {screen}")
    for view, size, screen, scale in required_views(args.theme_c):
        current = view
        image = root / (view + ".png")
        if not image.is_file():
            report("coverage", "missing PNG")
        else:
            with image.open("rb") as stream:
                header = stream.read(24)
            if (len(header) != 24 or header[:8] != b"\x89PNG\r\n\x1a\n" or
                    struct.unpack(">II", header[16:24]) != size):
                report("coverage", f"expected PNG at {size}")
        layout = root / (view + ".layout.json")
        if not layout.is_file():
            report("coverage", "missing layout")
        else:
            data = json.loads(layout.read_text(encoding="utf-8"))
            if ((data["width"], data["height"]) != size or data["screen"] != screen or
                    data.get("text_scale", 1) != scale):
                report("coverage", "incorrect layout or scale")
            if not (data["rml_elements"] or data["imgui_windows"]):
                report("coverage", "empty layout")
    files = sorted(root.rglob("*.layout.json"))
    for path in files:
        current = str(path.relative_to(root))
        check_layout(json.loads(path.read_text(encoding="utf-8")), "C" if args.theme_c else path.parent.name,
                     report, args.theme_c)
    for key, messages in sorted(errors.items()):
        print(f"FAIL {key} ({len(messages)})")
        for message in messages[:8]:
            print(" ", message)
    if errors:
        raise SystemExit(1)
    print(f"PASS {len(files)} layouts, versions, targets, skins and three AA palettes")


if __name__ == "__main__":
    main()
