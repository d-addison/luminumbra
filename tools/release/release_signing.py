#!/usr/bin/env python3
"""Sign and verify the downloads of one release.

One manifest lists the SHA-256 of every release asset and names the release version. An
Ed25519 signature over its exact bytes sits next to it. The private key comes only from
RELEASE_PACKAGE_SIGNING_KEY; this tool never creates a key. Trusted public keys are in
config/release-signing.json.

Before 1.0.0 a release without a key is published as before and labelled unsigned. From
1.0.0, candidates included, a missing or invalid download signature refuses the release.

The Windows programs (authenticode.py) need no signature, for any version, until a trusted
Windows publisher covers it. An unsigned release is labelled unsigned.
"""

from __future__ import annotations

import argparse
import base64
from dataclasses import dataclass
import hashlib
import json
import os
from pathlib import Path, PureWindowsPath
import re
import shutil
import subprocess
import sys
import tempfile


sys.path.append(str(Path(__file__).resolve().parent))
import authenticode  # noqa: E402
import release_notes  # noqa: E402
import validate_release_gates as gates  # noqa: E402
from authenticode import SigningError, require  # noqa: E402


CONFIG = Path(__file__).resolve().parents[2] / "config/release-signing.json"
CONFIG_SCHEMA = "luminumbra.release_signing.v1"
HEADER = "# luminumbra.release_manifest.v1 v{version}"
KEY_ENVIRONMENT = "RELEASE_PACKAGE_SIGNING_KEY"
SPKI_PREFIX = bytes.fromhex("302a300506032b6570032100")  # Ed25519 SubjectPublicKeyInfo
SMALL_FILE_LIMIT = 1024 * 1024
SUMS = ("SHA256SUMS", "SHA256SUMS-linux", "SHA256SUMS-windows")
CHECKSUM = re.compile(r"([0-9a-f]{64}) [ *]([^/\\]+)")
LABEL_MARKER = "<!-- luminumbra-download-signatures -->"


def signing_required(version: str) -> bool:
    """1.0.0-rc.N already counts as 1.0: candidates must rehearse the real gate."""
    return int(gates.parse_release_version(version).core.split(".", 1)[0]) >= 1


@dataclass(frozen=True)
class Trusted:
    """One trusted Ed25519 public key or Windows certificate subject, and the
    releases it may sign. The version range is the rotation and retirement mechanism."""
    value: bytes | str
    first_version: str
    last_version: str | None

    def covers(self, version: str) -> bool:
        def core(value: str) -> tuple[int, ...]:
            return tuple(map(int, gates.parse_release_version(value).core.split(".")))
        return core(self.first_version) <= core(version) and (
            self.last_version is None or core(version) <= core(self.last_version))


@dataclass(frozen=True)
class Config:
    release_keys: list[Trusted]
    windows_publishers: list[Trusted]

    def keys_for(self, version: str) -> list[bytes]:
        return [item.value for item in self.release_keys if item.covers(version)]

    def publishers_for(self, version: str) -> list[str]:
        return [item.value for item in self.windows_publishers if item.covers(version)]


def signature_required(version: str, trusted: list) -> bool:
    """The download signature rule. A release that a trusted key covers must be signed, also
    before 1.0.0. Removing the signature therefore cannot turn a signed release into an
    acceptable unsigned one."""
    return signing_required(version) or bool(trusted)


def load_config(path: Path) -> Config:
    def entries(document: dict, section: str, field: str, decode) -> list[Trusted]:
        require(type(document[section]) is list, f"{section} must be a list")
        result = []
        for item in document[section]:
            require(type(item) is dict and {field, "first_version"} <= set(item)
                    <= {field, "first_version", "last_version"}
                    and all(type(value) is str and value for value in item.values()),
                    f"invalid entry in {section}")
            entry = Trusted(decode(item[field]), item["first_version"], item.get("last_version"))
            entry.covers(entry.first_version)  # refuse malformed versions now, not at release time
            result.append(entry)
        require(len({entry.value for entry in result}) == len(result), f"duplicate entry in {section}")
        return result

    def public_key(value: str) -> bytes:
        spki = base64.b64decode(value, validate=True)
        require(len(spki) == 44 and spki.startswith(SPKI_PREFIX), "public_key must be Ed25519")
        return spki

    try:
        document = gates.parse_json(read_small(path), SMALL_FILE_LIMIT)
        require(type(document) is dict and set(document) == {
            "schema", "release_keys", "windows_publishers"}, "unexpected fields")
        require(document["schema"] == CONFIG_SCHEMA, "unknown schema")
        return Config(entries(document, "release_keys", "public_key", public_key),
                      entries(document, "windows_publishers", "subject", str))
    except (OSError, ValueError) as exc:
        raise SigningError(f"{path.name}: {exc}") from exc


