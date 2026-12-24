#!/usr/bin/env python3
"""Sign and check the Windows programs in a release (Authenticode).

`sign` runs on the Windows release runner between the build and the packaging. The
certificate comes only from WINDOWS_SIGNING_CERTIFICATE (base64 PFX) and
WINDOWS_SIGNING_PASSWORD; this tool never creates a certificate.

`verify` reads the finished ZIP. The embedded signature and its file digest are checked on
every platform. Windows also checks the certificate chain and the publisher name.

A package without any signature is allowed, for every version, while no Windows publisher
in config/release-signing.json covers the version. It is reported as unsigned.
"""

from __future__ import annotations

import argparse
import base64
import binascii
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import zipfile


SIGNATURE_LIMIT = 1024 * 1024
PROGRAM_LIMIT = 1024 * 1024 * 1024
TIMESTAMP_URL = "http://timestamp.digicert.com"
# The first-party programs the release installs (CMakeLists.txt, ENABLE_BINARY_RELEASES).
PROGRAMS = ("luminumbra_client_app.exe", "luminumbra_server_app.exe")


class SigningError(ValueError):
    """The release must not be published with these signatures."""


def require(condition: object, message: str) -> None:
    if not condition:
        raise SigningError(message)


def signed_digest(data: bytes) -> str | None:
    """Return the verified Authenticode SHA-256 of a PE file, or None when it is unsigned."""
    try:
        header = struct.unpack_from("<I", data, 0x3C)[0]
        require(data[:2] == b"MZ" and data[header:header + 4] == b"PE\0\0", "not a Windows program")
        optional = header + 24
        magic = struct.unpack_from("<H", data, optional)[0]
        require(magic in (0x10B, 0x20B), "unknown Windows program format")
        directories = optional + (96 if magic == 0x10B else 112)
        count = struct.unpack_from("<I", data, directories - 4)[0]
        entry = directories + 4 * 8  # IMAGE_DIRECTORY_ENTRY_SECURITY
        if count <= 4:
            return None
        offset, size = struct.unpack_from("<II", data, entry)
        if offset == 0 and size == 0:
            return None
        require(offset >= entry + 8 and 8 < size <= SIGNATURE_LIMIT and offset + size == len(data),
                "signature table is outside the file")
        length, _, kind = struct.unpack_from("<IHH", data, offset)
        require(kind == 2 and 8 < length <= size, "signature table is malformed")
    except struct.error as exc:
        raise SigningError("Windows program is truncated") from exc
    checksum = optional + 64
    digest = hashlib.sha256()
    for part in (data[:checksum], data[checksum + 4:entry], data[entry + 8:offset]):
        digest.update(part)
    # The signed content carries the file digest as raw bytes. Windows proves who signed
    # it; this check proves on any host that the program is the one that was signed.
    require(digest.digest() in data[offset + 8:offset + length],
            "program does not match its embedded signature")
    return digest.hexdigest()


def package_programs(package: Path) -> dict[str, bytes]:
    programs = {}
    try:
        with zipfile.ZipFile(package) as archive:
            for entry in archive.infolist():
                if entry.filename.lower().endswith((".exe", ".dll")):
                    require(entry.file_size <= PROGRAM_LIMIT, f"{entry.filename} is too large")
                    require(entry.filename not in programs, f"{entry.filename} is listed twice")
                    programs[entry.filename] = archive.read(entry)
    except (OSError, zipfile.BadZipFile, RuntimeError) as exc:
        raise SigningError(f"cannot read {package.name}: {exc}") from exc
    require(programs, f"{package.name} contains no Windows program")
    return programs


def run(argv: list[str]) -> tuple[int, str, str]:
    try:
        done = subprocess.run(argv, stdin=subprocess.DEVNULL, capture_output=True, text=True,
                              encoding="utf-8", errors="replace", timeout=600, check=False)
    except (OSError, subprocess.TimeoutExpired) as exc:
        return 127, "", type(exc).__name__
    return done.returncode, done.stdout, done.stderr


def check_publisher(path: Path, publishers: list[str], runner=run) -> None:
    """Ask Windows to validate the chain, timestamp and publisher of one program."""
    quoted = str(path).replace("'", "''")
    shell = "pwsh" if shutil.which("pwsh") else "powershell"
    status, output, _ = runner([
        shell, "-NoProfile", "-NonInteractive", "-Command",
        "$ErrorActionPreference = 'Stop'; "
        f"$s = Get-AuthenticodeSignature -LiteralPath '{quoted}'; "
        "@{status = [string]$s.Status; subject = [string]$s.SignerCertificate.Subject; "
        "timestamped = [bool]$s.TimeStamperCertificate} | ConvertTo-Json -Compress"])
    try:
        result = json.loads(output) if status == 0 else {}
    except ValueError:
        result = {}
    require(result.get("status") == "Valid",
            f"{path.name}: Windows reports signature status {result.get('status')!r}")
    require(result.get("subject") in publishers,
            f"{path.name}: publisher {result.get('subject')!r} is not trusted")
    require(result.get("timestamped") is True, f"{path.name}: signature has no timestamp")


