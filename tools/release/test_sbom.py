#!/usr/bin/env python3
"""Offline SBOM regressions; Git operations are confined to temporary fixtures."""

from __future__ import annotations

import copy
import datetime as dt
import hashlib
import io
import json
import os
import stat
import subprocess
import sys
import tarfile
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools/ci"))
from fault_paths import same_path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import generate_sbom as generator
import validate_sbom as validator


CREATED = "2026-09-07T12:34:56Z"
SCRIPT = Path(generator.__file__).resolve()


def fixture_environment() -> dict[str, str]:
    # Parent Git overrides must never redirect fixture commits/index writes.
    return {key: value for key, value in os.environ.items() if not key.startswith("GIT_")}


def fixture_document() -> dict:
    inventory = {name: generator.checksums(io.BytesIO(data))
                 for name, data in {"pkg/a.txt": b"same", "pkg/b.txt": b"same", "pkg/c.bin": b"\0\xff"}.items()}
    return generator.make_document(inventory, "luminumbra-source", "1.2.3", CREATED, "Test timestamp.")


def write_archive(path: Path, entries: list[tuple[str, bytes | None]], member_type: bytes | None = None) -> None:
    with tarfile.open(path, "w:gz") as archive:
        for name, data in entries:
            member = tarfile.TarInfo(name)
            member.type = member_type or (tarfile.DIRTYPE if data is None else tarfile.REGTYPE)
            member.size = len(data) if data is not None and member.isfile() else 0
            member.linkname = "elsewhere" if member.issym() or member.islnk() else ""
            archive.addfile(member, io.BytesIO(data) if data is not None and member.isfile() else None)


