#!/usr/bin/env python3
"""Plan an exact Actions cache and replay packages without contacting a mirror."""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import sysconfig

sys.path.insert(0, str(Path(__file__).resolve().parent))
from dependency_outage import run

LISTS = Path(__file__).resolve().parent / "packages"
UBUNTU = LISTS / "ubuntu.list"
ATTRIBUTION = LISTS.parent / "ucrt_attribution.sh"
COHORT_DIR = Path("build/pkg-cache")
# setup-msys2 embeds the base archive URL and checksum in this revision.
MSYS2_ACTION = "3c51bf698df1e37b2261f53cb67797b97761185c"


def cache_key(packages: Path) -> str:
    manager = packages.parent.name
    digest = hashlib.sha256(packages.read_bytes())
    if manager == "apt":
        # ImageVersion is a runner process variable, not an Actions context.
        system = os.environ["ImageOS"] + "-" + os.environ["ImageVersion"]
        digest.update(UBUNTU.read_bytes())
    elif manager == "pip":
        system = sysconfig.get_platform() + "-" + sys.implementation.cache_tag
    else:
        system = "ucrt64"
        digest.update(MSYS2_ACTION.encode("ascii"))
        if packages.stem == "attribution":
            digest.update(ATTRIBUTION.read_bytes())
    # The daily Windows schedule checks out devel on the default branch.
    if os.environ.get("GITHUB_WORKFLOW") == "Daily Windows":
        system += "-daily"
    return f"packages-v1-{manager}-{packages.stem}-{system}-{digest.hexdigest()}"


def apt_command(minutes, *args):
    return ["sudo", "timeout", "--kill-after=30s", f"{minutes}m", "apt-get",
            "-o", "Acquire::Retries=3", "-o", "Acquire::http::Timeout=30",
            "-o", "Acquire::https::Timeout=30", "-o", "Dir::Etc::sourceparts=-", *args]


def apt(packages, cache, hit):
    names = package_names(packages)
    minutes = 5 if packages.stem in {"docs", "format", "python"} else 10
    install = ["install", "-y", "--no-install-recommends"]
    work = cache.parent / "ubuntu"
    archives = work / packages.stem
    archives.mkdir(parents=True, exist_ok=True)
    if not hit:
        # Isolate both apt source formats and indexes from the host. Only
        # required Ubuntu pockets remain, so even partial refreshes must fail.
        lists = work / "lists"
        lists.mkdir(parents=True, exist_ok=True)
        options = ["-o", f"Dir::Etc::sourcelist={UBUNTU}", "-o", f"Dir::State::lists={lists}"]
        refreshed = work / "updated"
        if not refreshed.exists():
            run(apt_command(5, *options, "-o", "APT::Update::Error-Mode=any", "update"))
            refreshed.touch()
        run(apt_command(minutes, *options, "-o", f"Dir::Cache::archives={archives}",
                        "--download-only", *install, *names))
        for path in archives.glob("*.deb"):
            shutil.copyfile(path, cache / path.name)
    else:
        for path in cache.glob("*.deb"):
            shutil.copyfile(path, archives / path.name)
    # Explicit local paths work even with an empty or stale runner package
    # index. Keep the requested names too, including preinstalled packages.
    run(apt_command(minutes, "-o", "Dir::Etc::sourcelist=-",
                    "-o", f"Dir::Cache::archives={archives}", "--no-download",
                    *install, *names, *map(str, sorted(archives.glob("*.deb")))))


def package_names(packages):
    names = packages.read_text(encoding="utf-8").split()
    if not names or not all(re.fullmatch(r"[a-z0-9][a-z0-9+._-]*", name) for name in names):
        raise ValueError("expected literal package names")
    return names


def user_scheme_needed():
    # Hosted runners' system Python has read-only site-packages. Plain pip
    # falls back to the user scheme there; --ignore-installed does not.
    if sys.prefix != sys.base_prefix:
        return False
    target = Path(sysconfig.get_paths()["purelib"])
    while not target.exists() and target != target.parent:
        target = target.parent
    return not os.access(target, os.W_OK)


def pip(packages, cache, hit):
    command = [sys.executable, "-I", "-B", "-m", "pip", "--disable-pip-version-check", "--no-cache-dir"]
    options = ["--only-binary=:all:", "--require-hashes", "-r", str(packages)]
    if not hit:
        run([*command, "download", "--dest", str(cache), *options])
    # Shadow distro-owned packages (no RECORD file) instead of uninstalling them.
    scheme = ["--user"] if user_scheme_needed() else []
    run([*command, "install", "--no-index", "--ignore-installed", *scheme, "--find-links", str(cache), *options])


