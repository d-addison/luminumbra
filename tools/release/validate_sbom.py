#!/usr/bin/env python3
"""Validate the Luminumbra SPDX 2.3 file-inventory profile and exact tar contents."""

from __future__ import annotations

import argparse
import hashlib
import json
import re
import sys
import tarfile
from pathlib import Path

from generate_sbom import (archive_inventory, canonical_text, creation_time, document_namespace,
                           make_document, package_sha256, valid_path, validate_created)
from validate_release_gates import open_regular_file, parse_json


SCHEMA = Path(__file__).with_name("spdx") / "spdx-2.3.schema.json"
SCHEMA_SHA256 = "239208b7ac287b3cf5d9a9af23f9d69863971102a5e1587a27a398b43490b89b"
# Binary sidecars are inventories, not payloads: cap each read/JSON parse at 16 MiB.
BINARY_SBOM_LIMIT = 16 * 1024 * 1024


def require(condition: bool, message: str) -> None:
    if not condition:
        raise ValueError(message)


def validate_schema(document: dict) -> None:
    # Imported only for the explicit release validator, never by ordinary tests.
    try:
        from jsonschema import Draft7Validator
    except ImportError as exc:
        raise ValueError("install tools/release/requirements-sbom.txt to validate the SPDX schema") from exc
    data = SCHEMA.read_bytes()
    require(hashlib.sha256(data).hexdigest() == SCHEMA_SHA256, "pinned SPDX schema checksum mismatch")
    schema = json.loads(data)
    Draft7Validator.check_schema(schema)
    errors = list(Draft7Validator(schema).iter_errors(document))
    if errors:
        error = errors[0]
        raise ValueError(f"SPDX schema: {'/'.join(map(str, error.absolute_path))}: {error.message}")


def validate_semantics(document: dict) -> None:
    """Check this generator's single-package profile beyond JSON Schema."""
    require(document["spdxVersion"] == "SPDX-2.3", "expected SPDX-2.3")
    require(document["dataLicense"] == "CC0-1.0", "expected CC0-1.0 dataLicense")
    require(document["SPDXID"] == "SPDXRef-DOCUMENT", "invalid document SPDXID")
    validate_created(document["creationInfo"]["created"])
    creators = document["creationInfo"]["creators"]
    require(bool(creators) and all(re.fullmatch(r"(?:Tool|Person|Organization): [^\r\n]+", item)
                                 for item in creators), "invalid creators")
    require(len(document["packages"]) == 1, "expected one inventoried package")
    package = document["packages"][0]
    require(package["filesAnalyzed"] is True, "expected filesAnalyzed=true")
    for item in (document["name"], package["name"], package["versionInfo"]):
        require(bool(item.strip()) and not any(ord(char) < 32 for char in item), "invalid name/version")
    require(document["name"] == f"{package['name']}-{package['versionInfo']}", "package/document name mismatch")
    require(package["downloadLocation"] == "NOASSERTION", "unexpected downloadLocation")
    require(package["licenseDeclared"] == "MIT", "unexpected project license declaration")
    require(package["licenseConcluded"] == "NOASSERTION"
            and package["copyrightText"] == "NOASSERTION", "unexpected package audit assertion")
    require(package.get("licenseInfoFromFiles", ["NOASSERTION"]) == ["NOASSERTION"],
            "unexpected package file-license assertion")
    require(not any(document.get(key) for key in ("snippets", "externalDocumentRefs", "hasExtractedLicensingInfos")),
            "unsupported content outside the file-inventory profile")

    ids = [document["SPDXID"], package["SPDXID"]]
    names, file_sha1s = set(), []
    for item in document["files"]:
        ids.append(item["SPDXID"])
        require(item["fileName"].startswith("./"), "fileName must start with ./")
        name = valid_path(item["fileName"][2:])
        require(name not in names, f"duplicate fileName: {name}")
        names.add(name)
        algorithms = [checksum["algorithm"] for checksum in item["checksums"]]
        require(sorted(algorithms) == ["SHA1", "SHA256"], f"expected one SHA1 and SHA256: {name}")
        for checksum in item["checksums"]:
            length = 40 if checksum["algorithm"] == "SHA1" else 64
            require(re.fullmatch(rf"[0-9a-f]{{{length}}}", checksum["checksumValue"]) is not None,
                    f"invalid {checksum['algorithm']} checksum: {name}")
            if checksum["algorithm"] == "SHA1":
                file_sha1s.append(checksum["checksumValue"])
        require(item["licenseConcluded"] == "NOASSERTION" and item["copyrightText"] == "NOASSERTION",
                f"unexpected file audit assertion: {name}")
        require(item.get("licenseInfoInFiles", ["NOASSERTION"]) == ["NOASSERTION"],
                f"unexpected file-license assertion: {name}")

    require(len(ids) == len(set(ids)), "duplicate SPDXID")
    require(all(re.fullmatch(r"SPDXRef-[A-Za-z0-9.-]+", item) for item in ids), "invalid SPDXID")
    expected = {(document["SPDXID"], "DESCRIBES", package["SPDXID"])}
    expected.update((package["SPDXID"], "CONTAINS", item["SPDXID"]) for item in document["files"])
    relationships = [(item["spdxElementId"], item["relationshipType"], item["relatedSpdxElement"])
                     for item in document["relationships"]]
    require(len(relationships) == len(set(relationships)), "duplicate relationship")
    require(all(source in ids and target in ids for source, _, target in relationships), "dangling relationship")
    require(set(relationships) == expected, "expected DOCUMENT DESCRIBES package and CONTAINS every file")

    verification = package.get("packageVerificationCode", {})
    require(not verification.get("packageVerificationCodeExcludedFiles"), "external SBOM must not exclude package files")
    digest = hashlib.sha1("".join(sorted(file_sha1s)).encode("ascii"), usedforsecurity=False).hexdigest()
    require(verification.get("packageVerificationCodeValue") == digest, "incorrect or missing packageVerificationCode")
    require(document["documentNamespace"] == document_namespace(document), "document namespace does not match content")


