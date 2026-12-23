"""Select once after checkout, then run Actions shell steps with the same paths and UID."""
from __future__ import annotations

import argparse
import os
from pathlib import Path
import re
import subprocess
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
import dependency_outage

# Forward only the workflow's build inputs and Actions file/identity variables.
# In particular, keep the image PATH and omit credentials and runner services.
FORWARD = """
CI GITHUB_ACTIONS GITHUB_ENV GITHUB_OUTPUT GITHUB_PATH GITHUB_STEP_SUMMARY
GITHUB_EVENT_NAME GITHUB_EVENT_PATH GITHUB_WORKSPACE GITHUB_JOB GITHUB_SHA
GITHUB_REF GITHUB_REF_NAME GITHUB_BASE_REF GITHUB_HEAD_REF GITHUB_REPOSITORY
GITHUB_RUN_ID GITHUB_RUN_ATTEMPT GITHUB_WORKFLOW GITHUB_SERVER_URL
RUNNER_OS RUNNER_ARCH RUNNER_TEMP CC CXX ASAN_OPTIONS CTEST_PARALLEL_LEVEL
CCACHE_COMPILERCHECK CCACHE_MAXSIZE CCACHE_DISABLE CCACHE_REMOTE_STORAGE CCACHE_SLOPPINESS
COMPILER SCENES SHARD CI_STRICT_ISSUE
TIDY_CACHE_MODE CI_JOB_STARTED_EPOCH CI_JOB_TIMEOUT CI_QUALIFICATION
CI_BASE_SHA CI_FULL_SELECTION CI_SCAN_SHA256 CI_NEEDS_HEAVY CI_HEAVY_REASON
CI_EVENT CI_HEAD_SHA CI_PAYLOAD_BASE CI_PR_HEAD EVENT_NAME BUILD_OUTCOME
QUALIFICATION_WORKFLOW_SHA QUALIFICATION_WORKFLOW_REF QUALIFICATION_EXPECTED_SHA
QUALIFICATION_PRODUCERS QUALIFICATION_BUILD_RESULT LOCAL_CHECK_JUNIT NEEDS_CPP PHASE SEED BASE
""".split()


def reference(digest):
    if not re.fullmatch(r"sha256:[0-9a-f]{64}", digest):
        raise ValueError("expected an empty digest file or one sha256 digest")
    return f"ghcr.io/{os.environ['GITHUB_REPOSITORY'].lower()}-ci@{digest}"


def select():
    digest = (HERE / "digest").read_text(encoding="utf-8").strip()
    image = ""
    if digest:
        image = reference(digest)
        try:
            subprocess.run(["docker", "pull", image], check=True)
        except (OSError, subprocess.CalledProcessError) as error:
            print(f"::warning::CI image pull failed for {image} ({error}). Using dependency caches.")
            dependency_outage.report("image")
            image = ""
    with open(os.environ["GITHUB_ENV"], "a", encoding="utf-8") as output:
        print(f"CI_TOOLCHAIN_IMAGE={image}", file=output)


def container(image, command, *, python=None):
    if image != reference((HERE / "digest").read_text(encoding="utf-8").strip()):
        raise ValueError("toolchain image differs from the checked-in digest")
    temp = Path(os.environ["RUNNER_TEMP"])
    home = temp / "ci-home"
    cache = Path(os.environ.get("CCACHE_DIR") or Path.home() / ".cache/ccache")
    home.mkdir(exist_ok=True)
    cache.mkdir(parents=True, exist_ok=True)
    args = ["docker", "run", "--rm", "--init", "--pull=never",
            "--user", f"{os.getuid()}:{os.getgid()}", "--workdir", str(Path.cwd()),
            "--volume", "/etc/passwd:/etc/passwd:ro", "--env", f"HOME={home}",
            "--env", f"CCACHE_DIR={cache}", "--env", "PIP_NO_INDEX=1", "--network", "none"]
    for path in (os.environ["GITHUB_WORKSPACE"], temp, cache):
        args.extend(["--volume", f"{path}:{path}"])
    for key in FORWARD:
        if key in os.environ:
            args.extend(["--env", key])
    if python:
        args.extend(["--env", f"PATH=/opt/{python}/bin:/usr/local/bin:/usr/bin:/bin"])
    return [*args, image, *command]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=("select", "run", "seed"))
    parser.add_argument("script", nargs="?")
    parser.add_argument("--pipefail", action="store_true")
    parser.add_argument("--python", choices=("floor", "contracts"))
    parser.add_argument("--profile", choices=("core", "gns", "diligent"), default="core")
    parser.add_argument("--root", default=".")
    args = parser.parse_args()
    if args.command == "select":
        select()
        return
    image = os.environ.get("CI_TOOLCHAIN_IMAGE")
    if args.command == "seed":
        if not image:
            parser.error("source seeding requires a pulled image")
        command = ["python3", "-I", "-B", str(HERE / "manifest.py"), "seed",
                   "--profile", args.profile, "--root", args.root]
    else:
        if not args.script:
            parser.error("missing Actions script")
        command = ["/bin/bash", "--noprofile", "--norc", "-e"]
        if args.pipefail:
            command.extend(["-o", "pipefail"])
        command.append(args.script)
    if image:
        command = container(image, command, python=args.python)
    # Only a failed pull permits fallback. Preserve the actual step exit status.
    os.execvp(command[0], command)


if __name__ == "__main__":
    main()
