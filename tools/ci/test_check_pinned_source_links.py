#!/usr/bin/env python3
"""Exercise pinned links with local history, shallow clones and the live gate."""

from contextlib import contextmanager, redirect_stdout, redirect_stderr
import errno
import io
import os
import stat
from pathlib import Path
import subprocess
import sys
import tempfile
import time
import tracemalloc
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))

import check_pinned_source_links as gate


FETCH = ("fetch", "--no-tags", "--depth=1", "--filter=blob:none", "origin")


def url(commit, path="", kind="blob"):
    return "https://github.com/d-addison/luminumbra/" + kind + "/" + commit + ("/" + path if path else "")


class RepositoryTests(unittest.TestCase):
    def setUp(self):
        self.workspace = tempfile.TemporaryDirectory(prefix="pinned-links-")
        self.addCleanup(self.workspace.cleanup)
        environment = {key: value for key, value in os.environ.items() if not key.startswith("GIT_")}
        environment.update(GIT_CONFIG_GLOBAL=os.devnull, GIT_CONFIG_NOSYSTEM="1",
                           GIT_TERMINAL_PROMPT="0")
        self.environment = mock.patch.dict(os.environ, environment, clear=True)
        self.environment.start()
        self.addCleanup(self.environment.stop)
        # A failed fetch is retried after a pause; fixtures need not wait for it.
        pause = mock.patch.object(time, "sleep")
        self.sleep = pause.start()
        self.addCleanup(pause.stop)
        self.root = Path(self.workspace.name) / "source"
        self.root.mkdir()
        self.git("init", "-q")
        self.git("config", "user.name", "Fixture")
        self.git("config", "user.email", "fixture@example.invalid")
        self.git("config", "commit.gpgsign", "false")
        self.git("config", "core.autocrlf", "false")
        self.write("src/old_name.txt", "source\n")
        self.write("src/space name.txt", "encoded\n")
        self.first = self.commit()

    def git(self, *arguments, root=None, input=None):
        return subprocess.check_output(["git", *arguments], cwd=root or self.root,
                                       input=input, stderr=subprocess.PIPE).decode().strip()

    def write(self, relative, content):
        path = self.root / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        if isinstance(content, bytes):
            path.write_bytes(content)
        else:
            path.write_text(content, encoding="utf-8")

    def commit(self):
        self.git("add", ".")
        self.git("commit", "-qm", "Fixture history")
        return self.git("rev-parse", "HEAD")

    def track_doc(self, content, name="docs/links.md"):
        self.write(name, content)
        self.git("add", "--", name)

    @staticmethod
    def fetch_calls(calls):
        return [call for call in calls.call_args_list if "fetch" in call.args[1:4]]

    def run_main(self, root=None, *arguments):
        output = io.StringIO()
        with redirect_stdout(output), redirect_stderr(output):
            status = gate.main(["--root", str(root or self.root), *arguments])
        return status, output.getvalue()

    def test_rename_preserves_historical_path(self):
        self.git("mv", "src/old_name.txt", "src/new_name.txt")
        self.track_doc(url(self.first, "src/old_name.txt"))
        second = self.commit()
        self.track_doc("\n".join((url(self.first, "src/old_name.txt"),
                                  url(self.first, "src/new_name.txt"),
                                  url(second, "src/new_name.txt"))))
        findings = gate.check(self.root)
        self.assertEqual(len(findings), 1)
        self.assertEqual(findings[0].condition, "BROKEN-PIN")
        self.assertEqual(findings[0].link, gate.SourceLink("docs/links.md", 2, self.first, "src/new_name.txt"))
        status, output = self.run_main()
        self.assertEqual(status, 1)
        self.assertIn("docs/links.md:2: BROKEN-PIN", output)
        self.assertIn(self.first[:12], output)
        self.assertIn("src/new_name.txt", output)
        self.assertIn("3 checked, 1 broken, 0 unavailable", output)

    def test_directories_encoding_delimiters_and_case(self):
        valid = url(self.first, "src/old_name.txt")
        self.track_doc("\n".join((
            url(self.first, "src", "tree"), url(self.first, kind="tree"),
            valid + "#L10-L20", valid + "?plain=1", valid + ".", valid + ",",
            valid + ";", valid + ":", "[text](" + valid + ")", "<" + valid + ">",
            '"' + valid + '"', "'" + valid + "'", "`" + valid + "`",
            valid.replace("d-addison/luminumbra", "D-ADDISON/LUMINUMBRA"),
            url(self.first, "src/space%20name.txt"), url(self.first, "missing", "tree"))))
        links = gate.scan(self.root)
        self.assertEqual(len(links), 16)
        findings = gate.check(self.root)
        self.assertEqual([(f.link.line, f.condition, f.link.path) for f in findings],
                         [(16, "BROKEN-PIN", "missing")])

    def test_ignored_urls_and_files(self):
        broken = url(self.first, "missing")
        ignored = [broken.replace("luminumbra/", "another/"),
                   broken.replace("luminumbra/", "luminumbra-foo/"),
                   broken.replace("github.com", "raw.githubusercontent.com"),
                   broken.replace("github.com", "example.com/github.com"),
                   url(self.first[:-1], "missing"), url(self.first + "a", "missing"),
                   url(self.first.upper(), "missing")]
        self.track_doc("\n".join(ignored))
        for name in ("vendor/links.md", "third_party/links.md", "nested/third_party/links.md",
                     "nested/_deps/links.md", "nested/__pycache__/links.md",
                     "src/luminumbra_client/ui/gl3/links.md", "test/support/net_sockets/steam/links.md"):
            self.track_doc(broken, name)
        self.write("untracked.md", broken)
        self.write("binary.dat", b"\0" + broken.encode())
        self.git("add", "binary.dat")
        self.write("deleted.md", broken)
        self.git("add", "deleted.md")
        (self.root / "deleted.md").unlink()
        # The index mode is authoritative even on hosts without link privileges.
        self.write("target.md", broken)
        link = self.root / "link.md"
        try:
            link.symlink_to("target.md")
        except OSError as error:
            if (error.errno not in (errno.EPERM, errno.EACCES, errno.ENOSYS, errno.EOPNOTSUPP)
                    and getattr(error, "winerror", None) not in (1, 50, 1314)):
                raise
            link.write_text(broken, encoding="utf-8")
        identity = self.git("hash-object", "-w", "--stdin", input=b"target.md")
        self.git("update-index", "--add", "--cacheinfo", "120000," + identity + ",link.md")
        self.git("update-index", "--add", "--cacheinfo", "160000," + self.first + ",submodule")
        self.assertEqual(gate.scan(self.root), [])
        self.assertEqual(gate.check(self.root), [])

    def test_symlink_exclusion_without_link_privilege(self):
        with mock.patch.object(Path, "symlink_to", side_effect=PermissionError(errno.EACCES, "denied")):
            self.test_ignored_urls_and_files()

    def test_invalid_argument_is_ignored_only_for_a_final_symlink(self):
        path = self.root / "src/old_name.txt"
        for mode in (stat.S_IFLNK, stat.S_IFREG, stat.S_IFDIR, 0):
            with self.subTest(mode=mode):
                info = os.stat_result((mode, 0, 0, 0, 0, 0, 0, 0, 0, 0))
                with (mock.patch.object(gate.os, "open", side_effect=OSError(errno.EINVAL, "invalid read")),
                      mock.patch.object(gate.os, "lstat", return_value=info)):
                    if mode == stat.S_IFLNK:
                        self.assertIsNone(gate.read_text(path))
                    else:
                        with self.assertRaisesRegex(OSError, "invalid read"):
                            gate.read_text(path)
        for code in (errno.ENOENT, errno.EIO, errno.EACCES):
            with self.subTest(code=code):
                with (mock.patch.object(gate.os, "open", side_effect=OSError(errno.EINVAL, "invalid read")),
                      mock.patch.object(gate.os, "lstat", side_effect=OSError(code, "metadata unavailable"))):
                    with self.assertRaisesRegex(OSError, "invalid read"):
                        gate.read_text(path)

    def test_input_cap_decode_and_special_file(self):
        broken = url(self.first, "missing")
        self.track_doc(b"\xff\n" + broken.encode(), "invalid_utf8.md")
        self.write("large.md", b"x" * (gate.MAX_INPUT + 1) + broken.encode())
        self.git("add", "large.md")
        self.assertEqual([link.file for link in gate.scan(self.root)], ["invalid_utf8.md"])
        with mock.patch.object(gate.os, "fstat", return_value=mock.Mock(st_mode=0, st_size=0)):
            self.assertIsNone(gate.read_text(self.root / "large.md"))
        with mock.patch.object(gate.os, "fstat", return_value=mock.Mock(st_mode=0o100644, st_size=0)):
            self.assertIsNone(gate.read_text(self.root / "large.md"))
        with mock.patch.object(gate.os, "open", side_effect=PermissionError("denied")):
            with self.assertRaises(PermissionError):
                gate.read_text(self.root / "large.md")
            self.assertEqual(self.run_main()[0], 1)
        with mock.patch.object(gate.os, "open", side_effect=OSError(errno.ELOOP, "link")):
            self.assertIsNone(gate.read_text(self.root / "large.md"))

    def test_absent_commit_and_mixed_exit_status(self):
        absent = "0" * 40
        self.track_doc(url(absent, "src/old_name.txt"))
        findings = gate.check(self.root)
        self.assertEqual([f.condition for f in findings], ["UNAVAILABLE-COMMIT"])
        status, output = self.run_main()
        self.assertEqual(status, 2)
        self.assertIn("absent; fetch history or use --fetch-missing", output)
        self.assertNotIn("BROKEN-PIN", output)
        self.track_doc(url(absent, "src/old_name.txt") + "\n" + url(self.first, "missing"))
        self.assertEqual(self.run_main()[0], 1)

    def test_commit_probes_survive_msys_commit_peel_expansion(self):
        self.track_doc(url(self.first, "src/old_name.txt"))
        run_git = subprocess.run

        def msys_run(argv, **kwargs):
            return run_git([arg.replace("^{commit}", "^commit") for arg in argv], **kwargs)

        with mock.patch.object(gate.subprocess, "run", side_effect=msys_run):
            self.assertEqual(gate.check(self.root), [])

    def test_encoded_nul_path_is_broken_without_crashing(self):
        self.track_doc(url(self.first, "src/%00.txt"))
        with mock.patch.object(gate, "git", wraps=gate.git) as calls:
            findings = gate.check_links(self.root, gate.scan(self.root), fetch_missing=True)
        self.assertEqual([f.condition for f in findings], ["BROKEN-PIN"])
        self.assertEqual([call.args[1] for call in calls.call_args_list], ["ls-files"])
        self.assertEqual(self.run_main()[0], 1)

    def test_blob_roots_are_malformed_and_tree_roots_are_valid(self):
        root = url(self.first)
        self.track_doc("\n".join((root, root + "/", root + "#L1", root + ".", root + "/.",
                                  url(self.first, kind="tree"), url(self.first, kind="tree") + "/")))
        findings = gate.check(self.root)
        self.assertEqual([(f.link.file, f.link.line, f.condition) for f in findings],
                         [("docs/links.md", line, "MALFORMED-LINK") for line in range(1, 6)])
        status, output = self.run_main()
        self.assertEqual(status, 1)
        self.assertIn("7 checked, 5 broken, 0 unavailable", output)
        self.assertIn("a blob link needs a path", output)
        self.assertIn("use a tree link for the repository root", output)

    def test_malformed_blob_root_never_probes_or_fetches_absent_commit(self):
        self.track_doc(url("0" * 40))
        links = gate.scan(self.root)
        with mock.patch.object(gate, "git", wraps=gate.git) as calls:
            findings = gate.check_links(self.root, links, fetch_missing=True)
        self.assertEqual([f.condition for f in findings], ["MALFORMED-LINK"])
        calls.assert_not_called()

    def test_scan_line_numbers_use_bounded_memory(self):
        link = url(self.first, "src/old_name.txt")
        half = 2 * 1024 * 1024
        self.track_doc("\n" * half + link + "\n" * half + link, "newlines.md")
        self.track_doc(link + " " + link + "\n\n" + link + "\r" + link + "\n" + link)
        file_size = (self.root / "newlines.md").stat().st_size
        tracemalloc.start()
        try:
            links = gate.scan(self.root)
            _, peak = tracemalloc.get_traced_memory()
        finally:
            tracemalloc.stop()
        self.assertEqual([(item.file, item.line) for item in links],
                         [("docs/links.md", line) for line in (1, 1, 3, 3, 4)]
                         + [("newlines.md", half + 1), ("newlines.md", 2 * half + 1)])
        self.assertLess(peak, 3 * file_size)

    def shallow_clone(self):
        self.git("config", "uploadpack.allowFilter", "true")
        self.git("mv", "src/old_name.txt", "src/new_name.txt")
        self.write("src/new_name.txt", "changed source\n")
        self.track_doc(url(self.first, "src/old_name.txt"))
        self.commit()
        clone = Path(self.workspace.name) / "shallow"
        self.git("clone", "--depth", "1", self.root.as_uri(), str(clone))
        return clone

    def test_real_shallow_clone_reports_unavailable(self):
        clone = self.shallow_clone()
        findings = gate.check(clone)
        self.assertEqual([f.condition for f in findings], ["UNAVAILABLE-COMMIT"])
        self.assertEqual(findings[0].link.commit, self.first)
        self.assertEqual(self.run_main(clone)[0], 2)

    def test_fetch_missing_is_blobless_and_checks_historical_paths(self):
        clone = self.shallow_clone()
        with mock.patch.object(gate, "git", wraps=gate.git) as calls:
            self.assertEqual(gate.check(clone, fetch_missing=True), [])
        fetches = [call.args[1:] for call in calls.call_args_list if call.args[1] == "fetch"]
        self.assertEqual(fetches, [FETCH + (self.first,)])
        self.assertNotEqual(gate.git(clone, "cat-file", "-e", self.first + ":src/old_name.txt").returncode, 0)
        (clone / "docs/links.md").write_text(url(self.first, "src/new_name.txt"), encoding="utf-8")
        self.assertEqual([f.condition for f in gate.check(clone, fetch_missing=True)], ["BROKEN-PIN"])

    def test_old_git_cannot_lazily_fetch_missing_blobs(self):
        clone = self.shallow_clone()
        self.git("fetch", "--no-tags", "--depth=1", "--filter=blob:none", "origin", self.first, root=clone)
        blob = self.git("rev-parse", self.first + ":src/old_name.txt")
        self.assertIn("?" + blob, self.git("rev-list", "--objects", self.first, "--missing=print", root=clone))
        original_run = subprocess.run

        def old_git(*args, **kwargs):
            kwargs.get("env", {}).pop("GIT_NO_LAZY_FETCH", None)
            return original_run(*args, **kwargs)

        with mock.patch.object(gate.subprocess, "run", side_effect=old_git):
            self.assertEqual(gate.check(clone), [])
            self.assertNotEqual(gate.git(clone, "cat-file", "-e", self.first + ":src/old_name.txt").returncode, 0)

    def test_git_transport_policy_preserves_explicit_fetch_environment(self):
        clone = self.shallow_clone()
        with mock.patch.dict(os.environ, GIT_ALLOW_PROTOCOL="file"):
            with mock.patch.object(gate.subprocess, "run", wraps=subprocess.run) as calls:
                self.assertEqual(gate.check(clone, fetch_missing=True), [])
        for call in calls.call_args_list:
            expected = "file" if call.args[0][1] == "fetch" else "none"
            self.assertEqual(call.kwargs["env"]["GIT_ALLOW_PROTOCOL"], expected)
            self.assertEqual(call.kwargs["env"]["GIT_NO_LAZY_FETCH"], "1")
            self.assertEqual(call.kwargs["env"]["GIT_TERMINAL_PROMPT"], "0")

        with mock.patch.object(gate.subprocess, "run") as calls:
            gate.git(clone, "fetch", "origin", self.first, network=True)
        self.assertNotIn("GIT_ALLOW_PROTOCOL", calls.call_args.kwargs["env"])

    def treeless_clone(self):
        self.shallow_clone()
        clone = Path(self.workspace.name) / "treeless"
        self.git("clone", "--filter=tree:0", self.root.as_uri(), str(clone))
        return clone

    def test_treeless_clone_reports_unavailable_and_fetches_only_trees(self):
        clone = self.treeless_clone()
        historical_path = self.first + ":src/old_name.txt"
        self.git("-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid",
                 "notes", "add", "-m", "Commit metadata", self.first, root=clone)
        self.git("config", "log.showNotes", "true", root=clone)
        # Emulate older Git so transport blocking, rather than version, controls probes.
        original_run = subprocess.run

        def old_git(*args, **kwargs):
            kwargs.get("env", {}).pop("GIT_NO_LAZY_FETCH", None)
            return original_run(*args, **kwargs)

        with mock.patch.object(gate.subprocess, "run", side_effect=old_git):
            findings = gate.check(clone)
            self.assertEqual([f.condition for f in findings], ["UNAVAILABLE-TREE"])
            status, output = self.run_main(clone)
            self.assertEqual(status, 2)
            self.assertIn(self.first[:12], output)
            self.assertIn("trees are unavailable", output)
            self.assertIn("fetch them or use --fetch-missing", output)
            self.assertIn("src/old_name.txt", output)
            self.assertIn("1 checked, 0 broken, 1 unavailable", output)
            (clone / "docs/links.md").write_text("\n".join((url(self.first, "src/old_name.txt"),
                                                          url(self.first, "src/space%20name.txt"),
                                                          url(self.first, "src/old_name.txt"))), encoding="utf-8")
            with mock.patch.object(gate, "git", wraps=gate.git) as calls:
                self.assertEqual(gate.check(clone, fetch_missing=True), [])
            fetches = self.fetch_calls(calls)
            self.assertEqual([call.args[1:] for call in fetches], [FETCH + (self.first,)])
            self.assertTrue(fetches[0].kwargs["network"])
            self.assertEqual(sum(call.args[1] == "ls-tree" for call in calls.call_args_list), 1)
            self.assertEqual(self.run_main(clone, "--fetch-missing")[0], 0)
            self.assertNotEqual(gate.git(clone, "cat-file", "-e", historical_path).returncode, 0)
            self.assertEqual([f.condition for f in gate.check(clone)], ["UNAVAILABLE-TREE"] * 3)
            (clone / "docs/links.md").write_text(url(self.first, "missing"), encoding="utf-8")
            self.assertEqual([f.condition for f in gate.check(clone, fetch_missing=True)], ["BROKEN-PIN"])

    def test_treeless_fetch_failure_is_cached_and_stays_unavailable(self):
        clone = self.treeless_clone()
        (clone / "docs/links.md").write_text("\n".join((url(self.first, "src/old_name.txt"),
                                                      url(self.first, "missing"),
                                                      url(self.first, "src/old_name.txt"))), encoding="utf-8")
        with mock.patch.object(gate, "git", wraps=gate.git) as calls:
            findings = gate.check(clone, fetch_missing=True, remote="nonexistent")
        self.assertEqual([f.condition for f in findings], ["UNAVAILABLE-TREE"] * 3)
        # One commit fetch, retried once; the failure is cached for the other links.
        self.assertEqual(len(self.fetch_calls(calls)), gate.FETCH_ATTEMPTS)
        self.assertEqual(sum(call.args[1] == "ls-tree" for call in calls.call_args_list), 2)
        self.assertEqual(self.run_main(clone, "--fetch-missing", "--remote", "nonexistent")[0], 2)

    def nested_partial_clone(self):
        """Return a treeless clone of an ordinary bare remote, and the pinned nested commit.

        The remote sets neither uploadpack.allowAnySHA1InWant nor allowReachableSHA1InWant,
        so a protocol-0 client may fetch only advertised tips: the pinned commit is a
        branch tip, while its trees are only reachable through that commit.
        """
        self.write("src/deep/inner/leaf.txt", "leaf\n")
        nested = self.commit()
        self.git("branch", "pinned")
        self.write("src/deep/inner/leaf.txt", "later\n")
        self.track_doc("placeholder\n")
        self.commit()
        remote = Path(self.workspace.name) / "remote.git"
        self.git("clone", "-q", "--bare", self.root.as_uri(), str(remote))
        self.git("config", "uploadpack.allowFilter", "true", root=remote)
        for setting in ("allowAnySHA1InWant", "allowReachableSHA1InWant"):
            with self.assertRaises(subprocess.CalledProcessError):
                self.git("config", "--get", "uploadpack." + setting, root=remote)
        clone = Path(self.workspace.name) / "nested"
        self.git("clone", "-q", "--filter=tree:0", remote.as_uri(), str(clone))
        return clone, nested

    def test_partial_clone_missing_descendant_trees_are_unavailable_not_broken(self):
        clone, nested = self.nested_partial_clone()
        # Keep the root tree but not the trees below it, as a root-only lazy fetch would.
        root_tree = self.git("show", "-s", "--format=%T", nested)
        directory = self.git("rev-parse", nested + ":src")
        self.git("fetch", "-q", "--no-tags", "--filter=tree:0", "origin", root_tree, root=clone)
        self.assertEqual(gate.git(clone, "cat-file", "-e", root_tree).returncode, 0)
        self.assertNotEqual(gate.git(clone, "cat-file", "-e", directory).returncode, 0)
        links = [url(nested, "src/deep/inner/leaf.txt"), url(nested, "src/deep", kind="tree"),
                 url(nested, "src/deep/inner/missing.txt"), url(nested, "src/deep/absent/x.txt"),
                 url(nested, "src/old_name.txt/x"), url(nested, "nothing/x")]
        (clone / "docs/links.md").write_text("\n".join(links), encoding="utf-8")
        conditions = [f.condition for f in gate.check(clone)]
        self.assertEqual(conditions, ["UNAVAILABLE-TREE", "UNAVAILABLE-TREE", "UNAVAILABLE-TREE",
                                      "UNAVAILABLE-TREE", "UNAVAILABLE-TREE", "BROKEN-PIN"])
        with mock.patch.object(gate, "git", wraps=gate.git) as calls:
            findings = gate.check(clone, fetch_missing=True, remote="nonexistent")
        self.assertEqual([f.condition for f in findings], conditions)
        self.assertEqual(len(self.fetch_calls(calls)), gate.FETCH_ATTEMPTS)
        with mock.patch.object(gate, "git", wraps=gate.git) as calls:
            findings = gate.check(clone, fetch_missing=True)
        self.assertEqual([f.condition for f in findings], ["BROKEN-PIN"] * 4)
        self.assertEqual([f.link.path for f in findings], ["src/deep/inner/missing.txt", "src/deep/absent/x.txt",
                                                           "src/old_name.txt/x", "nothing/x"])
        self.assertEqual([call.args[1:] for call in self.fetch_calls(calls)], [FETCH + (nested,)])
        self.assertEqual(self.run_main(clone, "--fetch-missing")[0], 1)
        self.assertEqual([f.condition for f in gate.check(clone)], conditions)

    def test_commit_based_fetch_serves_a_remote_that_refuses_tree_ids(self):
        clone, nested = self.nested_partial_clone()
        self.git("config", "protocol.version", "0", root=clone)
        root_tree = self.git("show", "-s", "--format=%T", nested)
        # The premise: this remote refuses a bare tree ID but serves the pinned commit.
        with self.assertRaises(subprocess.CalledProcessError):
            self.git("fetch", "--no-tags", "--filter=blob:none", "origin", root_tree, root=clone)
        self.assertNotEqual(gate.git(clone, "cat-file", "-e", root_tree).returncode, 0)
        (clone / "docs/links.md").write_text(url(nested, "src/deep/inner/leaf.txt"), encoding="utf-8")
        self.assertEqual([f.condition for f in gate.check(clone)], ["UNAVAILABLE-TREE"])
        self.assertEqual(self.run_main(clone)[0], 2)
        self.assertEqual(gate.check(clone, fetch_missing=True), [])
        self.assertNotEqual(gate.git(clone, "cat-file", "-e", root_tree).returncode, 0)
        self.assertEqual(self.run_main(clone, "--fetch-missing")[0], 0)
        (clone / "docs/links.md").write_text(url(nested, "src/deep/inner/missing.txt"), encoding="utf-8")
        self.assertEqual([f.condition for f in gate.check(clone, fetch_missing=True)], ["BROKEN-PIN"])

    def test_pathless_tree_link_requires_the_commit_root_tree(self):
        clone, nested = self.nested_partial_clone()
        root_tree = self.git("show", "-s", "--format=%T", nested)
        self.assertNotEqual(gate.git(clone, "cat-file", "-e", root_tree).returncode, 0)
        link = url(nested, kind="tree")
        (clone / "docs/links.md").write_text(link + "\n" + url(nested, kind="tree") + "/", encoding="utf-8")
        findings = gate.check(clone)
        self.assertEqual([f.condition for f in findings], ["UNAVAILABLE-TREE"] * 2)
        status, output = self.run_main(clone)
        self.assertEqual((status, "2 checked, 0 broken, 2 unavailable" in output), (2, True))
        self.assertIn("trees are unavailable", output)
        with mock.patch.object(gate, "git", wraps=gate.git) as calls:
            self.assertEqual(gate.check(clone, fetch_missing=True, remote="nonexistent"),
                             findings)
        self.assertEqual(len(self.fetch_calls(calls)), gate.FETCH_ATTEMPTS)
        self.assertNotEqual(gate.git(clone, "cat-file", "-e", root_tree).returncode, 0)
        with mock.patch.object(gate, "git", wraps=gate.git) as calls:
            self.assertEqual(gate.check(clone, fetch_missing=True), [])
        self.assertEqual([call.args[1:] for call in self.fetch_calls(calls)], [FETCH + (nested,)])
        self.assertNotEqual(gate.git(clone, "cat-file", "-e", root_tree).returncode, 0)
        self.assertEqual(self.run_main(clone, "--fetch-missing")[0], 0)

    def test_treeless_main_fetches_and_mixed_findings_exit_broken(self):
        clone = self.treeless_clone()
        valid = url(self.first, "src/old_name.txt")
        (clone / "docs/links.md").write_text(valid + "\n" + url(self.first), encoding="utf-8")
        status, output = self.run_main(clone)
        self.assertEqual(status, 1)
        self.assertIn("2 checked, 1 broken, 1 unavailable", output)
        (clone / "docs/links.md").write_text(valid, encoding="utf-8")
        self.assertEqual(self.run_main(clone, "--fetch-missing")[0], 0)
        self.assertNotEqual(gate.git(clone, "cat-file", "-e", self.first + ":src/old_name.txt").returncode, 0)

    def test_treeless_failed_fetch_with_partial_trees_stays_unavailable(self):
        clone = self.treeless_clone()
        original_git = gate.git

        def fail_after_fetch(root, *arguments, **kwargs):
            result = original_git(root, *arguments, **kwargs)
            if "fetch" in arguments[:3]:
                self.assertEqual(result.returncode, 0)
                return subprocess.CompletedProcess(result.args, 1, result.stdout, result.stderr)
            return result

        with mock.patch.object(gate, "git", side_effect=fail_after_fetch):
            findings = gate.check(clone, fetch_missing=True)
        self.assertEqual([f.condition for f in findings], ["UNAVAILABLE-TREE"])
        self.assertEqual([f.condition for f in gate.check(clone)], ["UNAVAILABLE-TREE"])

    def test_treeless_successful_fetch_without_trees_stays_unavailable(self):
        clone = self.treeless_clone()
        original_git = gate.git

        def fetch_without_trees(root, *arguments, **kwargs):
            if "fetch" in arguments[:3]:
                return subprocess.CompletedProcess(arguments, 0, b"", b"")
            return original_git(root, *arguments, **kwargs)

        with mock.patch.object(gate, "git", side_effect=fetch_without_trees) as calls:
            findings = gate.check(clone, fetch_missing=True)
        self.assertEqual([f.condition for f in findings], ["UNAVAILABLE-TREE"])
        self.assertEqual(len(self.fetch_calls(calls)), 1)
        self.assertEqual(sum(call.args[1] == "ls-tree" for call in calls.call_args_list), 2)

    def test_fetch_failure_stays_unavailable_and_remote_option(self):
        clone = self.shallow_clone()
        self.git("remote", "rename", "origin", "fixture", root=clone)
        self.assertEqual(self.run_main(clone, "--fetch-missing", "--remote", "fixture")[0], 0)
        (clone / "docs/links.md").write_text(url("0" * 40, "missing") + "\n" + url("0" * 40, kind="tree"), encoding="utf-8")
        with mock.patch.object(gate, "git", wraps=gate.git) as calls:
            findings = gate.check(clone, fetch_missing=True, remote="fixture")
        self.assertEqual([f.condition for f in findings], ["UNAVAILABLE-COMMIT"] * 2)
        self.assertEqual(sum(call.args[1] == "fetch" for call in calls.call_args_list), gate.FETCH_ATTEMPTS)
        self.assertEqual(self.run_main(clone, "--fetch-missing", "--remote", "fixture")[0], 2)

    def test_failed_fetch_with_partial_objects_stays_unavailable(self):
        clone = self.shallow_clone()
        original_git = gate.git

        def fail_after_fetch(root, *arguments, **kwargs):
            result = original_git(root, *arguments, **kwargs)
            if "fetch" in arguments[:3]:
                self.assertEqual(result.returncode, 0)
                return subprocess.CompletedProcess(result.args, 1, result.stdout, result.stderr)
            return result

        with mock.patch.object(gate, "git", side_effect=fail_after_fetch):
            findings = gate.check(clone, fetch_missing=True)
        self.assertEqual([f.condition for f in findings], ["UNAVAILABLE-COMMIT"])
        self.assertEqual([f.condition for f in gate.check(clone)], ["UNAVAILABLE-COMMIT"])

    # Git's error text as a throttled HTTPS fetch reports it, with planted credentials.
    THROTTLED = (b"remote: Enumerating objects: 1, done.\n"
                 b"fatal: unable to access 'https://x-access-token:ghs_PLANTEDSECRET0123456789abc@github.com/"
                 b"d-addison/luminumbra/?access_token=PLANTEDQUERY': The requested URL returned error: 429\n"
                 b"\nPlease make sure you have the correct access rights\nand the repository exists.\n")

    def failing_fetch(self, replies):
        """Patch gate.git so successive fetches fail with each stderr in turn; None runs Git."""
        original_git = gate.git
        replies = list(replies)

        def fetch(root, *arguments, **kwargs):
            if "fetch" in arguments[:3] and replies:
                stderr = replies.pop(0)
                if stderr is not None:
                    return subprocess.CompletedProcess(["git", *arguments], 128, b"", stderr)
            return original_git(root, *arguments, **kwargs)

        return mock.patch.object(gate, "git", side_effect=fetch)

    def test_failed_fetch_reports_a_sanitised_git_error(self):
        clone = self.shallow_clone()
        never_fetched = str(gate.check(clone)[0])
        self.assertIn("is absent; fetch history or use --fetch-missing", never_fetched)
        self.assertNotIn("fetch failed", never_fetched)
        cases = (
            (self.THROTTLED, "fetch failed: fatal: unable to access 'https://github.com/d-addison/luminumbra/"
                             "?<redacted>': The requested URL returned error: 429 (path"),
            (b"error: http.extraheader=AUTHORIZATION: basic UExBTlRFRA==\n"
             b"fatal: Authorization: Bearer PLANTEDBEARER\n",
             "fetch failed: error: http.extraheader: <redacted>; fatal: Authorization: <redacted> (path"),
            (b"fatal: proxy https://user:PLANTEDPASSWORD@proxy.invalid:8080 refused Basic UExBTlRFRA== "
             b"with ghp_PLANTEDTOKEN0123456789abcdef\n",
             "fetch failed: fatal: proxy https://proxy.invalid:8080 refused Basic <redacted> with <redacted> (path"),
            (b"fatal: remote error: \x1b[31mupload-pack: not our ref\r\n",
             "fetch failed: fatal: remote error: [31mupload-pack: not our ref (path"),
            (b"", "fetch failed: git exited with status 128 and no error output (path"),
        )
        for stderr, expected in cases:
            with self.subTest(stderr=stderr[:40]):
                self.sleep.reset_mock()
                with self.failing_fetch([stderr, stderr]) as calls:
                    findings = gate.check(clone, fetch_missing=True)
                self.assertEqual([f.condition for f in findings], ["UNAVAILABLE-COMMIT"])
                message = str(findings[0])
                self.assertIn(self.first[:12] + " is absent; " + expected, message)
                for secret in ("PLANTED", "x-access-token", "UExBTlRFRA", "Please make sure", "\x1b", "\r"):
                    self.assertNotIn(secret, message)
                # The failure was retried once, after a short pause, before it was reported.
                self.assertEqual(len(self.fetch_calls(calls)), 2)
                self.assertEqual(len(self.sleep.call_args_list), 1)
                self.assertTrue(0 < self.sleep.call_args.args[0] <= 5)
        with self.failing_fetch([b"fatal: " + b"x" * 5000] * 2):
            message = str(gate.check(clone, fetch_missing=True)[0])
        self.assertIn("fetch failed: fatal: xxx", message)
        self.assertLess(len(message), 500)
        with self.failing_fetch([self.THROTTLED] * 2):
            status, output = self.run_main(clone, "--fetch-missing")
        self.assertEqual(status, 2)
        self.assertIn("fetch failed: fatal: unable to access 'https://github.com/d-addison/luminumbra/", output)
        self.assertNotIn("PLANTED", output)

    def test_failed_tree_fetch_reports_the_git_error(self):
        clone = self.treeless_clone()
        with self.failing_fetch([b"error: RPC failed; HTTP 503 curl 22\nfatal: early EOF\n"] * 2):
            findings = gate.check(clone, fetch_missing=True)
        self.assertEqual([f.condition for f in findings], ["UNAVAILABLE-TREE"])
        self.assertIn("trees are unavailable; fetch failed: error: RPC failed; HTTP 503 curl 22; fatal: early EOF",
                      str(findings[0]))

    def test_a_transient_fetch_failure_is_retried_once(self):
        clone = self.shallow_clone()
        resolve = b"fatal: unable to access 'https://github.com/d-addison/luminumbra/': Could not resolve host\n"
        with self.failing_fetch([resolve, None]) as calls:
            self.assertEqual(gate.check(clone, fetch_missing=True), [])
        self.assertEqual([call.args[1:] for call in self.fetch_calls(calls)], [FETCH + (self.first,)] * 2)
        self.assertEqual(len(self.sleep.call_args_list), 1)
        self.sleep.reset_mock()
        # A first attempt that succeeds is never repeated and never waits.
        with mock.patch.object(gate, "git", wraps=gate.git) as calls:
            self.assertEqual(gate.check(clone, fetch_missing=True), [])
        self.assertEqual(len(self.fetch_calls(calls)), 1)
        self.sleep.assert_not_called()

    def long_history(self):
        """Give the source several commits; return the middle one that holds a nested file."""
        self.git("config", "uploadpack.allowFilter", "true")
        self.track_doc("placeholder\n")
        self.write("src/deep/inner/leaf.txt", "one\n")
        middle = self.commit()
        for number in range(3):
            self.write("src/deep/inner/leaf.txt", "later %d\n" % number)
            self.commit()
        return middle

    def repository_state(self, clone):
        shallow = clone / ".git" / "shallow"
        return {"is_shallow": self.git("rev-parse", "--is-shallow-repository", root=clone),
                "shallow_file": shallow.read_bytes() if shallow.exists() else None,
                "refs": self.git("for-each-ref", "--format=%(refname) %(objectname)", root=clone),
                "head_log": self.git("rev-list", "--count", "--all", root=clone),
                "config": (clone / ".git" / "config").read_bytes()}

    def test_fetch_missing_never_changes_a_full_history_partial_clone(self):
        middle = self.long_history()
        for kind in ("tree:0", "blob:none"):
            with self.subTest(filter=kind):
                clone = Path(self.workspace.name) / ("full-" + kind.replace(":", "-"))
                self.git("clone", "-q", "--filter=" + kind, self.root.as_uri(), str(clone))
                (clone / "docs/links.md").write_text(url(middle, "src/deep/inner/leaf.txt") + "\n"
                                                     + url(middle, "src/deep", kind="tree") + "\n"
                                                     + url(middle, kind="tree"), encoding="utf-8")
                tip = self.git("rev-parse", "HEAD", root=clone)
                before = self.repository_state(clone)
                ancestry = self.git("rev-list", "--count", middle, root=clone)
                self.assertEqual(before["is_shallow"], "false")
                self.assertIsNone(before["shallow_file"])
                self.assertEqual(ancestry, "2")
                self.assertEqual((gate.git(clone, "cat-file", "-e", middle + ":").returncode == 0),
                                 kind == "blob:none")
                scratch = []
                real_mkdtemp = tempfile.mkdtemp

                def record(*args, **kwargs):
                    scratch.append(real_mkdtemp(*args, **kwargs))
                    return scratch[-1]

                with mock.patch.object(tempfile, "mkdtemp", side_effect=record):
                    status, output = self.run_main(clone, "--fetch-missing")
                self.assertEqual((status, "0 broken, 0 unavailable" in output), (0, True), output)
                self.assertEqual(self.git("rev-parse", "--is-shallow-repository", root=clone), "false")
                self.assertFalse((clone / ".git" / "shallow").exists())
                self.assertEqual(self.git("rev-list", "--count", tip, root=clone), self.git("rev-list", "--count", "HEAD", root=clone))
                self.assertEqual(self.git("rev-list", "--count", middle, root=clone), ancestry)
                self.assertEqual(self.repository_state(clone), before)
                # The fetch used one throwaway repository, deleted before the run returned.
                self.assertEqual(len(scratch), 1 if kind == "tree:0" else 0)
                self.assertFalse(any(os.path.exists(path) for path in scratch))

    def test_absent_commit_fetch_leaves_a_full_history_clone_complete(self):
        self.long_history()
        self.git("checkout", "-q", "-b", "side")
        self.write("src/side.txt", "side\n")
        side = self.commit()
        self.git("checkout", "-q", "-")
        clone = Path(self.workspace.name) / "single-branch"
        self.git("clone", "-q", "--single-branch", "--filter=blob:none", self.root.as_uri(), str(clone))
        (clone / "docs/links.md").write_text(url(side, "src/side.txt"), encoding="utf-8")
        self.assertEqual([f.condition for f in gate.check(clone)], ["UNAVAILABLE-COMMIT"])
        before = self.repository_state(clone)
        tip = self.git("rev-parse", "HEAD", root=clone)
        count = self.git("rev-list", "--count", tip, root=clone)
        self.assertEqual(self.run_main(clone, "--fetch-missing")[0], 0)
        self.assertFalse((clone / ".git" / "shallow").exists())
        self.assertEqual(self.git("rev-parse", "--is-shallow-repository", root=clone), "false")
        self.assertEqual(self.git("rev-list", "--count", tip, root=clone), count)
        self.assertEqual(self.repository_state(clone), before)

    def test_fetch_missing_leaves_an_already_shallow_clone_byte_identical(self):
        middle = self.long_history()
        clone = Path(self.workspace.name) / "shallow-partial"
        self.git("clone", "-q", "--depth=2", "--filter=tree:0", self.root.as_uri(), str(clone))
        tip = self.git("rev-parse", "HEAD", root=clone)
        # The checkout holds the tip's trees; the shallow boundary commit's trees are absent.
        parent = self.git("rev-parse", "HEAD~1", root=clone)
        (clone / "docs/links.md").write_text(url(parent, "src/deep/inner/leaf.txt") + "\n"
                                             + url(middle, "src/deep/inner/leaf.txt"), encoding="utf-8")
        shallow = clone / ".git" / "shallow"
        before_bytes = shallow.read_bytes()
        before = self.repository_state(clone)
        self.assertEqual(before["is_shallow"], "true")
        self.assertEqual([f.condition for f in gate.check(clone)], ["UNAVAILABLE-TREE", "UNAVAILABLE-COMMIT"])
        status, output = self.run_main(clone, "--fetch-missing")
        self.assertEqual((status, "0 broken, 0 unavailable" in output), (0, True), output)
        self.assertEqual(shallow.read_bytes(), before_bytes)
        self.assertEqual(self.repository_state(clone), before)
        self.assertEqual(self.git("rev-list", "--count", tip, root=clone), "2")

    def test_repository_selection_variables_never_reach_the_scratch_store(self):
        middle = self.long_history()
        clone = Path(self.workspace.name) / "selected"
        self.git("clone", "-q", "--filter=tree:0", self.root.as_uri(), str(clone))
        (clone / "docs/links.md").write_text(url(middle, "src/deep/inner/leaf.txt"), encoding="utf-8")
        git_dir = (clone / ".git").resolve()

        def state():
            files = sorted(str(path.relative_to(git_dir)) for path in git_dir.rglob("*") if path.is_file())
            return (self.repository_state(clone), (git_dir / "HEAD").read_bytes(), files,
                    self.git("config", "--get", "core.bare", root=clone))

        before = state()
        self.assertEqual(before[3], "false")
        selection = {"GIT_DIR": str(git_dir), "GIT_WORK_TREE": str(clone), "GIT_COMMON_DIR": str(git_dir),
                     "GIT_OBJECT_DIRECTORY": str(git_dir / "objects"), "GIT_INDEX_FILE": str(git_dir / "index")}
        with mock.patch.dict(os.environ, selection):
            status, output = self.run_main(clone, "--fetch-missing")
        # The scratch fetch still resolves the link, so the store was a real repository of its own.
        self.assertEqual((status, "1 checked, 0 broken, 0 unavailable" in output), (0, True), output)
        self.assertEqual(state(), before)
        self.assertEqual(self.git("rev-parse", "--is-bare-repository", root=clone), "false")

    def test_scratch_commands_clear_every_repository_local_variable_and_bind_the_store(self):
        local = self.git("rev-parse", "--local-env-vars").split()
        self.assertIn("GIT_DIR", local)
        scratch = Path(self.workspace.name) / "bound"
        scratch.mkdir()
        elsewhere = Path(self.workspace.name) / "elsewhere"
        with mock.patch.dict(os.environ, dict.fromkeys(local, str(elsewhere))):
            self.assertEqual(gate.git(scratch, "init", "-q", "--bare", scratch=True).returncode, 0)
            reported = gate.git(scratch, "rev-parse", "--git-dir", scratch=True)
        self.assertEqual(reported.stdout.decode().strip(), str(scratch))
        self.assertFalse(elsewhere.exists())
        # A failed query falls back to a fixed list that still covers what Git reports.
        with mock.patch.object(subprocess, "run", side_effect=OSError("no git")):
            self.assertTrue(set(local) <= set(gate.local_environment_names(refresh=True)))
        self.assertTrue(set(local) <= set(gate.local_environment_names(refresh=True)))

    def scratch_view(self, clone, remote="origin", **queries):
        """Fetch through the checker and report what Git sees in its scratch repository.

        Each query is a git config argument tuple, run with the exact environment,
        injected configuration and working directory of the scratch fetch.
        """
        seen = {}
        real = gate.git

        def spy(root, *arguments, **options):
            if arguments and arguments[0] == "fetch":
                for name, query in queries.items():
                    reply = real(root, *query, **options)
                    seen[name] = (reply.returncode, reply.stdout.decode().splitlines())
            return real(root, *arguments, **options)

        with mock.patch.object(gate, "git", side_effect=spy):
            self.assertEqual(gate.check(clone, fetch_missing=True, remote=remote), [])
        self.assertEqual(sorted(seen), sorted(queries))
        return seen

    def test_valueless_boolean_settings_are_forwarded_as_true(self):
        clone = self.shallow_clone()
        with (clone / ".git" / "config").open("a", encoding="utf-8") as config:
            config.write("[http]\n\tsslVerify\n\tproxy =\n")
        seen = self.scratch_view(clone, verify=("config", "--type=bool", "--get", "http.sslverify"),
                                 proxy=("config", "--get", "http.proxy"))
        self.assertEqual(seen["verify"], (0, ["true"]))
        # An explicitly empty value is a different setting and stays empty.
        self.assertEqual(seen["proxy"], (0, [""]))

    def test_selected_remotes_transport_settings_reach_the_scratch_origin(self):
        clone = self.shallow_clone()
        self.git("config", "remote.origin.proxy", "http://proxy.invalid:3128", root=clone)
        self.git("config", "remote.origin.proxyAuthMethod", "basic", root=clone)
        self.git("config", "remote.origin.uploadpack", "git upload-pack", root=clone)
        self.git("config", "remote.other.proxy", "http://other.invalid:3128", root=clone)
        seen = self.scratch_view(clone, proxy=("config", "--get-all", "remote.origin.proxy"),
                                 method=("config", "--get-all", "remote.origin.proxyauthmethod"),
                                 upload=("config", "--get-all", "remote.origin.uploadpack"),
                                 other=("config", "--get-all", "remote.other.proxy"))
        self.assertEqual(seen["proxy"], (0, ["http://proxy.invalid:3128"]))
        self.assertEqual(seen["method"], (0, ["basic"]))
        self.assertEqual(seen["upload"], (0, ["git upload-pack"]))
        self.assertEqual(seen["other"][0], 1)  # another remote's settings stay behind

    def test_each_configuration_source_is_applied_once(self):
        clone = self.shallow_clone()
        global_config = Path(self.workspace.name) / "global.config"
        global_config.write_text("[http]\n\textraHeader = X-Fixture: global\n", encoding="utf-8")
        self.git("config", "--add", "http.extraHeader", "X-Fixture: local", root=clone)
        with mock.patch.dict(os.environ, GIT_CONFIG_GLOBAL=str(global_config)):
            seen = self.scratch_view(clone, headers=("config", "--get-all", "http.extraheader"))
        self.assertEqual(seen["headers"], (0, ["X-Fixture: global", "X-Fixture: local"]))

    def global_config(self, text):
        """Install text as the global configuration read by the clone."""
        path = Path(self.workspace.name) / "global.config"
        path.write_text(text, encoding="utf-8")
        return mock.patch.dict(os.environ, GIT_CONFIG_GLOBAL=str(path))

    def included(self, name, text):
        path = Path(self.workspace.name) / name
        path.write_text(text, encoding="utf-8")
        return path.as_posix()

    @contextmanager
    def legacy_global_config(self, text):
        """Simulate Git 2.31 ignoring the global override in scratch commands."""
        real = subprocess.run
        with self.global_config(text):
            inherited = os.environ["GIT_CONFIG_GLOBAL"]

            def old_git(command, **options):
                if command == ["git", "--version"]:
                    return subprocess.CompletedProcess(command, 0, b"git version 2.31.1\n", b"")
                environment = options.get("env")
                if environment and "GIT_DIR" in environment:
                    options["env"] = dict(environment, GIT_CONFIG_GLOBAL=inherited)
                return real(command, **options)

            with mock.patch.object(gate.subprocess, "run", side_effect=old_git):
                yield

    @staticmethod
    def effective_values(reply):
        """Apply the empty resets used by HTTP headers and credential helpers."""
        status, values = reply
        if status not in (0, 1):
            raise AssertionError(reply)
        effective = []
        for value in values:
            if value:
                effective.append(value)
            else:
                effective.clear()
        return effective

    def test_object_integrity_settings_from_every_scope_reach_the_scratch_fetch(self):
        clone = self.shallow_clone()
        skip = self.included("skip-list", "")
        system = self.included("fsck-system.config", "[transfer]\n\tfsckObjects = true\n"
                               "[fetch \"fsck\"]\n\tmissingEmail = error\n")
        self.git("config", "fetch.fsckObjects", "false", root=clone)
        self.git("config", "fetch.fsck.missingEmail", "warn", root=clone)
        with mock.patch.dict(os.environ, GIT_CONFIG_SYSTEM=system, GIT_CONFIG_NOSYSTEM="0"):
            with self.global_config('[fetch]\n\tfsckObjects\n[fetch "fsck"]\n'
                                    f'\tskipList = {skip}\n\tzeroPaddedFilemode = error\n'):
                queries = {key: ("config", "--get-all", key) for key in (
                    "fetch.fsckobjects", "transfer.fsckobjects", "fetch.fsck.missingemail",
                    "fetch.fsck.skiplist", "fetch.fsck.zeropaddedfilemode")}
                seen = self.scratch_view(clone, **queries)
        self.assertEqual(seen, {"fetch.fsckobjects": (0, ["true", "false"]),
                                "transfer.fsckobjects": (0, ["true"]),
                                "fetch.fsck.missingemail": (0, ["error", "warn"]),
                                "fetch.fsck.skiplist": (0, [skip]),
                                "fetch.fsck.zeropaddedfilemode": (0, ["error"])})

    def test_legacy_global_multivalued_settings_are_not_duplicated(self):
        clone = self.shallow_clone()
        self.git("config", "--add", "http.extraHeader", "X-Fixture: local", root=clone)
        # Repeated values are deliberate and must not be deduplicated by value.
        self.git("config", "--add", "credential.helper", "fixture-helper", root=clone)
        with self.legacy_global_config("[http]\n\textraHeader = X-Fixture: global\n"
                                       "[credential]\n\thelper = fixture-helper\n"):
            seen = self.scratch_view(clone, headers=("config", "--get-all", "http.extraheader"),
                                     helpers=("config", "--get-all", "credential.helper"))
        self.assertEqual(seen["headers"], (0, ["X-Fixture: global", "X-Fixture: local"]))
        self.assertEqual(seen["helpers"], (0, ["fixture-helper", "fixture-helper"]))

    def test_legacy_header_replay_keeps_authorization_at_url_specificity(self):
        clone = self.shallow_clone()
        address = "https://example.invalid/project/repo"
        self.git("remote", "set-url", "origin", address, root=clone)
        extra = self.included("http-conditional.config", "[http]\n\tproxy = http://conditional.invalid\n")
        condition = f"gitdir:{(clone / '.git').resolve().as_posix()}"
        prefix = f'[includeIf "{condition}"]\n\tpath = {extra}\n'
        text = (prefix + '[http]\n\textraHeader = Authorization: fixture\n'
                '[http "https://example.invalid/"]\n\textraHeader = X-Fixture: scoped\n')
        store = gate.ScratchStore(clone, "origin")
        self.addCleanup(store.close)

        def headers_at_url(settings):
            # This fixture has three known, matching specificity levels. HTTP
            # appends equal/more-specific callbacks and ignores later generic ones.
            levels = {"http.extraheader": 0, "http.https://example.invalid/.extraheader": 1,
                      f"http.{address}.extraheader": 2}
            selected = -1
            values = []
            for key, value in settings:
                if key in levels and levels[key] >= selected:
                    selected = levels[key]
                    values.append(value)
            return self.effective_values((0, values))

        with self.legacy_global_config(text):
            self.assertTrue(store._open())
            wanted = list(store._transport(gate.git(clone, "config", "-z", "--list"), "origin"))
            inherited = list(store._transport(store._git("config", "-z", "--list"), "origin"))
            replay = store._transport_config()
        self.assertEqual(headers_at_url(wanted), ["Authorization: fixture", "X-Fixture: scoped"])
        self.assertEqual(headers_at_url(inherited + replay), headers_at_url(wanted))
        scoped = [value for key, value in replay if key == f"http.{address}.extraheader"]
        self.assertEqual(self.effective_values((0, scoped)), ["Authorization: fixture", "X-Fixture: scoped"])
        cases = (
            ('[http "https://other.invalid/"]\n\textraHeader = unrelated\n', []),
            ('[http "https://example.invalid/project/"]\n\textraHeader = specific\n'
             '[http]\n\textraHeader = ignored-late-generic\n', ["specific"]),
            ('[http]\n\textraHeader = before-reset\n'
             '[http "https://example.invalid/"]\n\textraHeader =\n\textraHeader = after-reset\n',
             ["after-reset"]),
            ('[http]\n\textraHeader = generic\n'
             '[http "https://example.invalid/"]\n\textraHeader = host\n'
             '[http "https://example.invalid/project/"]\n\textraHeader = path\n',
             ["generic", "host", "path"]),
            ('[http "https://*.invalid/"]\n\textraHeader = wildcard\n', ["wildcard"]),
            ("", []),
        )
        for settings, expected in cases:
            with self.subTest(settings=settings), self.legacy_global_config(prefix + settings):
                replay = store._transport_config()
                scoped = [value for key, value in replay if key == f"http.{address}.extraheader"]
                self.assertEqual(self.effective_values((0, scoped)), expected)
        real = gate.git
        for status, output in ((128, b""), (1, b""), (1, b"partial"), (0, b""), (0, b"unknown\n"), (None, b"")):
            with self.subTest(status=status, output=output):
                def fail_match(root, *arguments, **options):
                    if arguments[:3] == ("config", "--file=-", "--get-urlmatch"):
                        if status is None:
                            raise OSError("unreadable URL matching input")
                        return subprocess.CompletedProcess(arguments, status, output, b"sensitive data")
                    return real(root, *arguments, **options)

                with self.legacy_global_config(text), mock.patch.object(gate, "git", side_effect=fail_match):
                    with self.assertRaises(OSError) as error:
                        store._transport_config()
                self.assertNotIn("sensitive", str(error.exception))
        for ending in (b"\n", b"\r\n"):
            with self.subTest(ending=ending):
                def crlf_match(root, *arguments, **options):
                    reply = real(root, *arguments, **options)
                    if arguments[:3] == ("config", "--file=-", "--get-urlmatch"):
                        reply.stdout = reply.stdout.replace(b"\n", ending)
                    return reply

                with self.legacy_global_config(text), mock.patch.object(gate, "git", side_effect=crlf_match):
                    replay = store._transport_config()
                scoped = [value for key, value in replay if key == f"http.{address}.extraheader"]
                self.assertEqual(self.effective_values((0, scoped)), ["Authorization: fixture", "X-Fixture: scoped"])

    def test_legacy_first_match_proxy_reordering_refuses_before_fetch(self):
        clone = self.shallow_clone()
        extra = self.included("first-proxy.config", "[core]\n\tgitProxy = conditional-proxy\n")
        condition = f"gitdir:{(clone / '.git').resolve().as_posix()}"
        text = (f'[includeIf "{condition}"]\n\tpath = {extra}\n'
                '[core]\n\tgitProxy = global-proxy\n')
        before = self.repository_state(clone)
        with self.legacy_global_config(text):
            with mock.patch.object(gate, "git", wraps=gate.git) as calls:
                status, output = self.run_main(clone, "--fetch-missing")
        self.assertEqual(status, 1)
        self.assertIn("cannot safely replay configuration", output)
        self.assertNotIn("conditional-proxy", output)
        self.assertNotIn("global-proxy", output)
        self.assertEqual(self.fetch_calls(calls), [])
        self.assertEqual(self.repository_state(clone), before)

        # A genuine inherited prefix keeps Git's first-match order and remains usable.
        text = ('[core]\n\tgitProxy = global-proxy\n'
                f'[includeIf "{condition}"]\n\tpath = {extra}\n')
        with self.legacy_global_config(text):
            seen = self.scratch_view(clone, proxies=("config", "--get-all", "core.gitproxy"))
        self.assertEqual(seen["proxies"], (0, ["global-proxy", "conditional-proxy"]))

    def test_legacy_conditional_includes_preserve_resets_and_scalar_order(self):
        clone = self.shallow_clone()
        extra = self.included("legacy-conditional.config", "[http]\n\tproxy = http://early.invalid\n"
                              "\textraHeader = X-Fixture: conditional\n[credential]\n"
                              "\thelper =\n\thelper = conditional-helper\n")
        condition = f"gitdir:{(clone / '.git').resolve().as_posix()}"
        text = ('[credential]\n\thelper = first-helper\n'
                f'[includeIf "{condition}"]\n\tpath = {extra}\n'
                '[http]\n\tproxy = http://later.invalid\n\textraHeader =\n'
                '\textraHeader = X-Fixture: global\n[credential]\n\thelper = later-helper\n')
        with self.legacy_global_config(text):
            seen = self.scratch_view(clone, headers=("config", "--get-all", "http.extraheader"),
                                     helpers=("config", "--get-all", "credential.helper"),
                                     proxy=("config", "--get", "http.proxy"))
        self.assertEqual(self.effective_values(seen["headers"]), ["X-Fixture: global"])
        self.assertEqual(self.effective_values(seen["helpers"]), ["conditional-helper", "later-helper"])
        self.assertEqual(seen["proxy"], (0, ["http://later.invalid"]))

    def test_legacy_conditional_includes_without_resets_do_not_duplicate_values(self):
        clone = self.shallow_clone()
        extra = self.included("legacy-values.config", "[http]\n\textraHeader = X-Fixture: conditional\n"
                              "[credential]\n\thelper = conditional-helper\n")
        condition = f"gitdir:{(clone / '.git').resolve().as_posix()}"
        text = (f'[includeIf "{condition}"]\n\tpath = {extra}\n'
                '[http]\n\textraHeader = X-Fixture: global\n'
                '[credential]\n\thelper = global-helper\n')
        with self.legacy_global_config(text):
            seen = self.scratch_view(clone, headers=("config", "--get-all", "http.extraheader"),
                                     helpers=("config", "--get-all", "credential.helper"))
        self.assertEqual(self.effective_values(seen["headers"]),
                         ["X-Fixture: conditional", "X-Fixture: global"])
        self.assertEqual(self.effective_values(seen["helpers"]), ["conditional-helper", "global-helper"])

    def test_legacy_scratch_only_headers_and_helpers_are_reset(self):
        clone = self.shallow_clone()
        extra = self.included("legacy-scratch.config", "[http]\n\textraHeader = X-Fixture: scratch\n"
                              '[credential "https://example.invalid"]\n\thelper = scratch-helper\n')
        real_mkdtemp = tempfile.mkdtemp
        with mock.patch.object(gate.tempfile, "mkdtemp",
                               side_effect=lambda **options: real_mkdtemp(**dict(options, prefix="legacy-store-"))):
            with self.legacy_global_config(f'[includeIf "gitdir:**/legacy-store-*"]\n\tpath = {extra}\n'):
                seen = self.scratch_view(clone, headers=("config", "--get-all", "http.extraheader"),
                                         helpers=("config", "--get-all",
                                                  "credential.https://example.invalid.helper"))
        self.assertEqual(seen["headers"], (0, ["X-Fixture: scratch", ""]))
        self.assertEqual(seen["helpers"], (0, ["scratch-helper", ""]))
        self.assertEqual(self.effective_values(seen["headers"]), [])
        self.assertEqual(self.effective_values(seen["helpers"]), [])

    def test_legacy_scratch_only_scalar_refuses_to_fetch(self):
        clone = self.shallow_clone()
        extra = self.included("legacy-scalar.config", "[http]\n\tproxy = http://secret.invalid\n")
        before = self.repository_state(clone)
        real_mkdtemp = tempfile.mkdtemp
        with mock.patch.object(gate.tempfile, "mkdtemp",
                               side_effect=lambda **options: real_mkdtemp(**dict(options, prefix="legacy-store-"))):
            with self.legacy_global_config(f'[includeIf "gitdir:**/legacy-store-*"]\n\tpath = {extra}\n'):
                with mock.patch.object(gate, "git", wraps=gate.git) as calls:
                    status, output = self.run_main(clone, "--fetch-missing")
        self.assertEqual(status, 1)
        self.assertIn("cannot safely replay configuration", output)
        self.assertNotIn("secret.invalid", output)
        self.assertEqual(self.fetch_calls(calls), [])
        self.assertEqual(self.repository_state(clone), before)

    def test_failed_config_listings_never_fetch_or_leak_partial_values(self):
        clone = self.shallow_clone()
        real = gate.git
        for scratch in (False, True):
            for failure in ("unreadable", "partial"):
                with self.subTest(scratch=scratch, failure=failure):
                    def fail_listing(root, *arguments, **options):
                        if arguments == ("config", "-z", "--list") and options.get("scratch", False) == scratch:
                            if failure == "unreadable":
                                raise OSError("config unreadable")
                            return subprocess.CompletedProcess(["git", *arguments], 1,
                                                               b"http.extraheader\nsecret\0", b"bad config")
                        return real(root, *arguments, **options)

                    with mock.patch.object(gate, "git", side_effect=fail_listing) as calls:
                        status, output = self.run_main(clone, "--fetch-missing")
                    self.assertEqual(status, 1)
                    self.assertNotIn("secret", output)
                    self.assertEqual(self.fetch_calls(calls), [])

    def test_gitdir_conditional_include_settings_reach_the_scratch_fetch(self):
        clone = self.shallow_clone()
        extra = self.included("gitdir.config", "[http]\n\tproxy = http://gitdir.invalid:3128\n")
        condition = f"gitdir:{(clone / '.git').resolve().as_posix()}"
        with self.global_config(f'[includeIf "{condition}"]\n\tpath = {extra}\n'):
            self.assertEqual(self.git("config", "--get", "http.proxy", root=clone), "http://gitdir.invalid:3128")
            seen = self.scratch_view(clone, proxy=("config", "--get-all", "http.proxy"))
        self.assertEqual(seen["proxy"], (0, ["http://gitdir.invalid:3128"]))

    def test_clone_only_conditional_proxy_before_a_global_proxy_keeps_the_clones_effective_proxy(self):
        clone = self.shallow_clone()
        extra = self.included("proxy.config", "[http]\n\tproxy = http://clone-only.invalid:3128\n")
        condition = f"gitdir:{(clone / '.git').resolve().as_posix()}"
        text = (f'[includeIf "{condition}"]\n\tpath = {extra}\n'
                '[http]\n\tproxy = http://global.invalid:3128\n')
        with self.global_config(text):
            effective = self.git("config", "--get", "http.proxy", root=clone)
            self.assertEqual(effective, "http://global.invalid:3128")
            ordered = self.git("config", "--get-all", "http.proxy", root=clone).splitlines()
            self.assertEqual(ordered, ["http://clone-only.invalid:3128", "http://global.invalid:3128"])
            seen = self.scratch_view(clone, proxy=("config", "--get", "http.proxy"),
                                     proxies=("config", "--get-all", "http.proxy"))
        self.assertEqual(seen["proxy"], (0, effective.splitlines()))
        self.assertEqual(seen["proxies"], (0, ordered))

    def test_interleaved_extra_headers_and_an_inherited_reset_replay_in_the_clones_order(self):
        clone = self.shallow_clone()
        extra = self.included("headers.config", "[http]\n\textraHeader = X-Fixture: conditional\n")
        condition = f"gitdir:{(clone / '.git').resolve().as_posix()}"
        text = (f'[includeIf "{condition}"]\n\tpath = {extra}\n'
                '[http]\n\textraHeader =\n\textraHeader = X-Fixture: global\n')
        self.git("config", "--add", "http.extraHeader", "X-Fixture: local", root=clone)
        with self.global_config(text):
            ordered = self.git("config", "--get-all", "http.extraheader", root=clone).splitlines()
            # Git reports the reset itself; the HTTP transport discards headers before it.
            self.assertEqual(ordered, ["X-Fixture: conditional", "", "X-Fixture: global", "X-Fixture: local"])
            seen = self.scratch_view(clone, headers=("config", "--get-all", "http.extraheader"))
        self.assertEqual(seen["headers"], (0, ordered))

    def test_credential_helper_resets_replay_in_the_clones_order(self):
        clone = self.shallow_clone()
        extra = self.included("helpers.config", "[credential]\n\thelper =\n\thelper = conditional-helper\n")
        condition = f"gitdir:{(clone / '.git').resolve().as_posix()}"
        text = ('[credential]\n\thelper = first-helper\n'
                f'[includeIf "{condition}"]\n\tpath = {extra}\n'
                '[credential]\n\thelper = later-helper\n')
        with self.global_config(text):
            ordered = self.git("config", "--get-all", "credential.helper", root=clone).splitlines()
            self.assertEqual(ordered, ["first-helper", "", "conditional-helper", "later-helper"])
            seen = self.scratch_view(clone, helpers=("config", "--get-all", "credential.helper"))
        self.assertEqual(seen["helpers"], (0, ordered))

    def test_scratch_repository_reads_no_system_or_global_configuration(self):
        clone = self.shallow_clone()
        system = self.included("system.config", "[fixture]\n\tsystem = system-only\n"
                               "[http]\n\textraHeader = X-Fixture: system\n")
        with mock.patch.dict(os.environ, GIT_CONFIG_SYSTEM=system, GIT_CONFIG_NOSYSTEM="0"):
            with self.global_config("[fixture]\n\tglobal = global-only\n"
                                    "[http]\n\textraHeader = X-Fixture: global\n"):
                self.assertEqual(self.git("config", "--get", "fixture.system", root=clone), "system-only")
                self.assertEqual(self.git("config", "--get", "fixture.global", root=clone), "global-only")
                ordered = self.git("config", "--get-all", "http.extraheader", root=clone).splitlines()
                seen = self.scratch_view(clone, system=("config", "--get", "fixture.system"),
                                         global_setting=("config", "--get", "fixture.global"),
                                         headers=("config", "--get-all", "http.extraheader"))
        self.assertEqual(seen["system"], (1, []))
        self.assertEqual(seen["global_setting"], (1, []))
        self.assertEqual(ordered, ["X-Fixture: system", "X-Fixture: global"])
        self.assertEqual(seen["headers"], (0, ordered))

    def test_global_ssh_and_prompt_transport_settings_are_replayed_once(self):
        clone = self.shallow_clone()
        with self.global_config("[core]\n\taskPass = fixture-askpass\n\tgitProxy = fixture-proxy\n"
                                "[ssh]\n\tvariant = ssh\n"):
            seen = self.scratch_view(clone, askpass=("config", "--get-all", "core.askpass"),
                                     proxy=("config", "--get-all", "core.gitproxy"),
                                     variant=("config", "--get-all", "ssh.variant"))
        self.assertEqual(seen["askpass"], (0, ["fixture-askpass"]))
        self.assertEqual(seen["proxy"], (0, ["fixture-proxy"]))
        self.assertEqual(seen["variant"], (0, ["ssh"]))

    def test_onbranch_conditional_include_settings_reach_the_scratch_fetch(self):
        clone = self.shallow_clone()
        self.git("checkout", "-q", "-b", "fixture-topic", root=clone)
        extra = self.included("branch.config", "[http]\n\tproxy = http://branch.invalid:3128\n")
        with self.global_config(f'[includeIf "onbranch:fixture-topic"]\n\tpath = {extra}\n'):
            self.assertEqual(self.git("config", "--get", "http.proxy", root=clone), "http://branch.invalid:3128")
            seen = self.scratch_view(clone, proxy=("config", "--get-all", "http.proxy"))
        self.assertEqual(seen["proxy"], (0, ["http://branch.invalid:3128"]))

    def test_hasconfig_conditional_include_settings_reach_the_scratch_fetch(self):
        version = self.git("--version").split()[2].split(".")
        if tuple(int(part) for part in version[:2]) < (2, 36):
            self.skipTest("includeIf hasconfig needs Git 2.36")
        clone = self.shallow_clone()
        self.git("remote", "add", "mirror", "https://mirror.invalid/fixture.git", root=clone)
        extra = self.included("has.config", "[http]\n\tproxy = http://has.invalid:3128\n")
        with self.global_config(f'[includeIf "hasconfig:remote.*.url:https://mirror.invalid/*"]\n\tpath = {extra}\n'):
            self.assertEqual(self.git("config", "--get", "http.proxy", root=clone), "http://has.invalid:3128")
            seen = self.scratch_view(clone, proxy=("config", "--get-all", "http.proxy"))
        self.assertEqual(seen["proxy"], (0, ["http://has.invalid:3128"]))

    def test_settings_from_every_scope_are_replayed_once_in_order(self):
        clone = self.shallow_clone()
        direct = self.included("direct.config", "[http]\n\textraHeader = X-Fixture: included\n")
        only_clone = self.included("clone.config", "[http]\n\textraHeader = X-Fixture: conditional\n")
        condition = f"gitdir:{(clone / '.git').resolve().as_posix()}"
        self.git("config", "--add", "http.extraHeader", "X-Fixture: local", root=clone)
        text = (f"[http]\n\textraHeader = X-Fixture: global\n[include]\n\tpath = {direct}\n"
                f'[includeIf "{condition}"]\n\tpath = {only_clone}\n[credential]\n\thelper = fixture-helper\n')
        with self.global_config(text):
            seen = self.scratch_view(clone, headers=("config", "--get-all", "http.extraheader"),
                                     helpers=("config", "--get-all", "credential.helper"))
        # Global, included, conditional and local values are all replayed once in Git's order.
        self.assertEqual(seen["headers"], (0, ["X-Fixture: global", "X-Fixture: included",
                                                "X-Fixture: conditional", "X-Fixture: local"]))
        self.assertEqual(seen["helpers"], (0, ["fixture-helper"]))

    def test_worktree_configuration_is_replayed_when_git_cannot_name_scopes(self):
        clone = self.shallow_clone()
        self.git("config", "extensions.worktreeConfig", "true", root=clone)
        self.git("config", "--worktree", "http.proxy", "http://worktree.invalid:3128", root=clone)
        self.git("config", "--worktree", "remote.origin.proxy", "http://remote-worktree.invalid:3128", root=clone)
        real = gate.git

        def old_git(root, *arguments, **options):
            if any(argument.startswith(("--show-scope", "--show-origin")) for argument in arguments):
                return subprocess.CompletedProcess(["git", *arguments], 129, b"", b"unknown option")
            return real(root, *arguments, **options)

        with mock.patch.object(gate, "git", side_effect=old_git):
            seen = self.scratch_view(clone, proxy=("config", "--get-all", "http.proxy"),
                                     via_remote=("config", "--get-all", "remote.origin.proxy"))
        self.assertEqual(seen["proxy"], (0, ["http://worktree.invalid:3128"]))
        self.assertEqual(seen["via_remote"], (0, ["http://remote-worktree.invalid:3128"]))

    def test_selected_remotes_inherited_transport_settings_reach_the_scratch_origin(self):
        clone = self.shallow_clone()
        self.git("remote", "rename", "origin", "upstream", root=clone)
        text = ('[remote "upstream"]\n\tproxy = http://global.invalid:3128\n\tuploadpack = git upload-pack\n'
                '[remote "elsewhere"]\n\tproxyAuthMethod = digest\n')
        with self.global_config(text):
            seen = self.scratch_view(clone, remote="upstream",
                                     proxy=("config", "--get-all", "remote.origin.proxy"),
                                     upload=("config", "--get-all", "remote.origin.uploadpack"),
                                     method=("config", "--get-all", "remote.origin.proxyauthmethod"))
        self.assertEqual(seen["proxy"], (0, ["http://global.invalid:3128"]))
        self.assertEqual(seen["upload"], (0, ["git upload-pack"]))
        self.assertEqual(seen["method"][0], 1)  # another remote's inherited settings stay behind

    def test_origin_settings_inherited_from_global_scope_are_applied_once(self):
        clone = self.shallow_clone()
        with self.global_config('[remote "origin"]\n\tproxy = http://global.invalid:3128\n'):
            seen = self.scratch_view(clone, proxy=("config", "--get-all", "remote.origin.proxy"))
        self.assertEqual(seen["proxy"], (0, ["http://global.invalid:3128"]))

    def test_scratch_commands_run_from_the_clone_so_relative_transport_paths_resolve(self):
        clone = self.shallow_clone()
        with mock.patch.object(gate.subprocess, "run", wraps=subprocess.run) as calls:
            self.assertEqual(gate.check(clone, fetch_missing=True), [])
        scratch_calls = [call for call in calls.call_args_list if "GIT_DIR" in call.kwargs["env"]]
        self.assertTrue(any(call.args[0][1] == "fetch" for call in scratch_calls))
        for call in scratch_calls:
            self.assertEqual(Path(call.kwargs["cwd"]), clone)
            self.assertNotEqual(Path(call.kwargs["env"]["GIT_DIR"]), clone)
            self.assertTrue(Path(call.kwargs["env"]["GIT_DIR"]).name.startswith("pinned-links-"))
            for name in ("HOME", "XDG_CONFIG_HOME"):
                self.assertEqual(call.kwargs["env"].get(name), os.environ.get(name))

    @unittest.skipIf(os.name == "nt", "the transport command is a POSIX shell script")
    def test_relative_transport_command_runs_during_the_scratch_fetch(self):
        clone = self.shallow_clone()
        (clone / ".git" / "upload.sh").write_text('echo used >> .git/upload.log\nexec git upload-pack "$@"\n',
                                                  encoding="utf-8")
        self.git("config", "remote.origin.uploadpack", "sh .git/upload.sh", root=clone)
        self.assertEqual(gate.check(clone, fetch_missing=True), [])
        self.assertEqual((clone / ".git" / "upload.log").read_text(encoding="utf-8"), "used\n")

    def test_directory_walk_treats_path_components_as_literal_names(self):
        clone, nested = self.nested_partial_clone()
        root_tree = self.git("show", "-s", "--format=%T", nested)
        directory = self.git("rev-parse", nested + ":src")
        self.git("fetch", "-q", "--no-tags", "--filter=tree:0", "origin", root_tree, root=clone)
        self.assertNotEqual(gate.git(clone, "cat-file", "-e", directory).returncode, 0)
        # Read as pathspec magic ("top"), this component would name the absent src tree.
        (clone / "docs/links.md").write_text(url(nested, "%3A%28top%29src/deep/inner/leaf.txt"),
                                             encoding="utf-8")
        self.assertEqual([f.condition for f in gate.check(clone)], ["BROKEN-PIN"])
        self.assertEqual([f.condition for f in gate.check(clone, fetch_missing=True)], ["BROKEN-PIN"])

    def test_clean_summary_ordering_and_cached_probes(self):
        status, output = self.run_main()
        self.assertEqual(status, 0)
        self.assertEqual(output, "pinned source links: 0 checked, 0 broken, 0 unavailable\n")
        self.track_doc(url(self.first, "missing"), "z.md")
        self.track_doc("\n" + url(self.first, "missing") + "\n" + url(self.first, "missing"), "a.md")
        with mock.patch.object(gate, "git", wraps=gate.git) as calls:
            findings = gate.check(self.root)
        self.assertEqual([(f.link.file, f.link.line) for f in findings], [("a.md", 2), ("a.md", 3), ("z.md", 1)])
        self.assertEqual(sum(call.args[1] == "cat-file" for call in calls.call_args_list), 2)
        with mock.patch.object(gate.subprocess, "run", wraps=subprocess.run) as calls:
            gate.check(self.root)
        for call in calls.call_args_list:
            self.assertEqual(call.kwargs["env"]["GIT_NO_LAZY_FETCH"], "1")
            self.assertEqual(call.kwargs["env"]["GIT_TERMINAL_PROMPT"], "0")


class LiveRepositoryTests(unittest.TestCase):
    def test_repository_pinned_source_links(self):
        with mock.patch.dict(os.environ, GIT_CONFIG_GLOBAL=os.devnull, GIT_CONFIG_NOSYSTEM="1",
                             GIT_TERMINAL_PROMPT="0"):
            findings = gate.check(gate.ROOT, fetch_missing=True)
        self.assertEqual(findings, [], "\n".join(str(finding) for finding in findings))


if __name__ == "__main__":
    unittest.main()
