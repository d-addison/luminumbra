"""Evidence is external. Reopen the files both on submission and on replay."""

import struct
import wave
import zlib

from .common import fields, identifier, local, note, read, require, sha
from .media import png, wav


def artifact(root, role, name, medium):
    path = local(root, name)
    require(path.stat().st_size, f"empty {role}")
    try:
        if medium == "application/json":
            obj = read(path)
            require(isinstance(obj, dict) and obj, f"empty {role} document")
        elif medium == "image/png":
            png(path.read_bytes())
        elif medium == "audio/wav":
            wav(path)
        elif medium == "application/octet-stream" and role != "proof":
            require(path.stat().st_size > 1 and path.suffix.lower() not in {".txt", ".md"},
                    "supply the delivered asset")
    except (struct.error, zlib.error, wave.Error, EOFError) as exc:
        raise ValueError(f"malformed {role}") from exc
    return {"role": role, "path": name, "sha256": sha(path), "media_type": medium}


def parts(data):
    rows = data["parts"]
    require(isinstance(rows, list) and 3 <= len(rows) <= 24, "split into 3 to 24 parts")
    names = []
    for row in rows:
        key = identifier(row["id"])
        require(key not in names, "duplicate part")
        for field in ("what", "joins", "budget"):
            note(row[field])
        require(type(row.get("shared", False)) is bool, "shared must be boolean")
        deps = row.get("depends", [])
        require(isinstance(deps, list) and set(deps) <= set(names),
                "list dependencies before their users")
        names.append(key)
    return names


def outputs(root, task, submission, receipt):
    results = []
    expected = task["outputs"]
    provided = submission["outputs"]
    require(isinstance(provided, dict) and set(provided) == {
        role for role, medium in expected.items() if medium != "receipt"
    }, "supply exactly the requested outputs")
    used = {item["sha256"] for item in task["inputs"]}
    for role, medium in expected.items():
        if medium == "receipt":
            results.append(dict(receipt, role=role))
            continue
        entry = provided[role]
        fields(entry, "path sha256")
        item = artifact(root, role, entry["path"], medium)
        require(item["sha256"] == entry["sha256"], f"wrong digest for {role}")
        require(item["sha256"] not in used, f"repeated evidence for {role}")
        used.add(item["sha256"])
        if role.endswith("_report"):
            report = read(root / item["path"])
            require(report["passed"] is True and report["item"] == task["item"]
                    and report["input_hash"] == task["input_hash"]
                    and report["step"] == task["step"] and note(report["observations"]),
                    "missing or failed measurement report")
        results.append(item)
    if "contract" in expected:
        contract = read(root / provided["contract"]["path"])
        report = read(root / provided["validation"]["path"])
        require(contract["id"] == task["item"] and report["passed"] is True
                and report["schema_sha256"] == task["inputs"][-1]["sha256"]
                and report["contract_sha256"] == provided["contract"]["sha256"],
                "validation must cover this schema and contract")
    return results
