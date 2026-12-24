#!/usr/bin/env python3
"""Independently verify a published Luminumbra release.

Run this from a fresh checkout independently of the release runner, either on an
operator machine or through the Verify published release workflow.
External commands (gh, git, and the release validators) go through an injectable
Runner so the logic can be exercised with fakes. The exit status is 0 only when
every check passes. A JSON report and a text table are written to --out.
The required --verdicts directory must match the native verdict files in the
expected tagged commit, including file names and every byte of their contents.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
from dataclasses import asdict, dataclass
from pathlib import Path, PureWindowsPath
from typing import Dict, Iterator, List, Mapping, Optional, Sequence, Tuple


SCHEMA = "luminumbra.verify_release.v1"
SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = Path(__file__).resolve().parents[2]
# The gate validator is standalone so that release.yml can run it in isolated mode. Its
# version, package-name and native-verdict rules are reused here rather than copied. The
# directory is appended, not prepended, so it can never shadow a standard module.
sys.path.append(str(SCRIPT_DIR))
import authenticode  # noqa: E402
import release_signing  # noqa: E402
import validate_release_gates as gates  # noqa: E402
import validate_sbom as sbom  # noqa: E402
SIGNER_WORKFLOW = ".github/workflows/release.yml"
SLSA_PREDICATE = "https://slsa.dev/provenance/v1"
SPDX_PREDICATE = "https://spdx.dev/Document/v2.3"
SUMS_NAME = "SHA256SUMS"
# Package name the source release workflow passes to generate_sbom.py --name.
SOURCE_SBOM_PACKAGE = "luminumbra-source"
# Package identities passed by the binary release jobs to generate_sbom.py --name.
BINARY_SBOM_PACKAGES = {"linux": "luminumbra-linux", "windows": "luminumbra-windows"}
REPORT_NAME = "verify-report.json"
SHA_LINE = re.compile(r"^([0-9a-f]{64}) [ *](.+)$")
REPO_PATTERN = re.compile(r"^[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+$")
PLATFORMS = ("linux", "windows")
SHA40_PATTERN = re.compile(r"^[0-9a-f]{40}$")


class Runner:
    """Runs external commands. Tests substitute an object with the same run()."""

    def run(self, argv: Sequence[str], cwd: Optional[Path] = None) -> Tuple[int, str, str]:
        try:
            proc = subprocess.run(
                list(argv),
                cwd=str(cwd) if cwd is not None else None,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                check=False,
                timeout=600,
            )
        except subprocess.TimeoutExpired:
            return 124, "", "command timed out"
        except OSError as exc:
            return 127, "", str(exc)
        return proc.returncode, proc.stdout, proc.stderr

    def run_bytes(self, argv: Sequence[str], cwd: Optional[Path] = None) -> Tuple[int, bytes, str]:
        """Like run(), but stdout is returned as raw bytes for binary-safe output."""
        try:
            proc = subprocess.run(
                list(argv),
                cwd=str(cwd) if cwd is not None else None,
                capture_output=True,
                check=False,
                timeout=600,
            )
        except subprocess.TimeoutExpired:
            return 124, b"", "command timed out"
        except OSError as exc:
            return 127, b"", str(exc)
        return proc.returncode, proc.stdout, proc.stderr.decode("utf-8", "replace")


# Status of an accepted Windows package without signatures. It does not fail a release.
UNSIGNED = "UNSIGNED"


@dataclass
class Check:
    name: str
    status: str
    detail: str


class ShapeError(Exception):
    """A response parsed as JSON but does not have the nested shape the checks rely on."""


def add_check(checks: List[Check], name: str, ok: bool, detail: str) -> bool:
    checks.append(Check(name, "PASS" if ok else "FAIL", detail))
    return ok


def record_failure(checks: List[Check], names: Sequence[str], exc: Exception) -> None:
    """Turn an exception raised while evaluating a section into FAIL checks for its names.

    Names that were already recorded before the exception are left alone, so a partial
    section never produces duplicate entries.
    """
    if isinstance(exc, ShapeError):
        detail = f"malformed response: {exc}"
    else:
        detail = f"unexpected response shape: {type(exc).__name__}: {exc}"
    recorded = {c.name for c in checks}
    for name in names:
        if name not in recorded:
            add_check(checks, name, False, detail)


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def parse_sums(text: str) -> Optional[List[Tuple[str, str]]]:
    entries: List[Tuple[str, str]] = []
    for line in text.splitlines():
        match = SHA_LINE.match(line)
        if match is None:
            return None
        entries.append((match.group(1), match.group(2)))
    return entries


def api_json(runner: Runner, argv: Sequence[str]) -> Tuple[bool, dict, str]:
    rc, out, err = runner.run(argv)
    if rc != 0:
        return False, {}, f"gh exit {rc}: {err.strip()[:300]}"
    try:
        data = json.loads(out)
    except ValueError:
        return False, {}, "non-JSON response"
    if not isinstance(data, dict):
        return False, {}, "unexpected JSON shape"
    return True, data, ""


def _obj(parent: dict, key: str) -> dict:
    """Return parent[key] as a dict; missing or null means {}; any other type is malformed."""
    value = parent.get(key)
    if value is None:
        return {}
    if not isinstance(value, dict):
        raise ShapeError(f"{key} must be a JSON object, got {type(value).__name__}")
    return value


def expected_signer(repo: str, tag: str) -> str:
    return f"https://github.com/{repo}/{SIGNER_WORKFLOW}@refs/tags/{tag}"


def certificate_of(result: dict) -> dict:
    verification = _obj(result, "verificationResult")
    return _obj(_obj(verification, "signature"), "certificate")


def signer_matches(result: dict, repo: str, tag: str) -> bool:
    """Exact signer identity check. Substring or other-field matches never count.

    buildSignerURI must be present and equal the expected workflow URI exactly. If a
    signerWorkflow field is present it must be the exact `<repo>/<workflow>@refs/tags/<tag>`.
    """
    certificate = certificate_of(result)
    if certificate.get("buildSignerURI") != expected_signer(repo, tag):
        return False
    if "signerWorkflow" in certificate:
        if certificate["signerWorkflow"] != f"{repo}/{SIGNER_WORKFLOW}@refs/tags/{tag}":
            return False
    return True


def commit_pinned(result: dict, commit: str) -> bool:
    """The attestation certificate must name the expected commit as its source digest.

    buildSignerDigest is checked too when present; a mismatch is a failure.
    """
    certificate = certificate_of(result)
    if certificate.get("sourceRepositoryDigest") != commit:
        return False
    build_digest = certificate.get("buildSignerDigest")
    if build_digest is not None and build_digest != commit:
        return False
    return True


def statement_of(result: dict) -> dict:
    return _obj(_obj(result, "verificationResult"), "statement")


# Command builders. Shared by live execution and --dry-run-plan.

def cmd_tag_ref(repo: str, tag: str) -> List[str]:
    return ["gh", "api", f"repos/{repo}/git/ref/tags/{tag}"]


def cmd_tag_object(repo: str, sha: str) -> List[str]:
    return ["gh", "api", f"repos/{repo}/git/tags/{sha}"]


def cmd_release(repo: str, tag: str) -> List[str]:
    return ["gh", "api", f"repos/{repo}/releases/tags/{tag}"]


def cmd_download(repo: str, tag: str, out: Path, name: str) -> List[str]:
    return ["gh", "release", "download", tag, "--repo", repo, "--dir", str(out),
            "--clobber", "--pattern", name]


def cmd_git_archive(tar_path: Path, commit: str, version: str) -> List[str]:
    # Same tree as release.yml's `git archive ... HEAD` on the tag checkout; the commit is
    # the one the signed tag points at, so it is pinned explicitly here.
    # Pin the release runner's default tar mode and disable checkout conversion:
    # an operator's global git configuration must not change regenerated bytes.
    # core.autocrlf=false alone leaves core.eol=native, which is CRLF on Git for Windows
    # and converts `* text=auto` files, so the end-of-line style is pinned to LF too.
    return ["git", "-c", "tar.umask=0002", "-c", "core.autocrlf=false", "-c", "core.eol=lf",
            "archive", "--format=tar", f"--prefix=luminumbra-{version}/",
            f"--output={tar_path}", commit]


def find_gzip(*, which=None, platform=None) -> str:
    """Find GNU gzip, including Git for Windows when its usr/bin is off PATH.

    Lookup and platform are injectable so both Windows layouts run in offline
    tests on any host. An unavailable fallback preserves the existing failure.
    """
    which = which if which is not None else shutil.which
    platform = platform if platform is not None else os.name
    gzip = which("gzip")
    if gzip:
        return gzip
    if platform == "nt":
        git = which("git")
        if git:
            parent = PureWindowsPath(git).parent
            if parent.is_absolute() and parent.name.lower() in ("cmd", "bin"):
                candidate = parent.parent / "usr" / "bin" / "gzip.exe"
                try:
                    if Path(str(candidate)).is_file():
                        return str(candidate)
                except OSError:
                    pass
    return "gzip"


def cmd_gzip(tar_path: Path, executable: str = "gzip") -> List[str]:
    # Mirrors `... | gzip -n` in release.yml, reading the tar from a file instead of a pipe.
    return [executable, "-n", "-c", str(tar_path)]


def cmd_gate_record(commit: str, version: str) -> List[str]:
    return ["git", "--no-replace-objects", "ls-tree", "-z", commit, "--",
            f"docs/release-gates/v{version}.json"]


def cmd_git_blob(operation: str, blob: str) -> List[str]:
    return ["git", "--no-replace-objects", "cat-file", operation, blob]


def native_evidence_waived(args: argparse.Namespace, runner: Runner, source_root: Path, version: str) -> bool:
    """The validator's pre-1.0 waiver, read from the immutable tagged tree."""
    if gates.native_evidence_required(version):
        return False
    rc, entries, err = runner.run_bytes(
        ["git", "ls-tree", "-z", args.expected_commit, "--", f"docs/release-gates/v{version}.json",
         f"docs/release-gates/verdicts/v{version}"], cwd=source_root)
    gates.require(rc == 0, f"cannot read tagged tree (exit {rc}): {err.strip()[:200]}")
    return not entries


