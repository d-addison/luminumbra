"""Make a two-triangle card and its one-triangle proxy for the kit contract."""

from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tools/blender"))
from fixtures.make_fixtures import GlbBuilder, make_document, write_glb
from validate_glb import report_for_path


def main(output: Path) -> None:
    output.mkdir(parents=True, exist_ok=True)
    document, binary = make_document(skinned=False)
    write_glb(output / "far.glb", document, binary)
    card = GlbBuilder()
    card.accessor("f", [0, 0, 0, 1, 0, 0, 0, 1, 0, 1, 1, 0], "VEC3", 5126, count=4)
    card.accessor("f", [0, 0, 1] * 4, "VEC3", 5126, count=4)
    card.accessor("f", [0, 0, 1, 0, 0, 1, 1, 1], "VEC2", 5126, count=4)
    card.accessor("H", [0, 1, 2, 2, 1, 3], "SCALAR", 5123, count=6)
    document.update(bufferViews=card.views, accessors=card.accessors)
    write_glb(output / "near.glb", document, bytes(card.binary))
    # Separate snapshot for importer readback. Preserve the interchange pin.
    document, binary = make_document(skinned=False)
    document["nodes"][0]["children"] = [1]
    document["nodes"].append({"name": "socket_tip", "translation": [0, 0.75, 0]})
    document["materials"] = [{"name": "leaf"}]
    document["meshes"][0]["primitives"][0]["material"] = 0
    write_glb(output / "readback.glb", document, binary)
    for name in ("near.glb", "far.glb", "readback.glb"):
        report, status = report_for_path(output / name)
        if status:
            raise ValueError(report["findings"])


if __name__ == "__main__":
    main(Path(sys.argv[1]))
