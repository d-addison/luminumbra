#!/usr/bin/env python3
"""Exercise pinned links with local history, shallow clones and the live gate."""

from contextlib import redirect_stdout, redirect_stderr
import errno
import io
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))

import check_pinned_source_links as gate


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

    def test_encoded_nul_path_is_broken_without_crashing(self):
        self.track_doc(url(self.first, "src/%00.txt"))
        findings = gate.check(self.root)
        self.assertEqual([f.condition for f in findings], ["BROKEN-PIN"])
        self.assertEqual(self.run_main()[0], 1)

    def shallow_clone(self):
        self.git("config", "uploadpack.allowAnySHA1InWant", "true")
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
        self.assertEqual(fetches, [("fetch", "--no-tags", "--depth=1", "--filter=blob:none", "origin", self.first)])
        self.assertNotEqual(gate.git(clone, "cat-file", "-e", self.first + ":src/old_name.txt").returncode, 0)
        (clone / "docs/links.md").write_text(url(self.first, "src/new_name.txt"), encoding="utf-8")
        self.assertEqual([f.condition for f in gate.check(clone, fetch_missing=True)], ["BROKEN-PIN"])

    def test_fetch_failure_stays_unavailable_and_remote_option(self):
        clone = self.shallow_clone()
        self.git("remote", "rename", "origin", "fixture", root=clone)
        self.assertEqual(self.run_main(clone, "--fetch-missing", "--remote", "fixture")[0], 0)
        (clone / "docs/links.md").write_text(url("0" * 40, "missing") + "\n" + url("0" * 40), encoding="utf-8")
        with mock.patch.object(gate, "git", wraps=gate.git) as calls:
            findings = gate.check(clone, fetch_missing=True, remote="fixture")
        self.assertEqual([f.condition for f in findings], ["UNAVAILABLE-COMMIT"] * 2)
        self.assertEqual(sum(call.args[1] == "fetch" for call in calls.call_args_list), 1)
        self.assertEqual(self.run_main(clone, "--fetch-missing", "--remote", "fixture")[0], 2)

    def test_failed_fetch_with_partial_objects_stays_unavailable(self):
        clone = self.shallow_clone()
        original_git = gate.git

        def fail_after_fetch(root, *arguments):
            result = original_git(root, *arguments)
            if arguments[0] == "fetch":
                self.assertEqual(result.returncode, 0)
                return subprocess.CompletedProcess(result.args, 1, result.stdout, result.stderr)
            return result

        with mock.patch.object(gate, "git", side_effect=fail_after_fetch):
            findings = gate.check(clone, fetch_missing=True)
        self.assertEqual([f.condition for f in findings], ["UNAVAILABLE-COMMIT"])
        self.assertEqual(gate.check(clone), [])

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