def tagged_record_bytes(args: argparse.Namespace, runner: Runner, source_root: Path,
                        version: str) -> bytes:
    """Read a regular, size-bounded record from the immutable tagged tree."""
    record_path = f"docs/release-gates/v{version}.json"
    try:
        rc, entry, err = runner.run_bytes(cmd_gate_record(args.expected_commit, version), cwd=source_root)
        gates.require(rc == 0, f"cannot read tagged tree (exit {rc}): {err.strip()[:200]}")
        gates.require(entry.endswith(b"\0") and entry.count(b"\0") == 1,
                      "missing committed gate record")
        metadata, name = entry[:-1].split(b"\t", 1)
        fields = metadata.split()
        gates.require(len(fields) == 3 and fields[0] in (b"100644", b"100755")
                      and fields[1] == b"blob" and name == record_path.encode("utf-8"),
                      "gate record must be a regular committed file")
        blob = fields[2].decode("ascii")
        gates.require(SHA40_PATTERN.fullmatch(blob) is not None, "invalid gate record blob ID")
        rc, size_text, err = runner.run_bytes(cmd_git_blob("-s", blob), cwd=source_root)
        gates.require(rc == 0, f"cannot read gate record size (exit {rc}): {err.strip()[:200]}")
        gates.require(re.fullmatch(rb"[0-9]{1,20}(?:\r?\n)?", size_text) is not None,
                      "invalid gate record size")
        size = int(size_text)
        # Probe the same immutable blob before allocating its contents: at most 64 KiB.
        gates.require(size <= gates.RECORD_LIMIT, "gate record exceeds size limit")
        rc, data, err = runner.run_bytes(cmd_git_blob("blob", blob), cwd=source_root)
        gates.require(rc == 0, f"cannot read gate record blob (exit {rc}): {err.strip()[:200]}")
        gates.require(len(data) == size, "gate record blob size mismatch")
        return data
    except (ValueError, OSError) as exc:
        raise gates.GateError(f"{record_path}: {exc}") from exc