def check_package(package: Path, publishers: list[str], runner=run,
                  windows: bool | None = None) -> bool:
    """Return True for a signed package and False for an unsigned one; raise when it must
    not be published. `publishers` are the trusted publishers that cover the version: with
    one, every program must be signed. Any signature that is present is always checked."""
    windows = os.name == "nt" if windows is None else windows
    programs = package_programs(package)
    unsigned = []
    for name, data in programs.items():
        try:
            if signed_digest(data) is None:
                unsigned.append(name)
        except SigningError as exc:
            raise SigningError(f"{name}: {exc}") from exc
    if len(unsigned) == len(programs) and not publishers:
        return False
    require(not unsigned, f"{', '.join(unsigned)}: the program is unsigned")
    require(publishers, "no trusted Windows publisher is configured for this version")
    if windows:
        with tempfile.TemporaryDirectory(prefix="authenticode-") as directory:
            for index, (name, data) in enumerate(sorted(programs.items())):
                path = Path(directory) / f"{index}-{name.rsplit('/', 1)[-1]}"
                path.write_bytes(data)
                check_publisher(path, publishers, runner)
    return True


def find_signtool() -> str:
    found = shutil.which("signtool")
    if found:
        return found
    kits = Path(os.environ.get("ProgramFiles(x86)", "")) / "Windows Kits/10/bin"
    tools = sorted(kits.glob("10.*/x64/signtool.exe"))
    require(tools, "signtool.exe was not found")
    return str(tools[-1])


def sign(root: Path, publishers: list[str], environment, runner=run,
         signtool: str | None = None) -> bool:
    """Sign the built programs in place. Do nothing only when no signing is configured: no
    certificate, no password and no trusted publisher for the version."""
    encoded = environment.get("WINDOWS_SIGNING_CERTIFICATE", "")
    if not encoded:
        require(not environment.get("WINDOWS_SIGNING_PASSWORD"),
                "WINDOWS_SIGNING_PASSWORD is set without WINDOWS_SIGNING_CERTIFICATE")
        require(not publishers, "WINDOWS_SIGNING_CERTIFICATE is required for this version")
        return False
    require(publishers, "no trusted Windows publisher is configured for this version")
    try:
        certificate = base64.b64decode("".join(encoded.split()), validate=True)
    except (binascii.Error, ValueError) as exc:
        raise SigningError("WINDOWS_SIGNING_CERTIFICATE is not base64") from exc
    require(certificate, "WINDOWS_SIGNING_CERTIFICATE is empty")
    targets = []
    for name in PROGRAMS:
        matches = [path for path in root.rglob(name) if path.is_file()]
        require(len(matches) == 1, f"expected one built {name}, found {len(matches)}")
        targets.append(matches[0])
    signtool = signtool or find_signtool()
    with tempfile.TemporaryDirectory(prefix="authenticode-") as directory:
        pfx = Path(directory) / "certificate.pfx"
        pfx.write_bytes(certificate)
        for target in targets:
            # signtool has no other way to receive a PFX password. Never print the command.
            status, _, _ = runner([signtool, "sign", "/fd", "SHA256", "/td", "SHA256",
                                   "/tr", TIMESTAMP_URL, "/f", str(pfx),
                                   "/p", environment.get("WINDOWS_SIGNING_PASSWORD", ""), str(target)])
            require(status == 0, f"signtool could not sign {target.name} (exit {status})")
    return True


def main(argv=None) -> int:
    # Imported here because release_signing imports this module.
    sys.path.append(str(Path(__file__).resolve().parent))
    import release_signing
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    for name in ("sign", "verify"):
        command = commands.add_parser(name)
        command.add_argument("--version", required=True)
        command.add_argument("--root", type=Path, required=True,
                             help="build tree (sign) or directory with the ZIP (verify)")
    args = parser.parse_args(argv)
    try:
        publishers = release_signing.load_config(release_signing.CONFIG).publishers_for(args.version)
        if args.command == "sign":
            signed = sign(args.root, publishers, os.environ)
        else:
            package = args.root / release_signing.gates.binary_package_names(args.version)["windows"]
            signed = check_package(package, publishers)
    except (OSError, ValueError) as exc:
        print(f"authenticode: FAIL: {exc}", file=sys.stderr)
        return 1
    reason = ("no certificate is configured" if args.command == "sign"
              else "the package carries no signature")
    print(f"authenticode: {'signed' if signed else f'unsigned ({reason})'}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
