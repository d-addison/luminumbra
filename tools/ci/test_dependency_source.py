#!/usr/bin/env python3
"""Shared enrollment, offline publication and Basis Universal pin contracts."""

from contextlib import redirect_stderr
import io
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import dependency_source as source
import offline_deps
from test_rmlui_source import object_file


class DependencySourceTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="dependency source ")
        self.addCleanup(temporary.cleanup)
        self.directory = Path(temporary.name).resolve()
        self.root = self.directory / "build"

    def test_legacy_init_binds_both_pins_and_refuses_changed_owner(self):
        subprocess.run([sys.executable, "-I", "-B", HERE / "rmlui_source.py",
                        "init", "--root", self.root], check=True)
        ui = source.Workspace(self.root, source.Specification.load(source.RMLUI))
        basis = source.Workspace(self.root, source.Specification.load(source.BASISU))
        self.assertEqual(ui.owner(), basis.owner())
        self.assertEqual(set(json.loads(ui.owner())["delivery"]), {"rmlui", "basisu"})
        self.assertEqual(list(self.root.iterdir()), [ui.owner_path])
        for field in ("source", "stage", "admission", "receipt"):
            self.assertNotEqual(getattr(ui, field), getattr(basis, field))
        with self.assertRaises(source.Refusal):
            basis.initialize()
        with self.assertRaisesRegex(source.Refusal, "fully disconnected"):
            basis.preflight(True)
        owner = json.loads(ui.owner())
        owner["delivery"]["basisu"]["patch_sha256"] = "0" * 64
        ui.owner_path.write_bytes(source.encoded(owner))
        for workspace in (ui, basis):
            with self.assertRaisesRegex(source.Refusal, "patch_sha256"):
                workspace.preflight(False)

    def test_basisu_patch_and_build_inputs(self):
        spec = source.Specification.load(source.BASISU)
        changed = {name for name, entry in spec.files.items()
                   if entry["pristine_sha256"] != entry["patched_sha256"]}
        self.assertEqual(changed, {"transcoder/basisu_containers.h",
                                   "transcoder/basisu_transcoder.cpp"})
        additions = [line for line in spec.patch_bytes.splitlines()
                     if line.startswith(b"+") and not line.startswith(b"+++")]
        self.assertEqual(len(additions), 3)
        self.assertEqual(sum(b"safe_shift_left(uint64_t(1)" in line for line in additions), 2)
        self.assertTrue(any(b"channel0, channel1, decode_flags" in line for line in additions))
        vendor = source.REPOSITORY / "vendor"
        self.assertIn(spec.pin.source_id, (vendor / "CMakeLists.txt").read_text(encoding="utf-8"))
        cmake = (vendor / "basisu/CMakeLists.txt").read_text(encoding="utf-8")
        self.assertIn("LUMINUMBRA_BASISU_PACK", cmake)
        self.assertIn("--dependency basisu", cmake)
        self.assertLess(cmake.index('" verify'), cmake.index("add_library(basisu_transcoder"))
        self.assertIn('"${basisu_SOURCE_DIR}/transcoder/basisu_transcoder.cpp"', cmake)
        self.assertIn('list(TRANSFORM _basisu_encoder_sources PREPEND "${basisu_SOURCE_DIR}/")', cmake)
        self.assertFalse((vendor / "basisu/transcoder/basisu_transcoder.cpp").exists())

    def test_basisu_fetch_only_runs_for_an_enrolled_connected_root(self):
        pin = source.BASISU
        workspace = source.Workspace(self.root, source.Specification.load(pin))
        workspace.initialize()
        command = ["download", "--dependency", "basisu", "--root", str(self.root)]
        with patch.object(source, "git") as git, redirect_stderr(io.StringIO()) as errors:
            self.assertEqual(source.main([*command, "--source-id", "0" * 64]), 1)
            self.assertIn("build source identity mismatch", errors.getvalue())
            self.assertEqual(source.main([*command, "--fully-disconnected"]), 1)
            self.assertIn("fully disconnected", errors.getvalue())
            git.assert_not_called()
            git.side_effect = [b"", source.Refusal("stop at transport")]
            self.assertEqual(source.main([*command, "--source-id", pin.source_id]), 1)
            self.assertIn("stop at transport", errors.getvalue())
            git.assert_called_with(workspace.stage, "fetch", "--depth=1", "--no-tags",
                                   pin.upstream, pin.revision, pin=pin)
        self.assertFalse(workspace.receipt.exists())

    def test_snapshot_fetches_exact_basisu_commit_and_rejects_bad_pack(self):
        def transport(path, *args, **kwargs):
            if args[0] == "init":
                return
            self.assertEqual(args, ("-c", "fetch.unpackLimit=1", "fetch", "--depth=1",
                                    "--no-tags", source.BASISU.upstream, source.BASISU.revision))
            self.assertTrue(kwargs["network"])
            objects = path / ".git/objects/pack"
            objects.mkdir(parents=True)
            (objects / "fixture.pack").write_bytes(b"PACK" + b"x" * 40)

        with patch.object(offline_deps, "git", side_effect=transport):
            digest = offline_deps.snapshot_pack(source.REPOSITORY, self.directory, "basisu")
        pack = self.directory / "basisu.pack"
        self.assertEqual(digest, source.digest(pack.read_bytes()))
        lock = self.directory / "lock.json"
        lock.write_bytes(source.encoded(dict(version=1, status="resolved", dependencies={},
                                             basisu_pack=digest)))
        pack.write_bytes(b"PACK" + b"y" * 40)
        with patch.object(offline_deps, "declarations", return_value={}):
            with self.assertRaisesRegex(offline_deps.DependencyError, "basisu pack digest mismatch"):
                offline_deps.verify(self.directory, self.directory, lock)
        pack.write_bytes(b"INVALID" * 10)
        with self.assertRaisesRegex(offline_deps.DependencyError, "basisu pack header"):
            offline_deps.pack_digest(self.directory, "basisu")

    def test_pack_publication_and_disconnected_reuse_without_network(self):
        # A miniature Git pin exercises real checkout, patch and receipt validation
        # without a network dependency or a second copy of the upstream assets.
        repo = self.directory / "repo"
        repo.mkdir()
        source.git(repo, "init", "--template=")
        before, after = b"old\n", b"new\n"
        blob = object_file(repo, "blob", before)
        tree = object_file(repo, "tree", b"100644 file.txt\0" + bytes.fromhex(blob))
        commit = object_file(repo, "commit", (
            f"tree {tree}\nauthor Fixture <fixture@example.invalid> 1 +0000\n"
            "committer Fixture <fixture@example.invalid> 1 +0000\n\nfixture\n").encode())
        (repo / ".git/HEAD").write_bytes((commit + "\n").encode())
        source.git(repo, "pack-objects", "--all", str(self.directory / "input"))
        pack, = self.directory.glob("*.pack")
        change = b"--- a/file.txt\n+++ b/file.txt\n@@ -1 +1 @@\n-old\n+new\n"
        patch_file = self.directory / "fixture.patch"
        patch_file.write_bytes(change)
        pin = source.BASISU._replace(
            revision=commit, tree=tree, patch_sha=source.digest(change), patch_size=len(change),
            file_count=1, source_bytes=len(before), executable_count=0)
        entry = dict(mode="100644", blob=blob, size=len(before), patched_size=len(after),
                     pristine_sha256=source.digest(before), patched_sha256=source.digest(after))
        manifest = self.directory / "manifest.json"
        manifest.write_bytes(source.encoded(dict(
            schema=1, tree=tree, revision=commit, patch_sha256=pin.patch_sha,
            source_identity=pin.source_id, file_count=1, pristine_bytes=len(before),
            patched_bytes=len(after), files={"file.txt": entry})))
        spec = source.Specification(manifest, patch_file, pin)
        workspace = source.Workspace(self.root, spec)
        workspace.initialize()
        owner = workspace.owner()
        with patch.object(source, "git", wraps=source.git) as commands:
            workspace.download(pack)
            workspace.preflight(True)
            workspace.download()
            self.assertFalse(any("fetch" in call.args for call in commands.call_args_list))
        self.assertEqual(workspace.owner(), owner)
        self.assertEqual((workspace.source / "file.txt").read_bytes(), after)
        (workspace.source / "file.txt").write_bytes(before)
        with self.assertRaisesRegex(source.Refusal, "source digest mismatch"):
            workspace.preflight(True)


if __name__ == "__main__":
    if "--configured" in sys.argv:
        sys.argv.remove("--configured")
        source.Workspace(Path.cwd(), source.Specification.load(source.BASISU)).verify()
    unittest.main()
