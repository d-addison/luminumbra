#!/usr/bin/env python3
"""Offline regressions for verify_release.py using a fake Runner; no network or gh calls."""

from __future__ import annotations

import contextlib
import copy
import errno
import gzip
import hashlib
import io
import json
import ntpath
import os
import shutil
import stat
import subprocess
import tarfile
import tempfile
import tracemalloc
import unittest
import sys
from pathlib import Path
from unittest import mock
from typing import Dict, List, Optional, Sequence, Tuple

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools/ci"))
from fault_paths import same_path

# Import from this directory even under `python3 -I`, which drops the script directory from sys.path.
sys.path.insert(0, str(Path(__file__).resolve().parent))
import verify_release as verifier  # noqa: E402
import resolve_release_target as resolver  # noqa: E402
import generate_sbom as generator  # noqa: E402
import validate_sbom as sbom_validator  # noqa: E402
import signing_fixtures as signing  # noqa: E402


REPO = "example-owner/example-repo"
TAG = "v9.9.9"
VERSION = "9.9.9"
COMMIT_EPOCH = "1788784496"
COMMIT = "0123456789abcdef0123456789abcdef01234567"
QUALIFIED = "89abcdef" * 5
RECORD_BLOB = "a" * 40
TAG_OBJECT = "fedcba9876543210fedcba9876543210fedcba98"
ARCHIVE = f"luminumbra-{VERSION}-source.tar.gz"
SPDX = f"luminumbra-{VERSION}-source.spdx.json"
SUMS = "SHA256SUMS"
LINUX_PACKAGE = f"luminumbra-{VERSION}-Linux-x86_64.tar.gz"
WINDOWS_PACKAGE = f"luminumbra-{VERSION}-Windows-AMD64.zip"
LINUX_SPDX = "luminumbra-linux.spdx.json"
WINDOWS_SPDX = "luminumbra-windows.spdx.json"
LINUX_SUMS = "SHA256SUMS-linux"
WINDOWS_SUMS = "SHA256SUMS-windows"
PLATFORM_PACKAGES = {"linux": LINUX_PACKAGE, "windows": WINDOWS_PACKAGE}
PLATFORM_SPDX = {"linux": LINUX_SPDX, "windows": WINDOWS_SPDX}
PLATFORM_SUMS = {"linux": LINUX_SUMS, "windows": WINDOWS_SUMS}
MANIFEST = f"luminumbra-{VERSION}-SHA256SUMS"
SIGNATURE = MANIFEST + ".sig"
CHECK_COUNT = 29
SIGNER = f"https://github.com/{REPO}/.github/workflows/release.yml@refs/tags/{TAG}"
SLSA_PRED = verifier.SLSA_PREDICATE
SIGNER_CHECKS = ("attestation-provenance-archive", "attestation-provenance-spdx",
                 "attestation-provenance-sha256sums", "attestation-sbom")

# Recorded generate_sbom.py --root output, with identity adapted below for each platform/tag.
BINARY_SPDX_FIXTURE = {
    "SPDXID": "SPDXRef-DOCUMENT", "spdxVersion": "SPDX-2.3", "dataLicense": "CC0-1.0",
    "name": "luminumbra-linux-9.9.9",
    "creationInfo": {"comment": "Creation timestamp is the generation wall clock in UTC.",
                     "created": "2026-09-07T12:34:56Z",
                     "creators": ["Tool: luminumbra-generate-sbom-2"]},
    "comment": "File inventory of the supplied package bytes. No dependency resolution or "
               "per-file license audit was performed. MIT is the project's declared license; "
               "bundled third-party files retain their own licenses.",
    "packages": [{"SPDXID": "SPDXRef-Package", "name": "luminumbra-linux", "versionInfo": VERSION,
                  "downloadLocation": "NOASSERTION", "filesAnalyzed": True,
                  "licenseConcluded": "NOASSERTION", "licenseDeclared": "MIT",
                  "licenseInfoFromFiles": ["NOASSERTION"], "copyrightText": "NOASSERTION",
                  "packageVerificationCode": {
                      "packageVerificationCodeValue": "32917fa7bc70d2855d246a4f5ce81f95e5fad291"}}],
    "files": [{"SPDXID": "SPDXRef-File-1", "fileName": "./bin/luminumbra_server_app",
               "checksums": [{"algorithm": "SHA1", "checksumValue": "24b2c127158791df872bbfcb5f71c34ae2c8799b"},
                             {"algorithm": "SHA256", "checksumValue":
                              "a6c12f479dd1b4cc225f316ec635cdda0abcb8bbdd7b115acd4b43b6771235e2"}],
               "copyrightText": "NOASSERTION", "licenseConcluded": "NOASSERTION",
               "licenseInfoInFiles": ["NOASSERTION"]}],
    "relationships": [{"spdxElementId": "SPDXRef-DOCUMENT", "relationshipType": "DESCRIBES",
                       "relatedSpdxElement": "SPDXRef-Package"},
                      {"spdxElementId": "SPDXRef-Package", "relationshipType": "CONTAINS",
                       "relatedSpdxElement": "SPDXRef-File-1"}],
}


def binary_spdx_document(platform, version):
    document = copy.deepcopy(BINARY_SPDX_FIXTURE)
    document["name"] = f"luminumbra-{platform}-{version}"
    document["packages"][0].update(name=f"luminumbra-{platform}", versionInfo=version)
    document["documentNamespace"] = generator.document_namespace(document)
    return document


def certificate(signer: str = SIGNER, source: str = COMMIT, build: str = COMMIT) -> dict:
    """Certificate fields as gh reports them; the digests default to the expected commit."""
    return {"buildSignerURI": signer, "sourceRepositoryDigest": source, "buildSignerDigest": build}


def attestation_json(predicate_type: str, predicate: object, cert: Optional[dict] = None) -> str:
    return json.dumps([{
        "verificationResult": {
            "signature": {"certificate": certificate() if cert is None else cert},
            "statement": {"predicateType": predicate_type, "predicate": predicate},
        }
    }])


def source_tar() -> bytes:
    buffer = io.BytesIO()
    with tarfile.open(fileobj=buffer, mode="w") as archive:
        body = b"project(Luminumbra)\n"
        info = tarfile.TarInfo(f"luminumbra-{VERSION}/CMakeLists.txt")
        info.size = len(body)
        archive.addfile(info, io.BytesIO(body))
    return buffer.getvalue()


def gzip_n(data: bytes) -> bytes:
    """Fake for `gzip -n`: no name, mtime 0. Byte-equal to GNU gzip only by accident; the
    fake runner uses it for both the downloaded archive and the regeneration, so they agree."""
    buffer = io.BytesIO()
    with gzip.GzipFile(filename="", mode="wb", fileobj=buffer, mtime=0, compresslevel=6) as gz:
        gz.write(data)
    return buffer.getvalue()


def build_scenario(version: str = VERSION) -> Dict[str, object]:
    tag = f"v{version}"
    archive_name = f"luminumbra-{version}-source.tar.gz"
    spdx_name = f"luminumbra-{version}-source.spdx.json"
    cert = certificate(signer=f"https://github.com/{REPO}/.github/workflows/release.yml@refs/tags/{tag}")
    tar = source_tar()
    archive = gzip_n(tar)
    spdx_doc = {"spdxVersion": "spdx_name-2.3", "name": f"luminumbra-source-{version}"}
    spdx = (json.dumps(spdx_doc, indent=2, sort_keys=True) + "\n").encode("utf-8")
    sums = (f"{hashlib.sha256(archive).hexdigest()}  {archive_name}\n"
            f"{hashlib.sha256(spdx).hexdigest()}  {spdx_name}\n").encode("utf-8")
    linux_package, windows_package = b"linux package bytes", signing.windows_package()
    inventory = {"bin/luminumbra": generator.checksums(io.BytesIO(b"staged executable"))}

    def binary_document(platform, package, data):
        document = generator.make_document(inventory, f"luminumbra-{platform}", version,
                                           "2026-09-07T12:34:56Z", "Test timestamp.",
                                           package_file_name=package,
                                           package_checksum=hashlib.sha256(data).hexdigest())
        return document

    linux_doc = binary_document("linux", LINUX_PACKAGE, linux_package)
    windows_doc = binary_document("windows", WINDOWS_PACKAGE, windows_package)
    linux_spdx = generator.canonical_text(linux_doc).encode("utf-8")
    windows_spdx = generator.canonical_text(windows_doc).encode("utf-8")
    # Both platform manifests cover the package and its SPDX sidecar.
    linux_sums = (f"{hashlib.sha256(linux_package).hexdigest()}  {LINUX_PACKAGE}\n"
                  f"{hashlib.sha256(linux_spdx).hexdigest()}  {LINUX_SPDX}\n").encode("utf-8")
    windows_sums = (f"{hashlib.sha256(windows_package).hexdigest()}  {WINDOWS_PACKAGE}\n"
                    f"{hashlib.sha256(windows_spdx).hexdigest()}  {WINDOWS_SPDX}\n").encode("utf-8")

    def attestation(predicate_type: str, predicate: object) -> str:
        return attestation_json(predicate_type, predicate, cert)

    def binary_attestation(predicate, package, data):
        results = json.loads(attestation(verifier.SPDX_PREDICATE, predicate))
        results[0]["verificationResult"]["statement"]["subject"] = [
            {"name": package, "digest": {"sha256": hashlib.sha256(data).hexdigest()}}]
        return json.dumps(results)

    assets = {archive_name: archive, spdx_name: spdx, SUMS: sums,
              LINUX_PACKAGE: linux_package, LINUX_SPDX: linux_spdx, LINUX_SUMS: linux_sums,
              WINDOWS_PACKAGE: windows_package, WINDOWS_SPDX: windows_spdx, WINDOWS_SUMS: windows_sums}
    assets.update(signing.sign_assets(assets, version))
    return {
        "record": json.dumps({
            "schema_version": 1, "version": version, "qualified_commit": QUALIFIED,
            "gates": [{"id": name, "status": "passed",
                       "evidence": f"{QUALIFIED} https://github.com/owner/repository/actions/runs/123"}
                      for name in verifier.gates.GATE_IDS],
        }).encode("utf-8"),
        "record_path": f"docs/release-gates/v{version}.json",
        "tar": tar,
        "ref": {"ref": f"refs/tags/{tag}", "object": {"type": "tag", "sha": TAG_OBJECT}},
        "tag": {"sha": TAG_OBJECT, "object": {"type": "commit", "sha": COMMIT},
                "verification": {"verified": True, "reason": "valid"}},
        "release": {"draft": False, "prerelease": False,
                    "assets": [{"name": name} for name in assets]},
        "assets": assets,
        "git_rc": 0,
        "validators": {},
        "attest": {
            (archive_name, verifier.SLSA_PREDICATE): (0, attestation(verifier.SLSA_PREDICATE, {})),
            (spdx_name, verifier.SLSA_PREDICATE): (0, attestation(verifier.SLSA_PREDICATE, {})),
            (SUMS, verifier.SLSA_PREDICATE): (0, attestation(verifier.SLSA_PREDICATE, {})),
            (archive_name, verifier.SPDX_PREDICATE): (0, attestation(verifier.SPDX_PREDICATE, spdx_doc)),
            (LINUX_PACKAGE, verifier.SLSA_PREDICATE): (0, attestation(verifier.SLSA_PREDICATE, {})),
            (WINDOWS_PACKAGE, verifier.SLSA_PREDICATE): (0, attestation(verifier.SLSA_PREDICATE, {})),
            (LINUX_PACKAGE, verifier.SPDX_PREDICATE): (
                0, binary_attestation(linux_doc, LINUX_PACKAGE, linux_package)),
            (WINDOWS_PACKAGE, verifier.SPDX_PREDICATE): (
                0, binary_attestation(windows_doc, WINDOWS_PACKAGE, windows_package)),
        },
    }


def argv_signer(argv: List[str]) -> int:
    """Index of the --signer-workflow value, or 0 (the gh command word) when absent."""
    return argv.index("--signer-workflow") + 1 if "--signer-workflow" in argv else 0


