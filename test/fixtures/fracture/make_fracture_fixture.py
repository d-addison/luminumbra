#!/usr/bin/env python3
"""Generate the synthetic destructible wall: a fragment GLB plus its sidecar.

The wall is six boxes in two rows. The bottom row is grounded; the top row sits
on it. The two top corner boxes are crack-stage chips, the top middle box is
break-stage. It exists so tests need no Blender and no kit content.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import sys
from pathlib import Path
from typing import Any

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tools" / "blender"))
from fixtures.make_fixtures import GlbBuilder, write_glb  # noqa: E402

HALF = (0.3, 0.25, 0.1)
ROW_Y = (0.25, 0.75)
COLUMN_X = (-0.6, 0.0, 0.6)
ROOT_NAME = "fracture_root"
SCHEMA = "luminumbra.fracture.v1"


def fragment_ids() -> list[str]:
    return sorted(f"r{row}c{column}" for row in range(2) for column in range(3))


def box_mesh(builder: GlbBuilder, half: tuple[float, float, float]) -> list[dict[str, Any]]:
    hx, hy, hz = half
    corners = [(sx * hx, sy * hy, sz * hz) for sx in (-1, 1) for sy in (-1, 1) for sz in (-1, 1)]
    positions = [value for corner in corners for value in corner]
    indices = [
        0, 1, 3, 0, 3, 2, 4, 6, 7, 4, 7, 5,
        0, 4, 5, 0, 5, 1, 2, 3, 7, 2, 7, 6,
        0, 2, 6, 0, 6, 4, 1, 5, 7, 1, 7, 3,
    ]
    accessor = builder.accessor("f", positions, "VEC3", 5126, count=len(corners))
    builder.accessors[accessor]["min"] = [-hx, -hy, -hz]
    builder.accessors[accessor]["max"] = [hx, hy, hz]
    unit = 3 ** -0.5
    normals = [value * unit / abs(value) if value else 0.0 for value in positions]
    texcoords = [float(index % 2) for index in range(len(corners) * 2)]
    normal_accessor = builder.accessor("f", normals, "VEC3", 5126, count=len(corners))
    texcoord_accessor = builder.accessor("f", texcoords, "VEC2", 5126, count=len(corners))
    attributes = {"POSITION": accessor, "NORMAL": normal_accessor, "TEXCOORD_0": texcoord_accessor}
    # The two side faces (+/-X) are the seam faces: the interior primitive.
    exterior = builder.accessor("H", indices[12:], "SCALAR", 5123, count=len(indices) - 12)
    interior = builder.accessor("H", indices[:12], "SCALAR", 5123, count=12)
    return [
        {"attributes": attributes, "indices": exterior},
        {"attributes": attributes, "indices": interior},
    ]


def build() -> tuple[dict[str, Any], bytes, dict[str, Any]]:
    """Return (glb document, binary chunk, sidecar) for the wall."""
    builder = GlbBuilder()
    primitives = box_mesh(builder, HALF)
    ids = fragment_ids()
    nodes: list[dict[str, Any]] = [{"name": ROOT_NAME, "children": list(range(1, len(ids) + 1))}]
    fragments: list[dict[str, Any]] = []
    for index, fragment_id in enumerate(ids):
        row, column = int(fragment_id[1]), int(fragment_id[3])
        nodes.append(
            {
                "name": f"frag_{fragment_id}",
                "mesh": 0,
                "translation": [COLUMN_X[column], ROW_Y[row], 0.0],
            }
        )
        chip = row == 1 and column != 1
        fragments.append(
            {
                "id": fragment_id,
                "stage": "crack" if chip else "break",
                "grounded": row == 0,
                "material_id": "stone_masonry",
                "interior_material_id": "stone_fresh_cut",
                "collider": {"center": [0.0, 0.0, 0.0], "half_extents": list(HALF)},
            }
        )
    links: list[dict[str, Any]] = []
    for row in range(2):
        for column in range(2):
            links.append({"a": f"r{row}c{column}", "b": f"r{row}c{column + 1}", "strength": 200})
    for column in range(3):
        links.append({"a": f"r0c{column}", "b": f"r1c{column}", "strength": 600})
    links.sort(key=lambda link: (link["a"], link["b"]))
    document = {
        "asset": {"version": "2.0", "generator": "test/fixtures/fracture/make_fracture_fixture.py"},
        "buffers": [{"byteLength": len(builder.binary)}],
        "bufferViews": builder.views,
        "accessors": builder.accessors,
        "meshes": [{"name": "block", "primitives": primitives}],
        "nodes": nodes,
        "scenes": [{"nodes": [0]}],
        "scene": 0,
    }
    sidecar = {
        "schema": SCHEMA,
        "root": ROOT_NAME,
        "density_kg_m3": 1800,
        "fragments": fragments,
        "links": links,
        "carve": {"spheres": [{"center": [0.0, 0.0, 0.0], "radius": 0.6}]},
    }
    return document, bytes(builder.binary), sidecar


def generate(output_dir: Path, stem: str = "synthetic_wall") -> tuple[Path, Path]:
    output_dir.mkdir(parents=True, exist_ok=True)
    document, binary, sidecar = build()
    glb_path = output_dir / f"{stem}.glb"
    write_glb(glb_path, document, binary)
    sidecar["glb_sha256"] = hashlib.sha256(glb_path.read_bytes()).hexdigest()
    sidecar_path = output_dir / f"{stem}.fracture.json"
    sidecar_path.write_bytes((json.dumps(sidecar, indent=2, sort_keys=True) + "\n").encode("utf-8"))
    return glb_path, sidecar_path


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output_dir", type=Path)
    arguments = parser.parse_args()
    glb_path, sidecar_path = generate(arguments.output_dir)
    print(glb_path)
    print(sidecar_path)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