def manifest_name(version: str) -> str:
    return f"luminumbra-{version}-SHA256SUMS"


def signature_names(version: str) -> list[str]:
    return [manifest_name(version), manifest_name(version) + ".sig"]


def source_assets(version: str) -> list[str]:
    return [f"luminumbra-{version}-source.tar.gz", f"luminumbra-{version}-source.spdx.json", SUMS[0]]


def release_assets(version: str) -> list[str]:
    packages = gates.binary_package_names(version)
    return source_assets(version) + [name for platform in ("linux", "windows") for name in (
        packages[platform], f"luminumbra-{platform}.spdx.json", f"SHA256SUMS-{platform}")]


def find_openssl() -> str:
    found = shutil.which("openssl")
    if found:
        return found
    git = shutil.which("git")
    if os.name == "nt" and git:
        for parent in PureWindowsPath(git).parents:
            for folder in ("usr/bin", "mingw64/bin"):
                candidate = Path(str(parent)) / folder / "openssl.exe"
                if candidate.is_file():
                    return str(candidate)
    raise SigningError("openssl was not found")


def openssl(*arguments: str) -> bytes | None:
    """Run openssl without a terminal. Its messages are never shown: they may describe keys."""
    try:
        done = subprocess.run([find_openssl(), *arguments], stdin=subprocess.DEVNULL,
                              capture_output=True, timeout=60, check=False)
    except (OSError, subprocess.TimeoutExpired) as exc:
        raise SigningError(f"openssl could not run: {type(exc).__name__}") from exc
    return done.stdout if done.returncode == 0 else None


