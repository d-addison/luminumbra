"""Load a closed luminumbra.export_receipt.v1 using the authoring schema reader."""

from pathlib import Path

from authoring.service.luminumbra_author.contracts import Refusal, read_json
from authoring.service.luminumbra_author.meshgen_registry import validate_schema

SCHEMA = read_json(Path(__file__).with_name("export_receipt.v1.schema.json"))
# The stdlib validator implements a strict subset and rejects unknown keywords.
del SCHEMA["$schema"]


def load_receipt(path: Path) -> dict:
    try:
        receipt = validate_schema(read_json(path), SCHEMA)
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
    for clip in receipt["clips"] or []:
        if clip["fps"] <= 0:
            raise ValueError("clips: expected positive fps")
    return receipt
