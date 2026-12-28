"""Locations and evidence checks supplied by the game."""

from dataclasses import dataclass
from pathlib import Path

from . import delivery
from ..common import HERE, local, read, require
from ..evidence import artifact

ROOT = HERE.parents[1]
HOME = "tools/golden_path"
CATALOGUE = "data/common/items/items.json"
CONTRACT = "tools/assets/item_contract.schema.json"
TEXT = (".json", ".md", ".py", ".h", ".cpp", ".toml", ".glsl", ".yaml", ".txt")
BINARY = (".glb", ".gltf", ".lmesh", ".wav", ".png", ".jpg", ".lanim", ".ltex", ".blend", ".ogg")
SOURCES = {
    "data": "keep", "parts-library": "reuse", "docs": "keep", "tools": "reuse",
    "src": "reuse", "include": "reuse", "res": "reuse", "test/fixtures": "keep",
    "config": "keep",
}


def validate_glb_asset(path, role, medium):
    if medium != "model/gltf-binary":
        return
    from tools.blender.validate_glb import report_for_path

    report, _ = report_for_path(path)
    require(report["valid"], f"invalid GLB for {role}")


@dataclass(frozen=True)
class Game:
    paths: Path = HERE / "paths"
    records: str = f"{HOME}/records"
    work: str = "build/golden_path"
    receipts: str = "docs/evidence/golden-path"
    sources: tuple = tuple(SOURCES.items())
    exclude: tuple = (f"{HOME}/", "docs/golden-path.")
    schema: str = CONTRACT
    text: tuple = TEXT
    binary: tuple = BINARY
    glb_check: object = validate_glb_asset

    def medium(self, path):
        if path["id"] == "texture" or path["sample"] == "audio/wav":
            return path["sample"]
        return "model/gltf-binary"

    def check_artifact(self, path, role, medium):
        if self.glb_check is not None:
            self.glb_check(path, role, medium)

    def inputs(self, root, step):
        if "contract" not in step["outputs"]:
            return []
        require(step["check"] == self.schema, "wrong contract check")
        return [artifact(root, "schema", self.schema, "application/json")]

    def validate(self, root, task, receipt):
        extra = []
        provided = receipt["outputs"]
        if "contract" in task["outputs"]:
            import jsonschema

            schema_ref = next(row for row in task["inputs"] if row["role"] == "schema")
            schema_doc = read(local(root, self.schema))
            contract = read(local(root, provided["contract"]["path"]))
            report = read(local(root, provided["validation"]["path"]))
            require(contract.get("id") == task["item"] and report.get("passed") is True
                    and report.get("schema_sha256") == schema_ref["sha256"]
                    and report.get("contract_sha256") == provided["contract"]["sha256"],
                    "validation must cover this schema and contract")
            try:
                cls = jsonschema.validators.validator_for(schema_doc)
                cls.check_schema(schema_doc)
                cls(schema_doc).validate(contract)
            except (jsonschema.ValidationError, jsonschema.SchemaError) as error:
                raise ValueError(f"contract schema validation failed: {error.message}") from error
        if task["step"] == "integrate":
            extra.extend(delivery.integration(root, task, receipt, checker=self.check_artifact))
        return extra


GAME = Game()