class FakeRunner(verifier.Runner):
    """Answers the commands verify_release issues from a scenario dictionary."""

    def __init__(self, scenario: Dict[str, object]) -> None:
        self.s = scenario
        self.calls: List[List[str]] = []

    def run_bytes(self, argv: Sequence[str], cwd: Optional[Path] = None) -> Tuple[int, bytes, str]:
        argv = list(argv)
        self.calls.append(argv)
        if ntpath.basename(argv[0]).casefold() in ("gzip", "gzip.exe") and argv[1:3] == ["-n", "-c"] and len(argv) == 4:
            if self.s.get("gzip_rc", 0) != 0:
                return self.s["gzip_rc"], b"", "gzip failed"
            return 0, gzip_n(Path(argv[3]).read_bytes()), ""
        if argv[:3] == ["git", "--no-replace-objects", "ls-tree"]:
            prefix = self.s["record_path"].replace("/v", "/verdicts/v").removesuffix(".json") + "/"
            if argv == ["git", "--no-replace-objects", "ls-tree", "-z", COMMIT, "--", prefix]:
                files = self.verdict_files()
                default = b"".join(
                    f"100644 blob {self.verdict_blob(name)}\t{prefix}{name}\0".encode()
                    for name in sorted(files))
                return self.s.get("verdict_tree", (0, default, ""))
            expected = ["git", "--no-replace-objects", "ls-tree", "-z", COMMIT, "--",
                        self.s["record_path"]]
            if argv != expected:
                return 1, b"", f"gate record must target the expected tree: {argv}"
            default = f"100644 blob {RECORD_BLOB}\t{self.s['record_path']}\0".encode()
            return self.s.get("record_tree", (0, default, ""))
        if argv[:3] == ["git", "--no-replace-objects", "cat-file"] and argv[-1] == RECORD_BLOB:
            if argv[3] == "-s":
                size = str(len(self.s["record"])).encode() + b"\n"
                return self.s.get("record_size", (0, size, ""))
            if argv[3] == "blob":
                return self.s.get("record_read", (0, self.s["record"], ""))
        if argv[:3] == ["git", "--no-replace-objects", "cat-file"]:
            for name, data in self.verdict_files().items():
                if argv[-1] == self.verdict_blob(name):
                    if argv[3] == "-s":
                        return self.s.get("verdict_size", (0, f"{len(data)}\n".encode(), ""))
                    if argv[3] == "blob":
                        return self.s.get("verdict_read", (0, data, ""))
        return 1, b"", f"unexpected binary command: {argv}"

    def native_attestation(self, argv: List[str]) -> Tuple[int, str, str]:
        """Answer the native record/verdict attestation check like gh does for genuine records."""
        override = self.s.get("native_attest")
        if override is not None and override.get("rc", 0) != 0:
            return override["rc"], "", override.get("error", "verification failed")
        subject = Path(argv[3])
        digest = hashlib.sha256(subject.read_bytes()).hexdigest()
        if override is not None and "output" in override:
            return 0, override["output"], ""
        commits = [argv[argv.index("--source-digest") + 1]] if "--source-digest" in argv else [QUALIFIED, COMMIT]
        workflow = f"{REPO}/.github/workflows/release-records.yml"
        return 0, json.dumps([{"verificationResult": {
            "statement": {"predicateType": verifier.SLSA_PREDICATE,
                          "subject": [{"digest": {"sha256": digest}}]},
            "signature": {"certificate": {
                "buildSignerURI": f"https://github.com/{workflow}@refs/heads/main",
                "sourceRepositoryURI": f"https://github.com/{REPO}",
                "sourceRepositoryRef": "refs/heads/main",
                "sourceRepositoryDigest": commit}}}} for commit in commits]), ""

    def verdict_files(self):
        if "tagged_verdicts" in self.s:
            return self.s["tagged_verdicts"]
        root = self.s.get("verdict_directory")
        if root is None:
            return {"timelapse.json": json.dumps(native_verdict()).encode()}
        return {path.name: path.read_bytes() for path in Path(root).glob("*.json")}

    @staticmethod
    def verdict_blob(name):
        return hashlib.sha1(name.encode()).hexdigest()

    def run(self, argv: Sequence[str], cwd: Optional[Path] = None) -> Tuple[int, str, str]:
        argv = list(argv)
        self.calls.append(argv)
        if argv == ["git", "--no-replace-objects", "show", "-s", "--format=%ct", COMMIT]:
            return self.s.get("commit_epoch", (0, COMMIT_EPOCH + "\n", ""))
        if argv[0] == "git":
            if argv[:8] != ["git", "-c", "tar.umask=0002", "-c", "core.autocrlf=false", "-c", "core.eol=lf", "archive"] or argv[-1] != COMMIT:
                return 1, "", f"git archive must target the expected commit: {argv}"
            output = [a for a in argv if a.startswith("--output=")]
            if len(output) != 1:
                return 1, "", "missing --output="
            Path(output[0].split("=", 1)[1]).write_bytes(self.s["tar"])
            return self.s["git_rc"], "", "" if self.s["git_rc"] == 0 else "git failed"
        if "Get-AuthenticodeSignature" in argv[-1]:  # asked only on Windows
            return self.s.get("authenticode", signing.signature_status())
        if argv[:2] == ["gh", "api"]:
            path = argv[2]
            if "/git/ref/tags/" in path:
                return 0, json.dumps(self.s["ref"]), ""
            if "/git/tags/" in path:
                return 0, json.dumps(self.s["tag"]), ""
            if "/releases/tags/" in path:
                return 0, json.dumps(self.s["release"]), ""
            return 1, "", "unexpected api path"
        if argv[:3] == ["gh", "release", "download"]:
            name = argv[argv.index("--pattern") + 1]
            directory = Path(argv[argv.index("--dir") + 1])
            if name not in self.s["assets"]:
                return 1, "", f"release asset not found: {name}"
            directory.mkdir(parents=True, exist_ok=True)
            (directory / name).write_bytes(self.s["assets"][name])
            return 0, "", ""
        if (argv[:3] == ["gh", "attestation", "verify"] and "--signer-workflow" in argv
                and argv[argv.index("--signer-workflow") + 1].endswith("/release-records.yml")):
            return self.native_attestation(argv)
        if argv[:3] == ["gh", "attestation", "verify"]:
            key = (Path(argv[3]).name, argv[argv.index("--predicate-type") + 1])
            rc, body = self.s["attest"].get(key, (1, ""))
            return rc, body, "" if rc == 0 else "verification failed"
        if len(argv) > 1 and Path(argv[1]).name in ("validate_package.py", "validate_sbom.py"):
            key = Path(argv[1]).name
            if key == "validate_sbom.py" and "--binary" in argv:
                if Path(argv[2]).name in self.s["validators"]:
                    return self.s["validators"][Path(argv[2]).name]
                # Exercise the real CLI and identity/semantics checks offline. The official
                # schema has its own dependency-bearing suite; this suite remains stdlib-only.
                output, error = io.StringIO(), io.StringIO()
                with mock.patch.object(sbom_validator, "validate_schema"), \
                        contextlib.redirect_stdout(output), contextlib.redirect_stderr(error):
                    rc = sbom_validator.main(argv[2:])
                return rc, output.getvalue(), error.getvalue()
            if key == "validate_package.py" and Path(argv[2]).name in self.s["validators"]:
                return self.s["validators"][Path(argv[2]).name]
            return self.s["validators"].get(key, (0, "ok", ""))
        return 1, "", f"unexpected command: {argv}"


def run_package_sbom_validator(arguments: Sequence[str]) -> Tuple[int, str, str]:
    """Run the real package-binding validator in this process.

    The checks are the validator's own; only the per-call interpreter start is
    avoided, which otherwise dominated this contract's run time.
    """
    import validate_sbom
    stdout, stderr = io.StringIO(), io.StringIO()
    with mock.patch.object(sys, "argv", ["validate_sbom.py", *arguments]), \
            contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
        try:
            status = validate_sbom.main()
        except SystemExit as exit:  # argparse usage errors
            status = exit.code if isinstance(exit.code, int) else 2
    return status, stdout.getvalue(), stderr.getvalue()


@contextlib.contextmanager
def report_symlink(link: Path, target: Path):
    """Use native links when possible, otherwise simulate link metadata and existence."""
    with contextlib.ExitStack() as stack:
        try:
            os.symlink(str(target), str(link))
        except (OSError, NotImplementedError) as error:
            if (isinstance(error, OSError)
                    and error.errno not in (errno.EPERM, errno.EACCES, errno.ENOSYS, errno.EOPNOTSUPP)
                    and getattr(error, "winerror", None) not in (1, 50, 1314)):
                raise
            original_lstat = os.lstat
            original_lexists = os.path.lexists
            original_islink = os.path.islink
            def lstat(path, *args, **kwargs):
                if same_path(path, link):
                    return mock.Mock(st_mode=stat.S_IFLNK)
                return original_lstat(path, *args, **kwargs)
            def lexists(path):
                return same_path(path, link) or original_lexists(path)
            def islink(path):
                return same_path(path, link) or original_islink(path)
            stack.enter_context(mock.patch.object(os, "lstat", new=lstat))
            stack.enter_context(mock.patch.object(Path, "lstat", new=lstat))
            # Windows native existence and link queries can bypass lstat.
            stack.enter_context(mock.patch.object(os.path, "lexists", new=lexists))
            stack.enter_context(mock.patch.object(os.path, "islink", new=islink))
        yield


def native_verdict() -> dict:
    """Use the shared hand-computed native report fixture."""
    from test_validate_release_gates import verdict
    return verdict(COMMIT, VERSION)


