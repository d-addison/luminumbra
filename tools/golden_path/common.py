"""Shared, portable representations for paths, evidence and receipts."""

import hashlib
from contextlib import contextmanager
import json
import os
from pathlib import Path
import re
import tempfile

HERE = Path(__file__).resolve().parent


def require(condition, message):
    if not condition:
        raise ValueError(message)


def fields(obj, names):
    require(isinstance(obj, dict) and set(obj) == set(names.split()), f"expected fields {names}")


def identifier(value):
    require(isinstance(value, str) and re.fullmatch(r"[a-z0-9]+(?:[-_][a-z0-9]+)*", value)
            and len(value) <= 80, "expected a short lower-case identifier")
    return value


def note(value):
    require(isinstance(value, str) and value.strip() and len(value) <= 400
            and value.isprintable() and not re.search(r"[/\\]|data:|[A-Za-z0-9+=]{80}", value),
            "supply a short reason without paths or embedded data")
    return value


def local(root, name):
    require(isinstance(name, str) and name and all(
        re.fullmatch(r"[a-zA-Z0-9_][a-zA-Z0-9._-]*", part) for part in name.split("/")
    ) and name.split("/")[0].lower() not in {"logs", "scratch", "build", "tmp", "home", "users"}
            and not {"private", "internal"}.intersection(name.lower().split("/")),
            "use a public repository-relative path")
    path = root / name
    require(path.resolve() == path and path.is_file(), f"missing or linked file {name}")
    return path


def portable(name):
    """One spelling of a repository-relative path, or a refusal: no absolute path, no drive,
    no backslash, no `..`; `.` and doubled slashes are dropped."""
    require(isinstance(name, str) and name and "\\" not in name and not name.startswith("/")
            and not re.match(r"[A-Za-z]:", name) and name.isprintable(),
            "use a public repository-relative path")
    parts = [part for part in name.split("/") if part not in ("", ".")]
    require(parts and ".." not in parts, "use a public repository-relative path")
    return "/".join(parts)


def pairs(items):
    result = dict(items)
    require(len(items) == len(result), "duplicate key in JSON")
    return result


def read(path):
    # Game data written on Windows may start with a byte order mark.
    return json.loads(path.read_text(encoding="utf-8-sig"), object_pairs_hook=pairs)


_COMPACT = json.JSONEncoder(sort_keys=True, separators=(",", ":"), allow_nan=False).encode


def digest(value):
    return hashlib.sha256(_COMPACT(value).encode()).hexdigest()


def sha(path):
    total = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            total.update(block)
    return total.hexdigest()


def normalized_sha(path):
    """SHA-256 of `path`, normalizing CRLF to LF for UTF-8 text without NUL bytes.
    Binary files are hashed over their exact bytes."""
    data = path.read_bytes()
    if b"\x00" not in data:
        try:
            data.decode("utf-8")
        except UnicodeDecodeError:
            pass
        else:
            data = data.replace(b"\r\n", b"\n")
    return hashlib.sha256(data).hexdigest()


def atomic(path, content):
    path.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(dir=path.parent, delete=False, mode="w",
                                     encoding="utf-8", newline="\n") as stream:
        stream.write(content)
        stream.flush()
        os.fsync(stream.fileno())
    os.replace(stream.name, path)


def save(path, value):
    atomic(path, json.dumps(value, indent=2, ensure_ascii=False, allow_nan=False) + "\n")


@contextmanager
def exclusive(folder, item, name="lock"):
    """Serialize competing writers. The OS releases the lock after a crash."""
    path = folder / identifier(item) / name
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("a+b") as stream:
        if os.name == "nt":
            import msvcrt
            stream.seek(0)
            msvcrt.locking(stream.fileno(), msvcrt.LK_NBLCK, 1)
        else:
            import fcntl
            fcntl.flock(stream, fcntl.LOCK_EX | fcntl.LOCK_NB)
        yield
