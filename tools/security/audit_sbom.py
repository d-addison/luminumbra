#!/usr/bin/env python3
"""Audit third-party dependency pins, permissive licenses, threat model, and emit SPDX-2.3 SBOM."""

from __future__ import annotations

import argparse
from dataclasses import dataclass
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import stat
import sys


ROOT = Path(__file__).resolve().parents[2]
DETERMINISTIC_CREATED = "1970-01-01T00:00:00Z"

SHA256_RE = re.compile(r"^[0-9a-f]{64}$")
COMMIT_RE = re.compile(r"^[0-9a-f]{40}$")
RELEASE_TAG_RE = re.compile(r"^v?\d+\.\d+(?:\.\d+)*$")
MOVING_REFS = frozenset({
    "main", "master", "devel", "develop", "trunk", "head", "latest", "default", "nightly",
})

# Permissive open-source SPDX identifiers permitted for Luminumbra dependencies.
PERMISSIVE_SPDX_ALLOWLIST = frozenset({
    "0BSD",
    "Apache-2.0",
    "BSL-1.0",
    "BSD-2-Clause",
    "BSD-3-Clause",
    "CC-BY-4.0",
    "CC0-1.0",
    "FTL",
    "ISC",
    "MIT",
    "MIT-0",
    "Unlicense",
    "Zlib",
})

# Exact documented prose descriptions in THIRD_PARTY_LICENSES.md mapped to SPDX expressions.
# Unlisted prose or non-allowlisted SPDX identifiers are never implicitly approved.
LICENSE_TEXT_TO_SPDX = {
    "Apache-2.0. See `vendor/basisu/LICENSE` and bundled component notices in `vendor/basisu/LICENSES/` and the sources.": "Apache-2.0",
    "BSD-3-Clause, reproduced in `vendor/basisu/zstd/LICENSE`": "BSD-3-Clause",
    "BSD-3-Clause, reproduced in `vendor/basisu/LICENSES/Zstandard.txt`": "BSD-3-Clause",
    "FreeType License or GPL-2.0-or-later": "FTL OR GPL-2.0-or-later",
    "Public domain": "Unlicense",
    "MIT or public domain": "MIT OR Unlicense",
    "BSD-3-Clause, with BSD-2-Clause, MIT and Apache-2.0 parts (`LICENSE.txt`)": (
        "BSD-3-Clause AND BSD-2-Clause AND MIT AND Apache-2.0"
    ),
    "MIT-style Khronos license": "MIT",
    "Apache-2.0 (with MIT and CC-BY-4.0 parts under `LICENSES/`)": (
        "Apache-2.0 AND MIT AND CC-BY-4.0"
    ),
}

# Canonical project name aliases from THIRD_PARTY_LICENSES.md display titles to dependency IDs.
DISPLAY_NAME_ALIASES = {
    "basis universal": "basis_universal",
    "basis universal v1_60": "basis_universal",
    "cgltf": "cgltf",
    "dear imgui": "imgui_src",
    "diligentcore": "diligentcore",
    "entt": "entt",
    "fastnoise2": "fastnoise2",
    "freetype": "freetype",
    "gamenetworkingsockets": "gamenetworkingsockets",
    "glad": "glad",
    "glfw": "glfw",
    "glm": "glm",
    "glslang": "glslang",
    "googletest": "googletest",
    "jolt physics": "joltphysics",
    "luau": "luau",
    "lz4": "lz4_upstream",
    "meshoptimizer": "meshoptimizer",
    "microsoft.gameinput": "microsoft_gameinput",
    "miniaudio": "miniaudio",
    "nlohmann/json": "nlohmann_json",
    "renderdoc": "renderdoc",
    "rmlui": "rmlui",
    "soil2": "soil2",
    "spdlog": "spdlog",
    "spirv-cross": "spirv-cross",
    "spirv-headers": "spirv-headers",
    "spirv-tools": "spirv-tools",
    "stb": "stb",
    "tracy": "tracy",
    "zstandard": "zstd",
}

OPTIONAL_FETCHCONTENT_SOURCES = (
    ("diligentcore", "cmake/diligent.cmake"),
    ("tracy", "cmake/tracy.cmake"),
    ("gamenetworkingsockets", "src/luminumbra_common/CMakeLists.txt"),
)

REQUIRED_THREAT_MODEL_SECTIONS = (
    "Scope and 1.0 Release Gate",
    "Trust Boundaries",
    "Save Loader Threat Model",
    "Network Replication and Packet Threat Model",
    "Mod Loader and Asset Kit Threat Model",
    "Luau Scripting Sandbox Threat Model",
    "Fuzzing Targets and Coverage Inventory",
    "Third-Party License and SBOM Policy",
    "Crash-Capture Policy",
)

REQUIRED_FUZZ_TARGETS = (
    "save-loader-corruption-corpus",
    "network-wire-framing",
    "server-discovery",
    "kit-glb-manifest",
    "luau-sandbox-escape",
)


