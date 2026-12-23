"""Synthetic exporter. Keep GLBs, compiled meshes and the alpha atlas in the build tree."""

from pathlib import Path
import math
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tools/blender"))
from fixtures.make_fixtures import GlbBuilder, make_document, write_glb
from validate_glb import report_for_path


# Asymmetric crown with an exposed root and distinct side branch. The reference
# ray test below knows only the solids, not the exported triangles or GL frames.
BOXES = {
    "stem": [((-.125, 0, -.125), (.125, 3, .125))],
    "wood": [((-.875, 1.625, -.125), (.625, 1.875, .125))],
    "crown": [((-.625, 2.5, -.75), (.875, 4, .625)),
              ((-1.25, 1.5, -.375), (-.5, 2.625, .75))],
}


def export(path, boxes, splits, patch=(0, 0, 1, 1)):
    positions, normals, uvs, indices = [], [], [], []
    for lo, hi in boxes:
        for axis in range(3):
            for sign in (-1, 1):
                u, v = (axis + sign) % 3, (axis - sign) % 3
                start = len(positions) // 3
                row = splits + 1
                for j in range(row):
                    for i in range(row):
                        p = list(lo)
                        p[axis] = hi[axis] if sign > 0 else lo[axis]
                        p[u] += (hi[u] - lo[u]) * i / splits
                        p[v] += (hi[v] - lo[v]) * j / splits
                        positions.extend(p)
                        normals.extend(sign if k == axis else 0 for k in range(3))
                        uvs.extend([patch[0] + (patch[2] - patch[0]) * i / splits,
                                    patch[1] + (patch[3] - patch[1]) * j / splits])
                        if i < splits and j < splits:
                            a = start + j * row + i
                            indices.extend([a, a+1, a+row, a+row, a+1, a+row+1])
    builder = GlbBuilder()
    count = len(positions) // 3
    builder.accessor("f", positions, "VEC3", 5126, count=count)
    builder.accessor("f", normals, "VEC3", 5126, count=count)
    builder.accessor("f", uvs, "VEC2", 5126, count=count)
    builder.accessor("H", indices, "SCALAR", 5123, count=len(indices))
    document, _ = make_document(skinned=False)
    document.update(bufferViews=builder.views, accessors=builder.accessors)
    write_glb(path, document, bytes(builder.binary))
    report, status = report_for_path(path)
    if status:
        raise ValueError(report["findings"])


def reference(grid=4, tile=128):
    # A 5 m orthographic square centred
    # two metres above the root, origin lower left, one byte per pixel.
    side = tile * grid
    alpha = bytearray(side * side)
    for j in range(grid):
        for i in range(grid):
            x, z = (2*i + 1 - grid) / grid, (2*j + 1 - grid) / grid
            y = 1 - abs(x) - abs(z)
            if y < 0:
                x, z = math.copysign(1 - abs(z), x), math.copysign(1 - abs(x), z)
            norm = math.hypot(x, y, z)
            right = (z / math.hypot(x, z), 0, -x / math.hypot(x, z))
            up = (right[2] * y / norm, math.hypot(x, z) / norm, -right[0] * y / norm)
            # Intersect the three slabs in ray parameter space.
            for v in range(tile):
                dv = ((v + .5) / tile - .5) * 5
                for u in range(tile):
                    du = ((u + .5) / tile - .5) * 5
                    origin = [du * right[k] + dv * up[k] for k in range(3)]
                    origin[1] += 2
                    for boxes in BOXES.values():
                        for low, high in boxes:
                            near, far = -math.inf, math.inf
                            for k, direction in enumerate((x, y, z)):
                                if not direction:
                                    if not low[k] <= origin[k] <= high[k]:
                                        near = math.inf
                                    continue
                                a = (low[k] - origin[k]) / direction
                                b = (high[k] - origin[k]) / direction
                                near, far = max(near, min(a, b)), min(far, max(a, b))
                            if near <= far:
                                alpha[(j * tile + v) * side + i * tile + u] = 255
    return alpha


def main(directory, processor):
    directory.mkdir(parents=True, exist_ok=True)
    for name, boxes in BOXES.items():
        for level, splits in enumerate((4, 2, 1)):
            source = directory / f"{name}_{level}.glb"
            export(source, boxes, splits)
            subprocess.run([processor, source, source.with_suffix(".lmesh")], check=True)
    (directory / "views.alpha").write_bytes(reference())
    for grid, tile in ((8, 128), (12, 170)):
        (directory / f"views-{grid}.alpha").write_bytes(reference(grid, tile))


if __name__ == "__main__":
    main(Path(sys.argv[1]), sys.argv[2])