def qualified_commit(args: argparse.Namespace, data: bytes, version: str) -> str:
    """The qualified commit named by the validated gate record bytes read from the tagged tree."""
    record_path = f"docs/release-gates/v{version}.json"
    try:
        qualified = gates.validate_record(gates.parse_json(data, gates.RECORD_LIMIT), version)
        gates.require(args.qualified_commit is None or args.qualified_commit == qualified,
                      f"--qualified-commit {args.qualified_commit} does not match "
                      f"record qualified_commit {qualified}")
        return qualified
    except (ValueError, OSError) as exc:
        raise gates.GateError(f"{record_path}: {exc}") from exc


class TaggedVerdicts(Mapping):
    """Non-caching name -> bytes view of the verdict blobs in the expected tagged tree.

    Sizes are probed and bounded up front. Each lookup reads one immutable blob and checks
    it against its probed size, so a caller that drops the bytes before the next lookup
    holds one payload at a time instead of every verdict at once.
    """

    def __init__(self, runner: Runner, source_root: Path, prefix: str, blobs: Dict[str, str],
                 sizes: Dict[str, int]) -> None:
        self._runner = runner
        self._prefix = prefix
        self._source_root = source_root
        self._blobs = blobs
        self._sizes = sizes

    def __getitem__(self, name: str) -> bytes:
        if name not in self._blobs:
            raise KeyError(name)
        try:
            rc, data, err = self._runner.run_bytes(cmd_git_blob("blob", self._blobs[name]),
                                                   cwd=self._source_root)
            gates.require(rc == 0, f"native verdict {name} cannot read blob (exit {rc}): {err.strip()[:200]}")
            gates.require(len(data) == self._sizes[name], f"native verdict {name} blob size mismatch")
        except (ValueError, OSError) as exc:
            raise gates.GateError(f"{self._prefix}: {exc}") from exc
        return data

    def __contains__(self, name: object) -> bool:
        return name in self._blobs

    def __iter__(self) -> Iterator[str]:
        return iter(sorted(self._blobs))

    def __len__(self) -> int:
        return len(self._blobs)


def tagged_verdict_files(args: argparse.Namespace, runner: Runner, source_root: Path,
                         version: str) -> TaggedVerdicts:
    """List regular verdict blobs at the expected commit and probe their sizes.

    The returned mapping reads each blob only when it is looked up.
    """
    prefix = f"docs/release-gates/verdicts/v{version}/"
    prefix_bytes = prefix.encode("utf-8")
    try:
        rc, listing, err = runner.run_bytes(
            ["git", "--no-replace-objects", "ls-tree", "-z", args.expected_commit, "--", prefix],
            cwd=source_root)
        gates.require(rc == 0, f"cannot read tagged tree (exit {rc}): {err.strip()[:200]}")
        gates.require(not listing or listing.endswith(b"\0"), "incomplete tagged tree listing")
        blobs = {}
        for entry in listing.split(b"\0")[:-1]:
            metadata, path = entry.split(b"\t", 1)
            gates.require(path.startswith(prefix_bytes), "unexpected tagged verdict path")
            name = os.fsdecode(path[len(prefix_bytes):])
            gates.require(bool(name) and "/" not in name, "verdict must be a direct child")
            if not name.endswith(".json"):
                continue
            fields = metadata.split()
            gates.require(len(fields) == 3 and fields[0] in (b"100644", b"100755")
                          and fields[1] == b"blob", f"native verdict {name} must be a regular committed file")
            blob = fields[2].decode("ascii")
            gates.require(SHA40_PATTERN.fullmatch(blob) is not None, f"native verdict {name} invalid blob ID")
            gates.require(name not in blobs, f"duplicate tagged verdict {name}")
            blobs[name] = blob
            gates.require(len(blobs) <= gates.VERDICT_FILE_LIMIT, "native verdict directory has too many files")
        gates.require(bool(blobs), "tagged tree contains no .json verdict files")
        sizes = {}
        for name, blob in sorted(blobs.items()):
            rc, size_text, err = runner.run_bytes(cmd_git_blob("-s", blob), cwd=source_root)
            gates.require(rc == 0, f"native verdict {name} cannot read size (exit {rc}): {err.strip()[:200]}")
            gates.require(re.fullmatch(rb"[0-9]{1,20}(?:\r?\n)?", size_text) is not None,
                          f"native verdict {name} invalid blob size")
            size = int(size_text)
            # Bound each immutable blob before allocation: smoke 64 MiB, captures 16 MiB.
            limit = gates.SMOKE_LIMIT if name == "smoke.json" else gates.VERDICT_LIMIT
            gates.require(size <= limit, f"native verdict {name} exceeds size limit")
            sizes[name] = size
        return TaggedVerdicts(runner, source_root, prefix, blobs, sizes)
    except (ValueError, OSError) as exc:
        raise gates.GateError(f"{prefix}: {exc}") from exc


def require_matching_verdicts(supplied: Mapping[str, bytes], tagged: Mapping[str, bytes]) -> None:
    """Compare names, then bytes one file at a time; lazy mappings keep one pair resident."""
    missing = sorted(tagged.keys() - supplied.keys())
    extra = sorted(supplied.keys() - tagged.keys())
    differing = sorted(name for name in supplied.keys() & tagged.keys() if supplied[name] != tagged[name])
    gates.require(not (missing or extra or differing),
                  f"native verdict directory does not match tagged tree: missing={missing}, "
                  f"extra={extra}, differing={differing}")


def cmd_attest(repo: str, subject: Path, predicate: str, signer_workflow: bool,
               commit: str) -> List[str]:
    argv = ["gh", "attestation", "verify", str(subject), "--repo", repo,
            "--source-digest", commit]
    if signer_workflow:
        argv += ["--signer-workflow", f"{repo}/{SIGNER_WORKFLOW}"]
    return argv + ["--predicate-type", predicate, "--format", "json"]


