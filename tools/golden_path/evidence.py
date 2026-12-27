"""Evidence is external. Reopen the files both on submission and on replay."""

import hashlib
import json
import struct
import wave
import zlib

from .common import fields, identifier, local, note, read, require, sha
from .media import glb, png, png_parts, wav


def artifact(root, role, name, medium, *, measurement=None, checker=None):
    path = local(root, name)
    require(path.stat().st_size, f"empty {role}")
    try:
        if medium == "application/json":
            obj = read(path)
            require(isinstance(obj, dict) and obj, f"empty {role} document")
        elif medium == "image/png":
            value = png(path.read_bytes())
        elif medium == "audio/wav":
            value = wav(path)
        elif medium == "model/gltf-binary":
            value = glb(path.read_bytes())
        else:
            require(role in {"proof", "dependency"}, f"unsupported format for {role}")
        if checker is not None:
            checker(path, role, medium)
        if measurement is not None:
            require(type(measurement) is int and value == measurement, "wrong measurement")
    except (struct.error, zlib.error, wave.Error, EOFError, UnicodeDecodeError,
            json.JSONDecodeError) as exc:
        raise ValueError(f"malformed {role}") from exc
    return {"role": role, "path": name, "sha256": sha(path), "media_type": medium}


def identity(root, ref):
    """What makes evidence the same evidence: a picture by its pixels, any other file by
    its bytes. Reused where the file is gone or has changed: the recorded digest stands."""
    if ref.get("media_type") == "image/png":
        try:
            path = local(root, ref["path"])
            data = path.read_bytes()
            if hashlib.sha256(data).hexdigest() == ref["sha256"]:
                return "png:" + _picture(ref["sha256"], data)
        except (OSError, ValueError, struct.error, zlib.error):
            pass
    return ref["sha256"]


_PICTURES = {}


def _picture(file_digest, data):
    # Content-addressed by file digest, so a cached key can never describe another file.
    if file_digest not in _PICTURES:
        _PICTURES[file_digest] = png_parts(data)[1]
    return _PICTURES[file_digest]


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


def measurement(root, task, report, used, checker=None):
    assembly = next(row for row in task["inputs"] if row["role"] == "assembly")
    require(report.get("assembly_sha256") == assembly["sha256"], "wrong measurement subject")
    sample = report.get("measurement")
    fields(sample, "path sha256 checker value")
    if task["step"] == "budgets":
        size = local(root, assembly["path"]).stat().st_size
        require(sample == dict(path=assembly["path"], sha256=assembly["sha256"],
                               checker="bytes", value=size)
                and size <= task["max_bytes"], "assembly exceeds budget or wrong measurement")
        return []
    audio = task["step"] == "sound" or task["sample"] == "audio/wav"
    require(sample["checker"] == ("frames" if audio else "pixels")
            and type(sample["value"]) is int, "wrong measurement checker")
    ref = artifact(root, task["step"] + "_evidence", sample["path"],
                   "audio/wav" if audio else "image/png", measurement=sample["value"],
                   checker=checker)
    require(ref["sha256"] == sample["sha256"] and identity(root, ref) not in used,
            "wrong or repeated measurement evidence")
    used.add(identity(root, ref))
    return [ref]


def outputs(root, task, submission, receipt, checker=None, known=()):
    results = []
    expected = task["outputs"]
    provided = submission["outputs"]
    require(isinstance(provided, dict) and set(provided) == {
        role for role, medium in expected.items() if medium != "receipt"
    }, "supply exactly the requested outputs")
    used = {identity(root, item) for item in task["inputs"]} | {identity(root, ref)
                                                                  for ref in known}
    for role, medium in expected.items():
        if medium == "receipt":
            results.append(dict(receipt, role=role))
            continue
        entry = provided[role]
        fields(entry, "path sha256")
        item = artifact(root, role, entry["path"], medium, checker=checker)
        require(item["sha256"] == entry["sha256"], f"wrong digest for {role}")
        require(identity(root, item) not in used, f"repeated evidence for {role}")
        used.add(identity(root, item))
        if role.endswith("_report"):
            report = read(root / item["path"])
            require(report["passed"] is True and report["item"] == task["item"]
                    and report["input_hash"] == task["input_hash"]
                    and report["step"] == task["step"] and note(report["observations"]),
                    "missing or failed measurement report")
            results.extend(measurement(root, task, report, used, checker=checker))
        results.append(item)
    return results