class AuditError(ValueError):
    """Raised when a security, pin, license, or documentation contract fails."""


@dataclass(frozen=True)
class DependencyRecord:
    name: str
    version: str
    download_location: str
    acquisition: str
    source_file: str
    relationship: str
    purpose: str
    commit: str | None = None
    sha256: str | None = None
    license_declared: str = ""
    license_concluded: str = ""


def _read_text(path: Path) -> str:
    if not path.is_file() or path.is_symlink():
        raise AuditError(f"missing or non-regular required file: {path}")
    return path.read_text(encoding="utf-8")


def normalize_license_expression(raw: str) -> str:
    cleaned = " ".join(raw.strip().split())
    if not cleaned:
        raise AuditError("empty license declaration")
    return LICENSE_TEXT_TO_SPDX.get(cleaned, cleaned)


def validate_spdx_expression(expression: str) -> str:
    """Validate an SPDX expression against the permissive allowlist.

    Returns the concluded permissive SPDX expression. Refuses empty strings,
    NOASSERTION/NONE, unknown identifiers, and copyleft-only licenses.
    """
    expr = expression.strip()
    if not expr or expr.upper() in {"NOASSERTION", "NONE"}:
        raise AuditError(f"missing or disallowed SPDX license expression: {expression!r}")
    if "(" in expr or ")" in expr:
        raise AuditError(f"unsupported parenthesized SPDX expression: {expression!r}")

    or_branches = [branch.strip() for branch in re.split(r"\s+OR\s+", expr)]
    if not or_branches or any(not branch for branch in or_branches):
        raise AuditError(f"malformed SPDX OR expression: {expression!r}")

    permissive_branches: list[str] = []
    for branch in or_branches:
        atoms = [atom.strip() for atom in re.split(r"\s+AND\s+", branch)]
        if not atoms or any(not atom for atom in atoms):
            raise AuditError(f"malformed SPDX AND expression: {expression!r}")
        if all(atom in PERMISSIVE_SPDX_ALLOWLIST for atom in atoms):
            permissive_branches.append(" AND ".join(atoms))

    if not permissive_branches:
        raise AuditError(f"license expression is not in permissive allowlist: {expression!r}")
    return permissive_branches[0]


def validate_pin(name: str, revision: str, *, commit: str | None = None,
                 sha256: str | None = None, require_hash_or_commit: bool = False) -> None:
    """Ensure a dependency pin is immutable and well-formed."""
    rev = revision.strip()
    if not rev:
        raise AuditError(f"{name}: empty revision/pin")
    lower = rev.lower()
    if lower in MOVING_REFS or lower.startswith("refs/heads/"):
        raise AuditError(f"{name}: moving branch reference is forbidden: {rev!r}")

    has_commit = False
    if commit is not None:
        if not COMMIT_RE.fullmatch(commit):
            raise AuditError(f"{name}: invalid 40-hex commit hash: {commit!r}")
        has_commit = True
    elif COMMIT_RE.fullmatch(rev):
        has_commit = True

    has_sha256 = False
    if sha256 is not None:
        if not SHA256_RE.fullmatch(sha256):
            raise AuditError(f"{name}: invalid 64-hex sha256 digest: {sha256!r}")
        has_sha256 = True

    if require_hash_or_commit and not (has_commit or has_sha256):
        raise AuditError(f"{name}: requires a 40-hex commit hash or 64-hex sha256 pin, got {rev!r}")

    if not (has_commit or has_sha256 or RELEASE_TAG_RE.fullmatch(rev)):
        raise AuditError(f"{name}: unpinned or malformed revision {rev!r}")


def _hash_directory(directory: Path, *, skip_dirs: frozenset[str] = frozenset()) -> str:
    if not directory.is_dir() or directory.is_symlink():
        raise AuditError(f"missing or symlinked vendored directory: {directory}")
    digest = hashlib.sha256()
    file_count = 0
    for current, dirs, files in os.walk(directory, followlinks=False):
        dirs[:] = sorted(name for name in dirs if name not in {".git", "__pycache__"} and name not in skip_dirs)
        for filename in sorted(files):
            path = Path(current) / filename
            info = path.lstat()
            if stat.S_ISLNK(info.st_mode) or not stat.S_ISREG(info.st_mode):
                raise AuditError(f"unsupported non-regular vendored entry: {path}")
            rel = path.relative_to(directory).as_posix().encode("utf-8")
            digest.update(len(rel).to_bytes(8, "big"))
            digest.update(rel)
            content = hashlib.sha256()
            with path.open("rb") as handle:
                for chunk in iter(lambda: handle.read(1 << 20), b""):
                    content.update(chunk)
            digest.update(content.digest())
            file_count += 1
    if file_count == 0:
        raise AuditError(f"vendored directory contains no files: {directory}")
    return digest.hexdigest()


