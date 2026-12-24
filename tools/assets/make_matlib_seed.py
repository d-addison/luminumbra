#!/usr/bin/env python3
"""Create tiny procedural test inputs. Never use these as a production pack."""
import argparse
import hashlib
import json
from pathlib import Path


def generate(root, *, dark_ramp=False):
    root.mkdir(parents=True, exist_ok=True)
    rows = []
    names = ["wood_raw", "wood_trim"]
    if dark_ramp:
        names.insert(0, "dark_ramp")
    for name in names:
        # These rows prove that texels arrive unchanged; close-up relief would alter them.
        row = dict(id=name, family="wood", physical_material_id="wood_dry", grain="none",
                   finish_class="matte_dielectric", texels_per_m=8, repeat_m=1, maps={})
        if name == "wood_trim":
            row["strips"] = [dict(id="rail", first_row=0, rows=4),
                             dict(id="bead", first_row=4, rows=4)]
        pixels = [16 * ((x + y) % 2 if name == "wood_raw" else y // 4)
                  for y in range(8) for x in range(8)]
        maps = {"base_color": bytes(c + d for d in pixels for c in (120, 96, 72)),
                "normal": bytes((128, 128, 255)) * 64,
                "orm": bytes(c for d in pixels for c in (255, 192 + d, 0))}
        if name == "wood_raw":
            maps["height"] = bytes(pixels)
        if name == "dark_ramp":
            # Keep luminance in the wood band while blue spans the sRGB knee.
            ramp = bytearray()
            for i in range(64):
                value = i / 8192
                srgb = 12.92 * value if value <= .0031308 else 1.055 * value ** (1 / 2.4) - .055
                ramp.extend((120, 96, round(255 * srgb)))
            maps["base_color"] = bytes(ramp)
        for role, data in maps.items():
            extension = "r8" if role == "height" else "rgb8"
            (root / f"{name}.{role}.{extension}").write_bytes(data)
            row["maps"][role] = hashlib.sha256(data).hexdigest()
        rows.append(row)
    doc = dict(schema="luminumbra.matlib.v1", version="0.1.0", edge=8, materials=rows)
    data = (json.dumps(doc, sort_keys=True, indent=2) + "\n").encode()
    (root / "matlib.json").write_bytes(data)
    return hashlib.sha256(data).hexdigest()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--archive", type=Path)
    args = parser.parse_args()
    print(generate(args.directory))
    if args.archive:
        import sys
        sys.path.insert(0, str(Path(__file__).resolve().parent))
        import matlib
        print(json.dumps(matlib.archive(args.directory, args.archive, fixture=True), indent=2))
