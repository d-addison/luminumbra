"""Exercise the dependency helper without installing host packages or using an index."""
from __future__ import annotations

import contextlib
import hashlib
import io
import json
import os
from pathlib import Path
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch
import zipfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import dependency_outage as outage
import offline_deps
import package_cache as packages


class DependencyTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.cache = self.root / "cache"
        self.summary = self.root / "summary"
        env = patch.dict(os.environ, ImageOS="ubuntu24", ImageVersion="fixture.1",
                         GITHUB_STEP_SUMMARY=str(self.summary), MSYS_ROOT=str(self.root / "msys"))
        env.start()
        self.addCleanup(env.stop)

    def test_keys_follow_the_exact_list_and_image(self):
        for original in packages.LISTS.glob("*/*.txt"):
            path = self.root / original.parent.name / original.name
            path.parent.mkdir(exist_ok=True)
            shutil.copyfile(original, path)
            key = packages.cache_key(path)
            with self.subTest(path=original):
                if path.parent.name == "apt":
                    with patch.dict(os.environ, ImageVersion="fixture.2"):
                        self.assertNotEqual(key, packages.cache_key(path))
                path.write_bytes(path.read_bytes() + b"\n")
                self.assertNotEqual(key, packages.cache_key(path))
                with self.assertRaisesRegex(ValueError, "cache key"):
                    packages.install(path, self.cache, key, True)

    def test_apt_deadlines_source_isolation_and_replay(self):
        self.assertEqual(set(re.findall(r"https://([^/]+)", packages.UBUNTU.read_text(encoding="utf-8"))),
                         {"archive.ubuntu.com", "security.ubuntu.com"})
        for path in packages.LISTS.glob("apt/*.txt"):
            with self.subTest(family=path.stem), tempfile.TemporaryDirectory() as d:
                cache = Path(d) / "cache"
                with patch.object(packages, "run") as run:
                    packages.install(path, cache, packages.cache_key(path), False)
                    packages.install(path, cache, packages.cache_key(path), True)
                commands = [call.args[0] for call in run.call_args_list]
                bound = "5m" if path.stem in ("python", "format", "docs") else "10m"
                self.assertEqual([cmd[3] for cmd in commands], ["5m", bound, bound, bound])
                for cmd in commands:
                    self.assertEqual(cmd[:3], ["sudo", "timeout", "--kill-after=30s"])
                    self.assertEqual(cmd[4:13], ["apt-get", "-o", "Acquire::Retries=3", "-o",
                                                 "Acquire::http::Timeout=30", "-o", "Acquire::https::Timeout=30",
                                                 "-o", "Dir::Etc::sourceparts=-"])
                update, download, local, warm = commands
                self.assertIn("APT::Update::Error-Mode=any", update)
                self.assertEqual(update[-1], "update")
                for cmd in (update, download):
                    self.assertIn(f"Dir::Etc::sourcelist={packages.UBUNTU}", cmd)
                self.assertIn("--download-only", download)
                self.assertEqual(local, warm)
                self.assertIn("--no-download", warm)
                self.assertIn("Dir::Etc::sourcelist=-", warm)
                self.assertTrue(set(packages.package_names(path)).issubset(warm))

    def test_one_refresh_for_two_cold_families_and_no_refresh_on_hit(self):
        with patch.object(packages, "run") as run:
            for family in ("shader", "fast"):
                path = packages.LISTS / "apt" / (family + ".txt")
                packages.install(path, self.root / family, packages.cache_key(path), False)
            self.assertEqual(sum("update" in call.args[0] for call in run.call_args_list), 1)

    @unittest.skipUnless(sys.platform == "linux" and shutil.which("apt-get") and shutil.which("dpkg-deb"),
                         "requires apt and dpkg-deb")
    def test_real_apt_offline_unpack_with_unreachable_mirror(self):
        # Real resolver, fixture dpkg. No sudo, host config hooks or writes.
        root = self.root
        name = "cache-fixture"
        control = root / "source/DEBIAN/control"
        control.parent.mkdir(parents=True)
        control.write_text(f"Package: {name}\nVersion: 1\nArchitecture: all\n"
                           "Maintainer: fixture\nDescription: offline\n", encoding="utf-8")
        self.cache.mkdir()
        archive = self.cache / f"{name}_1_all.deb"
        subprocess.run(["dpkg-deb", "-b", str(root / "source"), str(archive)], check=True, capture_output=True)
        path = root / "apt/test.txt"
        path.parent.mkdir()
        path.write_text(name, encoding="utf-8")
        key = packages.cache_key(path)
        (self.cache / "manifest.json").write_text(json.dumps({"key": key, "files": packages.inventory(self.cache)}),
                                                  encoding="utf-8")
        (root / "status").touch()
        (root / "mirror.list").write_text("deb http://127.0.0.1:1/ noble main\n", encoding="utf-8")
        (root / "parts").mkdir()
        (root / "apt.conf").write_text(f'Dir::Etc::parts "{root}/parts";\nDir::Etc::main "/dev/null";\n'
                                       f'Dir::Etc::sourcelist "{root}/mirror.list";\n', encoding="utf-8")
        dpkg = root / "dpkg"
        dpkg.write_text('#!/bin/sh\necho "$@" >> "$RECORD"\n', encoding="utf-8")
        dpkg.chmod(0o700)

        def real_apt(command):
            self.assertIn("--no-download", command)
            options = ["-o", "Debug::NoLocking=1", "-o", f"Dir::Bin::dpkg={dpkg}",
                       "-o", f"Dir::State={root}", "-o", f"Dir::State::status={root}/status",
                       "-o", f"Dir::Cache={root}", "-o", f"Dir::Log={root}"]
            result = subprocess.run([*command[1:5], *options, *command[5:]], capture_output=True, text=True,
                                    env=dict(os.environ, APT_CONFIG=str(root / "apt.conf"), RECORD=str(root / "calls")))
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

        with patch.object(packages, "run", side_effect=real_apt):
            packages.install(path, self.cache, key, True)
        calls = (root / "calls").read_text(encoding="utf-8")
        self.assertIn("--unpack", calls)
        self.assertIn(archive.name, calls)
        self.assertIn("--configure", calls)

    def test_unreachable_apt_and_pip_fail_on_miss(self):
        # Bound but never listening. The fixture only allows loopback.
        with socket.socket() as server:
            server.bind(("127.0.0.1", 0))
            address = server.getsockname()
            url = f"http://{address[0]}:{address[1]}"
            mirror = self.root / "mirror.list"
            mirror.write_text(f"deb {url} noble main\n", encoding="utf-8")

            def unavailable(command):
                if "apt-get" in command:
                    self.assertIn(f"Dir::Etc::sourcelist={mirror}", command)
                    self.assertIn("update", command)
                else:
                    self.assertIn("download", command)
                    self.assertIn("--require-hashes", command)
                    self.assertIn("--only-binary=:all:", command)
                    self.assertEqual(os.environ["PIP_INDEX_URL"], url)
                with self.assertRaises(OSError):
                    socket.create_connection(address, timeout=1)
                raise subprocess.CalledProcessError(100, command)

            with patch.object(packages, "UBUNTU", mirror), patch.dict(os.environ, PIP_INDEX_URL=url), \
                    patch.object(packages, "run", side_effect=unavailable) as run:
                for relative in ("apt/build.txt", "pip/floor.txt"):
                    path = packages.LISTS / relative
                    with self.assertRaises(subprocess.CalledProcessError):
                        packages.install(path, self.cache, packages.cache_key(path), False)
                    self.assertFalse((self.cache / "manifest.json").exists())
                self.assertEqual(run.call_count, 2)

    def test_pinned_wheelhouse_replays_without_index_and_refuses_corruption(self):
        # A tiny offline installer fixture avoids invoking pip on the test host.
        source = self.root / "demo-1-py3-none-any.whl"
        with zipfile.ZipFile(source, "w") as wheel:
            wheel.writestr("demo.py", b"VALUE = 42\n")
        path = self.root / "pip/test.txt"
        path.parent.mkdir()
        path.write_text("demo==1 --hash=sha256:" + hashlib.sha256(source.read_bytes()).hexdigest(), encoding="utf-8")
        key = packages.cache_key(path)
        output = self.root / "site"

        def fake_pip(command):
            self.assertIn("--require-hashes", command)
            self.assertIn("--no-cache-dir", command)
            self.assertEqual(command[-2:], ["-r", str(path)])
            if "download" in command:
                self.assertNotIn("PIP_INDEX_URL", os.environ)
                shutil.copyfile(source, Path(command[command.index("--dest") + 1]) / source.name)
                return
            self.assertIn("--no-index", command)
            # Distro-owned copies (Debian's typing_extensions on Ubuntu runners)
            # have no RECORD file, so pip must shadow them, not uninstall them.
            self.assertIn("--ignore-installed", command)
            wheel = Path(command[command.index("--find-links") + 1]) / source.name
            self.assertIn(hashlib.sha256(wheel.read_bytes()).hexdigest(), path.read_text(encoding="utf-8"))
            with zipfile.ZipFile(wheel) as archive:
                archive.extractall(output)

        with patch.dict(os.environ, {}), patch.object(packages, "run", side_effect=fake_pip) as run:
            os.environ.pop("PIP_INDEX_URL", None)
            packages.install(path, self.cache, key, False)
            self.assertEqual(run.call_count, 2)
            shutil.rmtree(output)
            source.unlink()
            os.environ["PIP_INDEX_URL"] = "http://127.0.0.1:1"
            packages.install(path, self.cache, key, True)
            self.assertEqual((output / "demo.py").read_bytes(), b"VALUE = 42\n")
            self.assertEqual(run.call_count, 3)
            (self.cache / source.name).write_bytes(b"changed")
            with self.assertRaisesRegex(ValueError, "corrupt"):
                packages.install(path, self.cache, key, True)
            self.assertEqual(run.call_count, 3)

    def test_read_only_system_site_packages_install_to_the_user_scheme(self):
        path = self.root / "pip/test.txt"
        path.parent.mkdir()
        path.write_text("demo==1 --hash=sha256:" + "0" * 64, encoding="utf-8")
        installs = []

        def fake_pip(command):
            if "install" in command:
                installs.append(command)

        for writable, expected in ((False, True), (True, False)):
            with patch.object(packages, "run", side_effect=fake_pip), \
                    patch.object(packages.sys, "prefix", packages.sys.base_prefix), \
                    patch.object(packages.os, "access", return_value=writable):
                packages.pip(path, self.cache, True)
            self.assertEqual("--user" in installs[-1], expected)
        with patch.object(packages, "run", side_effect=fake_pip), \
                patch.object(packages.sys, "prefix", str(self.root / "venv")), \
                patch.object(packages.os, "access", return_value=False):
            packages.pip(path, self.cache, True)
        self.assertNotIn("--user", installs[-1])

    def test_pacman_replays_database_and_archives_with_no_refresh_or_remote_server(self):
        for relative in ("pacman/attribution.txt", "pacman/ucrt64.txt"):
            path = packages.LISTS / relative
            cache = self.root / path.stem
            root = self.root / "msys"
            (root / "var/lib/pacman/sync").mkdir(parents=True)
            (root / "var/lib/pacman/sync/msys.db").write_bytes(b"database")
            (root / "etc").mkdir()
            config = root / "etc/pacman.conf"
            config.write_text("[msys]\n  Include = /etc/mirror\nCacheServer = https://mirror.invalid/\nServer = https://mirror.invalid/\n", encoding="utf-8")
            cohorts = self.root / "cell-archives"
            with patch.object(packages, "COHORT_DIR", cohorts), patch.object(packages, "run") as run:
                if path.stem == "attribution":
                    cohorts.mkdir()
                    (cohorts / "fixture.sig").write_bytes(b"signature")
                packages.install(path, cache, packages.cache_key(path), False)
                self.assertIn("-Syuu", run.call_args_list[0].args[0])
                if path.stem == "attribution":
                    self.assertIn("--stage-packages", run.call_args.args[0][2])
                    shutil.rmtree(cohorts)
                run.reset_mock()
                shutil.rmtree(root / "var")
                packages.install(path, cache, packages.cache_key(path), True)
                self.assertEqual((root / "var/lib/pacman/sync/msys.db").read_bytes(), b"database")
                if path.stem == "attribution":
                    self.assertEqual((cohorts / "fixture.sig").read_bytes(), b"signature")
                self.assertNotIn("mirror", (root / "etc/pacman-local.conf").read_text(encoding="utf-8"))
                for call in run.call_args_list:
                    command = call.args[0]
                    self.assertIn("/etc/pacman-local.conf", command)
                    self.assertNotIn("-Syuu", command)
                self.assertTrue(set(packages.package_names(path)).issubset(run.call_args.args[0]))
            shutil.rmtree(root)

    def test_git_failure_is_reported_without_publishing_a_snapshot(self):
        failure = subprocess.CalledProcessError(128, ["git", "fetch"], stderr=b"fatal: Could not resolve host")
        with patch.object(offline_deps, "snapshot", side_effect=failure), contextlib.redirect_stderr(io.StringIO()):
            self.assertNotEqual(offline_deps.main(["snapshot", "--cache", str(self.cache)]), 0)
        self.assertIn("external dependency outage (git), not a code failure", self.summary.read_text(encoding="utf-8"))

    def test_pack_validation_rejects_links_and_non_pack_data(self):
        for name in ("rmlui", "basisu"):
            with self.subTest(name=name):
                pack = self.root / f"{name}.pack"
                pack.write_bytes(b"BAD!" + b"a" * 40)
                with self.assertRaises(offline_deps.DependencyError):
                    offline_deps.pack_digest(self.root, name)
                data = b"PACK" + name.encode() * 10
                pack.write_bytes(data)
                self.assertEqual(offline_deps.pack_digest(self.root, name),
                                 hashlib.sha256(data).hexdigest())
                if os.name != "nt":
                    pack.rename(self.root / name)
                    pack.symlink_to(name)
                    with self.assertRaises(offline_deps.DependencyError):
                        offline_deps.pack_digest(self.root, name)

    def test_pacman_curl_diagnostic_and_log_scanner_agree(self):
        diagnostic = "curl: (6) Could not resolve host: mirror\nerror: failed retrieving file archive"
        log = self.root / "failed.log"
        log.write_text(diagnostic, encoding="utf-8")
        scan = subprocess.run([sys.executable, "-I", "-B", outage.__file__, str(log)],
                              capture_output=True, check=False)
        self.assertNotEqual(scan.returncode, 0)
        with self.assertRaises(subprocess.CalledProcessError), contextlib.redirect_stdout(io.StringIO()), \
                contextlib.redirect_stderr(io.StringIO()):
            outage.run([sys.executable, "-I", "-B", "-c", f"print({diagnostic!r});raise SystemExit(7)"])
        self.assertEqual(self.summary.read_text(encoding="utf-8").splitlines(),
                         ["external dependency outage (pacman), not a code failure"] * 2)

    def test_outage_signatures_and_exit_status(self):
        for manager, logs in {
            "image": ["CI image pull failed for ghcr.io/example/engine-ci@sha256:" + "a" * 64],
            "apt": ["Temporary failure resolving 'archive.ubuntu.com'"] + [
                f"E: Failed to fetch https://mirror.invalid/InRelease  {status} unavailable" for status in (403, 404, 503)],
            "pip": ["pip._vendor.requests.exceptions.ConnectionError", "HTTPError: upstream unavailable"],
            "git": ["fatal: Could not resolve host: github.com", "error: RPC failed"],
            "pacman": ["error: failed retrieving file 'pkg' from mirror", "failed to retrieve some files",
                       "error: failed retrieving file from mirror : Could not resolve host"],
        }.items():
            for line in logs:
                self.assertEqual(outage.classify(line), manager)
        for line in ("error: compilation failed", "hash mismatch", "E: Unable to locate package x", "RPC succeeded"):
            self.assertIsNone(outage.classify(line))
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
            for code in (0, 100):
                command = [sys.executable, "-I", "-B", "-c", f"print('RPC failed');raise SystemExit({code})"]
                if not code:
                    outage.run(command)
                    self.assertFalse(self.summary.exists())
                else:
                    with self.assertRaises(subprocess.CalledProcessError) as failed:
                        outage.run(command)
                    self.assertEqual(failed.exception.returncode, code)
                    self.assertEqual(self.summary.read_text(encoding="utf-8"),
                                     "external dependency outage (git), not a code failure\n")


if __name__ == "__main__":
    unittest.main()