class DocumentTests(unittest.TestCase):
    def test_source_document_bytes_stay_identical_without_package_binding(self):
        raw = generator.canonical_text(fixture_document()).encode("utf-8")
        self.assertEqual(hashlib.sha256(raw).hexdigest(),
                         "ca430d4d0e01700537df2d28bee5973786374853b7ef2bf68ae9eeb3c4688fa4")

    def test_streaming_hashes_cover_all_file_bytes(self):
        data = bytes(range(256)) * 10000
        self.assertEqual(generator.checksums(io.BytesIO(data)), [
            {"algorithm": "SHA1", "checksumValue": hashlib.sha1(data).hexdigest()},
            {"algorithm": "SHA256", "checksumValue": hashlib.sha256(data).hexdigest()}])

    def test_required_fields_and_independent_hashes(self):
        document = fixture_document()
        self.assertEqual(document["creationInfo"]["created"], CREATED)
        file_sha1s = []
        payloads = {"./pkg/a.txt": b"same", "./pkg/b.txt": b"same", "./pkg/c.bin": b"\0\xff"}
        for item in document["files"]:
            expected = payloads[item["fileName"]]
            digests = {entry["algorithm"]: entry["checksumValue"] for entry in item["checksums"]}
            self.assertEqual(digests, {"SHA1": hashlib.sha1(expected).hexdigest(),
                                       "SHA256": hashlib.sha256(expected).hexdigest()})
            file_sha1s.append(digests["SHA1"])
            self.assertEqual(item["licenseInfoInFiles"], ["NOASSERTION"])
        expected = hashlib.sha1("".join(sorted(file_sha1s)).encode("ascii")).hexdigest()
        self.assertEqual(document["packages"][0]["packageVerificationCode"],
                         {"packageVerificationCodeValue": expected})
        self.assertNotEqual(expected, hashlib.sha1("".join(sorted(set(file_sha1s))).encode("ascii")).hexdigest())
        validator.validate_semantics(document)

    def test_namespace_changes_with_content_profile_metadata_and_time(self):
        original = fixture_document()
        for field in ("bytes", "name", "version", "created", "creator", "comment", "path"):
            changed = copy.deepcopy(original)
            if field == "bytes":
                changed["files"][0]["checksums"][1]["checksumValue"] = "0" * 64
            elif field in ("name", "version"):
                changed["packages"][0]["name" if field == "name" else "versionInfo"] += "-linux"
            elif field == "created":
                changed["creationInfo"]["created"] = "2026-09-08T12:34:56Z"
            elif field == "creator":
                changed["creationInfo"]["creators"] = ["Tool: updated-generator"]
            elif field == "comment":
                changed["comment"] += " Updated metadata."
            else:
                changed["files"][0]["fileName"] += ".renamed"
            with self.subTest(field=field):
                self.assertNotEqual(generator.document_namespace(changed), original["documentNamespace"])
        body = {key: value for key, value in original.items() if key != "documentNamespace"}
        independent_hash = hashlib.sha256(json.dumps(body, sort_keys=True, separators=(",", ":"),
                                                    ensure_ascii=True).encode("ascii")).hexdigest()
        self.assertTrue(original["documentNamespace"].endswith("/" + independent_hash))
        inventory = {"a": generator.checksums(io.BytesIO(b"same"))}
        profiles = [generator.make_document(inventory, name, "1.2.3", CREATED, "Same timestamp.")
                    for name in ("luminumbra-source", "luminumbra-linux", "luminumbra-windows")]
        self.assertEqual(len({item["documentNamespace"] for item in profiles}), 3)

    def test_created_validation_and_epoch_convention(self):
        for bad in ("2026-9-07T12:34:56Z", "2026-02-30T12:34:56Z", "2026-09-07T12:34:56+00:00",
                    "2026-09-07T12:34:56.000Z", "2026-09-07T24:34:56Z", ""):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                generator.validate_created(bad)
        with patch.dict(os.environ, {"SOURCE_DATE_EPOCH": "0"}):
            created, comment = generator.creation_time(None)
            self.assertEqual(created, "1970-01-01T00:00:00Z")
            self.assertIn("committer timestamp", comment)
            self.assertEqual(generator.creation_time(CREATED)[0], CREATED)
        for bad in ("-1", "1.5", "", "not-a-date", "9" * 100):
            with self.subTest(bad=bad), patch.dict(os.environ, {"SOURCE_DATE_EPOCH": bad}):
                with self.assertRaises((ValueError, OverflowError, OSError)):
                    generator.creation_time(None)
        with patch.dict(os.environ, {}, clear=True):
            before = dt.datetime.now(dt.timezone.utc).replace(microsecond=0)
            created, comment = generator.creation_time(None)
            after = dt.datetime.now(dt.timezone.utc)
            parsed = dt.datetime.fromisoformat(created.replace("Z", "+00:00"))
            self.assertLessEqual(before, parsed)
            self.assertLessEqual(parsed, after)
            self.assertIn("wall clock", comment)

    def test_creation_time_explicit_epoch_and_environment_precedence(self):
        with patch.dict(os.environ, {"SOURCE_DATE_EPOCH": "invalid"}):
            self.assertEqual(generator.creation_time(CREATED, "also-invalid"),
                             (CREATED, "Creation timestamp explicitly supplied with --created."))
            created, comment = generator.creation_time(None, "0")
            self.assertEqual(created, "1970-01-01T00:00:00Z")
            self.assertIn("SOURCE_DATE_EPOCH", comment)
            for bad in ("-1", "+1", "1.5", "", " 0", "0\n", "invalid", "9" * 100):
                with self.subTest(epoch=bad), self.assertRaises((ValueError, OverflowError, OSError)):
                    generator.creation_time(None, bad)
        with patch.dict(os.environ, {"SOURCE_DATE_EPOCH": "1"}):
            self.assertEqual(generator.creation_time(None, None), generator.creation_time(None, "1"))

    def test_reproduction_rejects_metadata_inventory_and_namespace_changes(self):
        epoch = str(int(dt.datetime.fromisoformat(CREATED.replace("Z", "+00:00")).timestamp()))
        original = fixture_document()
        original["creationInfo"]["created"], original["creationInfo"]["comment"] = generator.creation_time(None, epoch)
        original["documentNamespace"] = generator.document_namespace(original)
        with tempfile.TemporaryDirectory() as temp:
            archive = Path(temp) / "source.tar.gz"
            write_archive(archive, [("pkg/a.txt", b"same"), ("pkg/b.txt", b"same"), ("pkg/c.bin", b"\0\xff")])
            validator.validate_reproduction(original, archive, epoch, "luminumbra-source", "1.2.3")
            with self.assertRaisesRegex(ValueError, "not the reproducible regeneration for the source epoch"):
                validator.validate_reproduction(original, archive, str(int(epoch) + 1),
                                                "luminumbra-source", "1.2.3")
            mutations = {
                "package checksum": lambda d: d["packages"][0].update(
                    packageFileName=archive.name,
                    checksums=[{"algorithm": "SHA256", "checksumValue": generator.package_sha256(archive)}]),
                "created": lambda d: d["creationInfo"].update(created="1970-01-01T00:00:00Z"),
                "comment": lambda d: d["creationInfo"].update(comment="Foreign convention."),
                "digest": lambda d: d["files"][0]["checksums"][0].update(checksumValue="0" * 40),
                "extra": lambda d: d.update(extra="metadata"),
                "reordered": lambda d: d["files"].reverse(),
                "namespace": lambda d: d.update(documentNamespace="https://example.org/foreign"),
            }
            for label, mutate in mutations.items():
                changed = copy.deepcopy(original)
                mutate(changed)
                sha1s = [c["checksumValue"] for f in changed["files"] for c in f["checksums"]
                         if c["algorithm"] == "SHA1"]
                changed["packages"][0]["packageVerificationCode"]["packageVerificationCodeValue"] = hashlib.sha1(
                    "".join(sorted(sha1s)).encode("ascii"), usedforsecurity=False).hexdigest()
                if label != "namespace":
                    changed["documentNamespace"] = generator.document_namespace(changed)
                with self.subTest(label=label), self.assertRaisesRegex(
                        ValueError, "not the reproducible regeneration for the source epoch"):
                    validator.validate_reproduction(changed, archive, epoch, "luminumbra-source", "1.2.3")
            for packages in ([], [original["packages"][0]] * 2):
                changed = copy.deepcopy(original)
                changed["packages"] = packages
                with self.subTest(packages=len(packages)), self.assertRaisesRegex(ValueError, "expected one"):
                    validator.validate_reproduction(changed, archive, epoch, "luminumbra-source", "1.2.3")

    def test_reproduction_binds_package_identity_to_supplied_values(self):
        epoch = str(int(dt.datetime.fromisoformat(CREATED.replace("Z", "+00:00")).timestamp()))
        created, comment = generator.creation_time(None, epoch)
        entries = [("pkg/a.txt", b"same"), ("pkg/b.txt", b"same"), ("pkg/c.bin", b"\0\xff")]
        with tempfile.TemporaryDirectory() as temp:
            archive = Path(temp) / "source.tar.gz"
            write_archive(archive, entries)
            inventory = generator.archive_inventory(archive)
            true_name, true_version = "luminumbra-source", "1.2.3"
            honest = generator.make_document(inventory, true_name, true_version, created, comment)
            validator.validate_reproduction(honest, archive, epoch, true_name, true_version)
            # A coordinated rewrite regenerates name, version, document name and namespace together,
            # so it is a valid, self-consistent document that only the supplied identity can refute.
            for label, (name, version), field in (
                    ("name", ("luminumbra-foreign", true_version), "package name"),
                    ("version", (true_name, "9.9.9"), "package version"),
                    ("both", ("luminumbra-foreign", "9.9.9"), "package name")):
                forged = generator.make_document(inventory, name, version, created, comment)
                validator.validate_semantics(forged)
                validator.validate_reproduction(forged, archive, epoch, name, version)
                self.assertNotEqual(forged["documentNamespace"], honest["documentNamespace"])
                with self.subTest(label=label), self.assertRaisesRegex(ValueError, f"{field} mismatch"):
                    validator.validate_reproduction(forged, archive, epoch, true_name, true_version)
            changed = copy.deepcopy(honest)
            changed["name"] = "foreign-document"
            changed["documentNamespace"] = generator.document_namespace(changed)
            with self.assertRaisesRegex(ValueError, "document name mismatch"):
                validator.validate_reproduction(changed, archive, epoch, true_name, true_version)

    def test_semantics_reject_original_defects_and_corruptions(self):
        mutations = {
            "missing created": lambda d: d["creationInfo"].pop("created"),
            "missing SHA1": lambda d: d["files"][0]["checksums"].pop(0),
            "missing package code": lambda d: d["packages"][0].pop("packageVerificationCode"),
            "wrong package code": lambda d: d["packages"][0]["packageVerificationCode"].update(packageVerificationCodeValue="0" * 40),
            "duplicate ID": lambda d: d["files"][0].update(SPDXID=d["files"][1]["SPDXID"]),
            "duplicate path": lambda d: d["files"][0].update(fileName=d["files"][1]["fileName"]),
            "dangling relationship": lambda d: d["relationships"][1].update(relatedSpdxElement="SPDXRef-Missing"),
            "missing describes": lambda d: d["relationships"].pop(0),
            "missing contains": lambda d: d["relationships"].pop(),
            "duplicate relationship": lambda d: d["relationships"].append(d["relationships"][0]),
            "invalid digest": lambda d: d["files"][0]["checksums"][0].update(checksumValue="G" * 40),
            "duplicate digest algorithm": lambda d: d["files"][0]["checksums"].append(d["files"][0]["checksums"][0]),
            "excluded file": lambda d: d["packages"][0]["packageVerificationCode"].update(packageVerificationCodeExcludedFiles=["pkg/a.txt"]),
            "old namespace": lambda d: d.update(documentNamespace="https://github.com/d-addison/luminumbra/sbom/1.2.3"),
            "path traversal": lambda d: d["files"][0].update(fileName="./../a.txt"),
        }
        for name, mutation in mutations.items():
            document = fixture_document()
            mutation(document)
            # Avoid a stale namespace masking the intended semantic defect.
            if name != "old namespace":
                document["documentNamespace"] = generator.document_namespace(document)
            with self.subTest(name=name), self.assertRaises((ValueError, KeyError)):
                validator.validate_semantics(document)

    def test_optional_license_info_omission_means_noassertion(self):
        document = fixture_document()
        for item in document["files"]:
            item.pop("licenseInfoInFiles")
        document["packages"][0].pop("licenseInfoFromFiles")
        document["documentNamespace"] = generator.document_namespace(document)
        validator.validate_semantics(document)

    def test_duplicate_json_keys_rejected(self):
        with self.assertRaisesRegex(ValueError, "duplicate JSON key"):
            json.loads('{"name": "first", "name": "second"}', object_pairs_hook=validator.no_duplicate_keys)