def cmd_validate_package(archive: Path) -> List[str]:
    return [sys.executable, str(SCRIPT_DIR / "validate_package.py"), str(archive)]


def cmd_commit_epoch(commit: str) -> List[str]:
    return ["git", "--no-replace-objects", "show", "-s", "--format=%ct", commit]


def cmd_validate_sbom(python: str, spdx: Path, archive: Path, epoch: str, version: str) -> List[str]:
    # The package identity comes from the tag under verification, never from the downloaded inventory.
    return [python, str(SCRIPT_DIR / "validate_sbom.py"), str(spdx), "--archive", str(archive),
            "--source-date-epoch", epoch, "--package-name", SOURCE_SBOM_PACKAGE,
            "--package-version", version]


def asset_names(version: str) -> Tuple[str, str]:
    return (f"luminumbra-{version}-source.tar.gz", f"luminumbra-{version}-source.spdx.json")


def cmd_validate_binary_sbom(python: str, spdx: Path, package: Path,
                             package_name: str, version: str) -> List[str]:
    return [python, str(SCRIPT_DIR / "validate_sbom.py"), str(spdx), "--binary", "--package", str(package),
            "--package-name", package_name, "--package-version", version]


def binary_assets(version: str, source_only: bool = False) -> Dict[str, Dict[str, str]]:
    """Per-platform package, SBOM and checksum names, as the release workflow uploads them."""
    if source_only:
        return {}
    packages = gates.binary_package_names(version)
    return {platform: {"package": packages[platform],
                       "spdx": f"luminumbra-{platform}.spdx.json",
                       "sums": f"SHA256SUMS-{platform}"}
            for platform in PLATFORMS}


def all_asset_names(version: str, source_only: bool = False) -> List[str]:
    names = list(asset_names(version)) + [SUMS_NAME]
    for entry in binary_assets(version, source_only).values():
        names += [entry["package"], entry["spdx"], entry["sums"]]
    return names


def signature_assets(version: str, source_only: bool, observed: Sequence[str]) -> List[str]:
    """The manifest and signature to expect: always when the version or a trusted key
    demands them, otherwise only when the release page offers one of them."""
    names = release_signing.signature_names(version)
    keys = release_signing.load_config(release_signing.CONFIG).keys_for(version)
    required = release_signing.signature_required(version, keys)
    return names if not source_only and (required or set(names) & set(observed)) else []


def check_signatures(checks: List[Check], runner: Runner, out: Path, version: str,
                     assets: Sequence[str]) -> None:
    """Unsigned passes only where the publication gate allowed it, and says so."""
    try:
        config = release_signing.load_config(release_signing.CONFIG)
        key = release_signing.verify_manifest(out, version, list(assets), config)
        add_check(checks, "release-signature", True,
                  f"signed by release key SHA-256 {key}" if key else "unsigned; allowed before 1.0.0")
    except Exception as exc:
        record_failure(checks, ["release-signature"], exc)
    try:
        signed = authenticode.check_package(
            out / gates.binary_package_names(version)["windows"],
            config.publishers_for(version), runner.run)
        if signed:
            add_check(checks, "windows-authenticode", True,
                      "programs signed by a trusted publisher" if os.name == "nt"
                      else "programs match their embedded signatures; only Windows checks the publisher")
        else:
            # Its own status: an unsigned package is accepted, but it has not passed a signature check.
            checks.append(Check("windows-authenticode", UNSIGNED,
                                "unsigned; the programs carry no signature and no publisher covers this version"))
    except Exception as exc:
        record_failure(checks, ["windows-authenticode"], exc)


def plan_commands(args: argparse.Namespace) -> List[List[str]]:
    version = args.tag[1:]
    archive_name, spdx_name = asset_names(version)
    out = Path(args.out)
    python = args.python or sys.executable
    archive, spdx = out / archive_name, out / spdx_name
    commit = args.expected_commit
    plan = [cmd_tag_ref(args.repo, args.tag), cmd_tag_object(args.repo, "<tag-object-sha>"),
            cmd_release(args.repo, args.tag)]
    plan += [cmd_download(args.repo, args.tag, out, name)
             for name in all_asset_names(version, args.source_only)
             + signature_assets(version, args.source_only, [])]
    plan.append(cmd_git_archive(Path("<tmp>/source.tar"), commit, version))
    plan.append(cmd_gzip(Path("<tmp>/source.tar")))
    plan.append(cmd_validate_package(archive))
    plan.append(cmd_commit_epoch(commit))
    plan.append(cmd_validate_sbom(python, spdx, archive, "<commit-epoch>", version))
    plan.append(cmd_attest(args.repo, archive, SLSA_PREDICATE, True, commit))
    plan.append(cmd_attest(args.repo, spdx, SLSA_PREDICATE, True, commit))
    plan.append(cmd_attest(args.repo, out / SUMS_NAME, SLSA_PREDICATE, True, commit))
    plan.append(cmd_attest(args.repo, archive, SPDX_PREDICATE, False, commit))
    for platform, entry in binary_assets(version, args.source_only).items():
        package = out / entry["package"]
        plan.append(cmd_validate_package(package))
        plan.append(cmd_validate_binary_sbom(python, out / entry["spdx"], package,
                                              BINARY_SBOM_PACKAGES[platform], version))
        plan.append(cmd_attest(args.repo, package, SLSA_PREDICATE, True, commit))
        plan.append(cmd_attest(args.repo, package, SPDX_PREDICATE, False, commit))
    plan += [cmd_gate_record(commit, version), cmd_git_blob("-s", "<gate-record-blob>"),
             cmd_git_blob("blob", "<gate-record-blob>")]
    plan += [["git", "--no-replace-objects", "ls-tree", "-z", commit, "--",
              f"docs/release-gates/verdicts/v{version}/"],
             cmd_git_blob("-s", "<verdict-blob>"), cmd_git_blob("blob", "<verdict-blob>")]
    return plan