def _parse_fetchcontent_file(path: Path) -> dict[str, dict[str, str]]:
    text = _read_text(path)
    text = re.sub(r"#[^\n]*", "", text)
    if "${LUMINUMBRA_TRACY_REVISION}" in text:
        revisions = re.findall(r'set\(LUMINUMBRA_TRACY_REVISION\s+"([0-9a-f]{40})"\)', text)
        if len(revisions) != 1:
            raise AuditError(f"{path.name}: expected exactly one 40-hex LUMINUMBRA_TRACY_REVISION")
        text = text.replace("${LUMINUMBRA_TRACY_REVISION}", revisions[0])

    matches = re.findall(r"FetchContent_Declare\s*\(([^()]*)\)", text, re.I)
    if len(matches) != len(re.findall(r"FetchContent_Declare\s*\(", text, re.I)):
        raise AuditError(f"{path.name}: unsupported nested FetchContent_Declare syntax")

    declared: dict[str, dict[str, str]] = {}
    for body in matches:
        tokens = shlex.split(body)
        if not tokens:
            raise AuditError(f"{path.name}: empty FetchContent_Declare")
        name = tokens[0].lower()
        if not re.fullmatch(r"[a-z][a-z0-9_]*", name) or name in declared:
            raise AuditError(f"{path.name}: invalid or duplicate FetchContent name: {name!r}")
        if len(tokens) % 2 != 1:
            raise AuditError(f"{path.name}: odd keyword list in FetchContent_Declare({name})")
        fields = dict(zip(tokens[1::2], tokens[2::2]))
        repo = fields.get("GIT_REPOSITORY", "")
        tag = fields.get("GIT_TAG", "")
        if not repo.startswith("https://") or not tag:
            raise AuditError(f"{path.name}: {name} missing https GIT_REPOSITORY or GIT_TAG")
        declared[name] = {"repository": repo, "revision": tag}
    return declared


def _collect_fetchcontent_dependencies(root: Path) -> list[DependencyRecord]:
    core_path = root / "vendor/CMakeLists.txt"
    core = _parse_fetchcontent_file(core_path)
    if not core:
        raise AuditError("vendor/CMakeLists.txt declared no FetchContent dependencies")

    all_declared: dict[str, tuple[dict[str, str], str, bool]] = {
        name: (entry, "vendor/CMakeLists.txt", False) for name, entry in core.items()
    }
    for expected_name, rel_path in OPTIONAL_FETCHCONTENT_SOURCES:
        optional_path = root / rel_path
        parsed = _parse_fetchcontent_file(optional_path)
        if expected_name not in parsed:
            raise AuditError(f"{rel_path}: expected FetchContent_Declare for {expected_name}")
        for name, entry in parsed.items():
            if name in all_declared:
                raise AuditError(f"duplicate FetchContent declaration across CMake files: {name}")
            all_declared[name] = (entry, rel_path, True)

    lock_path = root / "tools/ci/deps-lock.json"
    lock_data = json.loads(_read_text(lock_path))
    if not isinstance(lock_data, dict) or lock_data.get("version") != 1:
        raise AuditError("tools/ci/deps-lock.json: invalid schema version")
    lock_deps = lock_data.get("dependencies")
    if not isinstance(lock_deps, dict):
        raise AuditError("tools/ci/deps-lock.json: missing dependencies mapping")
    if set(lock_deps) != set(all_declared):
        missing = sorted(set(all_declared) - set(lock_deps))
        extra = sorted(set(lock_deps) - set(all_declared))
        raise AuditError(
            f"tools/ci/deps-lock.json mismatch with CMake FetchContent (missing={missing}, extra={extra})"
        )

    lock_resolved = lock_data.get("status") == "resolved"
    records: list[DependencyRecord] = []
    for name in sorted(all_declared):
        entry, source_file, is_optional = all_declared[name]
        lock_entry = lock_deps[name]
        if not isinstance(lock_entry, dict):
            raise AuditError(f"tools/ci/deps-lock.json: invalid entry for {name}")
        if (lock_entry.get("repository") != entry["repository"]
                or lock_entry.get("revision") != entry["revision"]):
            raise AuditError(f"tools/ci/deps-lock.json: repository/revision mismatch for {name}")

        commit = lock_entry.get("commit")
        sha256 = lock_entry.get("sha256")
        if lock_resolved and (commit is None or sha256 is None):
            raise AuditError(f"tools/ci/deps-lock.json: resolved lock missing commit/sha256 for {name}")

        if commit is None and COMMIT_RE.fullmatch(entry["revision"]):
            commit = entry["revision"]

        if name == "joltphysics":
            jolt_patch = json.loads(_read_text(root / "cmake/patches/jolt-startup.json"))
            jolt_rev = jolt_patch.get("revision")
            jolt_sha = jolt_patch.get("sha256")
            if not isinstance(jolt_rev, str) or not COMMIT_RE.fullmatch(jolt_rev):
                raise AuditError("cmake/patches/jolt-startup.json: invalid 40-hex revision")
            if not isinstance(jolt_sha, str) or not SHA256_RE.fullmatch(jolt_sha):
                raise AuditError("cmake/patches/jolt-startup.json: invalid 64-hex sha256")
            if commit is None:
                commit = jolt_rev
            if sha256 is None:
                sha256 = jolt_sha
        elif name == "stb":
            stb_cmake = _read_text(root / "cmake/stb_resize.cmake")
            stb_hashes = re.findall(r'STREQUAL\s+"([0-9a-f]{64})"', stb_cmake)
            if not stb_hashes:
                raise AuditError("cmake/stb_resize.cmake: missing 64-hex stb_image_resize2.h SHA-256 pin")
            if sha256 is None:
                sha256 = stb_hashes[0]

        validate_pin(
            name,
            entry["revision"],
            commit=commit,
            sha256=sha256,
            require_hash_or_commit=is_optional,
        )
        records.append(DependencyRecord(
            name=name,
            version=entry["revision"],
            download_location=entry["repository"],
            acquisition="fetched-optional" if is_optional else "fetched",
            source_file=source_file,
            relationship="OPTIONAL_DEPENDENCY_OF" if is_optional else "DEPENDS_ON",
            purpose="LIBRARY",
            commit=commit,
            sha256=sha256,
        ))
    return records