def pacman(packages, cache, hit):
    root = Path(os.environ["MSYS_ROOT"])
    shell = root / "usr/bin/bash.exe"
    # Re-enter MSYS2 after the core upgrade so the second pass uses the new
    # runtime. Reuse signed sync databases too, not just package archives.
    sync = root / "var/lib/pacman/sync"
    if hit:
        shutil.copytree(cache / "sync", sync, dirs_exist_ok=True)
    archives = cache / "pkg"
    archives.mkdir(exist_ok=True)

    def invoke(*args):
        run([str(shell), "-lc", 'archives=$(cygpath -u "$1") && shift && '
             'exec pacman --noconfirm --cachedir "$archives" --overwrite "*" "$@"',
             "packages", str(archives), *args])

    if hit:
        # Ensure even a missing archive cannot fall through to a network mirror.
        config = root / "etc/pacman.conf"
        text = re.sub(r"^[ \t]*(?:Include|CacheServer|Server)\s*=.*$", "Server = file:///var/empty",
                      config.read_text(encoding="utf-8"), flags=re.M)
        local = root / "etc/pacman-local.conf"
        local.write_text(text, encoding="utf-8", newline="\n")
        options = ["--config", "/etc/pacman-local.conf"]
    else:
        options = []
    invoke(*options, "-Suu" if hit else "-Syuu")
    invoke(*options, "-Suu")
    invoke(*options, "-S", "--needed", *package_names(packages))
    if not hit:
        shutil.copytree(sync, cache / "sync")
    if packages.stem == "attribution":
        if hit:
            shutil.copytree(cache / "cohorts", COHORT_DIR)
        else:
            run([str(shell), "-lc", 'cd "$(cygpath -u "$1")" && '
                 'exec bash tools/ci/ucrt_attribution.sh --stage-packages', "packages", str(Path.cwd())])
            shutil.copytree(COHORT_DIR, cache / "cohorts")


def inventory(cache):
    result = {}
    for path in sorted(cache.rglob("*")):
        if path.is_symlink():
            raise ValueError("unexpected cache symlink")
        if path.is_file() and path != cache / "manifest.json":
            digest = hashlib.sha256()
            with path.open("rb") as file:
                for block in iter(lambda: file.read(1 << 20), b""):
                    digest.update(block)
            result[path.relative_to(cache).as_posix()] = digest.hexdigest()
    return result


def install(packages, cache, key, hit):
    if key != cache_key(packages):
        raise ValueError("package list or platform differs from cache key")
    receipt = cache / "manifest.json"
    if hit:
        if json.loads(receipt.read_bytes()) != {"key": key, "files": inventory(cache)}:
            raise ValueError("incomplete or corrupt package cache")
    else:
        cache.mkdir(parents=True, exist_ok=True)
        if any(cache.iterdir()):
            raise ValueError("expected a clean cache on miss")
    {"apt": apt, "pip": pip, "pacman": pacman}[packages.parent.name](packages, cache, hit)
    if not hit:
        receipt.write_text(json.dumps({"key": key, "files": inventory(cache)}), encoding="utf-8")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("operation", choices=("plan", "install"))
    parser.add_argument("packages")
    parser.add_argument("--cache", type=Path)
    parser.add_argument("--key")
    parser.add_argument("--hit", choices=("true", "false", ""), default="")
    args = parser.parse_args()
    if not re.fullmatch(r"(apt|pip|pacman)/[a-z0-9-]+\.txt", args.packages):
        parser.error("invalid package list")
    packages = LISTS / args.packages
    if args.operation == "plan":
        with open(os.environ["GITHUB_OUTPUT"], "a", encoding="utf-8") as stream:
            print("key=" + cache_key(packages), file=stream)
            print("path=" + (Path(os.environ["RUNNER_TEMP"]) / "packages" / packages.stem).as_posix(), file=stream)
    else:
        if not args.cache or not args.key:
            parser.error("install requires --cache and --key")
        install(packages, args.cache.absolute(), args.key, args.hit == "true")


if __name__ == "__main__":
    try:
        main()
    except subprocess.CalledProcessError as error:
        sys.exit(error.returncode)