def check_sbom_attestation(checks: List[Check], runner: Runner, repo: str, tag: str,
                           expected: str, subject: Path, spdx_path: Path,
                           attest_check: str, predicate_check: str,
                           subject_digest: Optional[str] = None) -> None:
    """Verify a package's SPDX SBOM attestation and compare its predicate with the sidecar.

    The attestation must come from this repository's release workflow at the expected
    commit, and every attested predicate must equal the downloaded SPDX JSON, so replacing
    the sidecar and its checksum manifest cannot pass while the attested package is kept.
    """
    try:
        argv = cmd_attest(repo, subject, SPDX_PREDICATE, False, expected)
        ok, results, detail = attestation_results(runner, argv)
        signer_ok = ok and all(signer_matches(r, repo, tag) for r in results)
        commit_ok = ok and all(commit_pinned(r, expected) for r in results)
        binding_ok = ok and all(sbom_statement_matches(statement_of(r), subject_digest) for r in results)
        add_check(checks, attest_check, ok and signer_ok and commit_ok and binding_ok,
                  detail or f"{len(results)} SBOM attestation(s); signer identity "
                  f"{'matches' if signer_ok else 'does NOT match'} "
                  f"{expected_signer(repo, tag)}; source digest "
                  f"{'pinned' if commit_ok else 'NOT pinned'} to {expected}; "
                  f"SPDX predicate type/package digest {'matches' if binding_ok else 'does NOT match'}")
        try:
            if subject_digest is None:
                local_spdx = json.loads(spdx_path.read_text(encoding="utf-8"))
            else:
                _, local_spdx = sbom.read_binary_sbom(spdx_path)
        except ValueError:
            local_spdx = None
        predicates = [statement_of(r).get("predicate") for r in results] if ok else []
        pred_ok = ok and local_spdx is not None and all(p == local_spdx for p in predicates)
        add_check(checks, predicate_check, pred_ok,
                  f"{len(predicates)} attested predicate(s) compared with downloaded SPDX JSON"
                  if pred_ok else "attested SBOM predicate differs from downloaded SPDX or was unavailable")
    except Exception as exc:
        record_failure(checks, [attest_check, predicate_check], exc)


def sbom_statement_matches(statement: dict, digest: Optional[str]) -> bool:
    if statement.get("predicateType") != SPDX_PREDICATE:
        return False
    if digest is None:
        return True
    subjects = statement.get("subject")
    return isinstance(subjects, list) and bool(subjects) and all(
        isinstance(subject, dict) and isinstance(subject.get("digest"), dict)
        and subject["digest"].get("sha256") == digest for subject in subjects)