def file_digest(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        while chunk := handle.read(1024 * 1024):
            digest.update(chunk)
    return digest.hexdigest()


def read_small(path: Path) -> bytes:
    require(path.is_file() and not path.is_symlink(), f"{path.name} is missing")
    require(path.stat().st_size <= SMALL_FILE_LIMIT, f"{path.name} is too large")
    return path.read_bytes()


def manifest_bytes(directory: Path, version: str, assets: list[str]) -> bytes:
    lines = [HEADER.format(version=version)]
    lines += [f"{file_digest(directory / name)}  {name}" for name in sorted(assets)]
    return ("\n".join(lines) + "\n").encode("ascii")


def check_assets(directory: Path, assets: list[str]) -> None:
    """Every asset is a regular file whose digest its own checksum file already names."""
    for name in assets:
        path = directory / name
        require(path.is_file() and not path.is_symlink(), f"{name} is missing")
    listed: dict[str, str] = {}
    for name in assets:
        if name not in SUMS:
            continue
        try:
            lines = read_small(directory / name).decode("utf-8").splitlines()
        except UnicodeDecodeError as exc:
            raise SigningError(f"{name} is not UTF-8") from exc
        for line in lines:
            match = CHECKSUM.fullmatch(line)
            require(match is not None and match[2] not in listed, f"{name} is malformed")
            listed[match[2]] = match[1]
    require(set(listed) == set(assets) - set(SUMS), "checksum files do not cover the release assets")
    for name, digest in listed.items():
        require(file_digest(directory / name) == digest, f"{name} does not match its checksum")


def verify_manifest(directory: Path, version: str, assets: list[str], config: Config) -> str | None:
    """Return the trusted key fingerprint, or None for an allowed unsigned release."""
    keys = config.keys_for(version)
    paths = [directory / name for name in signature_names(version)]
    if not any(os.path.lexists(path) for path in paths):
        require(not signature_required(version, keys), "the release signature is missing")
        return None
    data, signature = read_small(paths[0]), read_small(paths[1])
    require(len(signature) == 64, f"{paths[1].name} is not an Ed25519 signature")
    require(keys, f"no trusted release key covers {version}")
    with tempfile.TemporaryDirectory(prefix="release-verify-") as temporary:
        # Verify the bytes read above, so a later change on disk cannot matter.
        public, manifest, detached = (Path(temporary) / name for name in ("public", "manifest", "sig"))
        manifest.write_bytes(data)
        detached.write_bytes(signature)
        for key in keys:
            public.write_bytes(key)
            if openssl("pkeyutl", "-verify", "-pubin", "-keyform", "DER", "-inkey", str(public),
                       "-rawin", "-in", str(manifest), "-sigfile", str(detached)) is not None:
                break
        else:
            raise SigningError("the release signature is not from a trusted key")
    require(data == manifest_bytes(directory, version, assets),
            "the signed manifest does not match the release assets")
    return hashlib.sha256(key).hexdigest()


def sign_release(directory: Path, version: str, config: Config, environment) -> bool:
    """Write the manifest and signature. Without a key, do nothing before 1.0.0."""
    secret = environment.get(KEY_ENVIRONMENT, "").replace("\r\n", "\n").strip()
    if not secret:
        require(not signature_required(version, config.keys_for(version)),
                f"{KEY_ENVIRONMENT} is required for {version}")
        return False
    assets = release_assets(version)
    check_assets(directory, assets)
    with tempfile.TemporaryDirectory(prefix="release-sign-") as temporary:
        private = Path(temporary) / "key.pem"
        descriptor = os.open(private, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
        with os.fdopen(descriptor, "w", encoding="utf-8", newline="\n") as handle:
            handle.write(secret + "\n")
        public = openssl("pkey", "-in", str(private), "-passin", "pass:", "-pubout", "-outform", "DER")
        require(public is not None and public.startswith(SPKI_PREFIX),
                f"{KEY_ENVIRONMENT} must be an unencrypted Ed25519 private key in PEM form")
        require(public in config.keys_for(version),
                f"the public half of {KEY_ENVIRONMENT} is not trusted for {version} in {CONFIG.name}")
        manifest, signature = (directory / name for name in signature_names(version))
        manifest.write_bytes(manifest_bytes(directory, version, assets))
        require(openssl("pkeyutl", "-sign", "-inkey", str(private), "-rawin", "-in", str(manifest),
                        "-out", str(signature)) is not None, "openssl could not sign the release")
    return True


def release_label(version: str, config: Config) -> str:
    """Text for the release page. The trust file alone decides it: the gate publishes a
    signature exactly when the file trusts a signer for the version (or refuses)."""
    if signature_required(version, config.keys_for(version)):
        lines = [f"`{signature_names(version)[1]}` signs the checksums of every download."]
    else:
        lines = ["These downloads are **unsigned**. The `SHA256SUMS` files detect damaged "
                 "downloads, but they do not prove who made them."]
    if config.publishers_for(version):
        lines.append("The Windows programs are signed.")
    else:
        package = gates.binary_package_names(version)["windows"]
        lines += [("The Windows programs are **unsigned**. Windows may show an unknown-publisher "
                   "warning."),
                  "",
                  "To check the Windows download, run this in PowerShell in its folder:",
                  "",
                  "```powershell",
                  f"Get-FileHash {package} -Algorithm SHA256",
                  "```",
                  "",
                  (f"The hash must equal the one for `{package}` in `SHA256SUMS-windows` on this "
                   "page. Letter case does not matter.")]
    return "\n".join([LABEL_MARKER, "### Download signatures", "", *lines])


def verify_release(directory: Path, version: str, config: Config) -> str:
    """The publication gate. Return the label that the release page carries, or raise."""
    assets = release_assets(version)
    names = {path.name for path in directory.iterdir()}
    unexpected = sorted(names - set(assets) - set(signature_names(version)))
    require(not unexpected, f"unexpected release files: {', '.join(unexpected)}")
    check_assets(directory, assets)
    verify_manifest(directory, version, assets, config)
    # The Windows build job already checked the certificate chain; only Windows can do that.
    authenticode.check_package(
        directory / gates.binary_package_names(version)["windows"],
        config.publishers_for(version), windows=False)
    return release_label(version, config)


def labelled_notes(notes: bytes, label: str) -> bytes:
    """Replace an earlier label, so that labelling twice gives the same page."""
    body = notes.decode("utf-8").split(LABEL_MARKER, 1)[0].rstrip()
    result = f"{body}\n\n{label}\n".encode("utf-8")
    release_notes.validate_body(result)
    return result


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    for name in ("sign", "verify", "label"):
        command = commands.add_parser(name)
        command.add_argument("--version", required=True)
        command.add_argument("--config", type=Path, default=CONFIG)
        if name == "label":
            command.add_argument("--notes", type=Path, required=True, help="release notes to label")
            command.add_argument("--output", type=Path, required=True)
        else:
            command.add_argument("--dir", type=Path, required=True,
                                 help="directory with every release asset")
    args = parser.parse_args(argv)
    try:
        config = load_config(args.config)
        if args.command == "sign":
            signed = sign_release(args.dir, args.version, config, os.environ)
            print(f"release signing: {'signed' if signed else 'no key is configured; unsigned'}")
        elif args.command == "verify":
            print(verify_release(args.dir, args.version, config))
        else:
            args.output.write_bytes(labelled_notes(
                args.notes.read_bytes(), release_label(args.version, config)))
    except (OSError, ValueError) as exc:
        print(f"release signing: FAIL: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