class VerifyReleaseTests(unittest.TestCase):
    def setUp(self) -> None:
        self.scenario = build_scenario()
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.trust(["release"], [signing.PUBLISHER])
        self.out = Path(self.tmp.name) / "out"
        self.verdicts = Path(self.tmp.name) / "verdicts"
        self.verdicts.mkdir()
        self.scenario["verdict_directory"] = str(self.verdicts)
        self.write_verdict("timelapse.json")

    def write_verdict(self, name: str, **overrides: object) -> None:
        report = native_verdict()
        report.update(overrides)
        (self.verdicts / name).write_text(json.dumps(report), encoding="utf-8")

    def run_with(self, scenario: Optional[Dict[str, object]] = None, *options: str):
        scenario = scenario or self.scenario
        args = verifier.parse_args([
            "--repo", REPO, "--tag", TAG, "--expected-commit", COMMIT,
            "--out", str(self.out), "--source-root", self.tmp.name, "--python", sys.executable,
            "--verdicts", str(self.verdicts),
            *options,
        ])
        checks = verifier.run_checks(args, FakeRunner(scenario))[0]
        return {c.name: c for c in checks}

    def assertFailed(self, results, name: str) -> None:
        self.assertEqual(results[name].status, "FAIL", results[name].detail)

    def trust(self, keys, publishers, **options) -> None:
        """Replace the committed list of trusted signers with throwaway ones."""
        path = signing.write_config(Path(self.tmp.name) / "signing.json", keys, publishers, **options)
        patch = mock.patch.object(verifier.release_signing, "CONFIG", path)
        patch.start()
        self.addCleanup(patch.stop)

    def without_signatures(self):
        scenario = copy.deepcopy(self.scenario)
        scenario["release"]["assets"] = [
            entry for entry in scenario["release"]["assets"] if entry["name"] not in (MANIFEST, SIGNATURE)]
        del scenario["assets"][MANIFEST], scenario["assets"][SIGNATURE]
        return scenario

    def test_missing_signature_fails(self) -> None:
        results = self.run_with(self.without_signatures())
        for name in ("release-assets", "download-assets", "release-signature"):
            self.assertFailed(results, name)

    def test_signature_from_an_untrusted_key_fails(self) -> None:
        self.trust(["other"], [signing.PUBLISHER])
        self.assertFailed(self.run_with(), "release-signature")

    def test_replaced_asset_with_a_matching_checksum_file_fails_the_signature(self) -> None:
        scenario = copy.deepcopy(self.scenario)
        assets = scenario["assets"]
        assets[LINUX_PACKAGE] += b" replaced"
        assets[LINUX_SUMS] = "".join(f"{hashlib.sha256(assets[name]).hexdigest()}  {name}\n"
                                     for name in (LINUX_PACKAGE, LINUX_SPDX)).encode()
        results = self.run_with(scenario)
        self.assertEqual(results["binary-linux-checksum"].status, "PASS")
        self.assertFailed(results, "release-signature")

    def test_unsigned_windows_program_fails(self) -> None:
        scenario = copy.deepcopy(self.scenario)
        scenario["assets"][WINDOWS_PACKAGE] = signing.windows_package(
            luminumbra_client_app=signing.program(), luminumbra_server_app=signing.program(signed=False))
        results = self.run_with(scenario)
        self.assertFailed(results, "windows-authenticode")
        self.assertIn("luminumbra_server_app.exe", results["windows-authenticode"].detail)

    def test_unsigned_windows_package_from_1_0_is_reported_unsigned_and_does_not_fail(self) -> None:
        packages = verifier.gates.binary_package_names(VERSION)
        self.out.mkdir()
        (self.out / packages["windows"]).write_bytes(signing.windows_package(**{
            name.removesuffix(".exe"): signing.program(signed=False) for name in signing.authenticode.PROGRAMS}))
        self.trust(["release"], [])
        checks = []
        verifier.check_signatures(checks, FakeRunner(self.scenario), self.out, VERSION,
                                  verifier.all_asset_names(VERSION))
        results = {check.name: check for check in checks}
        self.assertEqual(results["windows-authenticode"].status, "UNSIGNED", results["windows-authenticode"].detail)
        self.assertFailed(results, "release-signature")  # the download signature is still required
        args = verifier.parse_args([*self.cli_args(), "--source-only"])
        self.assertTrue(verifier.write_report(self.out, args, [results["windows-authenticode"]], {}))
        report = json.loads(verifier.report_path(self.out).read_text(encoding="utf-8"))
        self.assertEqual([report["overall"], report["checks"][0]["status"]], ["PASS", "UNSIGNED"])

    def test_unsigned_release_before_1_0_passes_and_is_labelled(self) -> None:
        version = "0.9.9"
        packages = verifier.gates.binary_package_names(version)
        self.out.mkdir()
        (self.out / packages["windows"]).write_bytes(
            signing.windows_package(luminumbra_client_app=signing.program(signed=False)))
        assets = verifier.all_asset_names(version)
        for keys, publishers, expected in (([], [], ["PASS", "UNSIGNED"]),
                                           (["release"], [signing.PUBLISHER], ["FAIL", "FAIL"])):
            with self.subTest(trusted=keys):
                self.trust(keys, publishers)
                checks = []
                verifier.check_signatures(checks, FakeRunner(self.scenario), self.out, version, assets)
                self.assertEqual([check.status for check in checks], expected)
                if "FAIL" not in expected:
                    self.assertTrue(all("unsigned" in check.detail for check in checks))
                    self.assertEqual(verifier.signature_assets(version, False, assets), [])
                    # One leftover signature file is never mistaken for an unsigned release.
                    names = verifier.release_signing.signature_names(version)
                    self.assertEqual(verifier.signature_assets(version, False, names[:1]), names)

    def test_pass_when_everything_matches(self) -> None:
        results = self.run_with()
        failing = [c for c in results.values() if c.status != "PASS"]
        self.assertEqual(failing, [], [f"{c.name}: {c.detail}" for c in failing])
        self.assertEqual(len(results), CHECK_COUNT)

    def test_wrong_asset_set_fails(self) -> None:
        scenario = copy.deepcopy(self.scenario)
        scenario["release"]["assets"].append({"name": "luminumbra-9.9.9-linux.tar.gz"})
        self.assertFailed(self.run_with(scenario), "release-assets")

    def source_only_scenario(self):
        scenario = copy.deepcopy(self.scenario)
        names = (ARCHIVE, SPDX, SUMS)
        scenario["release"]["assets"] = [{"name": name} for name in names]
        scenario["assets"] = {name: scenario["assets"][name] for name in names}
        return scenario

    def test_default_refuses_source_only_release(self):
        results = self.run_with(self.source_only_scenario())
        self.assertFailed(results, "release-assets")
        self.assertFailed(results, "download-assets")
        for platform in PLATFORM_PACKAGES:
            for check in ("checksum", "package-validation", "sbom-validation", "attestation", "sbom-attestation",
                          "sbom-predicate-matches-spdx"):
                self.assertFailed(results, f"binary-{platform}-{check}")

    def test_source_only_accepts_exact_source_assets(self):
        args = verifier.parse_args([*self.cli_args(), "--source-only"])
        runner = FakeRunner(self.source_only_scenario())
        checks, assets = verifier.run_checks(args, runner)
        self.assertEqual([f"{c.name}: {c.detail}" for c in checks if c.status != "PASS"], [])
        self.assertEqual(set(assets), {ARCHIVE, SPDX, SUMS})
        self.assertFalse(any(c.name.startswith("binary-") for c in checks))
        downloads = [cmd[-1] for cmd in runner.calls if cmd[:3] == ["gh", "release", "download"]]
        self.assertEqual(set(downloads), set(assets))

    def test_source_only_refuses_each_binary_asset_and_complete_binary_release(self):
        for name in (LINUX_PACKAGE, LINUX_SPDX, LINUX_SUMS,
                     WINDOWS_PACKAGE, WINDOWS_SPDX, WINDOWS_SUMS):
            with self.subTest(asset=name):
                scenario = self.source_only_scenario()
                scenario["release"]["assets"].append({"name": name})
                self.assertFailed(self.run_with(scenario, "--source-only"), "release-assets")
        self.assertFailed(self.run_with(self.scenario, "--source-only"), "release-assets")

    def test_asset_metadata_refused_in_both_modes(self):
        for options in ((), ("--source-only",)):
            for extra in ({"name": "unknown.bin"}, {"name": ARCHIVE}, {"name": None}, None):
                with self.subTest(options=options, extra=extra):
                    scenario = self.source_only_scenario() if options else copy.deepcopy(self.scenario)
                    scenario["release"]["assets"].append(extra)
                    self.assertFailed(self.run_with(scenario, *options), "release-assets")

    def test_source_only_checks_source_checksums(self):
        for value in (b"", b"partial", b"\xff", b"0" * 64 + b"  unknown.bin\n"):
            with self.subTest(value=value):
                scenario = self.source_only_scenario()
                scenario["assets"][SUMS] = value
                self.assertFailed(self.run_with(scenario, "--source-only"), "sha256sums-manifest")
        scenario = self.source_only_scenario()
        scenario["assets"][ARCHIVE] += b"tampered"
        self.assertFailed(self.run_with(scenario, "--source-only"), "sha256sums-manifest")

    def test_source_only_dry_run_matches_downloads_and_omits_binary_checks(self):
        args = verifier.parse_args([*self.cli_args(), "--source-only"])
        plan = verifier.plan_commands(args)
        downloads = [cmd[-1] for cmd in plan if cmd[:3] == ["gh", "release", "download"]]
        self.assertEqual(downloads, [ARCHIVE, SPDX, SUMS])
        for cmd in plan:
            self.assertFalse(any(name in cmd for name in
                                 (LINUX_PACKAGE, LINUX_SPDX, LINUX_SUMS,
                                  WINDOWS_PACKAGE, WINDOWS_SPDX, WINDOWS_SUMS)))

    def test_draft_release_fails(self) -> None:
        scenario = copy.deepcopy(self.scenario)
        scenario["release"]["draft"] = True
        self.assertFailed(self.run_with(scenario), "release-state")

    def test_wrong_commit_fails(self) -> None:
        scenario = copy.deepcopy(self.scenario)
        scenario["tag"]["object"]["sha"] = "f" * 40
        self.assertFailed(self.run_with(scenario), "tag-annotated-commit")

    def test_lightweight_tag_fails(self) -> None:
        scenario = copy.deepcopy(self.scenario)
        scenario["ref"]["object"] = {"type": "commit", "sha": COMMIT}
        self.assertFailed(self.run_with(scenario), "tag-annotated-commit")

    def test_unverified_tag_fails(self) -> None:
        scenario = copy.deepcopy(self.scenario)
        scenario["tag"]["verification"]["verified"] = False
        self.assertFailed(self.run_with(scenario), "tag-github-verified")

    def test_bad_checksum_fails(self) -> None:
        scenario = copy.deepcopy(self.scenario)
        scenario["assets"][SUMS] = (f"{'0' * 64}  {ARCHIVE}\n"
                                    f"{hashlib.sha256(scenario['assets'][SPDX]).hexdigest()}  {SPDX}\n"
                                    ).encode("utf-8")
        self.assertFailed(self.run_with(scenario), "sha256sums-manifest")

    def test_checksum_file_listing_extra_entry_fails(self) -> None:
        scenario = copy.deepcopy(self.scenario)
        scenario["assets"][SUMS] += b"0" * 64 + b"  luminumbra-9.9.9-extra.tar.gz\n"
        self.assertFailed(self.run_with(scenario), "sha256sums-manifest")

    def test_archive_not_reproducible_fails(self) -> None:
        scenario = copy.deepcopy(self.scenario)
        scenario["tar"] = source_tar() + b"\0" * 512
        self.assertFailed(self.run_with(scenario), "archive-regenerated")

    def test_provenance_attestation_failure_fails(self) -> None:
        scenario = copy.deepcopy(self.scenario)
        scenario["attest"][(ARCHIVE, verifier.SLSA_PREDICATE)] = (1, "")
        self.assertFailed(self.run_with(scenario), "attestation-provenance-archive")

    def test_wrong_signer_identity_fails(self) -> None:
        scenario = copy.deepcopy(self.scenario)
        wrong = f"https://github.com/{REPO}/.github/workflows/other.yml@refs/tags/{TAG}"
        scenario["attest"][(SPDX, verifier.SLSA_PREDICATE)] = (
            0, json.dumps([{"verificationResult": {
                "signature": {"certificate": {"buildSignerURI": wrong}},
                "statement": {"predicateType": verifier.SLSA_PREDICATE, "predicate": {}}}}]))
        self.assertFailed(self.run_with(scenario), "attestation-provenance-spdx")

    def test_sbom_attestation_failure_fails(self) -> None:
        scenario = copy.deepcopy(self.scenario)
        scenario["attest"][(ARCHIVE, verifier.SPDX_PREDICATE)] = (1, "")
        self.assertFailed(self.run_with(scenario), "attestation-sbom")

    def test_sbom_predicate_mismatch_fails(self) -> None:
        scenario = copy.deepcopy(self.scenario)
        tampered = {"spdxVersion": "SPDX-2.3", "name": "tampered"}
        scenario["attest"][(ARCHIVE, verifier.SPDX_PREDICATE)] = (
            0, attestation_json(verifier.SPDX_PREDICATE, tampered))
        results = self.run_with(scenario)
        self.assertEqual(results["attestation-sbom"].status, "PASS")
        self.assertFailed(results, "sbom-predicate-matches-spdx")

    def test_validator_failure_fails(self) -> None:
        scenario = copy.deepcopy(self.scenario)
        scenario["validators"]["validate_sbom.py"] = (1, "", "SBOM validation: FAIL - bad")
        self.assertFailed(self.run_with(scenario), "sbom-validation")

    def test_validator_receives_expected_commit_epoch_from_source_root(self) -> None:
        runner = FakeRunner(self.scenario)
        args = verifier.parse_args([
            "--repo", REPO, "--tag", TAG, "--expected-commit", COMMIT, "--out", str(self.out),
            "--source-root", self.tmp.name, "--python", sys.executable, "--verdicts", str(self.verdicts)])
        with mock.patch.object(runner, "run", wraps=runner.run) as run:
            results = {c.name: c for c in verifier.run_checks(args, runner)[0]}
        self.assertEqual(results["sbom-validation"].status, "PASS")
        lookup = ["git", "--no-replace-objects", "show", "-s", "--format=%ct", COMMIT]
        run.assert_any_call(lookup, cwd=Path(self.tmp.name).resolve())
        self.assertIn(verifier.cmd_validate_sbom(sys.executable, self.out / SPDX, self.out / ARCHIVE,
                                                COMMIT_EPOCH, VERSION), runner.calls)

    def test_validator_package_identity_comes_from_the_tag_not_the_inventory(self) -> None:
        command = verifier.cmd_validate_sbom(sys.executable, self.out / SPDX, self.out / ARCHIVE,
                                             COMMIT_EPOCH, VERSION)
        self.assertEqual(command[command.index("--package-name") + 1], "luminumbra-source")
        self.assertEqual(command[command.index("--package-version") + 1], VERSION)
        args = verifier.parse_args(["--repo", REPO, "--tag", "v1.2.3", "--expected-commit", COMMIT,
                                    "--out", str(self.out)])
        plan = verifier.plan_commands(args)
        planned = [cmd for cmd in plan if len(cmd) > 1 and Path(cmd[1]).name == "validate_sbom.py"]
        self.assertEqual(len(planned), 3)
        for command in planned:
            self.assertEqual(command[command.index("--package-version") + 1], "1.2.3")
        self.assertEqual(sum("--archive" in command for command in planned), 1)
        self.assertEqual(sum("--package" in command for command in planned), 2)
        planned = [cmd for cmd in plan if len(cmd) > 1 and Path(cmd[1]).name == "validate_sbom.py"
                   and "--binary" not in cmd]
        self.assertEqual(len(planned), 1)
        self.assertEqual(planned[0][planned[0].index("--package-version") + 1], "1.2.3")

    def test_epoch_lookup_failure_or_invalid_output_fails_sbom_validation(self) -> None:
        for answer in ((1, "", "lookup failed"), (0, "not an integer\n", ""),
                       (124, "", "command timed out"), (127, "", "git unavailable"), (1, "", ""),
                       (0, "", ""), (0, "-1\n", ""), (0, "1.5\n", ""), (0, "1\n2\n", "")):
            scenario = copy.deepcopy(self.scenario)
            scenario["commit_epoch"] = answer
            with self.subTest(answer=answer):
                checks = self.run_with(scenario)
                self.assertFailed(checks, "sbom-validation")
                self.assertIn("epoch", checks["sbom-validation"].detail)

    def test_epoch_zero_and_crlf_are_passed_as_nonnegative_integers(self) -> None:
        for output, expected in (("0\r\n", "0"), ("001788784496\r\n", COMMIT_EPOCH)):
            scenario = copy.deepcopy(self.scenario)
            scenario["commit_epoch"] = (0, output, "")
            runner = FakeRunner(scenario)
            args = verifier.parse_args([
                "--repo", REPO, "--tag", TAG, "--expected-commit", COMMIT, "--out", str(self.out),
                "--source-root", self.tmp.name, "--python", sys.executable, "--verdicts", str(self.verdicts)])
            with self.subTest(output=output):
                results = {c.name: c for c in verifier.run_checks(args, runner)[0]}
                self.assertEqual(results["sbom-validation"].status, "PASS")
                self.assertIn(verifier.cmd_validate_sbom(sys.executable, self.out / SPDX, self.out / ARCHIVE,
                                                        expected, VERSION), runner.calls)

    def test_dry_run_contains_epoch_lookup_and_validator_argument(self) -> None:
        args = verifier.parse_args([
            "--repo", REPO, "--tag", TAG, "--expected-commit", COMMIT, "--out", str(self.out)])
        plan = verifier.plan_commands(args)
        self.assertIn(["git", "--no-replace-objects", "show", "-s", "--format=%ct", COMMIT], plan)
        self.assertIn(verifier.cmd_validate_sbom(args.python or sys.executable, self.out / SPDX,
                                                self.out / ARCHIVE, "<commit-epoch>", VERSION), plan)

    def test_dry_run_plan_executes_nothing(self) -> None:
        args = verifier.parse_args([
            "--repo", REPO, "--tag", TAG, "--expected-commit", COMMIT, "--out", str(self.out),
        ])
        plan = verifier.plan_commands(args)
        self.assertTrue(any("attestation" in cmd for cmd in plan))
        self.assertFalse(self.out.exists())

    def test_archive_regeneration_uses_expected_commit_and_gzip_n(self) -> None:
        runner = FakeRunner(self.scenario)
        args = verifier.parse_args([
            "--repo", REPO, "--tag", TAG, "--expected-commit", COMMIT,
            "--out", str(self.out), "--source-root", self.tmp.name, "--python", sys.executable,
            "--verdicts", str(self.verdicts),
        ])
        checks = {c.name: c for c in verifier.run_checks(args, runner)[0]}
        self.assertEqual(checks["archive-regenerated"].status, "PASS", checks["archive-regenerated"].detail)
        git_calls = [c for c in runner.calls if c[:8] == ["git", "-c", "tar.umask=0002", "-c", "core.autocrlf=false", "-c", "core.eol=lf", "archive"]]
        self.assertEqual(len(git_calls), 1)
        self.assertEqual(git_calls[0][-1], COMMIT)
        self.assertIn([verifier.find_gzip(), "-n", "-c", git_calls[0][-2].split("=", 1)[1]], runner.calls)

    def test_regenerated_mismatch_reports_both_hashes(self) -> None:
        scenario = copy.deepcopy(self.scenario)
        scenario["tar"] = source_tar() + b"\0" * 512
        results = self.run_with(scenario)
        check = results["archive-regenerated"]
        self.assertEqual(check.status, "FAIL")
        regenerated = hashlib.sha256(gzip_n(scenario["tar"])).hexdigest()
        downloaded = hashlib.sha256(scenario["assets"][ARCHIVE]).hexdigest()
        self.assertIn(f"regenerated sha256={regenerated}", check.detail)
        self.assertIn(f"downloaded sha256={downloaded}", check.detail)
        self.assertIn("gzip build matching", check.detail)

    def test_gzip_failure_fails(self) -> None:
        scenario = copy.deepcopy(self.scenario)
        scenario["gzip_rc"] = 2
        self.assertFailed(self.run_with(scenario), "archive-regenerated")

    def test_dry_run_plan_shows_regeneration_commands(self) -> None:
        args = verifier.parse_args([
            "--repo", REPO, "--tag", TAG, "--expected-commit", COMMIT, "--out", str(self.out),
        ])
        plan = [" ".join(cmd).replace("\\", "/") for cmd in verifier.plan_commands(args)]
        self.assertIn(f"git -c tar.umask=0002 -c core.autocrlf=false -c core.eol=lf archive --format=tar --prefix=luminumbra-{VERSION}/ "
                      f"--output=<tmp>/source.tar {COMMIT}", plan)
        self.assertIn("gzip -n -c <tmp>/source.tar", plan)

    def test_bad_arguments_rejected(self) -> None:
        with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
            verifier.parse_args(["--repo", REPO, "--tag", "0.3.0", "--expected-commit", COMMIT,
                                 "--out", "x"])
        with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
            verifier.parse_args(["--repo", REPO, "--tag", TAG, "--expected-commit", "ABC",
                                 "--out", "x"])

    # Helpers for the regressions below.

    def cli_args(self) -> List[str]:
        return ["--repo", REPO, "--tag", TAG, "--expected-commit", COMMIT,
                "--out", str(self.out), "--source-root", self.tmp.name, "--python", sys.executable,
                "--verdicts", str(self.verdicts)]

    def archive_attestation(self, body: str) -> Dict[str, object]:
        scenario = copy.deepcopy(self.scenario)
        scenario["attest"][(ARCHIVE, SLSA_PRED)] = (0, body)
        return scenario

    def all_attestations_with(self, cert: dict) -> Dict[str, object]:
        """Every attestation carries `cert`; predicates are kept as in the clean scenario."""
        scenario = copy.deepcopy(self.scenario)
        for key, (rc, body) in list(scenario["attest"].items()):
            predicate_type = key[1]
            predicate = json.loads(body)[0]["verificationResult"]["statement"]["predicate"]
            scenario["attest"][key] = (rc, attestation_json(predicate_type, predicate, cert))
        return scenario

    # Finding 1: exact signer identity.

    def test_signer_with_suffixed_tag_rejected(self) -> None:
        # v9.9.90 contains v9.9.9 as a prefix, so a substring search would accept it.
        suffixed = SIGNER + "0"
        self.assertTrue(suffixed.endswith("release.yml@refs/tags/v9.9.90"))
        scenario = self.archive_attestation(attestation_json(SLSA_PRED, {}, certificate(signer=suffixed)))
        self.assertFailed(self.run_with(scenario), "attestation-provenance-archive")

    def test_signer_with_prefix_or_suffix_rejected(self) -> None:
        for signer in ("https://evil.example/" + SIGNER, SIGNER + "/../x", " " + SIGNER):
            with self.subTest(signer=signer):
                scenario = self.archive_attestation(
                    attestation_json(SLSA_PRED, {}, certificate(signer=signer)))
                self.assertFailed(self.run_with(scenario), "attestation-provenance-archive")

    def test_misleading_unrelated_field_rejected(self) -> None:
        cert = certificate(signer=f"https://github.com/{REPO}/.github/workflows/other.yml@refs/tags/{TAG}")
        cert["sourceRepositoryRef"] = SIGNER
        cert["githubWorkflowRef"] = SIGNER
        cert["workflowRef"] = f"refs/tags/{TAG}"
        scenario = self.archive_attestation(attestation_json(SLSA_PRED, {}, cert))
        self.assertFailed(self.run_with(scenario), "attestation-provenance-archive")

    def test_signer_field_missing_rejected(self) -> None:
        cert = certificate()
        del cert["buildSignerURI"]
        cert["githubWorkflowRef"] = SIGNER
        self.assertFailed(self.run_with(self.archive_attestation(attestation_json(SLSA_PRED, {}, cert))),
                          "attestation-provenance-archive")

    def test_signer_workflow_field_must_be_exact_when_present(self) -> None:
        bad = certificate()
        bad["signerWorkflow"] = f"{REPO}/{verifier.SIGNER_WORKFLOW}@refs/tags/v9.9.90"
        self.assertFailed(self.run_with(self.archive_attestation(attestation_json(SLSA_PRED, {}, bad))),
                          "attestation-provenance-archive")
        good = certificate()
        good["signerWorkflow"] = f"{REPO}/{verifier.SIGNER_WORKFLOW}@refs/tags/{TAG}"
        results = self.run_with(self.archive_attestation(attestation_json(SLSA_PRED, {}, good)))
        self.assertEqual(results["attestation-provenance-archive"].status, "PASS",
                         results["attestation-provenance-archive"].detail)

    # Finding 2: commit pin via --source-digest and certificate digests.

    def test_every_attestation_call_passes_source_digest(self) -> None:
        runner = FakeRunner(self.scenario)
        verifier.run_checks(verifier.parse_args(self.cli_args()), runner)
        attest = [c for c in runner.calls if c[:3] == ["gh", "attestation", "verify"]
                  and not c[argv_signer(c)].endswith("/release-records.yml")]
        self.assertEqual(len(attest), 8)
        for argv in attest:
            with self.subTest(argv=argv):
                self.assertIn("--source-digest", argv)
                self.assertEqual(argv[argv.index("--source-digest") + 1], COMMIT)

    def test_native_record_and_verdicts_are_verified_like_release_cut(self) -> None:
        runner = FakeRunner(self.scenario)
        verifier.run_checks(verifier.parse_args(self.cli_args()), runner)
        native = [c for c in runner.calls if c[:3] == ["gh", "attestation", "verify"]
                  and c[argv_signer(c)].endswith("/release-records.yml")]
        self.assertEqual([Path(c[3]).name for c in native], [f"v{VERSION}.json", "timelapse.json"])
        for argv in native:
            self.assertEqual(argv[argv.index("--signer-workflow") + 1],
                             f"{REPO}/.github/workflows/release-records.yml")
            self.assertEqual(argv[argv.index("--source-ref") + 1], "refs/heads/main")
        self.assertEqual(native[0][native[0].index("--source-digest") + 1], QUALIFIED)

    def test_unattested_or_wrongly_attested_native_records_fail_the_verifier(self) -> None:
        cases = {
            "gh unavailable": {"rc": 127, "error": "gh missing"},
            "no attestation": {"rc": 1, "error": "no attestations found"},
            "unparsable": {"output": "not json"},
            "empty": {"output": "[]"},
        }
        for label, override in cases.items():
            with self.subTest(label):
                scenario = build_scenario()
                scenario["native_attest"] = override
                scenario["verdict_directory"] = str(self.verdicts)
                results = self.run_with(scenario)
                self.assertFailed(results, "native-verdicts")
                self.assertRegex(results["native-verdicts"].detail, "attestation")

    def test_dry_run_plan_pins_source_digest(self) -> None:
        args = verifier.parse_args(["--repo", REPO, "--tag", TAG, "--expected-commit", COMMIT,
                                    "--out", str(self.out)])
        attest = [c for c in verifier.plan_commands(args) if "attestation" in c]
        self.assertEqual(len(attest), 8)
        for argv in attest:
            self.assertEqual(argv[argv.index("--source-digest") + 1], COMMIT)

    def test_source_digest_mismatch_fails_all_attestations(self) -> None:
        results = self.run_with(self.all_attestations_with(certificate(source="f" * 40)))
        for name in SIGNER_CHECKS:
            with self.subTest(check=name):
                self.assertFailed(results, name)

    def test_build_signer_digest_mismatch_fails_all_attestations(self) -> None:
        results = self.run_with(self.all_attestations_with(certificate(build="e" * 40)))
        for name in SIGNER_CHECKS:
            with self.subTest(check=name):
                self.assertFailed(results, name)

    def test_missing_source_digest_fails_all_attestations(self) -> None:
        cert = certificate()
        del cert["sourceRepositoryDigest"]
        results = self.run_with(self.all_attestations_with(cert))
        for name in SIGNER_CHECKS:
            with self.subTest(check=name):
                self.assertFailed(results, name)

    def test_absent_build_signer_digest_is_allowed(self) -> None:
        cert = certificate()
        del cert["buildSignerDigest"]
        results = self.run_with(self.all_attestations_with(cert))
        for name in SIGNER_CHECKS:
            with self.subTest(check=name):
                self.assertEqual(results[name].status, "PASS", results[name].detail)

    # Finding 3: malformed responses become FAIL checks, never escaping exceptions.

    def test_non_object_asset_entry_fails(self) -> None:
        scenario = copy.deepcopy(self.scenario)
        scenario["release"]["assets"].append(f"luminumbra-{VERSION}-extra.tar.gz")
        results = self.run_with(scenario)
        self.assertFailed(results, "release-assets")
        self.assertIn("malformed", results["release-assets"].detail)

    def test_asset_without_string_name_fails(self) -> None:
        for entry in ({"size": 3}, {"name": 7}):
            with self.subTest(entry=entry):
                scenario = copy.deepcopy(self.scenario)
                scenario["release"]["assets"].append(entry)
                results = self.run_with(scenario)
                self.assertFailed(results, "release-assets")
                self.assertIn("no string name", results["release-assets"].detail)

    def test_assets_not_a_list_fails(self) -> None:
        scenario = copy.deepcopy(self.scenario)
        scenario["release"]["assets"] = {"name": ARCHIVE}
        results = self.run_with(scenario)
        self.assertFailed(results, "release-assets")
        self.assertIn("assets must be a list", results["release-assets"].detail)

    def test_tag_object_not_an_object_fails(self) -> None:
        scenario = copy.deepcopy(self.scenario)
        scenario["ref"]["object"] = "abc"
        results = self.run_with(scenario)
        self.assertFailed(results, "tag-annotated-commit")
        self.assertFailed(results, "tag-github-verified")

    def test_tag_verification_not_an_object_fails(self) -> None:
        scenario = copy.deepcopy(self.scenario)
        scenario["tag"]["verification"] = True
        self.assertFailed(self.run_with(scenario), "tag-github-verified")

    def test_verification_result_not_an_object_fails(self) -> None:
        scenario = self.archive_attestation(json.dumps([{"verificationResult": "x"}]))
        results = self.run_with(scenario)
        self.assertFailed(results, "attestation-provenance-archive")
        self.assertIn("malformed", results["attestation-provenance-archive"].detail)

    def test_certificate_not_an_object_fails(self) -> None:
        body = json.dumps([{"verificationResult": {
            "signature": {"certificate": ["not", "an", "object"]},
            "statement": {"predicateType": SLSA_PRED, "predicate": {}}}}])
        self.assertFailed(self.run_with(self.archive_attestation(body)), "attestation-provenance-archive")

    def test_invalid_utf8_sums_is_reported_as_fail(self) -> None:
        scenario = copy.deepcopy(self.scenario)
        scenario["assets"][SUMS] = b"\xff\xfe  not utf-8\n"
        results = self.run_with(scenario)
        self.assertEqual(len(results), CHECK_COUNT)
        self.assertFailed(results, "sha256sums-manifest")
        self.assertIn("UTF-8", results["sha256sums-manifest"].detail)

    def test_unexpected_error_is_recorded_not_raised(self) -> None:
        with mock.patch.object(verifier, "signer_matches", side_effect=RuntimeError("boom")):
            results = self.run_with()
        self.assertEqual(len(results), CHECK_COUNT)
        for name in SIGNER_CHECKS:
            with self.subTest(check=name):
                self.assertFailed(results, name)
                self.assertIn("RuntimeError", results[name].detail)

    def test_malformed_response_still_writes_report(self) -> None:
        scenario = copy.deepcopy(self.scenario)
        scenario["tag"]["verification"] = "bad"
        scenario["release"]["assets"].append("stray")
        scenario["attest"][(ARCHIVE, SLSA_PRED)] = (0, json.dumps([{"verificationResult": "x"}]))
        with contextlib.redirect_stdout(io.StringIO()):
            rc = verifier.main(self.cli_args(), runner=FakeRunner(scenario))
        self.assertEqual(rc, 1)
        report = json.loads((self.out / verifier.REPORT_NAME).read_text(encoding="utf-8"))
        self.assertEqual(report["overall"], "FAIL")
        by_name = {c["name"]: c for c in report["checks"]}
        self.assertEqual(by_name["tag-github-verified"]["status"], "FAIL")
        self.assertEqual(by_name["release-assets"]["status"], "FAIL")

    def test_tag_without_committed_verdicts_still_completes_the_report(self) -> None:
        # The workflow hands the verifier an empty directory when the tagged tree has no
        # verdicts. Their absence is one recorded failure; every other check still runs.
        (self.verdicts / "timelapse.json").unlink()
        scenario = copy.deepcopy(self.scenario)
        scenario["tagged_verdicts"] = {}
        with contextlib.redirect_stdout(io.StringIO()):
            rc = verifier.main(self.cli_args(), runner=FakeRunner(scenario))
        self.assertEqual(rc, 1)
        report = json.loads((self.out / verifier.REPORT_NAME).read_text(encoding="utf-8"))
        self.assertEqual(report["overall"], "FAIL")
        by_name = {c["name"]: c for c in report["checks"]}
        self.assertEqual(len(by_name), CHECK_COUNT)
        self.assertEqual(by_name["native-verdicts"]["status"], "FAIL")
        self.assertIn("no .json verdict files", by_name["native-verdicts"]["detail"])
        self.assertEqual([name for name, check in by_name.items() if check["status"] != "PASS"],
                         ["native-verdicts"])

    # Pre-release versions, binary packages and native verdicts.

    def test_release_candidate_tag_verifies_with_prerelease_flag(self) -> None:
        version = f"{VERSION}-rc.1"
        scenario = build_scenario(version)
        scenario["verdict_directory"] = str(self.verdicts)
        scenario["release"]["prerelease"] = True
        args = verifier.parse_args([
            "--repo", REPO, "--tag", f"v{version}", "--expected-commit", COMMIT,
            "--out", str(self.out), "--source-root", self.tmp.name, "--python", sys.executable,
            "--verdicts", str(self.verdicts)])
        self.write_verdict("timelapse.json", engine_version=version)
        results = {c.name: c for c in verifier.run_checks(args, FakeRunner(scenario))[0]}
        failing = [f"{c.name}: {c.detail}" for c in results.values() if c.status != "PASS"]
        self.assertEqual(failing, [])
        scenario["release"]["prerelease"] = False
        results = {c.name: c for c in verifier.run_checks(args, FakeRunner(scenario))[0]}
        self.assertFailed(results, "release-state")

    def test_final_release_marked_prerelease_fails(self) -> None:
        scenario = copy.deepcopy(self.scenario)
        scenario["release"]["prerelease"] = True
        self.assertFailed(self.run_with(scenario), "release-state")

    def test_tag_version_forms(self) -> None:
        for tag in ("v0.3.2", "v1.0.0-rc.1", "v10.20.30-rc.12"):
            with self.subTest(tag=tag):
                self.assertEqual(verifier.parse_args(
                    ["--repo", REPO, "--tag", tag, "--expected-commit", COMMIT, "--out", "x"]).tag, tag)
        for tag in ("v0.3.2-dev", "v0.3.2-rc.0", "v0.3.2-rc.01", "v0.3.2-rc", "v0.3.2-beta.1",
                    "v0.3.2-rc.1+build", "v0.3.2+build", "v03.2.0", "0.3.2", "v0.3", "v0.3.2-rc.1\n"):
            with self.subTest(tag=tag), contextlib.redirect_stderr(io.StringIO()), \
                    self.assertRaises(SystemExit):
                verifier.parse_args(["--repo", REPO, "--tag", tag, "--expected-commit", COMMIT,
                                     "--out", "x"])

    def test_binary_package_names_follow_cpack(self) -> None:
        self.assertEqual(verifier.binary_assets("0.3.2-rc.1")["linux"]["package"],
                         "luminumbra-0.3.2-Linux-x86_64.tar.gz")
        self.assertEqual(verifier.binary_assets("0.3.2")["windows"]["package"],
                         "luminumbra-0.3.2-Windows-AMD64.zip")

    def test_missing_binary_package_fails_closed(self) -> None:
        for platform, name in PLATFORM_PACKAGES.items():
            with self.subTest(platform=platform):
                self.out = Path(self.tmp.name) / f"out-{platform}"
                scenario = copy.deepcopy(self.scenario)
                scenario["release"]["assets"] = [a for a in scenario["release"]["assets"]
                                                 if a["name"] != name]
                del scenario["assets"][name]
                results = self.run_with(scenario)
                for check in ("release-assets", "download-assets", f"binary-{platform}-checksum",
                              f"binary-{platform}-package-validation",
                              f"binary-{platform}-sbom-validation",
                              f"binary-{platform}-attestation", f"binary-{platform}-sbom-attestation",
                              f"binary-{platform}-sbom-predicate-matches-spdx"):
                    self.assertFailed(results, check)

    def test_wrongly_named_binary_package_fails(self) -> None:
        scenario = copy.deepcopy(self.scenario)
        wrong = f"luminumbra-{VERSION}-linux.tar.gz"
        scenario["release"]["assets"] = [{"name": wrong if a["name"] == LINUX_PACKAGE else a["name"]}
                                         for a in scenario["release"]["assets"]]
        scenario["assets"][wrong] = scenario["assets"].pop(LINUX_PACKAGE)
        results = self.run_with(scenario)
        self.assertFailed(results, "release-assets")
        self.assertFailed(results, "binary-linux-checksum")

    def test_binary_checksum_mismatch_fails(self) -> None:
        for platform, name, sums in (("linux", LINUX_PACKAGE, LINUX_SUMS),
                                     ("windows", WINDOWS_PACKAGE, WINDOWS_SUMS)):
            with self.subTest(platform=platform):
                scenario = copy.deepcopy(self.scenario)
                scenario["assets"][name] = scenario["assets"][name] + b" tampered"
                self.assertFailed(self.run_with(scenario), f"binary-{platform}-checksum")
                scenario = copy.deepcopy(self.scenario)
                scenario["assets"][sums] = f"{'0' * 64}  {name}\n".encode("utf-8")
                self.assertFailed(self.run_with(scenario), f"binary-{platform}-checksum")

    def test_binary_checksum_file_must_list_the_package(self) -> None:
        scenario = copy.deepcopy(self.scenario)
        scenario["assets"][WINDOWS_SUMS] = b""
        self.assertFailed(self.run_with(scenario), "binary-windows-checksum")
        scenario = copy.deepcopy(self.scenario)
        scenario["assets"][LINUX_SUMS] += b"0" * 64 + b"  unexpected.bin\n"
        self.assertFailed(self.run_with(scenario), "binary-linux-checksum")

    def test_binary_checksum_requires_spdx_entry_and_matching_bytes(self):
        for platform, spdx, sums in (("linux", LINUX_SPDX, LINUX_SUMS),
                                      ("windows", WINDOWS_SPDX, WINDOWS_SUMS)):
            for mutation in ("omitted", "tampered", "duplicate", "missing asset"):
                with self.subTest(platform=platform, mutation=mutation):
                    self.out = Path(self.tmp.name) / f"out-{platform}-{mutation}"
                    scenario = copy.deepcopy(self.scenario)
                    assets = scenario["assets"]
                    if mutation == "omitted":
                        assets[sums] = b"".join(line for line in assets[sums].splitlines(keepends=True)
                                                if not line.endswith(spdx.encode() + b"\n"))
                    elif mutation == "tampered":
                        assets[spdx] += b"tampered"
                    elif mutation == "duplicate":
                        assets[sums] += next(line + b"\n" for line in assets[sums].splitlines()
                                             if line.endswith(spdx.encode()))
                    else:
                        del assets[spdx]
                    results = self.run_with(scenario)
                    self.assertFailed(results, f"binary-{platform}-checksum")
                    if mutation == "missing asset":
                        self.assertFailed(results, f"binary-{platform}-sbom-validation")

    def test_invalid_binary_package_fails(self) -> None:
        scenario = copy.deepcopy(self.scenario)
        scenario["validators"][WINDOWS_PACKAGE] = (1, "forbidden package entry", "")
        results = self.run_with(scenario)
        self.assertFailed(results, "binary-windows-package-validation")
        self.assertEqual(results["binary-linux-package-validation"].status, "PASS")

    def test_binary_attestation_failure_fails(self) -> None:
        scenario = copy.deepcopy(self.scenario)
        scenario["attest"][(LINUX_PACKAGE, SLSA_PRED)] = (1, "")
        self.assertFailed(self.run_with(scenario), "binary-linux-attestation")

    def replace_binary_sbom(self, scenario, platform, raw):
        package, spdx, sums = (PLATFORM_PACKAGES[platform], PLATFORM_SPDX[platform],
                               PLATFORM_SUMS[platform])
        scenario["assets"][spdx] = raw
        scenario["assets"][sums] = (
            f"{hashlib.sha256(scenario['assets'][package]).hexdigest()}  {package}\n"
            f"{hashlib.sha256(raw).hexdigest()}  {spdx}\n").encode("utf-8")
        try:
            predicate = json.loads(raw)
        except (ValueError, UnicodeDecodeError):
            predicate = {}
        scenario["attest"][(package, verifier.SPDX_PREDICATE)] = (
            0, attestation_json(verifier.SPDX_PREDICATE, predicate))

    def test_binary_sbom_validation_refuses_even_with_matching_manifest_and_predicate(self):
        for platform in PLATFORM_PACKAGES:
            for defect in ("arbitrary bytes", "non SPDX JSON", "name", "version", "checksum",
                           "missing checksum", "filename"):
                with self.subTest(platform=platform, defect=defect):
                    scenario = copy.deepcopy(self.scenario)
                    document = json.loads(scenario["assets"][PLATFORM_SPDX[platform]])
                    package = document["packages"][0]
                    if defect == "arbitrary bytes":
                        raw = b"arbitrary bytes\x00\xff"
                    elif defect == "non SPDX JSON":
                        raw = generator.canonical_text({"name": "foreign"}).encode()
                    else:
                        if defect == "name":
                            package["name"] = "luminumbra-foreign"
                            document["name"] = f"{package['name']}-{VERSION}"
                        elif defect == "version":
                            package["versionInfo"] = "1.2.3"
                            document["name"] = f"{package['name']}-1.2.3"
                        elif defect == "checksum":
                            package["checksums"][0]["checksumValue"] = "0" * 64
                        elif defect == "missing checksum":
                            del package["checksums"]
                        else:
                            package["packageFileName"] = "foreign.zip"
                        document["documentNamespace"] = generator.document_namespace(document)
                        raw = generator.canonical_text(document).encode()
                    self.replace_binary_sbom(scenario, platform, raw)
                    results = self.run_with(scenario)
                    self.assertEqual(results[f"binary-{platform}-checksum"].status, "PASS")
                    if defect != "arbitrary bytes":
                        self.assertEqual(results[f"binary-{platform}-sbom-predicate-matches-spdx"].status, "PASS")
                    self.assertFailed(results, f"binary-{platform}-sbom-validation")
                    self.assertFalse(all(check.status == "PASS" for check in results.values()))

    def test_binary_sbom_attestation_must_exist_and_verify(self):
        for platform, package in PLATFORM_PACKAGES.items():
            with self.subTest(platform=platform, case="missing"):
                self.out = Path(self.tmp.name) / f"out-missing-{platform}"
                scenario = copy.deepcopy(self.scenario)
                del scenario["attest"][(package, verifier.SPDX_PREDICATE)]
                results = self.run_with(scenario)
                self.assertFailed(results, f"binary-{platform}-sbom-attestation")
                self.assertFailed(results, f"binary-{platform}-sbom-predicate-matches-spdx")
                self.assertEqual(results[f"binary-{platform}-sbom-validation"].status, "PASS")
                self.assertFalse(all(check.status == "PASS" for check in results.values()))
                # Provenance for the same package is independent and still passes.
                self.assertEqual(results[f"binary-{platform}-attestation"].status, "PASS")
            with self.subTest(platform=platform, case="wrong signer"):
                self.out = Path(self.tmp.name) / f"out-signer-{platform}"
                scenario = copy.deepcopy(self.scenario)
                other = certificate(signer=f"https://github.com/{REPO}/.github/workflows/other.yml@refs/tags/{TAG}")
                scenario["attest"][(package, verifier.SPDX_PREDICATE)] = (
                    0, attestation_json(verifier.SPDX_PREDICATE, json.loads(
                        scenario["assets"][PLATFORM_SPDX[platform]]), other))
                self.assertFailed(self.run_with(scenario), f"binary-{platform}-sbom-attestation")

    def replace_binary_document(self, scenario, platform, document):
        package, spdx, sums = (PLATFORM_PACKAGES[platform], PLATFORM_SPDX[platform], PLATFORM_SUMS[platform])
        payload = (json.dumps(document, indent=2, sort_keys=True) + "\n").encode("utf-8")
        scenario["assets"][spdx] = payload
        scenario["assets"][sums] = (
            f"{hashlib.sha256(scenario['assets'][package]).hexdigest()}  {package}\n"
            f"{hashlib.sha256(payload).hexdigest()}  {spdx}\n").encode("utf-8")
        results = json.loads(scenario["attest"][(package, verifier.SPDX_PREDICATE)][1])
        results[0]["verificationResult"]["statement"]["predicate"] = document
        scenario["attest"][(package, verifier.SPDX_PREDICATE)] = (0, json.dumps(results))

    def test_binary_sbom_wrong_identity_or_schema_is_refused_even_when_attested(self):
        for platform in PLATFORM_PACKAGES:
            for defect in ("version", "name", "schema", "empty packages", "missing creation", "file digest",
                           "package checksum", "empty package checksums", "unknown package algorithm"):
                with self.subTest(platform=platform, defect=defect):
                    scenario = copy.deepcopy(self.scenario)
                    document = json.loads(scenario["assets"][PLATFORM_SPDX[platform]])
                    if defect in ("version", "name"):
                        field = "versionInfo" if defect == "version" else "name"
                        document["packages"][0][field] = "wrong"
                        package = document["packages"][0]
                        document["name"] = f"{package['name']}-{package['versionInfo']}"
                    elif defect == "schema":
                        document["spdxVersion"] = "SPDX-2.2"
                    elif defect == "empty packages":
                        document["packages"] = []
                    elif defect == "missing creation":
                        del document["creationInfo"]
                    elif defect in ("package checksum", "empty package checksums", "unknown package algorithm"):
                        document["packages"][0]["checksums"] = (
                            [] if defect == "empty package checksums" else
                            [{"algorithm": "SHA1" if defect == "unknown package algorithm" else "SHA256",
                              "checksumValue": "0" * (40 if defect == "unknown package algorithm" else 64)}])
                    else:
                        document["files"][0]["checksums"][1]["checksumValue"] = "invalid"
                    document["documentNamespace"] = generator.document_namespace(document)
                    self.replace_binary_document(scenario, platform, document)
                    results = self.run_with(scenario)
                    self.assertEqual(results[f"binary-{platform}-checksum"].status, "PASS")
                    self.assertEqual(results[f"binary-{platform}-sbom-predicate-matches-spdx"].status, "PASS")
                    self.assertFailed(results, f"binary-{platform}-sbom-validation")

    def test_binary_sbom_attestation_binds_package_checksum_and_predicate_type(self):
        for platform, package in PLATFORM_PACKAGES.items():
            for defect in ("wrong digest", "missing subject", "empty subjects", "wrong algorithm",
                           "partial subject", "wrong type", "second result", "wrong subjects shape",
                           "wrong digest shape", "missing digest"):
                with self.subTest(platform=platform, defect=defect):
                    scenario = copy.deepcopy(self.scenario)
                    results = json.loads(scenario["attest"][(package, verifier.SPDX_PREDICATE)][1])
                    statement = results[0]["verificationResult"]["statement"]
                    if defect == "wrong digest":
                        statement["subject"][0]["digest"]["sha256"] = "0" * 64
                    elif defect == "missing subject":
                        del statement["subject"]
                    elif defect == "empty subjects":
                        statement["subject"] = []
                    elif defect == "wrong algorithm":
                        statement["subject"][0]["digest"] = {"sha512": "a" * 128}
                    elif defect == "partial subject":
                        statement["subject"] = [None]
                    elif defect == "wrong type":
                        statement["predicateType"] = verifier.SLSA_PREDICATE
                    elif defect == "wrong subjects shape":
                        statement["subject"] = {}
                    elif defect == "wrong digest shape":
                        statement["subject"][0]["digest"] = []
                    elif defect == "missing digest":
                        del statement["subject"][0]["digest"]
                    else:
                        results.append(copy.deepcopy(results[0]))
                        results[1]["verificationResult"]["statement"]["subject"] = []
                    scenario["attest"][(package, verifier.SPDX_PREDICATE)] = (0, json.dumps(results))
                    checks = self.run_with(scenario)
                    self.assertFailed(checks, f"binary-{platform}-sbom-attestation")

    def test_binary_sbom_validator_failure_or_deadline_is_refused(self):
        for platform, spdx in PLATFORM_SPDX.items():
            for failure in ((1, "", "SPDX schema: invalid"), (124, "", "command timed out"),
                            (127, "", "validator unavailable")):
                with self.subTest(platform=platform, failure=failure):
                    scenario = copy.deepcopy(self.scenario)
                    scenario["validators"][spdx] = failure
                    checks = self.run_with(scenario)
                    self.assertFailed(checks, f"binary-{platform}-sbom-validation")

    def test_binary_predicate_comparison_refuses_unreadable_inventory(self):
        for platform, spdx in PLATFORM_SPDX.items():
            with self.subTest(platform=platform):
                scenario = copy.deepcopy(self.scenario)
                # Keep the external validator successful to exercise the comparison's own
                # descriptor-based read refusal, independently of schema validation.
                scenario["validators"][spdx] = (0, "ok", "")
                with mock.patch.object(sbom_validator, "open_regular_file", side_effect=PermissionError("denied")):
                    checks = self.run_with(scenario)
                self.assertFailed(checks, f"binary-{platform}-sbom-predicate-matches-spdx")

    def test_source_sbom_attestation_requires_spdx_predicate_type(self):
        scenario = copy.deepcopy(self.scenario)
        results = json.loads(scenario["attest"][(ARCHIVE, verifier.SPDX_PREDICATE)][1])
        results[0]["verificationResult"]["statement"]["predicateType"] = verifier.SLSA_PREDICATE
        scenario["attest"][(ARCHIVE, verifier.SPDX_PREDICATE)] = (0, json.dumps(results))
        self.assertFailed(self.run_with(scenario), "attestation-sbom")

    def test_replaced_binary_spdx_sidecar_with_preserved_attestation_fails(self):
        # An asset-replacing attacker swaps the sidecar and rewrites the checksum manifest to
        # match, while the attested package and its original SBOM attestation stay in place.
        for platform, package in PLATFORM_PACKAGES.items():
            with self.subTest(platform=platform):
                self.out = Path(self.tmp.name) / f"out-{platform}"
                scenario = copy.deepcopy(self.scenario)
                spdx, sums = PLATFORM_SPDX[platform], PLATFORM_SUMS[platform]
                forged = b'{"name": "forged"}\n'
                scenario["assets"][spdx] = forged
                scenario["assets"][sums] = (
                    f"{hashlib.sha256(scenario['assets'][package]).hexdigest()}  {package}\n"
                    f"{hashlib.sha256(forged).hexdigest()}  {spdx}\n").encode("utf-8")
                results = self.run_with(scenario)
                self.assertEqual(results[f"binary-{platform}-checksum"].status, "PASS")
                self.assertEqual(results[f"binary-{platform}-attestation"].status, "PASS")
                self.assertFailed(results, f"binary-{platform}-sbom-predicate-matches-spdx")
                self.assertEqual(results[f"binary-{platform}-sbom-attestation"].status, "PASS")

    def test_binary_sbom_attestation_failure_is_recorded_not_raised(self):
        scenario = copy.deepcopy(self.scenario)
        scenario["attest"][(LINUX_PACKAGE, verifier.SPDX_PREDICATE)] = (0, json.dumps([{"verificationResult": []}]))
        results = self.run_with(scenario)
        self.assertFailed(results, "binary-linux-sbom-attestation")
        self.assertFailed(results, "binary-linux-sbom-predicate-matches-spdx")
        self.assertEqual(len(results), CHECK_COUNT)

    def test_dry_run_plan_verifies_binary_sbom_attestations(self) -> None:
        args = verifier.parse_args([
            "--repo", REPO, "--tag", TAG, "--expected-commit", COMMIT, "--out", str(self.out)])
        plan = verifier.plan_commands(args)
        for package in PLATFORM_PACKAGES.values():
            self.assertIn(verifier.cmd_attest(REPO, Path(args.out) / package, verifier.SPDX_PREDICATE,
                                              False, COMMIT), plan)
        for platform, spdx in PLATFORM_SPDX.items():
            self.assertIn(verifier.cmd_validate_binary_sbom(
                sys.executable, Path(args.out) / spdx, Path(args.out) / PLATFORM_PACKAGES[platform],
                verifier.BINARY_SBOM_PACKAGES[platform], VERSION), plan)

    def test_dry_run_plan_validates_binary_sbom_with_independent_identity(self):
        for tag in (TAG, "v9.9.9-rc.1"):
            for source_only in (False, True):
                with self.subTest(tag=tag, source_only=source_only):
                    args = verifier.parse_args([
                        "--repo", REPO, "--tag", tag, "--expected-commit", COMMIT,
                        "--out", str(self.out), "--python", "sbom-python",
                        *(["--source-only"] if source_only else [])])
                    plan = verifier.plan_commands(args)
                    for platform, package in PLATFORM_PACKAGES.items():
                        command = verifier.cmd_validate_binary_sbom(
                            "sbom-python", self.out / PLATFORM_SPDX[platform], self.out / package,
                            verifier.BINARY_SBOM_PACKAGES[platform], tag[1:])
                        self.assertEqual(command in plan, not source_only)

    def test_dry_run_plan_covers_binary_packages(self) -> None:
        args = verifier.parse_args([
            "--repo", REPO, "--tag", TAG, "--expected-commit", COMMIT, "--out", str(self.out)])
        plan = [" ".join(cmd) for cmd in verifier.plan_commands(args)]
        for name in (LINUX_PACKAGE, WINDOWS_PACKAGE, LINUX_SUMS, WINDOWS_SUMS):
            self.assertTrue(any(f"--pattern {name}" in line for line in plan), name)

    def test_native_verdict_pass_is_reported(self) -> None:
        self.assertEqual(self.run_with()["native-verdicts"].status, "PASS")
        self.write_verdict("survey.json", mode="survey", checks=native_verdict()["checks"][3:6])
        self.assertEqual(self.run_with()["native-verdicts"].status, "PASS")

    def test_smoke_is_optional_but_validated_when_present(self):
        from test_native_smoke import smoke_record
        self.assertEqual(self.run_with()["native-verdicts"].status, "PASS")
        report = smoke_record(VERSION, COMMIT)
        path = self.verdicts / "smoke.json"
        path.write_text(json.dumps(report), encoding="utf-8")
        self.assertEqual(self.run_with()["native-verdicts"].status, "PASS")
        report["frames"]["count"] = 1
        path.write_text(json.dumps(report), encoding="utf-8")
        self.assertFailed(self.run_with(), "native-verdicts")

    def test_native_verdict_structure_is_required(self):
        passing = native_verdict()
        checks = passing["checks"]
        cases = (
            ("missing id", {"checks": [{k: v for k, v in checks[0].items() if k != "id"}, *checks[1:]]}),
            ("duplicate id", {"checks": [*checks, checks[0]]}),
            ("missing weather_churn", {"checks": [c for c in checks if c["id"] != "weather_churn"]}),
            ("survey missing frame_health", {"mode": "survey", "checks": checks[:1]}),
            ("frame count", {"frame_records": passing["frame_records"][:-1]}),
            ("unknown mode", {"mode": "other"}),
            ("bool revision", {"rules_revision": True}),
            ("negative revision", {"rules_revision": -1}),
            ("missing revision", {"rules_revision": None}),
            ("invalid mode type", {"mode": []}),
            ("invalid records", {"frame_records": {}}),
            ("missing field", {"checks": [{k: v for k, v in checks[0].items() if k != "detail"}, *checks[1:]]}),
            ("extra field", {"checks": [dict(checks[0], extra=True), *checks[1:]]}),
            ("empty id", {"checks": [dict(checks[0], id=""), *checks[1:]]}),
            ("invalid id type", {"checks": [dict(checks[0], id=1), *checks[1:]]}),
            ("non-object check", {"checks": [None, *checks[1:]]}),
            ("empty checks", {"checks": []}),
            ("non-list checks", {"checks": {}}),
            ("unmeasured check", {"checks": [dict(checks[0], status="unmeasured"), *checks[1:]]}),
            ("failed check", {"checks": [dict(checks[0], status="fail"), *checks[1:]]}),
        )
        for label, overrides in cases:
            report = dict(passing, **overrides)
            with self.subTest(label=label):
                self.write_verdict("timelapse.json", **report)
                self.assertFailed(self.run_with(), "native-verdicts")

    def test_missing_native_verdicts_fail(self) -> None:
        shutil.rmtree(self.verdicts)
        self.assertFailed(self.run_with(), "native-verdicts")
        self.verdicts.mkdir()
        self.assertFailed(self.run_with(), "native-verdicts")

    def test_unsupplied_native_verdicts_fail(self) -> None:
        args = verifier.parse_args([
            "--repo", REPO, "--tag", TAG, "--expected-commit", COMMIT,
            "--out", str(self.out), "--source-root", self.tmp.name, "--python", sys.executable])
        results = {c.name: c for c in verifier.run_checks(args, FakeRunner(self.scenario))[0]}
        self.assertFailed(results, "native-verdicts")

    def test_failing_native_verdict_fails(self) -> None:
        for outcome in ("fail", "unmeasured"):
            with self.subTest(outcome=outcome):
                self.write_verdict("survey.json", verdict=outcome)
                self.assertFailed(self.run_with(), "native-verdicts")
        (self.verdicts / "survey.json").unlink()
        self.write_verdict("check.json", checks=[{"id": "twilight_cliff", "status": "fail"}])
        self.assertFailed(self.run_with(), "native-verdicts")

    def test_native_verdict_must_match_release(self) -> None:
        for overrides in ({"engine_version": "0.0.1"}, {"git_sha": "f" * 12},
                          {"schema": "luminumbra.verdict.v2"}, {"frames": 0}):
            with self.subTest(overrides=overrides):
                self.write_verdict("timelapse.json", **overrides)
                self.assertFailed(self.run_with(), "native-verdicts")

    def test_native_verdict_may_come_from_qualified_commit(self) -> None:
        for options in ((), ("--qualified-commit", QUALIFIED), ("--source-only",)):
            with self.subTest(options=options):
                self.write_verdict("timelapse.json", git_sha=QUALIFIED[:12])
                scenario = self.source_only_scenario() if "--source-only" in options else self.scenario
                result = self.run_with(scenario, *options)["native-verdicts"]
                self.assertEqual(result.status, "PASS", result.detail)

    def test_record_accepts_size_boundary_and_crlf_size_output(self):
        self.write_verdict("timelapse.json", git_sha=QUALIFIED[:12])
        for size in (len(self.scenario["record"]), verifier.gates.RECORD_LIMIT):
            with self.subTest(size=size):
                scenario = copy.deepcopy(self.scenario)
                scenario["record"] = scenario["record"].ljust(size, b" ")
                scenario["record_size"] = (0, f"{size}\r\n".encode(), "")
                result = self.run_with(scenario)["native-verdicts"]
                self.assertEqual(result.status, "PASS", result.detail)

    def test_record_os_errors_are_named_failures(self):
        args = verifier.parse_args(self.cli_args())
        runner = FakeRunner(self.scenario)
        original = runner.run_bytes
        def read(argv, cwd=None):
            if argv[0] == "git":
                raise OSError("cannot read repository")
            return original(argv, cwd=cwd)
        with mock.patch.object(runner, "run_bytes", side_effect=read):
            results = {c.name: c for c in verifier.run_checks(args, runner)[0]}
        self.assertFailed(results, "native-verdicts")
        self.assertIn(self.scenario["record_path"], results["native-verdicts"].detail)

    def test_explicit_qualified_commit_must_match_record_even_for_tag_verdict(self):
        result = self.run_with(self.scenario, "--qualified-commit", COMMIT)["native-verdicts"]
        self.assertEqual(result.status, "FAIL")
        self.assertIn(self.scenario["record_path"], result.detail)
        self.assertIn("does not match", result.detail)

    def test_missing_or_unreadable_record_fails_even_with_explicit_commit(self):
        for key, response in (("record_tree", (0, b"", "")),
                              ("record_tree", (1, b"", "unreadable tree")),
                              ("record_tree", (124, b"", "command timed out")),
                              ("record_size", (1, b"", "unreadable size")),
                              ("record_read", (1, b"", "unreadable blob")),
                              ("record_read", (124, b"", "command timed out")),
                              ("record_read", (0, b"partial", ""))):
            for options in ((), ("--qualified-commit", QUALIFIED)):
                with self.subTest(key=key, response=response, options=options):
                    scenario = copy.deepcopy(self.scenario)
                    scenario[key] = response
                    result = self.run_with(scenario, *options)["native-verdicts"]
                    self.assertEqual(result.status, "FAIL", result.detail)
                    self.assertIn(scenario["record_path"], result.detail)

    def test_invalid_records_never_fall_back_to_tag_commit(self):
        record = json.loads(self.scenario["record"])
        pending = dict(record, qualified_commit=None, gates=[
            dict(gate, status="pending", evidence="") for gate in record["gates"]])
        for data in (b"", b"{", b"\xff", b"[]", json.dumps(pending).encode(),
                     json.dumps(dict(record, version="0.0.1")).encode(),
                     json.dumps(dict(record, gates=[])).encode(),
                     json.dumps(dict(record, unknown=True)).encode(),
                     b'{"version":"9.9.9","version":"9.9.9"}',
                     b"[" * 33 + b"]" * 33):
            for options in ((), ("--qualified-commit", QUALIFIED)):
                with self.subTest(data=data, options=options):
                    scenario = copy.deepcopy(self.scenario)
                    scenario["record"] = data
                    result = self.run_with(scenario, *options)["native-verdicts"]
                    self.assertEqual(result.status, "FAIL", result.detail)
                    self.assertIn(scenario["record_path"], result.detail)

    def test_record_metadata_and_size_fail_closed_before_blob_read(self):
        path = self.scenario["record_path"]
        for key, value in (("record_tree", b"partial"),
                           ("record_tree", f"120000 blob {RECORD_BLOB}\t{path}\0".encode()),
                           ("record_tree", f"100644 blob {RECORD_BLOB}\twrong.json\0".encode()),
                           ("record_tree", f"100644 blob invalid\t{path}\0".encode()),
                           ("record_tree", b"malformed\0"),
                           ("record_size", b""), ("record_size", b"-1\n"),
                           ("record_size", b"invalid\n"), ("record_size", b"9" * 21),
                           ("record_size", str(verifier.gates.RECORD_LIMIT + 1).encode())):
            with self.subTest(key=key, value=value):
                scenario = copy.deepcopy(self.scenario)
                scenario[key] = (0, value, "")
                runner = FakeRunner(scenario)
                args = verifier.parse_args(self.cli_args())
                results = {c.name: c for c in verifier.run_checks(args, runner)[0]}
                self.assertFailed(results, "native-verdicts")
                self.assertIn(path, results["native-verdicts"].detail)
                self.assertNotIn(["git", "--no-replace-objects", "cat-file", "blob", RECORD_BLOB],
                                 runner.calls)

    def test_tagged_record_ignores_worktree_and_uses_source_root(self):
        path = Path(self.tmp.name) / self.scenario["record_path"]
        path.parent.mkdir(parents=True)
        path.write_text("invalid worktree record", encoding="utf-8")
        args = verifier.parse_args(self.cli_args())
        runner = FakeRunner(self.scenario)
        with mock.patch.object(runner, "run_bytes", wraps=runner.run_bytes) as run_bytes:
            checks = {c.name: c for c in verifier.run_checks(args, runner)[0]}
        self.assertEqual(checks["native-verdicts"].status, "PASS")
        record_calls = [call for call in run_bytes.call_args_list if call.args[0][0] == "git"]
        self.assertEqual([call.args[0] for call in record_calls], [
            verifier.cmd_gate_record(COMMIT, VERSION),
            verifier.cmd_git_blob("-s", RECORD_BLOB), verifier.cmd_git_blob("blob", RECORD_BLOB),
            ["git", "--no-replace-objects", "ls-tree", "-z", COMMIT, "--",
             f"docs/release-gates/verdicts/v{VERSION}/"],
            verifier.cmd_git_blob("-s", runner.verdict_blob("timelapse.json")),
            # The tagged verdict is read lazily, once each for the byte comparison, the
            # content validation and the provenance check.
            *[verifier.cmd_git_blob("blob", runner.verdict_blob("timelapse.json"))] * 3,
        ])
        for call in record_calls:
            self.assertEqual(call.kwargs["cwd"], Path(self.tmp.name))

    def test_supplied_verdicts_must_match_tagged_bytes_and_names(self):
        original = (self.verdicts / "timelapse.json").read_bytes()
        self.scenario["tagged_verdicts"] = {"timelapse.json": original}
        cases = ({"timelapse.json": original + b" "},
                 {"timelapse.json": original, "extra.json": original},
                 {"other.json": original}, {})
        for files in cases:
            for path in self.verdicts.iterdir():
                path.unlink()
            for name, data in files.items():
                (self.verdicts / name).write_bytes(data)
            result = self.run_with()["native-verdicts"]
            self.assertEqual(result.status, "FAIL", result.detail)
            if files:
                self.assertIn("does not match tagged tree", result.detail)
                self.assertIn("timelapse.json" if len(files) == 1 else "extra.json", result.detail)
            else:
                self.assertIn("no .json verdict files", result.detail)

    def padded_verdicts(self, count: int, size: int) -> Dict[str, bytes]:
        for path in self.verdicts.iterdir():
            path.unlink()
        files = {}
        for index in range(count):
            data = json.dumps({"pad": chr(ord("a") + index) * size}).encode()
            (self.verdicts / f"{index}.json").write_bytes(data)
            files[f"{index}.json"] = data
        return files

    def test_verdict_comparison_never_holds_every_payload_at_once(self):
        # A reader reserves its size bound up front, so shrink the bound to leave the
        # many-file total clearly above one file plus that reservation.
        limit, count, size = 1024 * 1024, 16, 512 * 1024
        self.scenario["tagged_verdicts"] = self.padded_verdicts(count, size)
        args = verifier.parse_args(self.cli_args())
        runner = FakeRunner(self.scenario)
        with mock.patch.object(verifier.gates, "VERDICT_LIMIT", limit):
            tracemalloc.start()
            try:
                checks = {c.name: c for c in verifier.run_checks(args, runner)[0]}
                peak = tracemalloc.get_traced_memory()[1]
            finally:
                tracemalloc.stop()
        # The files match, so the comparison passes and validation reports the padded schema.
        self.assertNotIn("does not match tagged tree", checks["native-verdicts"].detail)
        # Holding the supplied payloads alone would take count * size (8 MiB).
        self.assertLess(peak, 4 * 1024 * 1024, f"peak {peak} bytes for {count} files of {size} bytes")

    def test_verdict_verification_reads_supplied_and_tagged_files_lazily(self):
        original = verifier.gates.read_verdict_file
        reads = []
        files = self.padded_verdicts(3, 64)
        self.scenario["tagged_verdicts"] = files

        def counting(root, name, directory_fd):
            reads.append(name)
            return original(root, name, directory_fd)

        with mock.patch.object(verifier.gates, "read_verdict_directory",
                               side_effect=AssertionError("bulk read")), \
                mock.patch.object(verifier.gates, "read_verdict_file", counting):
            results = self.run_with()
        self.assertNotIn("bulk read", results["native-verdicts"].detail)
        # One supplied read per file, taken when its bytes are compared and then dropped.
        self.assertEqual(sorted(reads), ["0.json", "1.json", "2.json"])

    def test_supplied_directory_membership_change_during_comparison_is_refused(self):
        original = verifier.gates.read_verdict_file

        def add_after_read(root, name, directory_fd):
            result = original(root, name, directory_fd)
            (self.verdicts / "late.json").write_bytes(result)
            return result

        with mock.patch.object(verifier.gates, "read_verdict_file", add_after_read):
            result = self.run_with()["native-verdicts"]
        self.assertEqual(result.status, "FAIL", result.detail)
        self.assertIn("changed while reading", result.detail)
        self.assertIn("late.json", result.detail)

    def test_tagged_verdict_tree_refusals(self):
        prefix = f"docs/release-gates/verdicts/v{VERSION}/"
        blob = FakeRunner.verdict_blob("timelapse.json")
        for listing in (b"", b"partial", b"malformed\0",
                        f"120000 blob {blob}\t{prefix}timelapse.json\0".encode(),
                        f"040000 tree {blob}\t{prefix}timelapse.json\0".encode(),
                        f"100644 blob invalid\t{prefix}timelapse.json\0".encode(),
                        f"100644 blob {blob}\twrong/timelapse.json\0".encode(),
                        f"100644 blob {blob}\t{prefix}nested/timelapse.json\0".encode(),
                        f"100644 blob {blob}\t{prefix}\0".encode(),
                        (f"100644 blob {blob}\t{prefix}timelapse.json\0" * 2).encode()):
            scenario = copy.deepcopy(self.scenario)
            scenario["verdict_tree"] = (0, listing, "")
            with self.subTest(listing=listing):
                result = self.run_with(scenario)["native-verdicts"]
                self.assertEqual(result.status, "FAIL", result.detail)
                self.assertIn(prefix, result.detail)
        for key, response in (("verdict_tree", (1, b"", "unreadable tree")),
                              ("verdict_tree", (124, b"", "command timed out")),
                              ("verdict_size", (1, b"", "unreadable size")),
                              ("verdict_read", (1, b"", "unreadable blob")),
                              ("verdict_read", (124, b"", "command timed out")),
                              ("verdict_read", (0, b"partial", ""))):
            scenario = copy.deepcopy(self.scenario)
            scenario[key] = response
            with self.subTest(key=key, response=response):
                result = self.run_with(scenario)["native-verdicts"]
                self.assertEqual(result.status, "FAIL", result.detail)
                self.assertIn(prefix, result.detail)

    def test_verdict_metadata_size_and_count_checked_before_blob_read(self):
        for value in (b"", b"-1", b"invalid", b"9" * 21,
                      str(verifier.gates.VERDICT_LIMIT + 1).encode()):
            scenario = copy.deepcopy(self.scenario)
            scenario["verdict_size"] = (0, value, "")
            runner = FakeRunner(scenario)
            result = {c.name: c for c in verifier.run_checks(
                verifier.parse_args(self.cli_args()), runner)[0]}["native-verdicts"]
            self.assertEqual(result.status, "FAIL", result.detail)
            self.assertNotIn(verifier.cmd_git_blob("blob", runner.verdict_blob("timelapse.json")), runner.calls)
        scenario = copy.deepcopy(self.scenario)
        scenario["tagged_verdicts"] = {f"{index}.json": b"{}" for index in range(65)}
        runner = FakeRunner(scenario)
        checks = {c.name: c for c in verifier.run_checks(verifier.parse_args(self.cli_args()), runner)[0]}
        self.assertFailed(checks, "native-verdicts")
        self.assertIn("too many files", checks["native-verdicts"].detail)
        self.assertFalse(any(call[:4] == ["git", "--no-replace-objects", "cat-file", "blob"]
                             and call[-1] != RECORD_BLOB for call in runner.calls))

    def test_matching_hand_written_tagged_verdict_is_still_refused(self):
        for mutate in (lambda report: report.update(frame_records=[None] * report["frames"]),
                       lambda report: report["checks"][0].update(measured=0.2),
                       lambda report: report.update(verdict="fail")):
            report = native_verdict()
            mutate(report)
            data = json.dumps(report).encode()
            (self.verdicts / "timelapse.json").write_bytes(data)
            self.scenario["tagged_verdicts"] = {"timelapse.json": data}
            result = self.run_with()["native-verdicts"]
            self.assertEqual(result.status, "FAIL", result.detail)
            self.assertIn("native verdict timelapse.json", result.detail)

    def test_symlinked_verdict_root_is_refused(self):
        target = self.verdicts
        self.verdicts = Path(self.tmp.name) / "linked-verdicts"
        with report_symlink(self.verdicts, target):
            result = self.run_with()["native-verdicts"]
            self.assertEqual(result.status, "FAIL", result.detail)
            self.assertIn("not a symlink", result.detail)

    def test_tagged_verdict_os_errors_name_the_path(self):
        runner = FakeRunner(self.scenario)
        read = runner.run_bytes
        def fail(argv, cwd=None):
            if "ls-tree" in argv and "/verdicts/" in argv[-1]:
                raise OSError("cannot read tree")
            return read(argv, cwd=cwd)
        with mock.patch.object(runner, "run_bytes", side_effect=fail):
            results = {c.name: c for c in verifier.run_checks(verifier.parse_args(self.cli_args()), runner)[0]}
        self.assertFailed(results, "native-verdicts")
        self.assertIn(f"docs/release-gates/verdicts/v{VERSION}/", results["native-verdicts"].detail)

    def test_tagged_verdict_ignores_other_extensions_and_accepts_size_boundary(self):
        raw = (self.verdicts / "timelapse.json").read_bytes()
        self.assertGreater(verifier.gates.VERDICT_LIMIT, len(raw))
        limit = len(raw) + 64
        data = raw.ljust(limit, b" ")
        (self.verdicts / "timelapse.json").write_bytes(data)
        self.scenario["tagged_verdicts"] = {"notes.txt": b"ignored", "timelapse.json": data}
        prefix = f"docs/release-gates/verdicts/v{VERSION}/"
        self.scenario["verdict_tree"] = (0, (
            f"120000 blob {FakeRunner.verdict_blob('notes.txt')}\t{prefix}notes.txt\0"
            f"100755 blob {FakeRunner.verdict_blob('timelapse.json')}\t{prefix}timelapse.json\0"
        ).encode(), "")
        self.scenario["verdict_size"] = (0, f"{len(data)}\r\n".encode(), "")
        with mock.patch.object(verifier.gates, "VERDICT_LIMIT", limit):
            result = self.run_with()["native-verdicts"]
        self.assertEqual(result.status, "PASS", result.detail)

    def test_tagged_smoke_size_bound_is_distinct_and_checked_before_read(self):
        with mock.patch.object(verifier.gates, "VERDICT_LIMIT", 16), \
                mock.patch.object(verifier.gates, "SMOKE_LIMIT", 64):
            for name, limit in (("smoke.json", 64), ("timelapse.json", 16)):
                for size in (limit, limit + 1):
                    with self.subTest(name=name, size=size):
                        data = b"{}".ljust(size, b" ")
                        scenario = copy.deepcopy(self.scenario)
                        scenario["tagged_verdicts"] = {name: data}
                        runner = FakeRunner(scenario)
                        args = verifier.parse_args(self.cli_args())
                        if size == limit:
                            self.assertEqual(verifier.tagged_verdict_files(
                                args, runner, Path(self.tmp.name), VERSION), {name: data})
                        else:
                            with self.assertRaisesRegex(verifier.gates.GateError,
                                                        f"{name} exceeds size limit"):
                                verifier.tagged_verdict_files(args, runner, Path(self.tmp.name), VERSION)
                            self.assertNotIn(verifier.cmd_git_blob("blob", runner.verdict_blob(name)),
                                             runner.calls)

    def test_dry_run_plan_includes_tagged_record(self):
        args = verifier.parse_args(self.cli_args())
        self.assertIn(["git", "--no-replace-objects", "ls-tree", "-z", COMMIT, "--",
                       self.scenario["record_path"]], verifier.plan_commands(args))

    # Finding 4: refuse an existing report path (symlink or any file) before network work.

    def test_symlinked_report_refused_before_network(self) -> None:
        self.out.mkdir(parents=True)
        victim = Path(self.tmp.name) / "victim.txt"
        victim.write_text("keep", encoding="utf-8")
        link = verifier.report_path(self.out)
        with report_symlink(link, victim):
            runner = FakeRunner(self.scenario)
            stderr = io.StringIO()
            with contextlib.redirect_stderr(stderr):
                rc = verifier.main(self.cli_args(), runner=runner)
            self.assertEqual(rc, 2)
            self.assertEqual(runner.calls, [])
            self.assertIn("symlink", stderr.getvalue())
            self.assertEqual(victim.read_text(encoding="utf-8"), "keep")
            self.assertTrue(link.is_symlink())

    def test_dangling_symlink_report_refused_without_creating_target(self) -> None:
        self.out.mkdir(parents=True)
        target = Path(self.tmp.name) / "nowhere.json"
        link = verifier.report_path(self.out)
        with report_symlink(link, target):
            runner = FakeRunner(self.scenario)
            stderr = io.StringIO()
            with contextlib.redirect_stderr(stderr):
                rc = verifier.main(self.cli_args(), runner=runner)
            self.assertEqual(rc, 2)
            self.assertEqual(runner.calls, [])
            self.assertIn("symlink", stderr.getvalue())
            self.assertTrue(link.is_symlink())
            self.assertFalse(target.exists())

    def test_symlinked_report_refused_without_symlink_privilege(self) -> None:
        # Model Windows Python 3.14 queries that bypass lstat, even on POSIX.
        with mock.patch.object(os, "symlink", side_effect=PermissionError(errno.EACCES, "denied")), \
                mock.patch.object(os.path, "lexists", new=os.path.exists), \
                mock.patch.object(os.path, "islink", return_value=False), \
                mock.patch.object(Path, "is_symlink", new=lambda path: os.path.islink(path)):
            self.test_symlinked_report_refused_before_network()

    def test_dangling_symlink_report_refused_without_symlink_privilege(self) -> None:
        with mock.patch.object(os, "symlink", side_effect=PermissionError(errno.EACCES, "denied")), \
                mock.patch.object(os.path, "lexists", new=os.path.exists), \
                mock.patch.object(os.path, "islink", return_value=False), \
                mock.patch.object(Path, "is_symlink", new=lambda path: os.path.islink(path)):
            self.test_dangling_symlink_report_refused_without_creating_target()

    def test_existing_regular_report_refused(self) -> None:
        self.out.mkdir(parents=True)
        report = verifier.report_path(self.out)
        report.write_text("old", encoding="utf-8")
        runner = FakeRunner(self.scenario)
        with contextlib.redirect_stderr(io.StringIO()):
            rc = verifier.main(self.cli_args(), runner=runner)
        self.assertEqual(rc, 2)
        self.assertEqual(runner.calls, [])
        self.assertEqual(report.read_text(encoding="utf-8"), "old")

    def test_fresh_output_writes_regular_report(self) -> None:
        with contextlib.redirect_stdout(io.StringIO()):
            rc = verifier.main(self.cli_args(), runner=FakeRunner(self.scenario))
        self.assertEqual(rc, 0)
        report = verifier.report_path(self.out)
        self.assertTrue(report.is_file())
        self.assertFalse(report.is_symlink())
        self.assertEqual(json.loads(report.read_text(encoding="utf-8"))["overall"], "PASS")


class BinarySbomValidatorTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.path = Path(self.temp.name) / "binary.spdx.json"
        self.document = binary_spdx_document("windows", VERSION)
        self.digest = hashlib.sha256(b"windows package bytes").hexdigest()
        self.argv = [str(self.path), "--binary", "--package-name", "luminumbra-windows",
                     "--package-version", VERSION, "--package-sha256", self.digest]
        self.write_document()

    def write_document(self):
        self.document["documentNamespace"] = generator.document_namespace(self.document)
        self.path.write_text(generator.canonical_text(self.document), encoding="utf-8", newline="\n")

    def invoke(self, expected, argv=None, schema_error=None):
        with mock.patch.object(sbom_validator, "validate_schema", side_effect=schema_error) as schema, \
                contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()) as error:
            self.assertEqual(sbom_validator.main(self.argv if argv is None else argv), expected, error.getvalue())
        return schema, error.getvalue()

    def test_binary_cli_validates_recorded_profile_and_optional_package_sha256(self):
        schema, _ = self.invoke(0)
        schema.assert_called_once_with(self.document)
        with mock.patch.object(sbom_validator, "BINARY_SBOM_LIMIT", self.path.stat().st_size):
            self.invoke(0)
        self.document["packages"][0]["checksums"] = [{"algorithm": "SHA256", "checksumValue": self.digest}]
        self.write_document()
        self.invoke(0)

    def test_binary_cli_refuses_schema_errors(self):
        schema, error = self.invoke(1, schema_error=ValueError("SPDX schema: invalid metadata"))
        schema.assert_called_once_with(self.document)
        self.assertIn("SPDX schema", error)

    def test_binary_cli_refuses_partial_duplicate_noncanonical_and_unknown_json(self):
        original = self.path.read_bytes()
        payloads = (b"", b"{", b"\xff", b"null", b"[]", b"true", b'{"name":NaN}',
                    original[:-1], original.replace(b"\n", b"\r\n"),
                    original.replace(b'"spdxVersion": "SPDX-2.3"',
                                     b'"spdxVersion": "SPDX-2.3", "spdxVersion": "SPDX-2.3"'),
                    b"[" * 33 + b"0" + b"]" * 33)
        for payload in payloads:
            with self.subTest(payload=payload[:80]):
                self.path.write_bytes(payload)
                self.invoke(1)

    def test_binary_cli_refuses_unreadable_oversized_and_changed_input(self):
        self.invoke(1, [self.temp.name, *self.argv[1:]])
        link = Path(self.temp.name) / "linked.spdx.json"
        with report_symlink(link, self.path):
            self.invoke(1, [str(link), *self.argv[1:]])
        for failure in (PermissionError("denied"), FileNotFoundError("missing")):
            with self.subTest(failure=failure), \
                    mock.patch.object(sbom_validator, "open_regular_file", side_effect=failure):
                self.invoke(1)
        with mock.patch.object(sbom_validator, "BINARY_SBOM_LIMIT", 10):
            self.invoke(1)
        for size in (self.path.stat().st_size - 1, self.path.stat().st_size + 1):
            with self.subTest(size=size), self.path.open("rb") as stream:
                opened = contextlib.nullcontext((stream, mock.Mock(st_size=size)))
                with mock.patch.object(sbom_validator, "open_regular_file", return_value=opened):
                    self.invoke(1)

    def test_binary_cli_refuses_invalid_digest_and_checksum_metadata(self):
        for digest in ("", "0" * 63, "A" * 64, "unknown"):
            with self.subTest(digest=digest):
                self.invoke(1, self.argv[:-1] + [digest])
        for checksums in (None, [], [{"algorithm": "SHA256", "checksumValue": "0" * 64}],
                          [{"algorithm": "SHA1", "checksumValue": "0" * 40}],
                          [{"algorithm": "SHA256", "checksumValue": self.digest}] * 2):
            with self.subTest(checksums=checksums):
                self.document["packages"][0]["checksums"] = checksums
                self.write_document()
                self.invoke(1)

    def test_binary_cli_refuses_incompatible_or_missing_mode_arguments(self):
        for argv in (self.argv + ["--archive", "source.tar"], self.argv + ["--source-date-epoch", "0"],
                     self.argv[:-2], [item for item in self.argv if item != "--binary"],
                     [item for item in self.argv if item != "--binary"]
                     + ["--archive", "source.tar", "--source-date-epoch", "0"]):
            with self.subTest(argv=argv), contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                sbom_validator.main(argv)


