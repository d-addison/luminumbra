"""Policy and offline regression tests for the Linux CI image."""
from __future__ import annotations

import ast
import contextlib
import io
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import textwrap
import unittest
from unittest.mock import patch

CI = Path(__file__).resolve().parent
ROOT = CI.parents[1]
sys.path.insert(0, str(CI))
from check_workflow_trusted_checkout import load_yaml, workflow_files
from image import manifest, runner
from test_workflow_policy import external_fetches

BUILDER = ("ci-image.yml", "build-image")
DIGEST = "sha256:" + "a" * 64
SHELL = "tools/ci/image/runner.py"
FALLBACK = "env.CI_TOOLCHAIN_IMAGE == ''"
CONSUMERS = {
    "ci.yml": ("python-contracts python-floor linux anomaly-sweep gns-compile-probe "
               "diligent-rhi lint fast-compile strict-shard tidy-shard public-tree"),
    "asan.yml": "fast-lane asan-shard",
    "strict-sweep.yml": "plan sweep",
    "blender-authoring.yml": "contracts",
    "devel-compile.yml": "compile",
    "docs.yml": "doxygen",
    "game-assets.yml": "acquire",
    "linux-gcc-qualification-build.yml": "build",
    "performance.yml": "runner-contract preview-frame server-smoke-comparison qualification-capture",
    "release.yml": "source binary-linux",
    "release-records.yml": "linux-determinism",
}


def writes_packages(block):
    permissions = block.get("permissions")
    return permissions == "write-all" or isinstance(permissions, dict) and permissions.get("packages") == "write"


def fallback_only(step):
    condition = str(step.get("if", "")).removeprefix("${{").removesuffix("}}").strip()
    # No top-level OR can bypass the fallback condition.
    while re.search(r"\([^()]*\)", condition):
        condition = re.sub(r"\([^()]*\)", "group", condition)
    return condition == FALLBACK or condition.startswith(FALLBACK + " && ") and "||" not in condition


def installs(step):
    uses = step.get("uses", "")
    script = step.get("run", "")
    return (uses.endswith("/tools/ci/packages") or uses.startswith("actions/setup-python@")
            or external_fetches("run: |\n" + textwrap.indent(script, "  "))
            or re.search(r"apt_install\.sh|package_cache\.py\s+install|offline_deps\.py\s+snapshot|"
                         r"\b(?:uv\s+sync|npm\s+(?:ci|install))\b", script.replace("\\\n", " ")))


def problems(filename, source):
    doc = load_yaml(source)
    errors = []
    if writes_packages(doc):
        errors.append("workflow-wide packages: write")
    for scope, block in [("workflow", doc.get("env", {})), *doc["jobs"].items()]:
        # Include services, step images, env bindings and direct docker run/pull commands.
        for ref in re.findall(r'ghcr\.io/[^\s\'"]+', str(block)):
            if (filename, scope) == BUILDER and ref == "ghcr.io/${GITHUB_REPOSITORY,,}-ci":
                continue  # Destination of the new image, before it has a digest.
            if not re.fullmatch(r"ghcr\.io/[a-z0-9._/-]+@sha256:[0-9a-f]{64}", ref):
                errors.append(f"{scope}: unpinned image {ref}")
    for name, job in doc["jobs"].items():
        container = job.get("container")
        image = container.get("image") if isinstance(container, dict) else container
        if container and not re.fullmatch(r"[^@\s]+@sha256:[0-9a-f]{64}", str(image)):
            errors.append(f"{name}: container requires a digest")
        if (filename, name) == BUILDER:
            continue
        if writes_packages(job):
            errors.append(f"{name}: packages: write")
        expected = name in CONSUMERS.get(filename, "").split()
        default = job.get("defaults", {}).get("run", {}).get("shell", "")
        steps = job.get("steps", [])
        consumer = expected or container or SHELL in str(job) or "ghcr.io/" in str(job)
        selected = False
        wrapped = False
        for step in steps:
            command = step.get("run", "")
            if command in (f"python3 -I -B {SHELL} select", f"python3 -I -B ci-tools/{SHELL} select"):
                if step.get("shell") != "bash" or step.get("if") not in (None, "runner.os == 'Linux'"):
                    errors.append(f"{name}: invalid image selection")
                selected = True
                continue
            shell = step.get("shell", default)
            if SHELL in step.get("shell", "") and "${{" in shell:
                errors.append(f"{name}: select matrix shells in job defaults")
            if command and SHELL in shell:
                wrapped = True
                if not selected:
                    errors.append(f"{name}: shell precedes image selection")
            # Release and comparison jobs fetch checkout history before selection.
            fetch = (selected or container) and re.search(r"\bgit\b[^\n]*\bfetch\b", command)
            if consumer and (installs(step) or fetch):
                if container or not fallback_only(step):
                    errors.append(f"{name}: network install in image: {step.get('name', command)}")
            if (selected and command and SHELL not in shell and "tools/assets/acquire.py" not in command
                    and step.get("name") != "Create source-only GitHub release"):
                errors.append(f"{name}: step bypasses the image shell")
        if expected and not (selected and wrapped):
            errors.append(f"{name}: missing image selection or shell")
    return errors


