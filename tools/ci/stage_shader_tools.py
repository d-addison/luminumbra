#!/usr/bin/env python3
"""Stage the offline host shader tool sources from hash-pinned archives.

The lock (vendor/shader-tools.lock.json) names four source archives by commit and SHA-256. This script
never fetches anything. It reads `<project>-<commit>.tar.gz` files from an explicit input directory,
verifies every archive before it extracts any of them, and lays the sources out where the CMake module
expects them (SPIRV-Headers inside SPIRV-Tools inside glslang, SPIRV-Cross beside them). A missing
archive, a changed hash or a moving reference exits nonzero and leaves the stage directory untouched.

    stage_shader_tools.py --lock L --input-dir D --stage-dir S            stage the sources
    stage_shader_tools.py --lock L --check-lock                            validate the lock only
    stage_shader_tools.py --lock L --stage-dir S --report --bin-dir B --out F   record tool versions
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
from pathlib import Path, PurePosixPath

REQUIRED_PROJECTS = ("glslang", "SPIRV-Tools", "SPIRV-Headers", "SPIRV-Cross")
PROJECT_KEYS = {"name", "version", "commit", "sha256", "archive", "source_url", "extract_to", "retain"}
COMMIT = re.compile(r"[0-9a-f]{40}")
DIGEST = re.compile(r"[0-9a-f]{64}")
SOURCE_URL = "https://codeload.github.com/KhronosGroup/{name}/tar.gz/{commit}"
MAX_MEMBERS = 20000
MAX_UNPACKED_BYTES = 512 * 1024 * 1024
# Host tool executables and the arguments that make each print its own version.
TOOLS = (
    ("glslangValidator", ("--version",)),
    ("spirv-val", ("--version",)),
    ("spirv-opt", ("--version",)),
    ("spirv-cross", ("--help",)),
)
# The smallest valid module: assembled, validated and reflected by the built tools themselves.
SMOKE_MODULE = """OpCapability Shader
OpMemoryModel Logical GLSL450
OpEntryPoint GLCompute %main "main"
OpExecutionMode %main LocalSize 1 1 1
%void = OpTypeVoid
%fn = OpTypeFunction %void
%main = OpFunction %void None %fn
%entry = OpLabel
OpReturn
OpFunctionEnd
"""


class StageError(Exception):
    pass


def lock_problems(lock: object) -> list[str]:
    """Every way the lock can name something other than one immutable archive per project."""
    if not isinstance(lock, dict):
        return ["the lock is not a JSON object"]
    found: list[str] = []
    if lock.get("schema") != 1:
        found.append("schema must be 1")
    projects = lock.get("projects")
    if not isinstance(projects, list):
        return found + ["projects must be a list"]
    names = [project.get("name") if isinstance(project, dict) else None for project in projects]
    if sorted(map(str, names)) != sorted(REQUIRED_PROJECTS):
        found.append(f"projects must be exactly {', '.join(REQUIRED_PROJECTS)} once each; found {names}")
    destinations: list[str] = []
    for project in projects:
        if not isinstance(project, dict):
            found.append("every project must be an object")
            continue
        name = project.get("name")
        label = str(name)
        extra = set(project) - PROJECT_KEYS
        missing = PROJECT_KEYS - set(project)
        if extra or missing:
            found.append(f"{label}: unexpected keys {sorted(extra)} or missing keys {sorted(missing)}")
            continue
        commit = project["commit"]
        if not isinstance(commit, str) or not COMMIT.fullmatch(commit):
            found.append(f"{label}: commit {commit!r} is not a full lowercase 40-hex commit; refs move")
            continue
        digest = project["sha256"]
        if not isinstance(digest, str) or not DIGEST.fullmatch(digest):
            found.append(f"{label}: sha256 {digest!r} is not a full lowercase 64-hex digest")
        if project["archive"] != f"{name}-{commit}.tar.gz":
            found.append(f"{label}: archive {project['archive']!r} is not <project>-<commit>.tar.gz")
        if project["source_url"] != SOURCE_URL.format(name=name, commit=commit):
            found.append(f"{label}: source_url must be the codeload archive of the pinned commit")
        extract_to = project["extract_to"]
        parts = PurePosixPath(extract_to).parts if isinstance(extract_to, str) else ()
        if not parts or PurePosixPath(extract_to).is_absolute() or ".." in parts or "\\" in extract_to or ":" in extract_to:
            found.append(f"{label}: extract_to {extract_to!r} must be a relative path inside the stage")
        else:
            destinations.append(extract_to)
        retain = project["retain"]
        if not isinstance(retain, list) or not retain or not all(
                isinstance(item, str) and item and ".." not in item.split("/") and not item.startswith("/")
                for item in retain):
            found.append(f"{label}: retain must list the licence files to keep")
    if len(set(destinations)) != len(destinations):
        found.append("two projects share one extract_to")
    return found


def load_lock(path: Path) -> dict:
    try:
        lock = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError) as error:
        raise StageError(f"cannot read the lock {path.name}: {error}") from error
    problems = lock_problems(lock)
    if problems:
        raise StageError("lock refused:\n  " + "\n  ".join(problems))
    return lock


def sha256_of(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def archive_problems(lock: dict, input_dir: Path) -> list[str]:
    found: list[str] = []
    for project in lock["projects"]:
        path = input_dir / project["archive"]
        if not path.is_file():
            found.append(f"{project['name']}: archive missing: {project['archive']} (supply it in the input directory)")
            continue
        actual = sha256_of(path)
        if actual != project["sha256"]:
            found.append(f"{project['name']}: sha256 mismatch for {project['archive']}: expected {project['sha256']}, got {actual}")
    return found


def safe_relative(name: str, top: str) -> PurePosixPath | None:
    """The member path below the archive's single top directory, or None for the directory itself."""
    if "\\" in name or name.startswith("/") or ":" in name.split("/", 1)[0]:
        raise StageError(f"unsafe archive member name {name!r}")
    parts = PurePosixPath(name).parts
    if not parts or parts[0] != top or ".." in parts or "." in parts[1:]:
        raise StageError(f"archive member {name!r} is outside {top!r}")
    return PurePosixPath(*parts[1:]) if len(parts) > 1 else None