def validate_archive(document: dict, archive: Path) -> None:
    actual = {name: {item["algorithm"]: item["checksumValue"] for item in hashes}
              for name, hashes in archive_inventory(archive).items()}
    declared = {item["fileName"][2:]: {checksum["algorithm"]: checksum["checksumValue"]
                                     for checksum in item["checksums"]}
                for item in document["files"]}
    require(actual.keys() == declared.keys(), "archive/SBOM member set mismatch")
    for name in actual:
        require(actual[name] == declared[name], f"archive/SBOM checksum mismatch: {name}")


def no_duplicate_keys(pairs: list[tuple]) -> dict:
    result = {}
    for key, value in pairs:
        require(key not in result, f"duplicate JSON key: {key}")
        result[key] = value
    return result


def validate_reproduction(document: dict, archive: Path, epoch: str,
                          package_name: str, package_version: str) -> None:
    """Require the exact regeneration, using the caller's package identity, never the document's."""
    validate_identity(document, package_name, package_version)
    created, comment = creation_time(None, epoch)
    regenerated = make_document(archive_inventory(archive), package_name, package_version, created, comment)
    require(document == regenerated,
            "inventory is not the reproducible regeneration for the source epoch "
            "(archive/SBOM or metadata mismatch)")


def validate_identity(document: dict, package_name: str, package_version: str) -> None:
    """Match the inventory to a platform/source identity supplied independently by the caller."""
    require(len(document["packages"]) == 1, "expected one inventoried package")
    package = document["packages"][0]
    require(package["name"] == package_name,
            f"package name mismatch: inventory has {package['name']!r}, expected {package_name!r}")
    require(package["versionInfo"] == package_version,
            f"package version mismatch: inventory has {package['versionInfo']!r}, expected {package_version!r}")
    expected_name = f"{package_name}-{package_version}"
    require(document["name"] == expected_name,
            f"document name mismatch: inventory has {document['name']!r}, expected {expected_name!r}")


def validate_package_binding(document: dict, package_path: Path,
                             package_name: str, package_version: str) -> None:
    """Bind the inventory to the caller's package identity and independently hashed bytes."""
    require(len(document["packages"]) == 1, "expected one inventoried package")
    package = document["packages"][0]
    require(package["name"] == package_name,
            f"package name mismatch: inventory has {package['name']!r}, expected {package_name!r}")
    require(package["versionInfo"] == package_version,
            f"package version mismatch: inventory has {package['versionInfo']!r}, expected {package_version!r}")
    require(document["name"] == f"{package_name}-{package_version}", "document name mismatch")
    require(bool(document["files"]), "expected a non-empty file inventory")
    require(package.get("packageFileName") == package_path.name,
            f"packageFileName mismatch: expected {package_path.name!r}")
    require(package.get("checksums") == [{"algorithm": "SHA256",
                                         "checksumValue": package_sha256(package_path)}],
            "package checksum mismatch: expected exactly one SHA256 of the downloaded package")


