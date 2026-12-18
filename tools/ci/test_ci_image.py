"""Policy and offline regression tests for the Linux CI image."""
from __future__ import annotations

import contextlib
import io
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

CI = Path(__file__).resolve().parent
ROOT = CI.parents[1]
sys.path.insert(0, str(CI))
from image import manifest, runner

DIGEST = "sha256:" + "a" * 64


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
        self.assertEqual({key for key in git if "/" not in key}, {*deps, "rmlui"})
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
            lock = {"dependencies": deps, "rmlui_pack": "pack-digest"}
            (image / "lock.json").write_text(json.dumps(lock), encoding="utf-8")
            for name in deps:
                source = image / "sources" / name
                source.mkdir(parents=True)
                (source / "file").write_bytes(name.encode())
            (image / "sources/rmlui.pack").write_bytes(b"PACK")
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
                                 {"dependencies": selected, "rmlui_pack": "pack-digest"})
                sources = cache / "sources"
                self.assertEqual({p.name for p in sources.iterdir()}, {*selected, "rmlui.pack"})
                self.assertEqual((sources / "rmlui.pack").read_bytes(), b"PACK")
                for name in selected:
                    self.assertEqual((sources / name / "file").read_bytes(), name.encode())

    def test_shell_preserves_bash_and_only_runs_the_selected_digest_offline(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            (path / "digest").write_text(DIGEST, encoding="utf-8")
            env = dict(GITHUB_REPOSITORY="Example/Engine", GITHUB_WORKSPACE=str(path),
                       RUNNER_TEMP=str(path / "temp"), CCACHE_DIR=str(path / "cache"),
                       GITHUB_TOKEN="private", GITHUB_OUTPUT="output")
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