def extract_archive(project: dict, archive: Path, destination: Path) -> None:
    top = f"{project['name']}-{project['commit']}"
    if destination.exists():
        raise StageError(f"{project['name']}: destination {project['extract_to']} already exists in the stage")
    total = 0
    with tarfile.open(archive, "r:gz", encoding="utf-8") as tar:
        stamped = tar.pax_headers.get("comment")
        if stamped is not None and stamped != project["commit"]:
            raise StageError(f"{project['name']}: archive was cut from {stamped}, not {project['commit']}")
        destination.mkdir(parents=True)
        count = 0
        for member in tar:
            count += 1
            if count > MAX_MEMBERS:
                raise StageError(f"{project['name']}: archive has too many members")
            relative = safe_relative(member.name, top)
            if relative is None:
                continue
            target = destination.joinpath(*relative.parts)
            if member.isdir():
                target.mkdir(parents=True, exist_ok=True)
            elif member.isreg():
                total += member.size
                if total > MAX_UNPACKED_BYTES:
                    raise StageError(f"{project['name']}: archive unpacks past the size limit")
                target.parent.mkdir(parents=True, exist_ok=True)
                source = tar.extractfile(member)
                with target.open("wb") as handle:
                    shutil.copyfileobj(source, handle)
                target.chmod(0o755 if member.mode & 0o111 else 0o644)
            else:
                raise StageError(f"{project['name']}: archive member {member.name!r} is a link or special file")


def copy_licences(project: dict, source: Path, licences: Path) -> None:
    target_root = licences / project["name"]
    for item in project["retain"]:
        origin = source.joinpath(*item.rstrip("/").split("/"))
        if item.endswith("/"):
            if not origin.is_dir():
                raise StageError(f"{project['name']}: retained licence directory {item} is missing from the archive")
            shutil.copytree(origin, target_root / item.rstrip("/"))
        else:
            if not origin.is_file():
                raise StageError(f"{project['name']}: retained licence file {item} is missing from the archive")
            target_root.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(origin, target_root / item)


def stage_identity(lock: dict) -> dict:
    return {"schema": 1,
            "projects": [{"name": p["name"], "commit": p["commit"], "sha256": p["sha256"], "extract_to": p["extract_to"]}
                         for p in lock["projects"]]}


