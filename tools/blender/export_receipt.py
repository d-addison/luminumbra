"""Load a closed luminumbra.export_receipt.v1 using the authoring schema reader."""

from pathlib import Path

from authoring.service.luminumbra_author.contracts import Refusal, read_json
from authoring.service.luminumbra_author.meshgen_registry import validate_schema

SCHEMA = read_json(Path(__file__).with_name("export_receipt.v1.schema.json"))
# The stdlib validator implements a strict subset and rejects unknown keywords.
del SCHEMA["$schema"]


def load_receipt(path: Path) -> dict:
    try:
        raw = read_json(path)
        skin = raw.get("skin") if isinstance(raw, dict) else None
        if isinstance(skin, dict) and isinstance(skin.get("weights_sha256"), str):
            # The old scalar form hashed all LODs together. Say so instead of a schema-shape error.
            raise ValueError("skin.weights_sha256: expected one digest per LOD output, "
                             "in increasing LOD order, as an array")
        receipt = validate_schema(raw, SCHEMA)
    except Refusal as error:
        raise ValueError(f"{error.finding['field'] or 'receipt'}: {error}") from error
    for key, field in (("inputs", "path"), ("outputs", "path"), ("nodes", "name"),
                       ("sockets", "name"), ("clips", "name"), ("lods", "level")):
        rows = receipt[key] or []
        if len({row[field] for row in rows}) != len(rows):
            raise ValueError(f"{key}: duplicate {field}")
    for key in ("materials", "sound_ids"):
        if len(set(receipt[key])) != len(receipt[key]):
            raise ValueError(f"{key}: duplicate ID")
    skin = receipt["skin"]
    if skin and len(skin["weights_sha256"]) != len(receipt["outputs"]):
        raise ValueError(f"skin.weights_sha256: expected one digest per output "
                         f"({len(receipt['outputs'])}), got {len(skin['weights_sha256'])}")
    for clip in receipt["clips"] or []:
        if clip["fps"] <= 0:
            raise ValueError("clips: expected positive fps")
    return receipt