class ImagePolicyTests(unittest.TestCase):
    def test_workflows(self):
        for path in workflow_files(ROOT):
            with self.subTest(path=path.name):
                self.assertEqual(problems(path.name, path.read_text(encoding="utf-8")), [])

    def test_network_install_in_copy_of_linux_job(self):
        source = (ROOT / ".github/workflows/ci.yml").read_text(encoding="utf-8")
        marker = "      - name: Install analysis dependencies\n"
        for step in ("run: sudo apt-get update", "run: python3 -m pip install example",
                     "run: git clone https://example.invalid/source", "uses: ./tools/ci/packages",
                     "run: python3 -B tools/ci/offline_deps.py snapshot --profile core"):
            changed = source.replace(marker, "      - " + step + "\n" + marker, 1)
            self.assertIn("tidy-shard: network install in image", "\n".join(problems("ci.yml", changed)))

    def test_tags_permissions_and_guard_bypasses(self):
        source = (ROOT / ".github/workflows/ci.yml").read_text(encoding="utf-8")
        for change, reason in (("container: ghcr.io/example/engine-ci:latest", "unpinned image"),
                               ("container:\n      image: ghcr.io/example/engine-ci:main", "unpinned image"),
                               ("permissions: {packages: write}", "packages: write"),
                               ("permissions: write-all", "packages: write")):
            changed = source.replace("  linux:\n", f"  linux:\n    {change}\n", 1)
            self.assertIn("linux: " + reason, "\n".join(problems("ci.yml", changed)), change)
        env = "env:\n  IMAGE: ghcr.io/example/engine-ci:latest\n"
        self.assertIn("workflow: unpinned image", "\n".join(problems("example.yml", env + "jobs: {}\n")))
        self.assertTrue(problems("ci.yml", source.replace("contents: read", "packages: write", 1)))
        self.assertTrue(problems("ci.yml", source.replace(FALLBACK, FALLBACK + " || true")))
        self.assertTrue(problems("ci.yml", source.replace("runner.py select", "runner.py disabled")))

    def test_direct_container_cannot_use_the_host_fallback(self):
        source = textwrap.dedent(f"""\
            jobs:
              trial:
                runs-on: ubuntu-24.04
                container: ghcr.io/example/engine-ci@{DIGEST}
                steps:
                  - run: cmake --version
        """)
        self.assertEqual(problems("trial.yml", source), [])
        source += f"      - if: {FALLBACK}\n        run: sudo apt-get update\n"
        self.assertIn("trial: network install in image", "\n".join(problems("trial.yml", source)))

    def test_publisher_checks_before_credentials_or_push(self):
        doc = load_yaml((ROOT / ".github/workflows" / BUILDER[0]).read_text(encoding="utf-8"))
        self.assertEqual(set(doc["on"]), {"push", "schedule", "workflow_dispatch"})
        self.assertEqual(doc["on"]["push"]["branches"], ["main", "devel"])
        for path in ("tools/ci/image/**", "tools/ci/packages/apt/**", "tools/ci/packages/pip/**"):
            self.assertIn(path, doc["on"]["push"]["paths"])
        job = doc["jobs"][BUILDER[1]]
        self.assertEqual(job["if"], "github.ref == 'refs/heads/main' || github.ref == 'refs/heads/devel'")
        self.assertEqual(job["permissions"], {"contents": "read", "packages": "write"})
        checkout, build, verify, publish = job["steps"]
        self.assertIs(checkout["with"]["persist-credentials"], False)
        self.assertIn("docker build ", build["run"])
        self.assertIn("test_ci_image.py", build["run"])
        self.assertIn("--network none", verify["run"])
        self.assertIn("manifest.py check", verify["run"])
        self.assertNotIn("if", verify)
        self.assertNotIn("continue-on-error", verify)
        self.assertNotIn("if", publish)
        self.assertEqual(publish["env"], {"GITHUB_TOKEN": "${{ github.token }}"})
        self.assertIn('docker push "$CANDIDATE"', publish["run"])

    def test_publisher_paths_cover_every_dockerfile_copy_and_pinned_source(self):
        doc = load_yaml((ROOT / ".github/workflows" / BUILDER[0]).read_text(encoding="utf-8"))
        patterns = doc["on"]["push"]["paths"]
        recipe = (CI / "image/Dockerfile").read_text(encoding="utf-8")
        required = []
        for line in recipe.splitlines():
            stripped = line.strip()
            if not stripped.startswith("COPY ") or stripped.startswith("COPY --from="):
                continue
            tokens = [token for token in stripped.split()[1:] if not token.startswith("--")]
            required.extend(tokens[:-1])
        for pin in manifest.offline_deps.PINS.values():
            required.extend((pin.manifest, pin.patch))
        # The verification step runs the Python floor check, which reads the documented version.
        floor = CI / "check_python_floor.py"
        self.assertIn("docs/development.md", floor.read_text(encoding="utf-8"))
        required.append("docs/development.md")
        pending, seen = [floor], set()
        while pending:
            script = pending.pop()
            if script in seen:
                continue
            seen.add(script)
            required.append(script.relative_to(ROOT).as_posix())
            for node in ast.walk(ast.parse(script.read_text(encoding="utf-8"))):
                names = ([alias.name for alias in node.names] if isinstance(node, ast.Import)
                         else [node.module or ""] if isinstance(node, ast.ImportFrom) else [])
                pending.extend(sibling for name in names
                               if (sibling := CI / f"{name}.py").is_file())

        def covered(path):
            # GitHub applies the patterns in order; the last one that matches decides.
            normalized, result = path.rstrip("/"), False
            for pattern in patterns:
                body = pattern.removeprefix("!")
                if body == normalized or (body.endswith("/**") and (
                        normalized == body[:-3] or normalized.startswith(body[:-2]))):
                    result = not pattern.startswith("!")
            return result

        missing = sorted({path for path in required if not covered(path)})
        self.assertEqual(missing, [], "ci-image.yml push.paths omits image build inputs")

    def test_source_action_never_populates_or_saves_from_image(self):
        restore, seed, stage, save = load_yaml((CI / "sources/action.yml").read_text(encoding="utf-8"))["runs"]["steps"]
        self.assertTrue(fallback_only(restore))
        self.assertEqual(seed["if"], "env.CI_TOOLCHAIN_IMAGE != ''")
        self.assertIn('runner.py" seed', seed["run"])
        self.assertEqual(stage["env"]["HIT"],
                         "${{ env.CI_TOOLCHAIN_IMAGE != '' && 'true' || steps.sources.outputs.cache-hit }}")
        self.assertIn('if [[ "$HIT" != true ]]; then\n  "$RUNTIME" -I -B "$helper" snapshot', stage["run"])
        self.assertIn(FALLBACK, save["if"])