def run_checks(args: argparse.Namespace, runner: Runner) -> Tuple[List[Check], Dict[str, dict]]:
    repo, tag, expected = args.repo, args.tag, args.expected_commit
    version = tag[1:]
    archive_name, spdx_name = asset_names(version)
    parsed_version = gates.parse_release_version(version)
    binaries = binary_assets(version, args.source_only)
    expected_assets = all_asset_names(version, args.source_only)
    out = Path(args.out)
    source_root = Path(args.source_root) if args.source_root else REPO_ROOT
    python = args.python or sys.executable
    checks: List[Check] = []

    # Tag object: annotated, pointing at the expected commit, and GitHub-verified.
    try:
        ok, ref, err = api_json(runner, cmd_tag_ref(repo, tag))
        ref_obj = _obj(ref, "object") if ok else {}
        tag_sha = ref_obj.get("sha") if ref_obj.get("type") == "tag" else None
        if tag_sha is not None and not isinstance(tag_sha, str):
            raise ShapeError("object.sha must be a string")
        tag_data: dict = {}
        if tag_sha:
            _, tag_data, err2 = api_json(runner, cmd_tag_object(repo, tag_sha))
            err = err or err2
        tag_obj = _obj(tag_data, "object")
        verification = _obj(tag_data, "verification")
        add_check(checks, "tag-annotated-commit",
                  bool(tag_sha) and tag_obj.get("type") == "commit" and tag_obj.get("sha") == expected,
                  f"ref type={ref_obj.get('type')!r}; tag object -> {tag_obj.get('type')!r} "
                  f"{tag_obj.get('sha')!r}; expected commit {expected}" + (f"; {err}" if err else ""))
        add_check(checks, "tag-github-verified", verification.get("verified") is True,
                  f"verification.verified={verification.get('verified')!r} "
                  f"reason={verification.get('reason')!r}")
    except Exception as exc:
        record_failure(checks, ["tag-annotated-commit", "tag-github-verified"], exc)

    # Release metadata: published, flagged as a prerelease exactly when the version is
    # X.Y.Z-rc.N, and exactly the assets required by the selected release mode.
    observed: List[str] = []
    try:
        ok, release, err = api_json(runner, cmd_release(repo, tag))
        add_check(checks, "release-state",
                  ok and release.get("draft") is False
                  and release.get("prerelease") is parsed_version.is_prerelease,
                  f"draft={release.get('draft')!r} prerelease={release.get('prerelease')!r} "
                  f"expected prerelease={parsed_version.is_prerelease!r}"
                  + (f"; {err}" if err else ""))
        asset_problems: List[str] = []
        if ok:
            raw_assets = release.get("assets", [])
            if not isinstance(raw_assets, list):
                raise ShapeError(f"assets must be a list, got {type(raw_assets).__name__}")
            for index, entry in enumerate(raw_assets):
                if not isinstance(entry, dict):
                    asset_problems.append(f"entry {index} is {type(entry).__name__}, not an object")
                elif not isinstance(entry.get("name"), str):
                    asset_problems.append(f"entry {index} has no string name")
                else:
                    observed.append(entry["name"])
        observed.sort()
        if asset_problems:
            add_check(checks, "release-assets", False,
                      "malformed asset entries: " + "; ".join(asset_problems))
        else:
            wanted = sorted(expected_assets + signature_assets(version, args.source_only, observed))
            add_check(checks, "release-assets", ok and observed == wanted,
                      f"observed={observed} expected={wanted}"
                      + (f"; {err}" if err else ""))
    except Exception as exc:
        record_failure(checks, ["release-state", "release-assets"], exc)

    # Download the exact assets into the output directory.
    out.mkdir(parents=True, exist_ok=True)
    download_errors = []
    release_files = expected_assets
    expected_assets = release_files + signature_assets(version, args.source_only, observed)
    for name in expected_assets:
        rc, _, derr = runner.run(cmd_download(repo, tag, out, name))
        if rc != 0:
            download_errors.append(f"{name}: rc={rc} {derr.strip()[:200]}")
    paths = {name: out / name for name in expected_assets}
    present = {name: path.is_file() for name, path in paths.items()}
    digests = {name: sha256_file(path) for name, path in paths.items() if present[name]}
    missing = [name for name, here in present.items() if not here]
    download_ok = not download_errors and not missing
    download_detail = f"all {len(expected_assets)} assets downloaded"
    if not download_ok:
        problems = download_errors + ([f"missing: {', '.join(missing)}"] if missing else [])
        download_detail = "; ".join(problems)
    add_check(checks, "download-assets", download_ok, download_detail)

    # SHA256SUMS must list exactly the archive and SPDX, with matching digests.
    try:
        entries: Optional[List[Tuple[str, str]]] = None
        sums_reason = "SHA256SUMS missing or not sha256sum format"
        if present[SUMS_NAME]:
            try:
                sums_text = paths[SUMS_NAME].read_bytes().decode("utf-8")
            except UnicodeDecodeError as exc:
                sums_text = None
                sums_reason = f"SHA256SUMS is not valid UTF-8 ({exc.reason} at byte {exc.start})"
            if sums_text is not None:
                entries = parse_sums(sums_text)
        if entries is None:
            add_check(checks, "sha256sums-manifest", False, sums_reason)
        else:
            listed = sorted(name for _, name in entries)
            names_ok = listed == sorted([archive_name, spdx_name])
            mismatches = [name for digest, name in entries
                          if name not in digests or digests[name] != digest]
            add_check(checks, "sha256sums-manifest", names_ok and not mismatches,
                      f"listed={listed}; mismatched={mismatches or 'none'}; "
                      + ", ".join(f"{n}={d}" for n, d in sorted(digests.items())))
    except Exception as exc:
        record_failure(checks, ["sha256sums-manifest"], exc)

    # The archive must be byte-identical to `git archive | gzip -n` run on the expected commit.
    archive_path, spdx_path = paths[archive_name], paths[spdx_name]
    if present[archive_name]:
        with tempfile.TemporaryDirectory() as tmp:
            tar_path = Path(tmp) / "source.tar"
            rc, _, gerr = runner.run(cmd_git_archive(tar_path, expected, version), cwd=source_root)
            if rc != 0 or not tar_path.is_file():
                add_check(checks, "archive-regenerated", False,
                          f"git archive failed rc={rc} {gerr.strip()[:200]}")
            else:
                zrc, regenerated_bytes, zerr = runner.run_bytes(cmd_gzip(tar_path, find_gzip()), cwd=source_root)
                if zrc != 0:
                    add_check(checks, "archive-regenerated", False,
                              f"gzip -n failed rc={zrc} {zerr.strip()[:200]}")
                else:
                    regenerated = sha256_bytes(regenerated_bytes)
                    downloaded = digests[archive_name]
                    add_check(checks, "archive-regenerated", regenerated == downloaded,
                              f"regenerated sha256={regenerated}; downloaded sha256={downloaded}; "
                              f"equality depends on this verifier's gzip build matching the "
                              f"runner's (both GNU gzip -n; header OS byte and deflate output "
                              f"must agree)")
    else:
        add_check(checks, "archive-regenerated", False, "archive not downloaded")

    # Package and SBOM validators.
    if present[archive_name]:
        rc, sout, serr = runner.run(cmd_validate_package(archive_path))
        add_check(checks, "package-validation", rc == 0,
                  (sout.strip() or serr.strip())[:300] or f"rc={rc}")
    else:
        add_check(checks, "package-validation", False, "archive not downloaded")
    if present[archive_name] and present[spdx_name]:
        rc, sout, serr = runner.run(cmd_commit_epoch(expected), cwd=source_root)
        epoch = sout.strip()
        if rc != 0:
            add_check(checks, "sbom-validation", False,
                      f"source commit epoch lookup failed: {serr.strip()[:300] or f'rc={rc}'}")
        else:
            try:
                if re.fullmatch(r"[0-9]+", epoch) is None:
                    raise ValueError("invalid epoch")
                epoch = str(int(epoch))
            except ValueError:
                add_check(checks, "sbom-validation", False,
                          "source commit epoch must be a nonnegative integer")
            else:
                rc, sout, serr = runner.run(cmd_validate_sbom(python, spdx_path, archive_path, epoch, version))
                message = (sout.strip() or serr.strip())[:300] or f"rc={rc}"
                add_check(checks, "sbom-validation", rc == 0,
                          f"{message} [needs the pinned schema deps from requirements-sbom.txt "
                          f"installed in {python}; stdlib alone is not enough]")
    else:
        add_check(checks, "sbom-validation", False, "archive or SPDX not downloaded")

    # Provenance attestations for the three release files.
    for label, name in (("archive", archive_name), ("spdx", spdx_name), ("sha256sums", SUMS_NAME)):
        check_name = f"attestation-provenance-{label}"
        if not present[name]:
            add_check(checks, check_name, False, f"{name} not downloaded")
            continue
        try:
            argv = cmd_attest(repo, paths[name], SLSA_PREDICATE, True, expected)
            ok, results, detail = attestation_results(runner, argv)
            signer_ok = ok and all(signer_matches(r, repo, tag) for r in results)
            commit_ok = ok and all(commit_pinned(r, expected) for r in results)
            pred_ok = ok and all(statement_of(r).get("predicateType") == SLSA_PREDICATE for r in results)
            add_check(checks, check_name, ok and signer_ok and commit_ok and pred_ok,
                      detail or f"{len(results)} attestation(s); signer identity "
                      f"{'matches' if signer_ok else 'does NOT match'} "
                      f"{expected_signer(repo, tag)}; source digest "
                      f"{'pinned' if commit_ok else 'NOT pinned'} to {expected}")
        except Exception as exc:
            record_failure(checks, [check_name], exc)

    # SBOM attestation: archive subject, SPDX predicate, equal to the downloaded SPDX.
    if present[archive_name] and present[spdx_name]:
        check_sbom_attestation(checks, runner, repo, tag, expected, archive_path, spdx_path,
                               "attestation-sbom", "sbom-predicate-matches-spdx")
    else:
        add_check(checks, "attestation-sbom", False, "archive or SPDX not downloaded")
        add_check(checks, "sbom-predicate-matches-spdx", False, "archive or SPDX not downloaded")

    # Binary packages fail closed: every package, checksum file and attestation is required.
    for platform, entry in binaries.items():
        package_name, spdx_name, sums_name = entry["package"], entry["spdx"], entry["sums"]
        checksum_check = f"binary-{platform}-checksum"
        try:
            entries: Optional[List[Tuple[str, str]]] = None
            reason = (f"{sums_name}, {package_name} or {spdx_name} missing, "
                      "or checksum file not sha256sum format")
            if present[sums_name] and present[package_name] and present[spdx_name]:
                try:
                    entries = parse_sums(paths[sums_name].read_bytes().decode("utf-8"))
                except UnicodeDecodeError:
                    reason = f"{sums_name} is not valid UTF-8"
            if entries is None:
                add_check(checks, checksum_check, False, reason)
            else:
                listed = [name for _, name in entries]
                mismatches = [name for digest, name in entries
                              if name not in digests or digests[name] != digest]
                known = set(expected_assets)
                unknown = [name for name in listed if name not in known]
                add_check(checks, checksum_check,
                          listed.count(package_name) == 1 and listed.count(spdx_name) == 1
                          and not mismatches and not unknown,
                          f"listed={sorted(listed)}; mismatched={mismatches or 'none'}; "
                          f"unlisted package={package_name not in listed}; "
                          f"unlisted SPDX={spdx_name not in listed}; "
                          f"unknown={unknown or 'none'}")
        except Exception as exc:
            record_failure(checks, [checksum_check], exc)
        validation_check = f"binary-{platform}-package-validation"
        if present[package_name]:
            rc, sout, serr = runner.run(cmd_validate_package(paths[package_name]))
            add_check(checks, validation_check, rc == 0,
                      (sout.strip() or serr.strip())[:300] or f"rc={rc}")
        else:
            add_check(checks, validation_check, False, f"{package_name} not downloaded")
        sbom_validation_check = f"binary-{platform}-sbom-validation"
        if present[package_name] and present[spdx_name]:
            rc, sout, serr = runner.run(cmd_validate_binary_sbom(
                python, paths[spdx_name], paths[package_name], BINARY_SBOM_PACKAGES[platform], version))
            message = (sout.strip() or serr.strip())[:300] or f"rc={rc}"
            add_check(checks, sbom_validation_check, rc == 0,
                      f"{message} [needs the pinned schema deps from requirements-sbom.txt "
                      f"installed in {python}; stdlib alone is not enough]")
        else:
            add_check(checks, sbom_validation_check, False, "package or SPDX not downloaded")
        attest_check = f"binary-{platform}-attestation"
        sbom_check = f"binary-{platform}-sbom-attestation"
        sbom_predicate_check = f"binary-{platform}-sbom-predicate-matches-spdx"
        if not present[package_name]:
            add_check(checks, attest_check, False, f"{package_name} not downloaded")
            add_check(checks, sbom_check, False, f"{package_name} not downloaded")
            add_check(checks, sbom_predicate_check, False, f"{package_name} not downloaded")
            continue
        if present[spdx_name]:
            check_sbom_attestation(checks, runner, repo, tag, expected, paths[package_name],
                                   paths[spdx_name], sbom_check, sbom_predicate_check, digests[package_name])
        else:
            add_check(checks, sbom_check, False, f"{spdx_name} not downloaded")
            add_check(checks, sbom_predicate_check, False, f"{spdx_name} not downloaded")
        try:
            ok, results, detail = attestation_results(
                runner, cmd_attest(repo, paths[package_name], SLSA_PREDICATE, True, expected))
            signer_ok = ok and all(signer_matches(r, repo, tag) for r in results)
            commit_ok = ok and all(commit_pinned(r, expected) for r in results)
            pred_ok = ok and all(statement_of(r).get("predicateType") == SLSA_PREDICATE for r in results)
            add_check(checks, attest_check, ok and signer_ok and commit_ok and pred_ok,
                      detail or f"{len(results)} attestation(s); signer identity "
                      f"{'matches' if signer_ok else 'does NOT match'} "
                      f"{expected_signer(repo, tag)}; source digest "
                      f"{'pinned' if commit_ok else 'NOT pinned'} to {expected}")
        except Exception as exc:
            record_failure(checks, [attest_check], exc)

    if not args.source_only:
        check_signatures(checks, runner, out, version, release_files)

    # Native engine verdicts: at least one, and every one must pass for this release.
    try:
        if native_evidence_waived(args, runner, source_root, version):
            add_check(checks, "native-verdicts", True, "no Windows release run; not required before 1.0.0")
        else:
            record = tagged_record_bytes(args, runner, source_root, version)
            accepted = (expected, qualified_commit(args, record, version))
            with gates.open_verdict_directory(args.verdicts) as supplied:
                tagged = tagged_verdict_files(args, runner, source_root, version)
                require_matching_verdicts(supplied, tagged)
                supplied.verify_unchanged()
            names = gates.validate_verdict_files(tagged, version, accepted)
            # Content is not provenance: the record and every verdict need a verified attestation
            # from this repository's records workflow, the same check the publication gate runs.
            gates.verify_native_provenance(record, version, tagged, expected, accepted[1], repo, runner)
            add_check(checks, "native-verdicts", True,
                      f"{len(names)} passing, attested verdict file(s): {', '.join(names)}")
    except gates.GateError as exc:
        add_check(checks, "native-verdicts", False, str(exc))

    assets = {name: {"sha256": digests[name], "bytes": paths[name].stat().st_size}
              for name in expected_assets if present[name]}
    return checks, assets