def validate_binary_checksum(document: dict, digest: str) -> None:
    """Check an archive checksum when supplied; staged inventories normally omit it.

    The mandatory archive binding is the attestation subject's SHA256, checked by
    verify_release.py. packageVerificationCode instead hashes the inventory's SHA1s.
    """
    require(re.fullmatch(r"[0-9a-f]{64}", digest) is not None, "invalid package SHA256")
    package = document["packages"][0]
    if "checksums" in package:
        hashes = [item["checksumValue"] for item in package["checksums"] if item["algorithm"] == "SHA256"]
        require(hashes == [digest], "package SHA256 does not match downloaded package")


def read_binary_sbom(path: Path) -> tuple[bytes, dict]:
    """Read and parse one bounded, regular sidecar through its verified descriptor."""
    with open_regular_file(path) as (stream, info):
        require(info.st_size <= BINARY_SBOM_LIMIT, "binary SBOM exceeds size limit")
        raw = stream.read(info.st_size + 1)
        require(len(raw) == info.st_size, "binary SBOM size changed during read")
    document = parse_json(raw, BINARY_SBOM_LIMIT)
    require(isinstance(document, dict), "binary SBOM must be a JSON object")
    return raw, document


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("sbom", type=Path)
    parser.add_argument("--archive", type=Path, help="exact source tar/tar.gz to attest")
    parser.add_argument("--source-date-epoch",
                        help="tagged commit's committer timestamp (nonnegative integer)")
    parser.add_argument("--package", type=Path, help="released binary package to bind to the inventory")
    parser.add_argument("--binary", action="store_true", help="validate an attested staged binary inventory")
    parser.add_argument("--package-sha256", help="SHA256 of the downloaded binary package")
    parser.add_argument("--package-name",
                        help="expected package name, supplied independently of the inventory "
                             "(luminumbra-source for the source release)")
    parser.add_argument("--package-version",
                        help="expected package version, derived from the release tag without its leading v")
    args = parser.parse_args(argv)
    required = (["archive", "source_date_epoch"] if args.package is None and not args.binary else [])
    required += ["package_name", "package_version"]
    missing = ["--" + name.replace("_", "-") for name in required if getattr(args, name) is None]
    if missing:
        parser.error("the following arguments are required: " + ", ".join(missing))
    if args.package is not None and (args.archive is not None or args.source_date_epoch is not None):
        parser.error("--package is mutually exclusive with --archive and --source-date-epoch")
    if args.binary:
        if args.archive is not None or args.source_date_epoch is not None:
            parser.error("--binary cannot be combined with --archive or --source-date-epoch")
        if args.package_sha256 is None and args.package is None:
            parser.error("--binary requires --package-sha256 or --package")
    elif args.package_sha256 is not None:
        parser.error("--package-sha256 requires --binary")
    try:
        if args.binary or args.package is not None:
            raw, document = read_binary_sbom(args.sbom)
        else:
            raw = args.sbom.read_bytes()
            document = json.loads(raw.decode("utf-8"), object_pairs_hook=no_duplicate_keys)
        require(raw == canonical_text(document).encode("utf-8"), "SBOM bytes are not canonical JSON")
        validate_schema(document)
        validate_semantics(document)
        if args.package is not None:
            validate_package_binding(document, args.package, args.package_name, args.package_version)
        elif args.binary:
            validate_identity(document, args.package_name, args.package_version)
            validate_binary_checksum(document, args.package_sha256)
        else:
            # Exact regeneration also checks all archive members and both file digests in one read.
            validate_reproduction(document, args.archive, args.source_date_epoch,
                                  args.package_name, args.package_version)
    except (OSError, ValueError, OverflowError, KeyError, TypeError, tarfile.TarError) as exc:
        print(f"SBOM validation: FAIL - {exc}", file=sys.stderr)
        return 1
    detail = (f"{len(document['files'])} inventory files, package identity and SHA256 binding"
              if args.package is not None or args.binary else
              f"{len(document['files'])} archive files, source epoch reproduction check")
    print(f"SBOM validation: PASS - SPDX 2.3 schema, inventory semantics, {detail}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
