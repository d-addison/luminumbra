"""Compare the built image against checkout-owned inputs, or seed a job's source cache."""
from __future__ import annotations

import argparse
import difflib
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
IMAGE = Path("/opt/ci")
sys.path.insert(0, str(HERE.parent))
import offline_deps


def compare(label, expected, actual):
    diff = list(difflib.unified_diff(sorted(expected), sorted(actual),
                                     f"reviewed {label}", f"installed {label}", lineterm=""))
    if diff:
        raise ValueError("\n".join(diff))


def requirements(name):
    lines = (HERE.parent / "packages/pip" / f"{name}.txt").read_text(encoding="utf-8").splitlines()
    return [line.split()[0] for line in lines]


def normalize(line):
    name, version = line.split("==")
    return re.sub(r"[-_.]+", "-", name.lower()) + "==" + version


def check_python():
    seeds = (HERE / "pip.lock").read_text(encoding="utf-8").splitlines()
    for name in ("contracts", "requirements-sbom", "floor"):
        python = f"/opt/{name}/bin/python"
        frozen = subprocess.check_output([python, "-I", "-B", "-m", "pip", "freeze", "--all"],
                                         text=True, encoding="utf-8")
        expected = requirements(name) + [pin for env, pin in map(str.split, seeds) if env == name]
        compare(name, map(normalize, expected), map(normalize, frozen.splitlines()))
        if name == "floor":
            floor = subprocess.check_output([sys.executable, "-I", "-B", HERE.parent / "check_python_floor.py",
                                             "--print-floor"], text=True, encoding="utf-8").strip()
            subprocess.run([python, "-I", "-B", "-c",
                            "import sys, numpy, PIL, jsonschema; "
                            "sys.exit(sys.argv[1] != '%d.%d' % sys.version_info[:2])", floor], check=True)


def check_sources():
    cache = IMAGE / "sources"
    # verify re-reads each HEAD and recursive gitlink, plus the working tree hash.
    lock = offline_deps.verify(ROOT, cache, IMAGE / "lock.json")
    deps = lock["dependencies"]
    packs = [f"{name}.pack" for name in offline_deps.PINS]
    compare("source inventory", [*deps, *packs], [p.name for p in cache.iterdir()])
    revisions = []
    for name, entry in deps.items():
        revisions.append(f"{name}={entry['commit']}")
        revisions.extend(f"{name}/{path}={commit}" for path, commit in entry["submodules"].items())
    # Exercise the same offline checkout and patched-source verification as CMake.
    with tempfile.TemporaryDirectory() as directory:
        script = [sys.executable, "-I", "-B", HERE.parent / "rmlui_source.py"]
        build = Path(directory) / "build"
        subprocess.run([*script, "init", "--root", build], check=True)
        for name, pin in offline_deps.PINS.items():
            subprocess.run([sys.executable, "-I", "-B", HERE.parent / "dependency_source.py",
                            "download", "--dependency", name, "--root", build,
                            "--pack", cache / f"{name}.pack"], check=True)
            revisions.append(f"{name}={pin.revision}")
    compare("Git", (HERE / "git.lock").read_text(encoding="utf-8").splitlines(), revisions)


def check():
    installed = subprocess.check_output(["dpkg-query", "-W", "-f=${Package}=${Version}\\n"],
                                        text=True, encoding="utf-8")
    compare("apt", (HERE / "apt.lock").read_text(encoding="utf-8").splitlines(), installed.splitlines())
    check_python()
    subprocess.run(["pwsh", "--version"], check=True)
    check_sources()


def seed(profile, root):
    """Give Git runner-owned metadata and the existing verifier an exact profile lock."""
    lock = json.loads((IMAGE / "lock.json").read_bytes())
    selected = offline_deps.declarations(root, profile)
    lock["dependencies"] = {name: lock["dependencies"][name] for name in selected}
    cache = root / "scratch/fast-deps"
    offline_deps.contained(cache, root)
    cache.mkdir(parents=True)
    sources = cache / "sources"
    sources.mkdir()
    for name in selected:
        shutil.copytree(IMAGE / "sources" / name, sources / name, symlinks=True)
    for name in offline_deps.PINS:
        pack = f"{name}.pack"
        shutil.copyfile(IMAGE / "sources" / pack, sources / pack)
    (cache / "lock.json").write_text(json.dumps(lock), encoding="utf-8")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=("check", "seed"))
    parser.add_argument("--profile", choices=("core", "gns", "diligent"), default="core")
    parser.add_argument("--root", type=Path, default=Path.cwd())
    args = parser.parse_args()
    if args.command == "check":
        check()
    else:
        seed(args.profile, args.root.resolve())