def attestation_results(runner: Runner, argv: Sequence[str]) -> Tuple[bool, List[dict], str]:
    rc, out, err = runner.run(argv)
    if rc != 0:
        return False, [], f"gh attestation verify exit {rc}: {err.strip()[:300]}"
    try:
        data = json.loads(out)
    except ValueError:
        return False, [], "gh attestation verify returned non-JSON output"
    if not isinstance(data, list) or not data or not all(isinstance(d, dict) for d in data):
        return False, [], "no attestations returned"
    return True, data, ""


def report_path(out: Path) -> Path:
    return out / REPORT_NAME


def refuse_existing_report(out: Path) -> Optional[str]:
    """Return an error message if the report path already exists in any form.

    Checked before any network work. A symlink (even a dangling one) or any existing file
    is refused, so the report is only ever created fresh inside --out.
    """
    target = report_path(out)
    if os.path.lexists(target):
        kind = "symlink" if target.is_symlink() else "existing file"
        return (f"refusing to write {target}: {kind} already present; "
                f"use a fresh or empty --out directory")
    return None


def write_report(out: Path, args: argparse.Namespace, checks: List[Check],
                 assets: Dict[str, dict]) -> bool:
    overall = all(c.status in ("PASS", UNSIGNED) for c in checks)
    report = {
        "schema": SCHEMA,
        "repo": args.repo,
        "tag": args.tag,
        "expected_commit": args.expected_commit,
        "overall": "PASS" if overall else "FAIL",
        "assets": assets,
        "checks": [asdict(c) for c in checks],
    }
    flags = os.O_WRONLY | os.O_CREAT | os.O_EXCL | getattr(os, "O_NOFOLLOW", 0)
    fd = os.open(str(report_path(out)), flags, 0o644)
    with os.fdopen(fd, "w", encoding="utf-8", newline="\n") as handle:
        handle.write(json.dumps(report, indent=2, sort_keys=True) + "\n")
    return overall


