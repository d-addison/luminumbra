"""Resolve the files used by a selected game entry, independent of discovery."""

from pathlib import Path

from ..common import local, read, require, sha
from ..evidence import artifact

ASSETS = {".glb", ".gltf", ".lmesh", ".lanim", ".ltex", ".wav", ".png", ".ogg", ".jpg", ".flac",
          ".mp3"}
COMPILED = (".lmesh", ".lanim", ".ltex", ".ogg", ".gltf", ".flac", ".mp3")
MEDIA = {".json": "application/json", ".glb": "model/gltf-binary",
         ".png": "image/png", ".wav": "audio/wav"}


def rows(data, key=None):
    if isinstance(data, list):
        for row in data:
            yield from rows(row)
    elif isinstance(data, dict):
        yield data.get("id", data.get("name", key)), data
        for name, value in data.items():
            yield from rows(value, name)


def files(value):
    if isinstance(value, dict):
        for child in value.values():
            yield from files(child)
    elif isinstance(value, list):
        for child in value:
            yield from files(child)
    elif isinstance(value, str) and Path(value).suffix.lower() in ASSETS | {".json"}:
        yield value


def kit(root, model, assembly):
    require(isinstance(model, str) and model.count(":") == 1, "malformed kit model_id")
    key, part = model.split(":")
    pins = "parts-library/pins.json"
    manifest = f"parts-library/manifests/{key}.json"
    members = read(local(root, pins))[key]["members"]
    path = local(root, manifest)
    require(members["manifest.json"]["sha256"] == sha(path)
            and members["manifest.json"]["size"] == path.stat().st_size, "wrong kit pin")
    data = read(path)
    selected = [row for row in data["parts"] if row["id"] == part]
    require(len(selected) == 1, "unknown or ambiguous kit part")
    lods = {lod["level"]: lod["glb"] for lod in selected[0]["lods"]}
    require(data["glbs"][lods[0]] == assembly["sha256"], "kit differs from reviewed assembly")
    for name in lods.values():
        require(data["glbs"][name] == members[name]["sha256"], "wrong kit level pin")
    return [pins, manifest]


def _manifests(root):
    folder = root / "parts-library/manifests"
    return sorted(folder.glob("*.json")) if folder.is_dir() else []


def scattered(root, row, assembly):
    """Pin the kit part and the kit sound a scatter profile names without a path."""
    paths = []
    if isinstance(row.get("part"), str):
        holders = [file.stem for file in _manifests(root) if not file.name.endswith(".sound.json")
                   and any(isinstance(part, dict) and part.get("id") == row["part"]
                           for part in read(file).get("parts", ()))]
        require(len(holders) <= 1, "ambiguous kit part")
        if holders:
            paths.extend(kit(root, f"{holders[0]}:{row['part']}", assembly))
    if isinstance(row.get("sound_id"), str):
        for file in _manifests(root):
            if file.name.endswith(".sound.json") and any(
                    isinstance(bound, dict) and bound.get("sound_id") == row["sound_id"]
                    for bound in read(file).get("bindings", ())):
                name = file.name[:-len(".sound.json")]
                member = read(local(root, "parts-library/pins.json"))[name]["part_sound"]
                require(member["sha256"] == sha(file) and member["size"] == file.stat().st_size,
                        "wrong kit sound pin")
                paths.extend(["parts-library/pins.json", f"parts-library/manifests/{file.name}"])
    return paths


def dependencies(root, item, binding, assembly, checker=None):
    document = read(local(root, binding))
    selected = [row for name, row in rows(document) if name == item]
    require(selected, f"{item} absent from binding")
    paths = set()
    for row in selected:
        if isinstance(row.get("render"), dict) and "model_id" in row["render"]:
            paths.update(kit(root, row["render"]["model_id"], assembly))
        if isinstance(row.get("model"), str) and isinstance(document.get("models"), dict):
            require(row["model"] in document["models"], f"unknown model {row['model']}")
            paths.update(files(document["models"][row["model"]]))
        if isinstance(row.get("own"), dict) and "species" in document:
            folder = f"game-assets/creatures/{item}"
            paths.update(f"{folder}/{name}" for name in files(row["own"])
                         if (root / folder / name).is_file())
            row = {key: value for key, value in row.items() if key != "own"}
        paths.update(scattered(root, row, assembly))
        paths.update(files(row))

    resolved = {}
    pending = [(binding, path) for path in paths]
    while pending:
        parent, path = pending.pop()
        if not (root / path).is_file():
            path = (Path(parent).parent / path).as_posix()
        if path in resolved or path == binding:
            continue
        suffix = Path(path).suffix.lower()
        medium = MEDIA.get(suffix, "application/octet-stream")
        resolved[path] = artifact(root, "dependency", path, medium, checker=checker)
        if medium == "application/json" and not path.startswith("parts-library/"):
            pending.extend((path, name) for name in files(read(root / path)))
    return [resolved[name] for name in sorted(resolved)]


def integration(root, task, receipt, checker=None):
    binding = receipt["outputs"]["binding"]
    assembly = next(row for row in task["inputs"] if row["role"] == "assembly")
    refs = dependencies(root, task["item"], binding["path"], assembly, checker=checker)
    pins = {row["path"]: row["sha256"] for row in refs}
    require(receipt.get("capture_of") == dict(assembly=assembly["sha256"],
            binding=binding["sha256"], capture=receipt["outputs"]["capture"]["sha256"],
            dependencies=pins), "capture must cover assembly, binding and dependencies")
    suffix = {"model/gltf-binary": ".glb", "image/png": ".png", "audio/wav": ".wav"}
    direct = [value for name, value in pins.items()
              if name.lower().endswith(suffix[assembly["media_type"]])]
    if direct:
        require(assembly["sha256"] in direct, "delivery differs from reviewed assembly")
    elif "parts-library/pins.json" not in pins:
        # Compiled assets and procedural game rows have different bytes from the source.
        compiled = {name: value for name, value in pins.items()
                    if name.lower().endswith(COMPILED)}
        require(receipt.get("conversion") == dict(source=assembly["sha256"],
                outputs=compiled or {binding["path"]: binding["sha256"]}),
                "supply the conversion from the reviewed assembly")
    return refs