def _collect_rmlui_dependency(root: Path) -> DependencyRecord:
    manifest = json.loads(_read_text(root / "vendor/rmlui/rmlui-6.1-source.json"))
    cmake_text = _read_text(root / "cmake/rmlui_source.cmake")
    revision = manifest.get("revision")
    source_identity = manifest.get("source_identity")
    patch_sha = manifest.get("patch_sha256")
    if not isinstance(revision, str) or not COMMIT_RE.fullmatch(revision):
        raise AuditError("vendor/rmlui/rmlui-6.1-source.json: missing or invalid 40-hex revision")
    if not isinstance(source_identity, str) or not SHA256_RE.fullmatch(source_identity):
        raise AuditError("vendor/rmlui/rmlui-6.1-source.json: missing or invalid 64-hex source_identity")
    if not isinstance(patch_sha, str) or not SHA256_RE.fullmatch(patch_sha):
        raise AuditError("vendor/rmlui/rmlui-6.1-source.json: missing or invalid 64-hex patch_sha256")
    if f'set(_rmlui_identity "{source_identity}")' not in cmake_text:
        raise AuditError("cmake/rmlui_source.cmake: _rmlui_identity does not match manifest source_identity")
    return DependencyRecord(
        name="rmlui",
        version=revision,
        download_location="https://github.com/mikke89/RmlUi.git",
        acquisition="manifest-pinned",
        source_file="vendor/rmlui/rmlui-6.1-source.json",
        relationship="DEPENDS_ON",
        purpose="LIBRARY",
        commit=revision,
        sha256=source_identity,
    )


def _collect_shader_tools_dependencies(root: Path) -> list[DependencyRecord]:
    lock = json.loads(_read_text(root / "vendor/shader-tools.lock.json"))
    if not isinstance(lock, dict) or lock.get("schema") != 1:
        raise AuditError("vendor/shader-tools.lock.json: invalid schema")
    projects = lock.get("projects")
    if not isinstance(projects, list) or not projects:
        raise AuditError("vendor/shader-tools.lock.json: missing projects list")

    records: list[DependencyRecord] = []
    seen: set[str] = set()
    for project in projects:
        if not isinstance(project, dict):
            raise AuditError("vendor/shader-tools.lock.json: malformed project entry")
        raw_name = str(project.get("name", "")).strip()
        if not raw_name:
            raise AuditError("vendor/shader-tools.lock.json: missing project name")
        canonical = raw_name.lower()
        if canonical in seen:
            raise AuditError(f"vendor/shader-tools.lock.json: duplicate project {raw_name!r}")
        seen.add(canonical)
        commit = project.get("commit")
        sha256 = project.get("sha256")
        source_url = str(project.get("source_url", "")).strip()
        archive = str(project.get("archive", "")).strip()
        version = str(project.get("version", "")).strip() or str(commit or "")
        validate_pin(canonical, version, commit=commit if isinstance(commit, str) else "",
                     sha256=sha256 if isinstance(sha256, str) else "", require_hash_or_commit=True)
        if not source_url.startswith("https://") or not source_url.endswith(f"/{commit}"):
            raise AuditError(f"vendor/shader-tools.lock.json: {raw_name} source_url must pin commit")
        if archive != f"{raw_name}-{commit}.tar.gz":
            raise AuditError(f"vendor/shader-tools.lock.json: {raw_name} archive name does not match commit")
        records.append(DependencyRecord(
            name=canonical,
            version=version,
            download_location=source_url,
            acquisition="staged-offline-build-tool",
            source_file="vendor/shader-tools.lock.json",
            relationship="BUILD_DEPENDENCY_OF",
            purpose="OTHER",
            commit=commit,
            sha256=sha256,
        ))
    return records