class SbomFixture(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        # Windows temp paths may use an 8.3 alias; match root_inventory canonicalization.
        self.base = Path(self.temp.name).resolve()
        self.root = self.base / "stage"
        self.root.mkdir()
        (self.root / "a.txt").write_bytes(b"hello\r\n")
        self.output = self.base / "inventory.json"

    def cli(self, *args, success=True):
        env = dict(fixture_environment(), SOURCE_DATE_EPOCH="1788784496")
        result = subprocess.run([sys.executable, str(SCRIPT), "--name", "luminumbra-source",
                                 "--version", "1.2.3", "--output", str(self.output), *map(str, args)],
                                capture_output=True, text=True, env=env)
        self.assertEqual(result.returncode, 0 if success else 1, result.stderr)
        return result


class InputTests(SbomFixture):
    def test_package_file_cli_adds_binding_and_preserves_unbound_output(self):
        package = self.base / "released package.zip"
        data = b"package bytes" * 200000
        package.write_bytes(data)
        self.cli("--root", self.root)
        unbound = self.output.read_bytes()
        self.cli("--root", self.root, "--package-file", package)
        document = json.loads(self.output.read_bytes())
        self.assertEqual(document["packages"][0]["packageFileName"], package.name)
        self.assertEqual(document["packages"][0]["checksums"], [
            {"algorithm": "SHA256", "checksumValue": hashlib.sha256(data).hexdigest()}])
        validator.validate_semantics(document)
        self.assertNotEqual(document["documentNamespace"], json.loads(unbound)["documentNamespace"])
        self.cli("--root", self.root)
        self.assertEqual(self.output.read_bytes(), unbound)

    def test_invalid_package_file_cli_fails_before_output(self):
        for package in (self.base / "missing.zip", self.root):
            with self.subTest(package=package):
                failed = self.cli("--root", self.root, "--package-file", package, success=False)
                self.assertIn("SBOM: FAIL -", failed.stderr)
                self.assertFalse(self.output.exists())
        self.output.write_bytes(b"released bytes")
        failed = self.cli("--root", self.root, "--package-file", self.output, success=False)
        self.assertIn("must not replace the package file", failed.stderr)
        self.assertEqual(self.output.read_bytes(), b"released bytes")
        package = self.base / "package.zip"
        package.hardlink_to(self.output)
        failed = self.cli("--root", self.root, "--package-file", package, success=False)
        self.assertIn("must not replace the package file", failed.stderr)
        self.assertEqual(package.read_bytes(), b"released bytes")

    def test_package_file_rejects_links_reparse_points_and_special_files(self):
        package = self.base / "package.zip"
        package.write_bytes(b"bytes")
        for mode, attributes in ((stat.S_IFLNK, 0), (stat.S_IFIFO, 0), (stat.S_IFDIR, 0),
                                 (stat.S_IFREG, stat.FILE_ATTRIBUTE_REPARSE_POINT)):
            metadata = SimpleNamespace(st_mode=mode, st_file_attributes=attributes)
            with self.subTest(mode=mode, attributes=attributes), patch.object(Path, "lstat", return_value=metadata):
                with self.assertRaisesRegex(ValueError, "unsupported package file"):
                    generator.package_sha256(package)
        # Exercise the CLI failure path without relying on Windows symlink privileges.
        original_lstat = Path.lstat

        def link_metadata(path, *args, **kwargs):
            if same_path(path, package):
                return SimpleNamespace(st_mode=stat.S_IFLNK, st_file_attributes=0)
            return original_lstat(path, *args, **kwargs)

        with patch.object(sys, "argv", [str(SCRIPT), "--root", str(self.root), "--name", "binary",
                                       "--version", "1", "--output", str(self.output),
                                       "--package-file", str(package)]), \
                patch.object(Path, "lstat", new=link_metadata), \
                patch("sys.stderr", new_callable=io.StringIO) as error:
            self.assertEqual(generator.main(), 1)
            self.assertIn("SBOM: FAIL - unsupported package file", error.getvalue())
        self.assertFalse(self.output.exists())

    def test_package_hash_refuses_open_read_and_identity_failures(self):
        package = self.base / "package.zip"
        package.write_bytes(b"bytes")
        info = package.stat()
        for changed in (SimpleNamespace(st_mode=info.st_mode, st_dev=info.st_dev, st_ino=info.st_ino + 1),
                        SimpleNamespace(st_mode=stat.S_IFIFO),
                        SimpleNamespace(st_mode=stat.S_IFREG, st_file_attributes=stat.FILE_ATTRIBUTE_REPARSE_POINT)):
            with self.subTest(opened=changed), patch.object(os, "fstat", return_value=changed):
                with self.assertRaisesRegex(ValueError, "changed while opening"):
                    generator.package_sha256(package)
        for field in ("st_size", "st_mtime_ns", "st_ctime_ns"):
            metadata = {key: getattr(info, key) for key in ("st_size", "st_mtime_ns", "st_ctime_ns")}
            metadata[field] += 1
            with self.subTest(field=field), patch.object(os, "fstat", side_effect=[info, SimpleNamespace(**metadata)]):
                with self.assertRaisesRegex(ValueError, "changed while hashing"):
                    generator.package_sha256(package)
        with patch.object(os, "open", side_effect=PermissionError("denied")):
            with self.assertRaises(PermissionError):
                generator.package_sha256(package)
        original_fdopen = os.fdopen
        for failure in ("partial", "read error"):
            def changed_stream(fd, mode):
                stream = original_fdopen(fd, mode)
                if failure == "partial":
                    stream.read = lambda size: b""
                else:
                    def read_error(size):
                        raise OSError("read failed")
                    stream.read = read_error
                return stream
            with self.subTest(failure=failure), patch.object(os, "fdopen", side_effect=changed_stream):
                with self.assertRaisesRegex((ValueError, OSError), "truncated|read failed"):
                    generator.package_sha256(package)
        package.write_bytes(b"")
        self.assertEqual(generator.package_sha256(package), hashlib.sha256(b"").hexdigest())

    def test_cli_reproducibility_and_actual_staged_bytes(self):
        self.cli("--root", self.root)
        first = self.output.read_bytes()
        self.assertTrue(first.endswith(b"\n"))
        self.assertNotIn(b"\r\n", first)
        self.cli("--root", self.root)
        self.assertEqual(self.output.read_bytes(), first)
        document = json.loads(first)
        self.assertEqual(generator.canonical_text(document).encode("utf-8"), first)
        self.assertEqual(generator.canonical_text({"z": 1, "a": "雪"}),
                         json.dumps({"z": 1, "a": "雪"}, indent=2, sort_keys=True) + "\n")
        self.assertEqual(document["files"][0]["checksums"][1]["checksumValue"],
                         hashlib.sha256(b"hello\r\n").hexdigest())
        validator.validate_semantics(document)

    def test_output_inside_stage_rejected_before_creation_and_on_rerun(self):
        self.output = self.root / "sbom.json"
        self.cli("--root", self.root, success=False)
        self.assertFalse(self.output.exists())
        self.output.write_bytes(b"old sidecar")
        self.cli("--root", self.root, success=False)
        self.assertEqual(self.output.read_bytes(), b"old sidecar")

    def test_archive_output_overwrite_rejected(self):
        archive = self.base / "source.tar.gz"
        write_archive(archive, [("pkg/a", b"hello")])
        original = archive.read_bytes()
        self.output = archive
        self.cli("--archive", archive, success=False)
        self.assertEqual(archive.read_bytes(), original)

    def test_missing_root_invalid_created_and_incompatible_options(self):
        self.cli("--root", self.base / "missing", success=False)
        self.cli("--root", self.root, "--created", "bad", success=False)
        self.cli("--archive", self.base / "missing.tar", "--tracked", success=False)

    def test_portable_path_validation(self):
        for bad in ("", "/absolute", "../outside", "a/../b", "a/./b", "a//b", "a\\b", "C:/file", "a\nb", "bad\udcff"):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                generator.valid_path(bad)
        self.assertEqual(generator.valid_path("directory/a file-雪.txt"), "directory/a file-雪.txt")

    def test_symlinks_and_special_entries_rejected_without_following(self):
        # Mock metadata so this regression also runs on Windows without symlink privileges.
        original = Path.lstat
        for mode in (0o120777, 0o010600):
            intercepted = []

            def fake_lstat(path, *args, **kwargs):
                if same_path(path, self.root / "a.txt"):
                    intercepted.append(path)
                    info = list(original(path, *args, **kwargs))
                    info[0] = mode
                    return os.stat_result(info)
                return original(path, *args, **kwargs)
            with self.subTest(mode=mode), patch.object(Path, "lstat", fake_lstat):
                with self.assertRaisesRegex(ValueError, "unsupported package entry"):
                    generator.root_inventory(self.root, False, self.output)
                self.assertEqual(intercepted, [self.root / "a.txt"])

    def test_link_detection_with_optional_windows_attributes(self):
        # A synthetic Windows os.stat_result can expose attributes as None.
        for attributes in ({}, {"st_file_attributes": None}, {"st_file_attributes": 0}):
            for mode in (stat.S_IFREG | 0o600, stat.S_IFIFO | 0o600):
                with self.subTest(attributes=attributes, mode=mode):
                    self.assertFalse(generator.is_link(SimpleNamespace(st_mode=mode, **attributes)))
            self.assertTrue(generator.is_link(SimpleNamespace(st_mode=stat.S_IFLNK, **attributes)))
        for mode in (stat.S_IFREG, stat.S_IFDIR):
            self.assertTrue(generator.is_link(SimpleNamespace(
                st_mode=mode, st_file_attributes=stat.FILE_ATTRIBUTE_REPARSE_POINT)))

    def test_windows_junction_attributes_rejected_before_traversal(self):
        junction = self.root / "junction"
        junction.mkdir()
        (junction / "outside.txt").write_bytes(b"must not be inventoried")
        original = Path.lstat
        intercepted = []

        def junction_lstat(path, *args, **kwargs):
            info = original(path, *args, **kwargs)
            if same_path(path, junction):
                intercepted.append(path)
                return SimpleNamespace(st_mode=info.st_mode,
                                       st_file_attributes=stat.FILE_ATTRIBUTE_REPARSE_POINT)
            return info

        # Portable simulation of Windows lstat metadata; no junction privilege needed.
        with patch.object(Path, "lstat", junction_lstat):
            with self.assertRaisesRegex(ValueError, "unsupported package entry.*junction"):
                generator.root_inventory(self.root, False, self.output)
        self.assertEqual(intercepted, [junction])


class ArchiveTests(SbomFixture):
    def test_exact_archive_inventory_and_drift(self):
        archive = self.base / "source.tar.gz"
        entries = [("pkg/", None), ("pkg/b.txt", b"same"), ("pkg/a.txt", b"same"), ("pkg/c.bin", b"\0\xff")]
        write_archive(archive, entries)
        self.cli("--archive", archive)
        document = json.loads(self.output.read_text(encoding="utf-8"))
        # Independent tar enumeration and hashlib calls compare exact archive bytes.
        with tarfile.open(archive) as stream:
            expected = {"./" + member.name: stream.extractfile(member).read()
                        for member in stream if member.isfile()}
        self.assertEqual({item["fileName"] for item in document["files"]}, set(expected))
        for item in document["files"]:
            self.assertEqual(item["checksums"], [
                {"algorithm": "SHA1", "checksumValue": hashlib.sha1(expected[item["fileName"]]).hexdigest()},
                {"algorithm": "SHA256", "checksumValue": hashlib.sha256(expected[item["fileName"]]).hexdigest()}])
        validator.validate_semantics(document)
        validator.validate_archive(document, archive)
        for drift in ([*entries[:-1], ("pkg/c.bin", b"changed")], entries[:-1], [*entries, ("pkg/new", b"new")]):
            write_archive(archive, drift)
            with self.assertRaisesRegex(ValueError, "archive/SBOM"):
                validator.validate_archive(document, archive)

    def test_archive_rejects_unsupported_members_and_aliases(self):
        archive = self.base / "bad.tar.gz"
        for kind in (tarfile.SYMTYPE, tarfile.LNKTYPE, tarfile.FIFOTYPE, tarfile.CHRTYPE):
            write_archive(archive, [("pkg/file", b"data")], kind)
            with self.subTest(kind=kind), self.assertRaisesRegex(ValueError, "unsupported archive entry"):
                generator.archive_inventory(archive)
        for name in ("../escape", "/absolute", "pkg/../file", "pkg\\file", "pkg//file"):
            write_archive(archive, [(name, b"data")])
            with self.subTest(name=name), self.assertRaisesRegex(ValueError, "unsupported package path"):
                generator.archive_inventory(archive)
        write_archive(archive, [("pkg/a", b"one"), ("pkg/a", b"two")])
        with self.assertRaisesRegex(ValueError, "duplicate archive path"):
            generator.archive_inventory(archive)
        for entries in ([('pkg/a', b'file'), ('pkg/a/b', b'child')],
                        [('pkg/a/b', b'child'), ('pkg/a', b'file')]):
            write_archive(archive, entries)
            with self.assertRaisesRegex(ValueError, "file/directory archive path collision"):
                generator.archive_inventory(archive)

    def load_document(self) -> dict:
        return json.loads(self.output.read_text(encoding="utf-8"))

    def test_archive_generation_is_byte_stable_and_code_recomputed_from_tar(self):
        archive = self.base / "source.tar.gz"
        entries = [("pkg/", None), ("pkg/b.txt", b"same"), ("pkg/a.txt", b"same"), ("pkg/c.bin", b"\0\xff")]
        write_archive(archive, entries)
        self.cli("--archive", archive)
        first = self.output.read_bytes()
        self.cli("--archive", archive)
        self.assertEqual(self.output.read_bytes(), first)
        # Re-packing the same members changes container bytes but not the inventory.
        repacked = self.base / "repacked.tar"
        write_archive(repacked, list(reversed(entries)))
        self.assertNotEqual(repacked.read_bytes(), archive.read_bytes())
        self.cli("--archive", repacked)
        self.assertEqual(self.output.read_bytes(), first)
        # The package verification code is recomputed here straight from the tar members.
        with tarfile.open(archive) as stream:
            sha1s = sorted(hashlib.sha1(stream.extractfile(member).read()).hexdigest()
                           for member in stream if member.isfile())
        document = json.loads(first)
        self.assertEqual(document["packages"][0]["packageVerificationCode"]["packageVerificationCodeValue"],
                         hashlib.sha1("".join(sha1s).encode("ascii")).hexdigest())
        self.assertEqual(len(document["files"]), len(sha1s))

    def test_archive_content_or_member_change_changes_document_identity(self):
        archive = self.base / "source.tar.gz"
        write_archive(archive, [("pkg/a.txt", b"same"), ("pkg/b.txt", b"other")])
        self.cli("--archive", archive)
        seen = {self.load_document()["documentNamespace"]}
        variants = {
            "same-size content": [("pkg/a.txt", b"samf"), ("pkg/b.txt", b"other")],
            "renamed member": [("pkg/a.txt", b"same"), ("pkg/c.txt", b"other")],
            "added member": [("pkg/a.txt", b"same"), ("pkg/b.txt", b"other"), ("pkg/c.txt", b"x")],
        }
        for label, entries in variants.items():
            write_archive(archive, entries)
            self.cli("--archive", archive)
            changed = self.load_document()
            with self.subTest(variant=label):
                self.assertNotIn(changed["documentNamespace"], seen)
                seen.add(changed["documentNamespace"])
                validator.validate_semantics(changed)

    def test_archive_validation_rejects_member_and_digest_mismatch_of_equal_size(self):
        archive = self.base / "source.tar.gz"
        entries = [("pkg/a.txt", b"same"), ("pkg/b.txt", b"other")]
        write_archive(archive, entries)
        self.cli("--archive", archive)
        document = self.load_document()
        validator.validate_archive(document, archive)
        write_archive(archive, [("pkg/a.txt", b"samf"), entries[1]])
        with self.assertRaisesRegex(ValueError, "archive/SBOM checksum mismatch: pkg/a.txt"):
            validator.validate_archive(document, archive)
        # Same member count and contents under one different name.
        write_archive(archive, [("pkg/a.txt", b"same"), ("pkg/z.txt", b"other")])
        with self.assertRaisesRegex(ValueError, "archive/SBOM member set mismatch"):
            validator.validate_archive(document, archive)
        # A document whose digests were edited no longer matches the archive.
        write_archive(archive, entries)
        edited = copy.deepcopy(document)
        edited["files"][0]["checksums"][1]["checksumValue"] = "0" * 64
        with self.assertRaisesRegex(ValueError, "archive/SBOM checksum mismatch"):
            validator.validate_archive(edited, archive)

    def test_cli_fails_closed_on_unsupported_archive_entry_and_keeps_old_output(self):
        archive = self.base / "bad.tar.gz"
        self.output.write_bytes(b"old sidecar")
        for kind in (tarfile.SYMTYPE, tarfile.LNKTYPE, tarfile.FIFOTYPE):
            write_archive(archive, [("pkg/ok", b"data"), ("pkg/bad", b"data")], kind)
            with self.subTest(kind=kind):
                result = self.cli("--archive", archive, success=False)
                self.assertIn("unsupported archive entry", result.stderr)
                self.assertEqual(self.output.read_bytes(), b"old sidecar")

    def test_empty_archive_verification_code(self):
        archive = self.base / "empty.tar.gz"
        write_archive(archive, [])
        self.cli("--archive", archive)
        document = json.loads(self.output.read_text(encoding="utf-8"))
        self.assertEqual(document["files"], [])
        self.assertEqual(document["packages"][0]["packageVerificationCode"]["packageVerificationCodeValue"],
                         hashlib.sha1(b"").hexdigest())
        validator.validate_semantics(document)
        validator.validate_archive(document, archive)


class GitArchiveTests(SbomFixture):
    def git(self, *args):
        return subprocess.check_output(["git", "-C", str(self.root), "-c", "core.autocrlf=false",
                                        "-c", "core.eol=lf",
                                        "-c", "core.hooksPath=" + str(self.base / "no-hooks"),
                                        "-c", "commit.gpgsign=false", "-c", "user.name=SBOM Test",
                                        "-c", "user.email=sbom-test@example.invalid", *args],
                                       stderr=subprocess.PIPE, env=fixture_environment())

    def setUp(self):
        super().setUp()
        self.git("init", "-q")
        (self.root / ".gitattributes").write_bytes(b"* text=auto\nexcluded.txt export-ignore\nsubstitute.txt export-subst\n")
        (self.root / "excluded.txt").write_bytes(b"not in archive\n")
        (self.root / "substitute.txt").write_bytes(b"$Format:%H$\n")
        self.git("add", ".")
        self.git("commit", "-qm", "Create archive fixture")

    def test_git_archive_normalization_and_export_attributes(self):
        archive = self.base / "source.tar"
        archive.write_bytes(self.git("archive", "--format=tar", "--prefix=pkg/", "HEAD"))
        self.assertEqual((self.root / "a.txt").read_bytes(), b"hello\r\n")
        self.cli("--archive", archive)
        document = json.loads(self.output.read_text(encoding="utf-8"))
        files = {item["fileName"]: item for item in document["files"]}
        self.assertNotIn("./pkg/excluded.txt", files)
        self.assertEqual(files["./pkg/a.txt"]["checksums"][1]["checksumValue"],
                         hashlib.sha256(b"hello\n").hexdigest())
        commit = self.git("rev-parse", "HEAD").strip() + b"\n"
        self.assertEqual(files["./pkg/substitute.txt"]["checksums"][1]["checksumValue"],
                         hashlib.sha256(commit).hexdigest())
        validator.validate_archive(document, archive)

    def test_git_archive_crlf_bytes_match_inventory(self):
        # Archive applies checkout conversion: Windows native EOL can differ from the blob.
        archive = self.base / "crlf-source.tar"
        archive.write_bytes(self.git("-c", "core.eol=crlf", "archive", "--format=tar",
                                     "--prefix=pkg/", "HEAD"))
        self.assertEqual(self.git("show", "HEAD:a.txt"), b"hello\n")
        with tarfile.open(archive) as stream:
            self.assertEqual(stream.extractfile("pkg/a.txt").read(), b"hello\r\n")
        self.cli("--archive", archive)
        document = json.loads(self.output.read_text(encoding="utf-8"))
        files = {item["fileName"]: item for item in document["files"]}
        self.assertEqual(files["./pkg/a.txt"]["checksums"], [
            {"algorithm": "SHA1", "checksumValue": hashlib.sha1(b"hello\r\n").hexdigest()},
            {"algorithm": "SHA256", "checksumValue": hashlib.sha256(b"hello\r\n").hexdigest()}])
        validator.validate_archive(document, archive)

    def test_tracked_sidecar_reproducibility_and_self_inclusion(self):
        self.output = self.root / "sidecar.json"
        self.cli("--root", self.root, "--tracked")
        first = self.output.read_bytes()
        document = json.loads(first)
        files = {item["fileName"]: item for item in document["files"]}
        self.assertEqual(set(files), {"./.gitattributes", "./a.txt", "./excluded.txt", "./substitute.txt"})
        self.assertEqual(files["./a.txt"]["checksums"][1]["checksumValue"],
                         hashlib.sha256(b"hello\r\n").hexdigest())
        validator.validate_semantics(document)
        self.cli("--root", self.root, "--tracked")
        self.assertEqual(first, self.output.read_bytes())
        self.git("add", "sidecar.json")
        result = self.cli("--root", self.root, "--tracked", success=False)
        self.assertIn("SBOM output must not replace an inventoried file", result.stderr)
        self.assertEqual(first, self.output.read_bytes())

    def test_tracked_root_with_foreign_git_absolute_path(self):
        # Reproduce MSYS Git/native Python disagreement without requiring Windows:
        # Git's absolute path is not a path in Python's filesystem namespace.
        original = subprocess.check_output

        def foreign_top(command, *args, **kwargs):
            if "--show-toplevel" in command:
                return str(self.base / "msys-only-mount" / "stage") + "\n"
            return original(command, *args, **kwargs)

        with patch.object(subprocess, "check_output", foreign_top):
            inventory = generator.root_inventory(self.root, True, self.output)
        self.assertEqual(set(inventory), {".gitattributes", "a.txt", "excluded.txt", "substitute.txt"})
        self.assertEqual(inventory["a.txt"][1]["checksumValue"], hashlib.sha256(b"hello\r\n").hexdigest())

    def test_tracked_subdirectories_and_bare_repository_rejected(self):
        for name in ("nested", "nested with spaces"):
            nested = self.root / name
            nested.mkdir()
            (nested / "child.txt").write_bytes(b"child")
            self.git("add", f"{name}/child.txt")
            with self.subTest(name=name):
                result = self.cli("--root", nested, "--tracked", success=False)
                self.assertIn("--tracked requires the repository root", result.stderr)
                self.assertFalse(self.output.exists())
        bare = self.base / "bare.git"
        self.git("init", "--bare", "-q", str(bare))
        for root in (bare, self.root / ".git"):
            with self.subTest(root=root):
                result = self.cli("--root", root, "--tracked", success=False)
                self.assertIn("--tracked requires the repository root", result.stderr)
                self.assertFalse(self.output.exists())

    def test_tracked_replaced_symlink_and_parent_junction_rejected(self):
        nested = self.root / "nested"
        nested.mkdir()
        tracked = nested / "child.txt"
        tracked.write_bytes(b"tracked bytes")
        self.git("add", "nested/child.txt")
        original = Path.lstat
        for target, mode, attributes in (
                (tracked, stat.S_IFLNK, 0),
                (nested, stat.S_IFDIR, stat.FILE_ATTRIBUTE_REPARSE_POINT)):
            intercepted = []

            def link_lstat(path, *args, **kwargs):
                if same_path(path, target):
                    intercepted.append(path)
                    return SimpleNamespace(st_mode=mode, st_file_attributes=attributes)
                return original(path, *args, **kwargs)

            with self.subTest(target=target), patch.object(Path, "lstat", link_lstat):
                with self.assertRaisesRegex(ValueError, "unsupported package entry"):
                    generator.root_inventory(self.root, True, self.output)
                self.assertEqual(intercepted, [target])

    def test_tracked_gitlink_and_link_modes_rejected(self):
        commit = self.git("rev-parse", "HEAD").strip().decode("ascii")
        self.git("update-index", "--add", "--cacheinfo", f"160000,{commit},submodule")
        with self.assertRaisesRegex(ValueError, "unsupported tracked entry"):
            generator.files_for(self.root.resolve(), True)
        self.git("update-index", "--force-remove", "submodule")
        blob = self.git("rev-parse", "HEAD:a.txt").strip().decode("ascii")
        self.git("update-index", "--add", "--cacheinfo", f"120000,{blob},link")
        with self.assertRaisesRegex(ValueError, "unsupported tracked entry"):
            generator.files_for(self.root.resolve(), True)


class DocumentedCommandTests(unittest.TestCase):
    """The README release commands must pass every option the scripts require."""

    @staticmethod
    def required_options(script: Path) -> set[str]:
        import ast
        required = set()
        for node in ast.walk(ast.parse(script.read_text(encoding="utf-8"))):
            if (isinstance(node, ast.Call) and isinstance(node.func, ast.Attribute)
                    and node.func.attr == "add_argument"
                    and any(k.arg == "required" and isinstance(k.value, ast.Constant) and k.value.value is True
                            for k in node.keywords)):
                required.update(a.value for a in node.args
                                if isinstance(a, ast.Constant) and str(a.value).startswith("--"))
        return required

    @staticmethod
    def documented_commands(readme: Path, script_name: str) -> list[list[str]]:
        import shlex
        commands, pending = [], ""
        for line in readme.read_text(encoding="utf-8").splitlines():
            if line.rstrip().endswith("\\"):
                pending += line.rstrip()[:-1] + " "
                continue
            command, pending = pending + line, ""
            # Only shell invocations count; prose may name the script too.
            if command.lstrip().startswith(("python", '"')) and script_name in command:
                commands.append(shlex.split(command))
        return commands

    def test_readme_commands_pass_required_options(self):
        readme = SCRIPT.with_name("README.md")
        for script in (SCRIPT, SCRIPT.with_name("validate_sbom.py")):
            required = self.required_options(script)
            commands = self.documented_commands(readme, script.name)
            with self.subTest(script=script.name):
                self.assertTrue(commands, f"README documents no {script.name} command")
                for argv in commands:
                    missing = sorted(o for o in required
                                     if not any(a == o or a.startswith(o + "=") for a in argv))
                    self.assertEqual(missing, [], f"README {script.name} command lacks {missing}")


if __name__ == "__main__":
    unittest.main()
