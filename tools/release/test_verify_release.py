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
import os
import shutil
import stat
import tarfile
import tempfile
import unittest
import sys
from pathlib import Path
from unittest import mock
from typing import Dict, List, Optional, Sequence, Tuple

# Import from this directory even under `python3 -I`, which drops the script directory from sys.path.
sys.path.insert(0, str(Path(__file__).resolve().parent))
import verify_release as verifier  # noqa: E402


REPO = "example-owner/example-repo"
TAG = "v9.9.9"
VERSION = "9.9.9"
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
CHECK_COUNT = 21
SIGNER = f"https://github.com/{REPO}/.github/workflows/release.yml@refs/tags/{TAG}"
SLSA_PRED = verifier.SLSA_PREDICATE
SIGNER_CHECKS = ("attestation-provenance-archive", "attestation-provenance-spdx",
                 "attestation-provenance-sha256sums", "attestation-sbom")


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
    linux_package, windows_package = b"linux package bytes", b"windows package bytes"
    linux_spdx, windows_spdx = b'{"name": "luminumbra-linux"}\n', b'{"name": "luminumbra-windows"}\n'
    # Both platform manifests cover the package and its SPDX sidecar.
    linux_sums = (f"{hashlib.sha256(linux_package).hexdigest()}  {LINUX_PACKAGE}\n"
                  f"{hashlib.sha256(linux_spdx).hexdigest()}  {LINUX_SPDX}\n").encode("utf-8")
    windows_sums = (f"{hashlib.sha256(windows_package).hexdigest()}  {WINDOWS_PACKAGE}\n"
                    f"{hashlib.sha256(windows_spdx).hexdigest()}  {WINDOWS_SPDX}\n").encode("utf-8")

    def attestation(predicate_type: str, predicate: object) -> str:
        return attestation_json(predicate_type, predicate, cert)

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
                    "assets": [{"name": name} for name in (
                        archive_name, spdx_name, SUMS, LINUX_PACKAGE, LINUX_SPDX, LINUX_SUMS,
                        WINDOWS_PACKAGE, WINDOWS_SPDX, WINDOWS_SUMS)]},
        "assets": {archive_name: archive, spdx_name: spdx, SUMS: sums,
                   LINUX_PACKAGE: linux_package, LINUX_SPDX: linux_spdx, LINUX_SUMS: linux_sums,
                   WINDOWS_PACKAGE: windows_package, WINDOWS_SPDX: windows_spdx,
                   WINDOWS_SUMS: windows_sums},
        "git_rc": 0,
        "validators": {},
        "attest": {
            (archive_name, verifier.SLSA_PREDICATE): (0, attestation(verifier.SLSA_PREDICATE, {})),
            (spdx_name, verifier.SLSA_PREDICATE): (0, attestation(verifier.SLSA_PREDICATE, {})),
            (SUMS, verifier.SLSA_PREDICATE): (0, attestation(verifier.SLSA_PREDICATE, {})),
            (archive_name, verifier.SPDX_PREDICATE): (0, attestation(verifier.SPDX_PREDICATE, spdx_doc)),
            (LINUX_PACKAGE, verifier.SLSA_PREDICATE): (0, attestation(verifier.SLSA_PREDICATE, {})),
            (WINDOWS_PACKAGE, verifier.SLSA_PREDICATE): (0, attestation(verifier.SLSA_PREDICATE, {})),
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
        if argv[:3] == ["gzip", "-n", "-c"] and len(argv) == 4:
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
        if argv[0] == "git":
            if argv[1] != "archive" or argv[-1] != COMMIT:
                return 1, "", f"git archive must target the expected commit: {argv}"
            output = [a for a in argv if a.startswith("--output=")]
            if len(output) != 1:
                return 1, "", "missing --output="
            Path(output[0].split("=", 1)[1]).write_bytes(self.s["tar"])
            return self.s["git_rc"], "", "" if self.s["git_rc"] == 0 else "git failed"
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
            if key == "validate_package.py" and Path(argv[2]).name in self.s["validators"]:
                return self.s["validators"][Path(argv[2]).name]
            return self.s["validators"].get(key, (0, "ok", ""))
        return 1, "", f"unexpected command: {argv}"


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
                if Path(path) == link:
                    return mock.Mock(st_mode=stat.S_IFLNK)
                return original_lstat(path, *args, **kwargs)
            def lexists(path):
                return Path(path) == link or original_lexists(path)
            def islink(path):
                return Path(path) == link or original_islink(path)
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
            for check in ("checksum", "package-validation", "attestation"):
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
        git_calls = [c for c in runner.calls if c[:2] == ["git", "archive"]]
        self.assertEqual(len(git_calls), 1)
        self.assertEqual(git_calls[0][-1], COMMIT)
        self.assertIn(["gzip", "-n", "-c", git_calls[0][-2].split("=", 1)[1]], runner.calls)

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
        self.assertIn(f"git archive --format=tar --prefix=luminumbra-{VERSION}/ "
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
        self.assertEqual(len(attest), 6)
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
        self.assertEqual(len(attest), 6)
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
                              f"binary-{platform}-attestation"):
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
                    self.assertFailed(self.run_with(scenario), f"binary-{platform}-checksum")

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

    def test_dry_run_plan_covers_binary_packages(self) -> None:
        args = verifier.parse_args([
            "--repo", REPO, "--tag", TAG, "--expected-commit", COMMIT, "--out", str(self.out)])
        plan = [" ".join(cmd) for cmd in verifier.plan_commands(args)]
        for name in (LINUX_PACKAGE, WINDOWS_PACKAGE, LINUX_SUMS, WINDOWS_SUMS):
            self.assertTrue(any(f"--pattern {name}" in line for line in plan), name)

    def test_native_verdict_pass_is_reported(self) -> None:
        self.assertEqual(self.run_with()["native-verdicts"].status, "PASS")
        self.write_verdict("survey.json", mode="survey", checks=native_verdict()["checks"][3:])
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
            verifier.cmd_git_blob("blob", runner.verdict_blob("timelapse.json")),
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
        data = (self.verdicts / "timelapse.json").read_bytes().ljust(verifier.gates.VERDICT_LIMIT, b" ")
        (self.verdicts / "timelapse.json").write_bytes(data)
        self.scenario["tagged_verdicts"] = {"notes.txt": b"ignored", "timelapse.json": data}
        prefix = f"docs/release-gates/verdicts/v{VERSION}/"
        self.scenario["verdict_tree"] = (0, (
            f"120000 blob {FakeRunner.verdict_blob('notes.txt')}\t{prefix}notes.txt\0"
            f"100755 blob {FakeRunner.verdict_blob('timelapse.json')}\t{prefix}timelapse.json\0"
        ).encode(), "")
        self.scenario["verdict_size"] = (0, f"{len(data)}\r\n".encode(), "")
        result = self.run_with()["native-verdicts"]
        self.assertEqual(result.status, "PASS", result.detail)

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