def _collect_gameinput_dependency(root: Path) -> DependencyRecord:
    text = _read_text(root / "cmake/gameinput.cmake")
    version_match = re.search(r"Microsoft\.GameInput\s+([0-9]+\.[0-9]+\.[0-9]+)", text)
    if not version_match:
        raise AuditError("cmake/gameinput.cmake: missing Microsoft.GameInput version")
    hashes = re.findall(r'(?:header_hash|loader_hash)\s+STREQUAL\s+"([0-9a-f]{64})"', text)
    if len(hashes) != 2:
        raise AuditError("cmake/gameinput.cmake: expected exactly two 64-hex SHA-256 pins (header and loader)")
    combined_sha = hashlib.sha256(f"{hashes[0]}:{hashes[1]}".encode("ascii")).hexdigest()
    return DependencyRecord(
        name="microsoft_gameinput",
        version=version_match.group(1),
        download_location=f"https://www.nuget.org/packages/Microsoft.GameInput/{version_match.group(1)}",
        acquisition="external-optional",
        source_file="cmake/gameinput.cmake",
        relationship="OPTIONAL_DEPENDENCY_OF",
        purpose="LIBRARY",
        sha256=combined_sha,
    )


def _collect_vendored_dependencies(root: Path) -> list[DependencyRecord]:
    records: list[DependencyRecord] = []

    # Basis Universal (manifest-pinned in vendor/basisu/basisu-v1_60-source.json + vendor/CMakeLists.txt)
    basisu_manifest = json.loads(_read_text(root / "vendor/basisu/basisu-v1_60-source.json"))
    vendor_cmake = _read_text(root / "vendor/CMakeLists.txt")
    basisu_rev = basisu_manifest.get("revision")
    basisu_identity = basisu_manifest.get("source_identity")
    basisu_patch_sha = basisu_manifest.get("patch_sha256")
    if not isinstance(basisu_rev, str) or not COMMIT_RE.fullmatch(basisu_rev):
        raise AuditError("vendor/basisu/basisu-v1_60-source.json: missing or invalid 40-hex revision")
    if not isinstance(basisu_identity, str) or not SHA256_RE.fullmatch(basisu_identity):
        raise AuditError("vendor/basisu/basisu-v1_60-source.json: missing or invalid 64-hex source_identity")
    if not isinstance(basisu_patch_sha, str) or not SHA256_RE.fullmatch(basisu_patch_sha):
        raise AuditError("vendor/basisu/basisu-v1_60-source.json: missing or invalid 64-hex patch_sha256")
    if f'set(_basisu_identity "{basisu_identity}")' not in vendor_cmake:
        raise AuditError("vendor/CMakeLists.txt: _basisu_identity does not match manifest source_identity")
    if not (root / "vendor/basisu/LICENSE").is_file():
        raise AuditError("vendor/basisu/LICENSE is missing")
    records.append(DependencyRecord(
        name="basis_universal",
        version=basisu_rev,
        download_location="https://github.com/BinomialLLC/basis_universal.git",
        acquisition="manifest-pinned",
        source_file="vendor/basisu/basisu-v1_60-source.json",
        relationship="DEPENDS_ON",
        purpose="LIBRARY",
        commit=basisu_rev,
        sha256=basisu_identity,
    ))

    # Zstandard bundled inside the pinned Basis Universal manifest
    if not (root / "vendor/basisu/LICENSES/Zstandard.txt").is_file():
        raise AuditError("vendor/basisu/LICENSES/Zstandard.txt is missing")
    manifest_files = basisu_manifest.get("files")
    if not isinstance(manifest_files, dict):
        raise AuditError("vendor/basisu/basisu-v1_60-source.json: missing files table")
    zstd_entries = sorted(
        (path, meta.get("patched_sha256"))
        for path, meta in manifest_files.items()
        if path.startswith("zstd/") and isinstance(meta, dict)
    )
    if not zstd_entries or any(not isinstance(digest, str) or not SHA256_RE.fullmatch(digest) for _, digest in zstd_entries):
        raise AuditError("vendor/basisu/basisu-v1_60-source.json: missing or invalid zstd/ file hashes")
    zstd_hasher = hashlib.sha256()
    for path, digest in zstd_entries:
        zstd_hasher.update(f"{path}:{digest}\n".encode("utf-8"))
    records.append(DependencyRecord(
        name="zstd",
        version="basisu-v1_60",
        download_location="https://github.com/facebook/zstd",
        acquisition="manifest-pinned",
        source_file="vendor/basisu/basisu-v1_60-source.json",
        relationship="DEPENDS_ON",
        purpose="LIBRARY",
        sha256=zstd_hasher.hexdigest(),
    ))

    # FastNoise2 vendored under vendor/fastnoise
    if not (root / "vendor/fastnoise/LICENSE").is_file():
        raise AuditError("vendor/fastnoise/LICENSE is missing")
    fn_cmake = _read_text(root / "vendor/fastnoise/CMakeLists.txt")
    fn_version_match = re.search(r"project\(\s*FastNoise2\s+VERSION\s+([0-9.]+)\s*\)", fn_cmake)
    if not fn_version_match:
        raise AuditError("vendor/fastnoise/CMakeLists.txt: missing FastNoise2 VERSION")
    fn_sha = _hash_directory(root / "vendor/fastnoise")
    records.append(DependencyRecord(
        name="fastnoise2",
        version=fn_version_match.group(1),
        download_location="https://github.com/Auburn/FastNoise2",
        acquisition="vendored",
        source_file="vendor/fastnoise",
        relationship="DEPENDS_ON",
        purpose="LIBRARY",
        sha256=fn_sha,
    ))

    # cgltf vendored under vendor/cgltf
    cgltf_header = _read_text(root / "vendor/cgltf/cgltf.h")
    cgltf_version_match = re.search(r"Version:\s*([0-9.]+)", cgltf_header)
    if not cgltf_version_match:
        raise AuditError("vendor/cgltf/cgltf.h: missing Version header")
    cgltf_sha = _hash_directory(root / "vendor/cgltf")
    records.append(DependencyRecord(
        name="cgltf",
        version=cgltf_version_match.group(1),
        download_location="https://github.com/jkuhlmann/cgltf",
        acquisition="vendored",
        source_file="vendor/cgltf",
        relationship="DEPENDS_ON",
        purpose="LIBRARY",
        sha256=cgltf_sha,
    ))

    # Monocypher vendored under vendor/monocypher (Ed25519 mod signatures)
    monocypher_version = re.search(
        r"^// Monocypher version ([0-9.]+)$",
        _read_text(root / "vendor/monocypher/monocypher.c"), re.MULTILINE)
    if not monocypher_version:
        raise AuditError("vendor/monocypher/monocypher.c: missing version header")
    records.append(DependencyRecord(
        name="monocypher",
        version=monocypher_version.group(1),
        download_location="https://github.com/LoupVaillant/Monocypher",
        acquisition="vendored",
        source_file="vendor/monocypher",
        relationship="DEPENDS_ON",
        purpose="LIBRARY",
        sha256=_hash_directory(root / "vendor/monocypher"),
    ))

    # RenderDoc header vendored under vendor/renderdoc
    _read_text(root / "vendor/renderdoc/renderdoc_app.h")
    renderdoc_sha = _hash_directory(root / "vendor/renderdoc")
    records.append(DependencyRecord(
        name="renderdoc",
        version="renderdoc_app.h",
        download_location="https://github.com/baldurk/renderdoc",
        acquisition="vendored",
        source_file="vendor/renderdoc/renderdoc_app.h",
        relationship="OPTIONAL_DEPENDENCY_OF",
        purpose="LIBRARY",
        sha256=renderdoc_sha,
    ))

    return records


