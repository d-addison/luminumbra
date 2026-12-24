"""Throwaway signing material for tests. Keys are generated per process and never saved."""

from __future__ import annotations

import base64
import functools
import hashlib
import io
import json
from pathlib import Path
import struct
import sys
import tempfile
import zipfile

sys.path.append(str(Path(__file__).resolve().parent))
import authenticode  # noqa: E402
import release_signing as signing  # noqa: E402

PUBLISHER = "CN=Luminumbra Test Publisher"


@functools.lru_cache(maxsize=None)
def throwaway_key(name: str = "release", algorithm: str = "ED25519") -> tuple[str, str]:
    """Return (private PEM, base64 public key) for one test key."""
    with tempfile.TemporaryDirectory() as directory:
        private = Path(directory) / name
        assert signing.openssl("genpkey", "-algorithm", algorithm, "-out", str(private)) is not None
        public = signing.openssl("pkey", "-in", str(private), "-pubout", "-outform", "DER")
        return private.read_text(encoding="ascii"), base64.b64encode(public).decode("ascii")


def write_config(path: Path, keys=(), publishers=(), first_version: str = "0.0.1") -> Path:
    """`keys` holds key names or complete entries."""
    path.write_text(json.dumps({
        "schema": signing.CONFIG_SCHEMA,
        "release_keys": [key if isinstance(key, dict) else {
            "public_key": throwaway_key(key)[1], "first_version": first_version} for key in keys],
        "windows_publishers": [{"subject": name, "first_version": first_version} for name in publishers],
    }), encoding="utf-8")
    return path


def program(signed: bool = True, body: bytes = b"program code") -> bytes:
    """A minimal PE32+ image whose signature table names its real Authenticode digest."""
    data = bytearray(0x200)
    data[:2] = b"MZ"
    struct.pack_into("<I", data, 0x3C, 0x40)
    data[0x40:0x44] = b"PE\0\0"
    optional = 0x40 + 24
    struct.pack_into("<H", data, optional, 0x20B)
    struct.pack_into("<I", data, optional + 108, 16)
    data += body + b"\0" * (-len(body) % 8)
    if not signed:
        return bytes(data)
    entry = optional + 112 + 32
    digest = hashlib.sha256(data[:optional + 64] + data[optional + 68:entry] + data[entry + 8:]).digest()
    blob = b"test signature " + digest
    blob += b"\0" * (-len(blob) % 8)
    struct.pack_into("<II", data, entry, len(data), 8 + len(blob))
    return bytes(data) + struct.pack("<IHH", 8 + len(blob), 0x200, 2) + blob


def windows_package(**programs: bytes) -> bytes:
    """A ZIP like the CPack one. Default: both first-party programs, signed."""
    programs = programs or {name.removesuffix(".exe"): program() for name in authenticode.PROGRAMS}
    buffer = io.BytesIO()
    with zipfile.ZipFile(buffer, "w") as archive:
        for name, data in programs.items():
            archive.writestr(zipfile.ZipInfo(f"luminumbra/bin/{name}.exe"), data)
    return buffer.getvalue()


def signature_status(subject: str = PUBLISHER, status: str = "Valid", timestamped: bool = True):
    """What PowerShell answers for Get-AuthenticodeSignature in authenticode.check_publisher."""
    return 0, json.dumps({"status": status, "subject": subject, "timestamped": timestamped}), ""


def sign_assets(assets: dict[str, bytes], version: str, key: str = "release") -> dict[str, bytes]:
    """Sign a set of in-memory release files with the real tool."""
    return dict(_sign_assets(tuple(sorted(assets.items())), version, key))


@functools.lru_cache(maxsize=16)
def _sign_assets(assets: tuple, version: str, key: str) -> dict[str, bytes]:
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory) / "dist"
        root.mkdir()
        for name, data in assets:
            (root / name).write_bytes(data)
        config = signing.load_config(write_config(Path(directory) / "config.json", [key]))
        assert signing.sign_release(root, version, config, {signing.KEY_ENVIRONMENT: throwaway_key(key)[0]})
        return {name: (root / name).read_bytes() for name in signing.signature_names(version)}