class ToolchainTests(unittest.TestCase):
    def test_lists_cover_installed_tools_and_every_profile(self):
        recipe = (CI / "image/Dockerfile").read_text(encoding="utf-8")
        bases = re.findall(r"^FROM (\S+)", recipe, re.MULTILINE)
        self.assertTrue(bases)
        for base in bases:
            self.assertRegex(base, r"@sha256:[0-9a-f]{64}$")
        self.assertIn("$(cat apt.lock)", recipe)
        self.assertIn("--require-hashes", recipe)
        self.assertIn("offline_deps.py snapshot --profile all", recipe)
        pins = (CI / "image/apt.lock").read_text(encoding="utf-8").splitlines()
        self.assertTrue(all(re.fullmatch(r"[a-z0-9+.-]+=[\w.+:~-]+", line) for line in pins))
        apt = dict(line.split("=") for line in pins)
        self.assertEqual(len(apt), len(pins))
        # The hosted runner supplies pwsh before apt. Without it CMake silently
        # drops the capture, acceptance, scripting and far-ladder contracts.
        self.assertIn("powershell", apt, "missing hosted PowerShell test coverage")
        self.assertIn("powershell_" + apt["powershell"] + "_amd64.deb", recipe)
        for path in (CI / "packages/apt").glob("*.txt"):
            for name in path.read_text(encoding="utf-8").split():
                # Noble supplies this virtual package via libfreetype-dev.
                self.assertIn("libfreetype-dev" if name == "libfreetype6-dev" else name, apt)
        self.assertCountEqual(manifest.requirements("contracts"),
                              manifest.requirements("native") + manifest.requirements("schema"))
        git = dict(line.split("=") for line in (CI / "image/git.lock").read_text(encoding="utf-8").splitlines())
        deps = manifest.offline_deps.declarations(ROOT)
        self.assertEqual({key for key in git if "/" not in key}, {*deps, "rmlui", "basisu"})
        for name, pin in manifest.offline_deps.PINS.items():
            self.assertEqual(git[name], pin.revision)
            self.assertIn(pin.manifest, recipe)
        for name, entry in deps.items():
            if len(entry["revision"]) == 40:
                self.assertEqual(git[name], entry["revision"])
        for pin in git.values():
            self.assertRegex(pin, r"^[a-f0-9]{40}$")
        digest = (CI / "image/digest").read_text(encoding="utf-8")
        self.assertRegex(digest, r"\A(?:sha256:[a-f0-9]{64}\n?)?\Z")

    def test_publisher_rejects_extra_debs_and_wheels(self):
        apt = (CI / "image/apt.lock").read_text(encoding="utf-8")
        with patch.object(subprocess, "check_output", return_value=apt + "extra=1\n") as query:
            with self.assertRaisesRegex(ValueError, "installed apt"):
                manifest.check()
            self.assertEqual(query.call_args.args[0][0], "dpkg-query")
        wheels = "\n".join(manifest.requirements("contracts") + ["pip==24.0", "extra==1"])
        with patch.object(subprocess, "check_output", side_effect=[apt, wheels]) as query:
            with self.assertRaisesRegex(ValueError, "installed contracts"):
                manifest.check()
            self.assertEqual(query.call_args.args[0][-3:], ["pip", "freeze", "--all"])

    def test_drift_fails_in_both_directions(self):
        for label, pin in (("apt", "git=1"), ("pip", "numpy==1"), ("Git", "glm=" + "a" * 40)):
            for actual in ([], [pin, pin], [pin + "0"], [pin, "extra"]):
                with self.assertRaisesRegex(ValueError, "installed " + label):
                    manifest.compare(label, [pin], actual)

    def test_seed_projects_the_reviewed_snapshot_to_each_profile(self):
        with tempfile.TemporaryDirectory() as directory:
            image = Path(directory).resolve()
            deps = manifest.offline_deps.declarations(ROOT)
            packs = {"rmlui_pack": "pack-digest", "basisu_pack": "basisu-digest"}
            lock = {"dependencies": deps, **packs}
            (image / "lock.json").write_text(json.dumps(lock), encoding="utf-8")
            for name in deps:
                source = image / "sources" / name
                source.mkdir(parents=True)
                (source / "file").write_bytes(name.encode())
            (image / "sources/rmlui.pack").write_bytes(b"PACK")
            (image / "sources/basisu.pack").write_bytes(b"PACKbasisu")
            for profile in ("core", "gns", "diligent"):
                root = image / profile
                root.mkdir()
                selected = manifest.offline_deps.declarations(ROOT, profile)
                with patch.object(manifest, "IMAGE", image), patch.object(
                        manifest.offline_deps, "declarations", return_value=selected) as declarations:
                    manifest.seed(profile, root)
                    declarations.assert_called_once_with(root, profile)
                cache = root / "scratch/fast-deps"
                self.assertEqual(json.loads((cache / "lock.json").read_bytes()),
                                 {"dependencies": selected, **packs})
                sources = cache / "sources"
                self.assertEqual({p.name for p in sources.iterdir()}, {*selected, "rmlui.pack", "basisu.pack"})
                self.assertEqual((sources / "rmlui.pack").read_bytes(), b"PACK")
                self.assertEqual((sources / "basisu.pack").read_bytes(), b"PACKbasisu")
                for name in selected:
                    self.assertEqual((sources / name / "file").read_bytes(), name.encode())

    def test_shell_preserves_bash_and_only_runs_the_selected_digest_offline(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            (path / "digest").write_text(DIGEST, encoding="utf-8")
            env = dict(GITHUB_REPOSITORY="Example/Engine", GITHUB_WORKSPACE=str(path),
                       RUNNER_TEMP=str(path / "temp"), CCACHE_DIR=str(path / "cache"),
                       GITHUB_TOKEN="private", GITHUB_OUTPUT="output",
                       CCACHE_SLOPPINESS="pch_defines,time_macros", COMPILER="gcc",
                       SCENES="ON", SHARD="{}", CI_STRICT_ISSUE="123")
            (path / "temp").mkdir()
            argv = ["runner.py", "--pipefail", "--python", "floor", "run", "a script"]
            with patch.object(runner, "HERE", path), patch.dict(os.environ, env, clear=True), \
                    patch.object(sys, "argv", argv), patch.object(os, "execvp") as execute, \
                    patch.object(os, "getuid", return_value=123, create=True), \
                    patch.object(os, "getgid", return_value=456, create=True):
                runner.main()
                bash = ["/bin/bash", "--noprofile", "--norc", "-e", "-o", "pipefail", "a script"]
                execute.assert_called_once_with("/bin/bash", bash)
                image = runner.reference(DIGEST)
                os.environ["CI_TOOLCHAIN_IMAGE"] = image
                runner.main()
                executable, args = execute.call_args.args
                self.assertEqual(executable, "docker")
                self.assertEqual(args[args.index(image):], [image, *bash])
                self.assertEqual(args[args.index("--network") + 1], "none")
                self.assertEqual(args[args.index("--user") + 1], "123:456")
                self.assertIn("--pull=never", args)
                self.assertIn("GITHUB_OUTPUT", args)
                for key in ("CCACHE_SLOPPINESS", "COMPILER", "SCENES", "SHARD", "CI_STRICT_ISSUE"):
                    self.assertIn(key, args)
                self.assertIn("PATH=/opt/floor/bin:/usr/local/bin:/usr/bin:/bin", args)
                self.assertNotIn("GITHUB_TOKEN", args)
                os.environ["CI_TOOLCHAIN_IMAGE"] = "ghcr.io/example/engine-ci:latest"
                with self.assertRaises(ValueError):
                    runner.main()
                self.assertEqual(execute.call_count, 2)

    def test_empty_digest_pull_failure_success_and_invalid_pin(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            with patch.object(runner, "HERE", path), patch.dict(os.environ, GITHUB_REPOSITORY="Example/Engine",
                    GITHUB_ENV=str(path / "env"), GITHUB_STEP_SUMMARY=str(path / "summary")), \
                    patch.object(subprocess, "run") as pull:
                (path / "digest").write_bytes(b"")
                runner.select()
                pull.assert_not_called()
                (path / "digest").write_text(DIGEST + "\n", encoding="utf-8")
                ref = "ghcr.io/example/engine-ci@" + DIGEST
                pull.side_effect = subprocess.CalledProcessError(1, "docker")
                with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
                    runner.select()
                self.assertIn("outage (image)", (path / "summary").read_text(encoding="utf-8"))
                pull.side_effect = None
                runner.select()
                pull.assert_called_with(["docker", "pull", ref], check=True)
                self.assertEqual((path / "env").read_text(encoding="utf-8").splitlines(),
                                 ["CI_TOOLCHAIN_IMAGE=" + value for value in ("", "", ref)])
                (path / "digest").write_text("latest", encoding="utf-8")
                with self.assertRaises(ValueError):
                    runner.select()
                self.assertEqual(pull.call_count, 2)


if __name__ == "__main__":
    unittest.main()