def parse_third_party_licenses(root: Path) -> dict[str, tuple[str, str]]:
    """Parse THIRD_PARTY_LICENSES.md and return canonical_name -> (declared_spdx, concluded_spdx)."""
    text = _read_text(root / "THIRD_PARTY_LICENSES.md")
    licenses: dict[str, tuple[str, str]] = {}
    current_section = ""
    headers: list[str] | None = None

    for raw_line in text.splitlines():
        line = raw_line.strip()
        if line.startswith("## "):
            current_section = line[3:].strip()
            headers = None
            continue
        if current_section == "Redistributed assets":
            continue
        if not line.startswith("|"):
            headers = None
            continue
        cells = [cell.strip() for cell in line.strip("|").split("|")]
        if all(re.fullmatch(r":?-+:?", cell) for cell in cells if cell):
            continue
        if headers is None:
            headers = [cell.lower() for cell in cells]
            continue
        if "project" not in headers or "license" not in headers:
            continue
        if len(cells) != len(headers):
            raise AuditError(f"THIRD_PARTY_LICENSES.md: malformed table row: {line!r}")

        project_cell = cells[headers.index("project")]
        license_cell = cells[headers.index("license")]

        # Extract display title from markdown link "[Title](url)" or plain text.
        link_match = re.match(r"\[([^\]]+)\]\([^)]+\)", project_cell)
        display_name = (link_match.group(1) if link_match else project_cell).strip()
        display_key = display_name.lower()
        if display_key == "fdlibm":
            continue  # Embedded math notice, not a standalone dependency package.
        canonical = DISPLAY_NAME_ALIASES.get(display_key, display_key)
        if canonical in licenses:
            raise AuditError(f"THIRD_PARTY_LICENSES.md: duplicate license entry for {display_name!r}")

        declared_spdx = normalize_license_expression(license_cell)
        concluded_spdx = validate_spdx_expression(declared_spdx)
        licenses[canonical] = (declared_spdx, concluded_spdx)

    # Parse External Windows gamepad dependency section for Microsoft.GameInput.
    gameinput_section = re.search(
        r"^## External Windows gamepad dependency\s*\n(.*?)(?=^## |\Z)",
        text,
        re.M | re.S,
    )
    if gameinput_section:
        body = gameinput_section.group(1)
        if "Microsoft.GameInput" in body:
            if "MIT" not in body:
                raise AuditError("THIRD_PARTY_LICENSES.md: Microsoft.GameInput missing MIT license notice")
            licenses["microsoft_gameinput"] = ("MIT", validate_spdx_expression("MIT"))

    if not licenses:
        raise AuditError("THIRD_PARTY_LICENSES.md: no third-party license entries found")
    return licenses