def format_table(checks: List[Check]) -> str:
    width = max(len(c.name) for c in checks)
    lines = [f"{'CHECK'.ljust(width)}  STATUS  DETAIL"]
    lines += [f"{c.name.ljust(width)}  {c.status:<6}  {c.detail}" for c in checks]
    return "\n".join(lines)


def parse_args(argv: Optional[Sequence[str]] = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repo", required=True, type=_pattern(REPO_PATTERN, "OWNER/NAME"))
    parser.add_argument("--tag", required=True, type=_release_tag)
    parser.add_argument("--expected-commit", required=True, type=_pattern(SHA40_PATTERN, "40 lowercase hex"))
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--source-only", action="store_true",
                        help="require only source assets and refuse every binary asset; "
                             "default: require Linux and Windows binaries")
    parser.add_argument("--verdicts", type=Path, default=None,
                        help="required real directory of native luminumbra.verdict.v1 files; "
                             "names and bytes must match docs/release-gates/verdicts/v<VERSION>/ "
                             "in the expected tagged commit, and every verdict must pass")
    parser.add_argument("--qualified-commit", default=None, type=_pattern(SHA40_PATTERN, "40 lowercase hex"),
                        help="assert the qualified_commit in the tagged gate record; "
                             "resolved from that record when omitted")
    parser.add_argument("--source-root", type=Path, default=None,
                        help="checkout used for git archive and the tagged gate record "
                             "(default: the repository containing this script)")
    parser.add_argument("--python", default=None,
                        help="interpreter for validate_sbom.py; it needs requirements-sbom.txt installed")
    parser.add_argument("--dry-run-plan", action="store_true",
                        help="print the commands that would run, without executing them")
    return parser.parse_args(argv)


def _release_tag(value: str) -> str:
    try:
        if not value.startswith("v"):
            raise gates.GateError("tag must start with 'v'")
        gates.parse_release_version(value[1:])
    except gates.GateError as exc:
        raise argparse.ArgumentTypeError(f"expected vX.Y.Z or vX.Y.Z-rc.N, got {value!r}: {exc}")
    return value


def _pattern(regex: "re.Pattern[str]", label: str):
    def convert(value: str) -> str:
        if not regex.fullmatch(value):
            raise argparse.ArgumentTypeError(f"expected {label}, got {value!r}")
        return value
    return convert


def main(argv: Optional[Sequence[str]] = None, runner: Optional[Runner] = None) -> int:
    # gh decoding may include replacement characters that Windows ANSI streams
    # cannot print. Configure before even argument errors or early refusals.
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, "reconfigure"):
            stream.reconfigure(encoding="utf-8", errors="replace")
    args = parse_args(argv)
    if args.dry_run_plan:
        for command in plan_commands(args):
            print(shlex.join(command))
        return 0
    out = Path(args.out)
    refusal = refuse_existing_report(out)
    if refusal is not None:
        print(refusal, file=sys.stderr)
        return 2
    runner = runner or Runner()
    checks, assets = run_checks(args, runner)
    out.mkdir(parents=True, exist_ok=True)
    try:
        overall = write_report(out, args, checks, assets)
    except OSError as exc:
        print(f"could not write {report_path(out)}: {exc}", file=sys.stderr)
        return 2
    print(format_table(checks))
    print(f"overall: {'PASS' if overall else 'FAIL'}; report: {report_path(out)}")
    return 0 if overall else 1


if __name__ == "__main__":
    raise SystemExit(main())