class TargetRunner(verifier.Runner):
    def __init__(self):
        self.calls = []
        self.run_data = {"conclusion": "success", "run_started_at": "2026-01-02T03:04:05Z"}
        self.pages = [{"jobs": [{"name": "publish", "conclusion": "success"}]}]
        self.releases = [{"tagName": TAG, "isDraft": False, "publishedAt": "2026-01-02T03:04:05Z"}]
        self.runs = {"workflow_dispatch": [{"headSha": COMMIT}], "push": []}
        self.failure = None

    def run(self, argv, cwd=None):
        self.calls.append(list(argv))
        if self.failure is not None:
            return self.failure
        if argv[:2] == ["gh", "api"]:
            data = self.pages if "/jobs?" in argv[2] else self.run_data
        elif argv[:3] == ["gh", "release", "list"]:
            data = self.releases
        elif argv[:3] == ["gh", "run", "list"]:
            data = self.runs[argv[argv.index("--event") + 1]]
        else:
            raise AssertionError(argv)
        return 0, json.dumps(data), ""


class ResolveReleaseTargetTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.output = Path(self.temp.name) / "output"
        self.runner = TargetRunner()

    def invoke(self, *mode, ok=True):
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()) as stderr:
            status = resolver.main(["--repo", REPO, "--github-output", str(self.output), *mode], self.runner)
        self.assertEqual(status, 0 if ok else 1, stderr.getvalue())
        if not ok:
            self.assertFalse(self.output.exists(), "lookup failures must not emit workflow outputs")
        return stderr.getvalue()

    def test_automatic_resolves_exact_boundary_and_successful_source_run(self):
        self.invoke("--release-cut-run", "123")
        self.assertEqual(self.output.read_bytes(), f"tag={TAG}\ncommit={COMMIT}\n".encode())
        self.assertEqual(self.runner.calls[0], ["gh", "api", f"repos/{REPO}/actions/runs/123"])
        self.assertIn("--paginate", self.runner.calls[1])
        self.assertIn("--slurp", self.runner.calls[1])
        self.assertIn("--exclude-drafts", self.runner.calls[2])
        self.assertEqual(self.runner.calls[3], ["gh", "run", "list", "--repo", REPO, "--workflow", "release.yml",
                                               "--branch", TAG, "--event", "workflow_dispatch", "--status", "success",
                                               "--limit", "1", "--json", "headSha"])

    def test_publish_on_later_page_and_created_at_fallback(self):
        self.runner.pages.insert(0, {"jobs": [{"name": "decide", "conclusion": "success"}]})
        self.runner.run_data = {"conclusion": "success", "created_at": "2026-01-02T03:04:04Z"}
        self.invoke("--release-cut-run", "123")
        self.assertIn(f"commit={COMMIT}", self.output.read_text(encoding="utf-8"))

    def test_noop_never_queries_releases_or_source_runs(self):
        for pages in ([{"jobs": []}], [{"jobs": [{"name": "publish", "conclusion": "skipped"}]}],
                      [{"jobs": [{"name": "publish", "conclusion": "failure"}]}]):
            with self.subTest(pages=pages):
                self.runner = TargetRunner()
                self.runner.pages = pages
                self.invoke("--release-cut-run", "123")
                self.assertEqual(self.output.read_bytes(), b"tag=\ncommit=\n")
                self.assertEqual(len(self.runner.calls), 2)
                self.output.unlink()

    def test_failed_cut_is_noop_without_any_job_lookup(self):
        self.runner.run_data["conclusion"] = "failure"
        self.invoke("--release-cut-run", "123")
        self.assertEqual(len(self.runner.calls), 1)
        self.assertEqual(self.output.read_bytes(), b"tag=\ncommit=\n")

    def test_empty_old_or_draft_releases_are_noop(self):
        for releases in ([], [dict(self.runner.releases[0], publishedAt="2026-01-02T03:04:04Z")],
                         [{"isDraft": True}]):
            with self.subTest(releases=releases):
                self.runner.releases = releases
                self.invoke("--release-cut-run", "123")
                self.assertEqual(self.output.read_bytes(), b"tag=\ncommit=\n")
                self.output.unlink()

    def test_multiple_or_saturated_releases_fail(self):
        release = self.runner.releases[0]
        for releases in ([release, dict(release, tagName="v9.9.10")], [release] * resolver.RELEASE_LIMIT):
            with self.subTest(count=len(releases)):
                self.runner.releases = releases
                self.invoke("--release-cut-run", "123", ok=False)

    def test_manual_explicit_commit_needs_no_lookup_and_appends(self):
        for seed in (b"existing=value\n", b"existing=value\r\n"):
            with self.subTest(seed=seed):
                self.output.write_bytes(seed)
                self.invoke("--tag", TAG, "--expected-commit", COMMIT)
                self.assertEqual(self.runner.calls, [])
                self.assertEqual(self.output.read_bytes(), seed + f"tag={TAG}\ncommit={COMMIT}\n".encode())

    def test_manual_resolves_dispatch_and_push_runs(self):
        for event in ("workflow_dispatch", "push"):
            with self.subTest(event=event):
                self.runner.runs = {"workflow_dispatch": [], "push": []}
                self.runner.runs[event] = [{"headSha": COMMIT}]
                self.invoke("--tag", TAG)
                self.assertIn(f"commit={COMMIT}", self.output.read_text(encoding="utf-8"))
                self.output.unlink()

    def test_missing_source_run_fails_in_both_modes_with_operator_remedy(self):
        self.runner.runs = {"workflow_dispatch": [], "push": []}
        for mode in (("--tag", TAG), ("--release-cut-run", "123")):
            with self.subTest(mode=mode):
                self.assertIn("pass expected_commit", self.invoke(*mode, ok=False))

    def test_prerelease_tag_is_accepted(self):
        self.invoke("--tag", "v0.3.2-rc.1", "--expected-commit", COMMIT)
        self.assertIn("tag=v0.3.2-rc.1", self.output.read_text(encoding="utf-8"))

    def test_lookup_errors_deadlines_partial_and_non_json_fail_without_outputs(self):
        for failure in ((1, "", "unreadable"), (124, "", "command timed out"),
                        (0, "{", ""), (0, "null", "")):
            with self.subTest(failure=failure):
                self.runner.failure = failure
                self.invoke("--release-cut-run", "123", ok=False)
                self.invoke("--tag", TAG, ok=False)

    def test_malformed_run_jobs_releases_and_commits_fail_closed(self):
        cases = {
            "run_data": ([], {}, {"conclusion": []}, {"conclusion": "unknown"}, {"conclusion": "success"},
                         {"conclusion": "success", "run_started_at": "invalid"}),
            "pages": (None, [], [{}], [{}] * 101, [{"jobs": None}], [{"jobs": [None]}],
                      [{"jobs": [None] * 101}],
                      [{"jobs": [{"name": "publish", "conclusion": "unknown"}]}],
                      [{"jobs": [{"name": "publish"}]}],
                      [{"jobs": [{"name": "publish", "conclusion": "success"}] * 2}]),
            "releases": ({}, [None], [{}], [{"isDraft": False}],
                         [{"isDraft": False, "publishedAt": "2026-02-30T00:00:00Z"}],
                         [{"isDraft": False, "publishedAt": "2026-01-02T03:04:05Z"}],
                         [{"isDraft": False, "publishedAt": "2026-01-02T03:04:05Z", "tagName": "v1.0.0\nextra=value"}]),
            "runs": ({"workflow_dispatch": {}}, {"workflow_dispatch": [None]},
                     {"workflow_dispatch": [{}]}, {"workflow_dispatch": [{"headSha": "A" * 40}]},
                     {"workflow_dispatch": [{"headSha": COMMIT}] * 2}),
        }
        for attribute, values in cases.items():
            for value in values:
                with self.subTest(attribute=attribute, value=value):
                    self.runner = TargetRunner()
                    setattr(self.runner, attribute, value)
                    self.invoke("--release-cut-run", "123", ok=False)

    def test_invalid_cli_values_and_modes_fail_before_lookup(self):
        modes = ((), ("--tag", TAG, "--release-cut-run", "123"),
                 ("--release-cut-run", "123", "--expected-commit", COMMIT),
                 ("--tag", "--evil"), ("--tag", "v1.2.3-dev"), ("--tag", "v1.2.3\n"),
                 ("--tag", TAG, "--expected-commit", "A" * 40), ("--tag", TAG, "--expected-commit", ""),
                 ("--release-cut-run", "0"), ("--release-cut-run", "1/../2"),
                 ("--release-cut-run", "9" * 21),
                 ("--repo", "bad/repo/extra", "--tag", TAG), ("--repo", "owner/repo\n", "--tag", TAG),
                 ("--tag", "v1.2.3-rc.0"), ("--tag", TAG, "--expected-commit", COMMIT + "\n"),
                 ("--github-output", "bad\npath", "--tag", TAG))
        for mode in modes:
            with self.subTest(mode=mode), contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                resolver.main(["--repo", REPO, "--github-output", str(self.output), *mode], self.runner)
        self.assertEqual(self.runner.calls, [])
        self.assertFalse(self.output.exists())

    def test_output_open_failure_is_reported(self):
        self.output.mkdir()
        with contextlib.redirect_stderr(io.StringIO()) as stderr:
            self.assertEqual(resolver.main(["--repo", REPO, "--tag", TAG, "--expected-commit", COMMIT,
                                            "--github-output", str(self.output)], self.runner), 1)
        self.assertIn("Cannot resolve release target", stderr.getvalue())