def stage(lock: dict, input_dir: Path, stage_dir: Path) -> bool:
    """Verify all four archives, then extract. Returns False when the stage already matched the lock."""
    problems = archive_problems(lock, input_dir)
    if problems:
        raise StageError("offline inputs refused:\n  " + "\n  ".join(problems))
    identity = stage_identity(lock)
    marker = stage_dir / "stage.json"
    if marker.is_file() and (stage_dir / "src").is_dir():
        try:
            if json.loads(marker.read_text(encoding="utf-8")) == identity:
                return False
        except ValueError:
            pass
    stage_dir.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix=".stage-", dir=stage_dir))
    try:
        for project in sorted(lock["projects"], key=lambda item: len(PurePosixPath(item["extract_to"]).parts)):
            destination = work / "src" / Path(*PurePosixPath(project["extract_to"]).parts)
            extract_archive(project, input_dir / project["archive"], destination)
            copy_licences(project, destination, work / "licenses")
        (work / "stage.json").write_text(json.dumps(identity, indent=2) + "\n", encoding="utf-8")
        for name in ("src", "licenses", "stage.json"):
            old = stage_dir / name
            if old.is_dir():
                shutil.rmtree(old)
            elif old.exists():
                old.unlink()
            os.replace(work / name, old)
    finally:
        shutil.rmtree(work, ignore_errors=True)
    return True


def run_tool(bin_dir: Path, suffix: str, name: str, *arguments: str) -> str:
    exe = bin_dir / f"{name}{suffix}"
    run = subprocess.run([str(exe), *arguments], capture_output=True, encoding="utf-8", check=False, timeout=60)
    if run.returncode != 0:
        raise StageError(f"{exe.name} failed with exit {run.returncode}: {(run.stdout + run.stderr).strip()[:300]}")
    return run.stdout


def round_trip(bin_dir: Path, suffix: str) -> dict:
    """Assemble, validate and reflect a tiny module so 'runnable' means the tools work together."""
    with tempfile.TemporaryDirectory() as temporary:
        work = Path(temporary)
        (work / "smoke.spvasm").write_text(SMOKE_MODULE, encoding="utf-8")
        run_tool(bin_dir, suffix, "spirv-as", str(work / "smoke.spvasm"), "-o", str(work / "smoke.spv"))
        run_tool(bin_dir, suffix, "spirv-val", str(work / "smoke.spv"))
        reflection = json.loads(run_tool(bin_dir, suffix, "spirv-cross", str(work / "smoke.spv"), "--reflect"))
        modes = [entry.get("name") for entry in reflection.get("entryPoints", [])]
        if modes != ["main"]:
            raise StageError(f"spirv-cross did not reflect the smoke module entry point: {modes}")
    return {"module": "empty compute entry point", "assembled": True, "validated": True, "reflected": modes}


def report(lock: dict, bin_dir: Path, out: Path) -> None:
    """Record each built tool's own version line next to the pinned identities."""
    suffix = ".exe" if os.name == "nt" else ""
    tools = []
    for name, arguments in TOOLS:
        exe = bin_dir / f"{name}{suffix}"
        if not exe.is_file():
            raise StageError(f"tool not built: {exe.name}")
        run = subprocess.run([str(exe), *arguments], capture_output=True, encoding="utf-8", check=False, timeout=60)
        text = (run.stdout + run.stderr).strip().splitlines()
        if run.returncode != 0 or not text:
            raise StageError(f"{exe.name} {' '.join(arguments)} failed with exit {run.returncode}")
        tools.append({"tool": name, "arguments": list(arguments), "first_line": text[0].strip()})
    smoke = round_trip(bin_dir, suffix)
    document = {"schema": 1, "tools": tools, "round_trip": smoke,
                "pins": [{"name": p["name"], "version": p["version"], "commit": p["commit"], "sha256": p["sha256"]}
                         for p in lock["projects"]]}
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps(document, indent=2) + "\n", encoding="utf-8")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--lock", type=Path, required=True)
    parser.add_argument("--input-dir", type=Path)
    parser.add_argument("--stage-dir", type=Path)
    parser.add_argument("--check-lock", action="store_true", help="validate the lock only; read no archive")
    parser.add_argument("--report", action="store_true", help="write the built tools' version report")
    parser.add_argument("--bin-dir", type=Path)
    parser.add_argument("--out", type=Path)
    args = parser.parse_args(argv)
    try:
        lock = load_lock(args.lock)
        if args.check_lock:
            print("shader tools lock ok")
        elif args.report:
            if not (args.bin_dir and args.out):
                raise StageError("--report needs --bin-dir and --out")
            report(lock, args.bin_dir, args.out)
            print(f"shader tools report written: {args.out.name}")
        else:
            if not (args.input_dir and args.stage_dir):
                raise StageError("staging needs --input-dir and --stage-dir")
            changed = stage(lock, args.input_dir, args.stage_dir)
            print("shader tools staged" if changed else "shader tools stage already matches the lock")
    except StageError as error:
        print(f"stage_shader_tools: {error}", file=sys.stderr)
        return 1
    except (OSError, tarfile.TarError, subprocess.SubprocessError) as error:
        print(f"stage_shader_tools: {type(error).__name__}: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