def verify_threat_model_and_fuzz_inventory(root: Path) -> list[str]:
    """Verify docs/security-threat-model.md sections, link from engine-guide.md, and fuzz targets."""
    threat_model_path = root / "docs/security-threat-model.md"
    text = _read_text(threat_model_path)

    headings = {match.group(1).strip() for match in re.finditer(r"^##\s+(.+?)\s*$", text, re.M)}
    missing_sections = [section for section in REQUIRED_THREAT_MODEL_SECTIONS if section not in headings]
    if missing_sections:
        raise AuditError(
            "docs/security-threat-model.md missing required sections: " + ", ".join(missing_sections)
        )

    if "zero open p0/p1 security findings" not in " ".join(text.split()).lower():
        raise AuditError("docs/security-threat-model.md missing 1.0 gate rule (zero open P0/P1 security findings)")

    guide_text = _read_text(root / "docs/engine-guide.md")
    if "(security-threat-model.md)" not in guide_text:
        raise AuditError("docs/engine-guide.md missing relative link to security-threat-model.md")
    if "security-threat-model.md#" in guide_text:
        raise AuditError("docs/engine-guide.md must not use cross-file fragment links to security-threat-model.md")

    fuzz_section_match = re.search(
        r"^## Fuzzing Targets and Coverage Inventory\s*\n(.*?)(?=^## |\Z)",
        text,
        re.M | re.S,
    )
    if not fuzz_section_match:
        raise AuditError("docs/security-threat-model.md: missing Fuzzing Targets and Coverage Inventory section")

    fuzz_body = fuzz_section_match.group(1)
    found_targets: dict[str, list[str]] = {}
    table_headers: list[str] | None = None
    for raw_line in fuzz_body.splitlines():
        line = raw_line.strip()
        if not line.startswith("|"):
            table_headers = None
            continue
        cells = [cell.strip() for cell in line.strip("|").split("|")]
        if all(re.fullmatch(r":?-+:?", cell) for cell in cells if cell):
            continue
        if table_headers is None:
            table_headers = [cell.lower() for cell in cells]
            continue
        if "target id" not in table_headers or "in-tree harness / corpus" not in table_headers:
            continue
        if len(cells) != len(table_headers):
            raise AuditError(f"docs/security-threat-model.md: malformed fuzz table row: {line!r}")
        target_id = cells[table_headers.index("target id")].strip("`").strip()
        harness_cell = cells[table_headers.index("in-tree harness / corpus")]
        harnesses = [item.strip() for item in re.findall(r"`([^`]+)`", harness_cell) if item.strip()]
        if not target_id or not harnesses:
            raise AuditError(f"docs/security-threat-model.md: fuzz entry {target_id!r} missing harness paths")
        for harness in harnesses:
            harness_path = root / harness
            if not harness_path.is_file() or harness_path.is_symlink():
                raise AuditError(f"docs/security-threat-model.md: missing fuzz harness file: {harness}")
        found_targets[target_id] = harnesses

    missing_targets = [target for target in REQUIRED_FUZZ_TARGETS if target not in found_targets]
    if missing_targets:
        raise AuditError(
            "docs/security-threat-model.md missing required fuzz-target coverage entries: "
            + ", ".join(missing_targets)
        )
    return sorted(found_targets)


def audit_repository(root: Path) -> tuple[list[DependencyRecord], list[str]]:
    """Run all dependency pin, license allowlist, threat model, and fuzz-inventory checks."""
    raw_records: list[DependencyRecord] = []
    raw_records.extend(_collect_fetchcontent_dependencies(root))
    raw_records.append(_collect_rmlui_dependency(root))
    raw_records.extend(_collect_shader_tools_dependencies(root))
    raw_records.append(_collect_gameinput_dependency(root))
    raw_records.extend(_collect_vendored_dependencies(root))

    seen: set[str] = set()
    for rec in raw_records:
        if rec.name in seen:
            raise AuditError(f"duplicate dependency discovered: {rec.name}")
        seen.add(rec.name)

    licenses = parse_third_party_licenses(root)
    enriched: list[DependencyRecord] = []
    for rec in sorted(raw_records, key=lambda item: item.name):
        if rec.name not in licenses:
            raise AuditError(f"dependency {rec.name!r} ({rec.source_file}) missing license in THIRD_PARTY_LICENSES.md")
        declared, concluded = licenses[rec.name]
        validate_spdx_expression(declared)
        validate_spdx_expression(concluded)
        enriched.append(DependencyRecord(
            name=rec.name,
            version=rec.version,
            download_location=rec.download_location,
            acquisition=rec.acquisition,
            source_file=rec.source_file,
            relationship=rec.relationship,
            purpose=rec.purpose,
            commit=rec.commit,
            sha256=rec.sha256,
            license_declared=declared,
            license_concluded=concluded,
        ))

    fuzz_targets = verify_threat_model_and_fuzz_inventory(root)
    return enriched, fuzz_targets