class WindowsPortabilityTests(unittest.TestCase):
    def test_report_bytes_are_lf_even_with_windows_text_default(self):
        with tempfile.TemporaryDirectory() as directory:
            args = verifier.parse_args(["--repo", REPO, "--tag", TAG,
                                        "--expected-commit", COMMIT, "--out", directory])
            real_fdopen = os.fdopen
            def windows_fdopen(fd, mode, **kwargs):
                kwargs.setdefault("newline", "\r\n")
                return real_fdopen(fd, mode, **kwargs)
            with mock.patch.object(os, "fdopen", side_effect=windows_fdopen):
                verifier.write_report(Path(directory), args, [verifier.Check("check", "PASS", "ok")], {})
            data = verifier.report_path(Path(directory)).read_bytes()
            self.assertNotIn(b"\r", data)
            self.assertTrue(data.endswith(b"\n"))

    def test_main_reconfigures_ansi_streams_before_printing_lossy_gh_output(self):
        with tempfile.TemporaryDirectory() as directory:
            args = ["--repo", REPO, "--tag", TAG, "--expected-commit", COMMIT, "--out", directory]
            stdout_bytes, stderr_bytes = io.BytesIO(), io.BytesIO()
            stdout = io.TextIOWrapper(stdout_bytes, encoding="ascii")
            stderr = io.TextIOWrapper(stderr_bytes, encoding="ascii")
            with contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr), \
                    mock.patch.object(verifier, "run_checks", return_value=([verifier.Check("gh", "FAIL", "bad \ufffd")], {})):
                self.assertEqual(verifier.main(args), 1)
                stdout.flush()
                self.assertEqual(stdout.encoding, "utf-8")
                self.assertEqual(stderr.encoding, "utf-8")
                self.assertEqual(stdout.errors, "replace")
                self.assertIn("bad \ufffd".encode(), stdout_bytes.getvalue())

    def test_main_reconfigures_stderr_before_early_refusal(self):
        with tempfile.TemporaryDirectory() as directory:
            args = ["--repo", REPO, "--tag", TAG, "--expected-commit", COMMIT, "--out", directory]
            data = io.BytesIO()
            stderr = io.TextIOWrapper(data, encoding="ascii")
            with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(stderr), \
                    mock.patch.object(verifier, "refuse_existing_report", return_value="bad \ufffd"):
                self.assertEqual(verifier.main(args), 2)
                stderr.flush()
                self.assertIn("bad \ufffd".encode(), data.getvalue())

    def test_git_archive_pins_config_in_live_and_plan_commands(self):
        args = verifier.parse_args(["--repo", REPO, "--tag", TAG, "--expected-commit", COMMIT, "--out", "output"])
        expected = ["git", "-c", "tar.umask=0002", "-c", "core.autocrlf=false", "-c", "core.eol=lf", "archive"]
        self.assertEqual(verifier.cmd_git_archive(Path("source.tar"), COMMIT, VERSION)[:8], expected)
        self.assertTrue(any(cmd[:8] == expected for cmd in verifier.plan_commands(args)))

    def test_git_archive_keeps_lf_under_windows_native_eol(self):
        # 12-02 #1672: Git for Windows defaults core.eol=native (CRLF); with core.autocrlf=false
        # alone, `git archive` still converted `* text=auto` files and archive-regenerated failed
        # against a valid Linux-produced release. Repo config simulates that default on any host.
        git = shutil.which("git")
        if git is None:
            self.skipTest("git is not installed")
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory) / "repo"
            root.mkdir()
            env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
            env.update(GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL=os.devnull, HOME=directory)

            def run(*argv):
                return subprocess.run([git, *argv], cwd=root, env=env, check=True,
                                      stdout=subprocess.PIPE, stderr=subprocess.PIPE).stdout

            run("init", "-q")
            (root / ".gitattributes").write_bytes(b"* text=auto\n")
            (root / "a.txt").write_bytes(b"hello\n")
            run("add", ".")
            run("-c", "user.name=Verify Test", "-c", "user.email=verify-test@example.invalid",
                "-c", "commit.gpgsign=false", "commit", "-qm", "fixture")
            run("config", "core.eol", "crlf")
            commit = run("rev-parse", "HEAD").decode().strip()
            tar_path = Path(directory) / "source.tar"
            run(*verifier.cmd_git_archive(tar_path, commit, VERSION)[1:])
            with tarfile.open(tar_path) as stream:
                self.assertEqual(stream.extractfile(f"luminumbra-{VERSION}/a.txt").read(), b"hello\n")

    def test_live_gzip_lookup_is_used_but_plan_stays_plain(self):
        with tempfile.TemporaryDirectory() as directory:
            args = verifier.parse_args(["--repo", REPO, "--tag", TAG, "--expected-commit", COMMIT,
                                        "--out", directory, "--source-only"])
            for executable in ("gzip", "C:/Git/usr/bin/gzip.exe", r"D:\msys64\usr\bin\gzip.EXE"):
                with self.subTest(executable=executable):
                    runner = FakeRunner(build_scenario())
                    with mock.patch.object(verifier, "find_gzip", return_value=executable) as find:
                        checks, _ = verifier.run_checks(args, runner)
                        find.assert_called_once_with()
                        self.assertIn(executable, [cmd[0] for cmd in runner.calls])
                        self.assertEqual(next(check.status for check in checks
                                              if check.name == "archive-regenerated"), "PASS")
                        self.assertIn(["gzip", "-n", "-c", str(Path("<tmp>/source.tar"))],
                                      verifier.plan_commands(args))

    def test_gzip_discovery_path_and_both_git_windows_layouts(self):
        for platform in ("nt", "posix"):
            with self.subTest(platform=platform):
                which = mock.Mock(return_value="selected-gzip")
                self.assertEqual(verifier.find_gzip(which=which, platform=platform), "selected-gzip")
                which.assert_called_once_with("gzip")
        for layout in ("cmd", "bin"):
            which = lambda name: None if name == "gzip" else f"C:/Program Files/Git/{layout}/git.exe"
            with self.subTest(layout=layout), mock.patch.object(Path, "is_file", return_value=True):
                self.assertEqual(verifier.find_gzip(which=which, platform="nt").replace("\\", "/"),
                                 "C:/Program Files/Git/usr/bin/gzip.exe")

    def test_gzip_discovery_missing_invalid_or_non_windows_falls_back(self):
        for platform, git in (("posix", "C:/Git/cmd/git.exe"), ("nt", None),
                              ("nt", "relative/cmd/git.exe"), ("nt", "C:/Git/other/git.exe")):
            which = mock.Mock(side_effect=lambda name: git if name == "git" else None)
            with self.subTest(platform=platform, git=git):
                self.assertEqual(verifier.find_gzip(which=which, platform=platform), "gzip")
            if platform == "posix":
                which.assert_called_once_with("gzip")
        for state in (False, PermissionError("denied")):
            kwargs = {"side_effect": state} if isinstance(state, Exception) else {"return_value": state}
            with self.subTest(state=state), mock.patch.object(Path, "is_file", **kwargs):
                self.assertEqual(verifier.find_gzip(which=lambda name: "C:/Git/cmd/git.exe" if name == "git" else None,
                                                   platform="nt"), "gzip")


class RunnerDecodingTests(unittest.TestCase):
    def test_undecodable_output_is_replaced_not_raised(self) -> None:
        code = "import sys; sys.stdout.buffer.write(b'bad \\xff byte'); sys.stderr.buffer.write(b'\\xfe')"
        rc, out, err = verifier.Runner().run([sys.executable, "-I", "-c", code])
        self.assertEqual(rc, 0)
        self.assertIn("bad", out)
        self.assertIn("\ufffd", out)
        self.assertIn("\ufffd", err)


if __name__ == "__main__":
    unittest.main()
