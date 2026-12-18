"""Game validator registry adapter for a pinned foliage release."""

import hashlib
import json
from pathlib import Path

CONTENT = "content/foliage/"
RUNTIME = "data/common/foliage/"


def check_member(path, raw, ctx):
    root = Path(ctx.root)
    manifest = root / "assets/foliage/runtime-manifest.json"
    if manifest.is_symlink() or not manifest.is_file():
        return [f"{path}: missing regular foliage runtime manifest"]
    files = json.loads(manifest.read_bytes())["files"]
    members = {row["path"].removeprefix(RUNTIME): row for row in files
               if row["path"].startswith(RUNTIME)}
    base = root / CONTENT
    present = {p.relative_to(base).as_posix() for p in base.rglob("*") if p.is_file()}
    if (len(members) != len(files) or set(members) != present
            or "scatter_set.json" not in members or len(members) < 2):
        return [f"{path}: incomplete or unexpected foliage membership"]
    row = members.get(path.removeprefix(CONTENT))
    if (not row or len(raw) != row["size"]
            or hashlib.sha256(raw).hexdigest() != row["sha256"]):
        return [f"{path}: foliage bytes do not match the release manifest"]
    return []


def scatter(path, obj, ctx):
    if path != CONTENT + "scatter_set.json":
        return [f"{path}: unexpected scatter palette path"]
    return check_member(path, ctx.raw, ctx)


def species(path, text, ctx):
    if json.loads(text).get("id") != Path(path).stem:
        return [f"{path}: species id must match its filename"]
    return check_member(path, text.encode("utf-8"), ctx)


SCHEMAS = {"luminumbra.foliage_scatter.v1": scatter}
GLOBS = {CONTENT + "species/*.json": species}