def _spdx_id(name: str) -> str:
    sanitized = re.sub(r"[^A-Za-z0-9.-]", "-", name)
    return f"SPDXRef-Package-{sanitized}"


def build_spdx_document(records: list[DependencyRecord]) -> dict:
    """Build a deterministic SPDX-2.3 JSON document from audited dependencies."""
    root_id = "SPDXRef-Package-luminumbra"
    packages: list[dict] = [{
        "SPDXID": root_id,
        "copyrightText": "NOASSERTION",
        "downloadLocation": "NOASSERTION",
        "filesAnalyzed": False,
        "licenseConcluded": "MIT",
        "licenseDeclared": "MIT",
        "name": "luminumbra",
        "primaryPackagePurpose": "APPLICATION",
        "versionInfo": "1.0",
    }]
    relationships: list[dict] = [{
        "relatedSpdxElement": root_id,
        "relationshipType": "DESCRIBES",
        "spdxElementId": "SPDXRef-DOCUMENT",
    }]

    for rec in sorted(records, key=lambda item: item.name):
        pkg_id = _spdx_id(rec.name)
        pin_parts = [f"acquisition={rec.acquisition}", f"source={rec.source_file}"]
        if rec.commit:
            pin_parts.append(f"commit={rec.commit}")
        package: dict = {
            "SPDXID": pkg_id,
            "copyrightText": "NOASSERTION",
            "downloadLocation": rec.download_location,
            "filesAnalyzed": False,
            "licenseConcluded": rec.license_concluded,
            "licenseDeclared": rec.license_declared,
            "name": rec.name,
            "primaryPackagePurpose": rec.purpose,
            "sourceInfo": "; ".join(pin_parts),
            "versionInfo": rec.version,
        }
        if rec.sha256:
            package["checksums"] = [{"algorithm": "SHA256", "checksumValue": rec.sha256}]
        packages.append(package)
        if rec.relationship == "DEPENDS_ON":
            relationships.append({
                "relatedSpdxElement": pkg_id,
                "relationshipType": "DEPENDS_ON",
                "spdxElementId": root_id,
            })
        else:
            relationships.append({
                "relatedSpdxElement": root_id,
                "relationshipType": rec.relationship,
                "spdxElementId": pkg_id,
            })

    document: dict = {
        "SPDXID": "SPDXRef-DOCUMENT",
        "comment": (
            "Deterministic SPDX-2.3 dependency SBOM generated from pinned third-party manifests "
            "and verified against the permissive OSS license allowlist."
        ),
        "creationInfo": {
            "comment": "Deterministic creation timestamp for byte-identical SBOM output.",
            "created": DETERMINISTIC_CREATED,
            "creators": ["Tool: luminumbra-audit-sbom-1"],
        },
        "dataLicense": "CC0-1.0",
        "name": "luminumbra-third-party-sbom",
        "packages": packages,
        "relationships": relationships,
        "spdxVersion": "SPDX-2.3",
    }
    payload_digest = hashlib.sha256(
        json.dumps(document, sort_keys=True, separators=(",", ":"), ensure_ascii=True).encode("ascii")
    ).hexdigest()
    document["documentNamespace"] = (
        f"https://github.com/d-addison/luminumbra/sbom/third-party/{payload_digest}"
    )
    return document


def serialize_spdx(document: dict) -> str:
    return json.dumps(document, indent=2, sort_keys=True, ensure_ascii=True) + "\n"


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=ROOT, help="repository root to audit")
    parser.add_argument("--check", action="store_true", help="verify pins, licenses, threat model, and fuzz inventory")
    parser.add_argument("--write-sbom", type=Path, help="write deterministic SPDX-2.3 JSON SBOM to path")
    args = parser.parse_args(argv)

    if not args.check and args.write_sbom is None:
        args.check = True

    try:
        root = args.root.resolve()
        records, fuzz_targets = audit_repository(root)
        if args.write_sbom is not None:
            output = args.write_sbom
            if output.is_symlink():
                raise AuditError(f"SBOM output path must not be a symlink: {output}")
            document = build_spdx_document(records)
            output.parent.mkdir(parents=True, exist_ok=True)
            output.write_text(serialize_spdx(document), encoding="utf-8", newline="\n")
    except (AuditError, OSError, ValueError, KeyError, TypeError) as exc:
        print(f"security-sbom-audit: FAIL - {exc}", file=sys.stderr)
        return 1

    print(
        f"security-sbom-audit: PASS - {len(records)} dependencies verified, "
        f"{len(fuzz_targets)} fuzz targets verified"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
