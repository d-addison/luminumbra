#!/usr/bin/env python3
"""Release signing with throwaway keys: the gate, the Windows check and the workflow wiring."""

from __future__ import annotations

import contextlib
import hashlib
import io
import json
import os
from pathlib import Path
import re
import struct
import sys
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(Path(__file__).resolve().parent))
import authenticode  # noqa: E402
import release_signing as signing  # noqa: E402
import signing_fixtures as fixtures  # noqa: E402

FINAL, CANDIDATE, EARLY = "1.0.0", "1.0.0-rc.1", "0.9.0"


class Directory(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.dist = self.root / "dist"
        self.dist.mkdir()

    def config(self, keys=("release",), publishers=(fixtures.PUBLISHER,), **options):
        return signing.load_config(
            fixtures.write_config(self.root / "config.json", keys, publishers, **options))


class ReleaseGateTests(Directory):
    def fill(self, version, windows=None):
        for path in self.dist.iterdir():
            path.unlink()
        names = signing.release_assets(version)
        for name in names:
            if name not in signing.SUMS:
                (self.dist / name).write_bytes(name.encode())
        package = signing.gates.binary_package_names(version)["windows"]
        (self.dist / package).write_bytes(windows or fixtures.windows_package())
        for index, sums in enumerate(signing.SUMS):
            self.write_sums(sums, names[index * 3:index * 3 + 3])

    def write_sums(self, sums, names):
        (self.dist / sums).write_text("".join(
            f"{hashlib.sha256((self.dist / name).read_bytes()).hexdigest()}  {name}\n"
            for name in names if name != sums), encoding="utf-8")

    def sign(self, version, config, key="release"):
        secret = {signing.KEY_ENVIRONMENT: fixtures.throwaway_key(key)[0]} if key else {}
        return signing.sign_release(self.dist, version, config, secret)

    def refuse(self, version, config, message):
        with self.assertRaisesRegex(ValueError, message):
            signing.verify_release(self.dist, version, config)

    def test_signed_release_passes_for_every_version(self):
        for version in (FINAL, CANDIDATE, EARLY):
            with self.subTest(version=version):
                self.fill(version)
                self.assertTrue(self.sign(version, self.config()))
                label = signing.verify_release(self.dist, version, self.config())
                self.assertNotIn("unsigned", label)
                self.assertIn(signing.signature_names(version)[1], label)

    def test_no_key_before_1_0_changes_no_file_and_says_unsigned(self):
        self.fill(EARLY, fixtures.windows_package(luminumbra_client_app=fixtures.program(signed=False)))
        before = {path.name: path.read_bytes() for path in self.dist.iterdir()}
        config = signing.load_config(signing.CONFIG)
        self.assertFalse(self.sign(EARLY, config, key=None))
        label = signing.verify_release(self.dist, EARLY, config)
        self.assertEqual(label.count("**unsigned**"), 2)
        self.assertEqual({path.name: path.read_bytes() for path in self.dist.iterdir()}, before)

    def test_no_key_from_1_0_fails_in_both_steps(self):
        for version in (FINAL, CANDIDATE):
            with self.subTest(version=version):
                self.fill(version)
                for config in (self.config(keys=()), self.config()):
                    with self.assertRaisesRegex(ValueError, "is required"):
                        self.sign(version, config, key=None)
                    self.refuse(version, config, "signature is missing")

    def test_trusted_key_makes_the_signature_mandatory_before_1_0(self):
        self.fill(EARLY)
        with self.assertRaisesRegex(ValueError, "is required"):
            self.sign(EARLY, self.config(), key=None)
        self.refuse(EARLY, self.config(), "signature is missing")

    def test_key_must_be_trusted_ed25519_and_never_appears_in_errors(self):
        self.fill(FINAL)
        rsa = fixtures.throwaway_key("rsa", "RSA")[0]
        for secret, message in ((fixtures.throwaway_key("other")[0], "not trusted"),
                                (rsa, "Ed25519"), ("not a key", "Ed25519")):
            with self.subTest(message=message), self.assertRaisesRegex(ValueError, message) as caught:
                signing.sign_release(self.dist, FINAL, self.config(), {signing.KEY_ENVIRONMENT: secret})
            self.assertNotIn(secret.strip().splitlines()[-1], str(caught.exception))
            self.assertFalse(set(signing.signature_names(FINAL)) & set(os.listdir(self.dist)))

    def test_tampering_after_signing_is_refused(self):
        linux = signing.gates.binary_package_names(FINAL)["linux"]
        manifest, signature = signing.signature_names(FINAL)

        def replace_package_and_sums():
            (self.dist / linux).write_bytes(b"replaced")
            self.write_sums("SHA256SUMS-linux", [linux, "luminumbra-linux.spdx.json"])

        def edit(name):
            data = bytearray((self.dist / name).read_bytes())
            data[-2] ^= 1
            (self.dist / name).write_bytes(data)

        cases = {
            "does not match its checksum": lambda: (self.dist / linux).write_bytes(b"replaced"),
            "manifest does not match": replace_package_and_sums,
            "not from a trusted key": lambda: edit(signature),
            "signature is not from": lambda: edit(manifest),
            f"{re.escape(signature)} is missing": lambda: (self.dist / signature).unlink(),
            f"{manifest} is missing": lambda: (self.dist / manifest).unlink(),
            "unexpected release files": lambda: (self.dist / "extra.zip").write_bytes(b"x"),
            f"{re.escape(linux)} is missing": lambda: (self.dist / linux).unlink(),
        }
        for message, tamper in cases.items():
            with self.subTest(message=message):
                self.fill(FINAL)
                self.sign(FINAL, self.config())
                tamper()
                self.refuse(FINAL, self.config(), message)

    def test_candidate_signature_cannot_be_replayed_as_the_final_release(self):
        self.fill(FINAL)
        self.sign(FINAL, self.config())
        data = (self.dist / signing.manifest_name(FINAL)).read_bytes()
        self.assertTrue(data.startswith(b"# luminumbra.release_manifest.v1 v1.0.0\n"))
        with mock.patch.object(signing, "HEADER", "# luminumbra.release_manifest.v1 v{version}-rc.1"):
            self.sign(FINAL, self.config())
        self.refuse(FINAL, self.config(), "manifest does not match")

    def test_rotation_retires_a_key_for_later_versions_only(self):
        old = {"public_key": fixtures.throwaway_key("release")[1], "first_version": "0.9.0", "last_version": "1.0.0"}
        new = {"public_key": fixtures.throwaway_key("next")[1], "first_version": "1.0.0"}
        config = self.config(keys=[old, new])
        for version, key, allowed in ((EARLY, "release", True), (FINAL, "release", True), (FINAL, "next", True),
                                      ("1.0.1", "release", False), ("1.0.1", "next", True), (EARLY, "next", False)):
            with self.subTest(version=version, key=key):
                self.fill(version)
                if allowed:
                    self.sign(version, config, key)
                    signing.verify_release(self.dist, version, config)
                else:
                    with self.assertRaisesRegex(ValueError, "not trusted"):
                        self.sign(version, config, key)
                    self.sign(version, self.config(keys=[key]), key)
                    self.refuse(version, config, "not from a trusted key")

    def test_unsigned_windows_programs_are_accepted_from_1_0_and_labelled_unsigned(self):
        package = fixtures.windows_package(
            **{name.removesuffix(".exe"): fixtures.program(signed=False) for name in authenticode.PROGRAMS})
        config = self.config(publishers=())
        for version in (FINAL, CANDIDATE):
            with self.subTest(version=version):
                self.fill(version, package)
                self.sign(version, config)
                label = signing.verify_release(self.dist, version, config)
                windows = signing.gates.binary_package_names(version)["windows"]
                self.assertIn("The Windows programs are **unsigned**", label)
                self.assertIn("unknown-publisher warning", label)
                self.assertIn(f"Get-FileHash {windows} -Algorithm SHA256", label)
                self.assertIn("SHA256SUMS-windows", label)
                self.assertNotIn("programs are signed", label)
                signing.release_notes.validate_body(signing.labelled_notes(b"Notes\n", label))
                (self.dist / "SHA256SUMS-windows").write_text("", encoding="utf-8")
                self.refuse(version, config, "do not cover")

    def test_partly_signed_or_untrusted_windows_programs_are_refused_from_1_0(self):
        self.fill(FINAL, fixtures.windows_package(
            luminumbra_client_app=fixtures.program(),
            luminumbra_server_app=fixtures.program(signed=False)))
        self.sign(FINAL, self.config())
        self.refuse(FINAL, self.config(), "unsigned")
        self.refuse(FINAL, self.config(publishers=()), "unsigned")
        self.fill(FINAL)
        self.sign(FINAL, self.config())
        self.refuse(FINAL, self.config(publishers=()), "no trusted Windows publisher")

    def test_command_line_labels_the_notes_once(self):
        self.fill(EARLY, fixtures.windows_package(luminumbra_client_app=fixtures.program(signed=False)))
        notes = self.root / "notes.md"
        notes.write_text("Notes\n", encoding="utf-8")
        config = fixtures.write_config(self.root / "empty.json")
        common = ["--version", EARLY, "--config", str(config)]
        for _ in range(2):
            with contextlib.redirect_stdout(io.StringIO()), \
                    mock.patch.dict(os.environ, {signing.KEY_ENVIRONMENT: ""}):
                for command in ("sign", "verify"):
                    self.assertEqual(signing.main([command, *common, "--dir", str(self.dist)]), 0)
                self.assertEqual(signing.main(
                    ["label", *common, "--notes", str(notes), "--output", str(notes)]), 0)
        text = notes.read_text(encoding="utf-8")
        self.assertTrue(text.startswith("Notes\n"))
        self.assertEqual(text.count(signing.LABEL_MARKER), 1)
        self.assertIn("**unsigned**", text)

    def test_malformed_trust_file_is_refused(self):
        key = fixtures.throwaway_key("release")[1]
        for keys in ([{"public_key": key}], [{"public_key": key, "first_version": "one"}],
                     [{"public_key": fixtures.throwaway_key("rsa", "RSA")[1], "first_version": "1.0.0"}],
                     [{"public_key": "???", "first_version": "1.0.0"}],
                     [{"public_key": key, "first_version": "1.0.0", "note": "x"}], ["release", "release"]):
            with self.subTest(keys=keys), self.assertRaises(signing.SigningError):
                self.config(keys=keys)


class AuthenticodeTests(Directory):
    def package(self, **programs):
        path = self.root / "package.zip"
        path.write_bytes(fixtures.windows_package(**programs))
        return path

    def test_digest_is_recomputed_from_the_program(self):
        program = fixtures.program()
        self.assertIsNotNone(authenticode.signed_digest(program))
        self.assertIsNone(authenticode.signed_digest(fixtures.program(signed=False)))
        changed = bytearray(program)
        changed[0x200] ^= 1
        for data in (bytes(changed), program + b"appended", program[:0x80], b"MZ", b"", program[:-9]):
            with self.subTest(size=len(data)), self.assertRaises(authenticode.SigningError):
                authenticode.signed_digest(data)

    def test_windows_checks_status_publisher_and_timestamp(self):
        package = self.package()
        for answer, message in ((fixtures.signature_status(), None),
                                (fixtures.signature_status(status="HashMismatch"), "HashMismatch"),
                                (fixtures.signature_status(subject="CN=Other"), "not trusted"),
                                (fixtures.signature_status(timestamped=False), "timestamp"),
                                ((1, "", "failed"), "status None"), ((0, "no json", ""), "status None")):
            with self.subTest(message=message):
                context = self.assertRaisesRegex(ValueError, message) if message else contextlib.nullcontext()
                with context:
                    self.assertTrue(authenticode.check_package(
                        package, [fixtures.PUBLISHER], lambda argv: answer, windows=True))

    def test_signing_uses_the_owner_certificate_for_both_programs(self):
        for name in authenticode.PROGRAMS:
            (self.root / name).write_bytes(b"x")
        calls = []

        def runner(argv):
            self.assertEqual(Path(argv[argv.index("/f") + 1]).read_bytes(), b"throwaway")
            calls.append(argv)
            return 0, "", ""

        environment = {"WINDOWS_SIGNING_CERTIFICATE": "dGhyb3dhd2F5", "WINDOWS_SIGNING_PASSWORD": "pass"}
        self.assertTrue(authenticode.sign(self.root, [fixtures.PUBLISHER], environment, runner, "signtool"))
        self.assertEqual([Path(argv[-1]).name for argv in calls], list(authenticode.PROGRAMS))
        self.assertFalse(Path(calls[0][calls[0].index("/f") + 1]).exists())
        with self.assertRaisesRegex(ValueError, "exit 1") as caught:
            authenticode.sign(self.root, [fixtures.PUBLISHER], environment,
                              lambda argv: (1, "pass", "pass"), "signtool")
        self.assertNotIn("pass", str(caught.exception))
        with self.assertRaisesRegex(ValueError, "no trusted Windows publisher"):
            authenticode.sign(self.root, [], environment, runner, "signtool")

    def test_missing_certificate_is_refused_when_signing_is_configured(self):
        def runner(argv):
            self.fail("signtool must not run")

        for publishers, environment, message in (
                ([fixtures.PUBLISHER], {}, "CERTIFICATE is required"),
                ([], {"WINDOWS_SIGNING_PASSWORD": "pass"}, "PASSWORD is set without"),
                ([], {"WINDOWS_SIGNING_CERTIFICATE": "  "}, "CERTIFICATE is empty|no trusted"),
                ([fixtures.PUBLISHER], {"WINDOWS_SIGNING_CERTIFICATE": "  "}, "CERTIFICATE is empty"),
                ([], {"WINDOWS_SIGNING_CERTIFICATE": "dGhyb3dhd2F5"}, "no trusted Windows publisher")):
            with self.subTest(environment=environment), self.assertRaisesRegex(ValueError, message):
                authenticode.sign(self.root, publishers, environment, runner, "signtool")
        self.assertFalse(authenticode.sign(self.root, [], {}, runner, "signtool"))

    def command(self, version, command, config, package):
        """Run the command line as release.yml does; return its status and output."""
        name = signing.gates.binary_package_names(version)["windows"]
        (self.root / name).write_bytes(package)
        output = io.StringIO()
        with mock.patch.dict(os.environ, {"WINDOWS_SIGNING_CERTIFICATE": "",
                                          "WINDOWS_SIGNING_PASSWORD": ""}), \
                mock.patch.object(signing, "CONFIG", config), \
                contextlib.redirect_stdout(output), contextlib.redirect_stderr(output):
            status = authenticode.main([command, "--version", version, "--root", str(self.root)])
        return status, output.getvalue()

    def test_unsigned_package_is_accepted_and_reported_unsigned(self):
        config = fixtures.write_config(self.root / "empty.json")
        package = fixtures.windows_package(
            **{name.removesuffix(".exe"): fixtures.program(signed=False) for name in authenticode.PROGRAMS})
        for version in (EARLY, CANDIDATE, FINAL, "1.2.0"):
            for command in ("sign", "verify"):
                with self.subTest(version=version, command=command):
                    status, output = self.command(version, command, config, package)
                    self.assertEqual(status, 0, output)
                    self.assertRegex(output, r"^authenticode: unsigned \(")

    def test_present_or_partial_signatures_are_still_checked(self):
        empty = fixtures.write_config(self.root / "empty.json")
        trusted = fixtures.write_config(self.root / "trusted.json", (), [fixtures.PUBLISHER])
        client, server = (name.removesuffix(".exe") for name in authenticode.PROGRAMS)
        plain = fixtures.program(signed=False)
        mismatched = bytearray(fixtures.program())
        mismatched[0x200] ^= 1
        malformed = bytearray(fixtures.program())
        struct.pack_into("<H", malformed, len(plain) + 6, 1)  # certificate type is not PKCS #7
        cases = (
            ("does not match", empty, {client: bytes(mismatched), server: plain}),
            ("does not match", empty, {client: bytes(mismatched), server: bytes(mismatched)}),
            ("malformed", empty, {client: bytes(malformed), server: bytes(malformed)}),
            ("is unsigned", empty, {client: fixtures.program(), server: plain}),
            ("is unsigned", trusted, {client: fixtures.program(), server: plain}),
            ("is unsigned", trusted, {client: plain, server: plain}),
            ("no trusted Windows publisher", empty, {client: fixtures.program(), server: fixtures.program()}),
        )
        for version in (EARLY, FINAL):
            for index, (message, config, programs) in enumerate(cases):
                with self.subTest(version=version, case=index):
                    status, output = self.command(
                        version, "verify", config, fixtures.windows_package(**programs))
                    self.assertEqual(status, 1, output)
                    self.assertIn(message, output)


class WorkflowWiringTests(unittest.TestCase):
    """Fails when a signing step is removed, made optional, or moved after publication."""

    def setUp(self):
        text = (ROOT / ".github/workflows/release.yml").read_text(encoding="utf-8")
        self.jobs = dict(re.findall(r"^  ([a-z-]+):\n((?:    .*\n|\n)+)", text.split("\njobs:\n", 1)[1], re.M))

    def assertOrder(self, job, *fragments):
        body = "".join(line + "\n" for line in self.jobs[job].splitlines() if not line.lstrip().startswith("#"))
        self.assertNotIn("continue-on-error", body)
        positions = []
        for fragment in fragments:
            self.assertEqual(body.count(fragment), 1, fragment)
            positions.append(body.index(fragment))
            step = body[:body.index(fragment)].rsplit("\n      - ", 1)[1]
            self.assertNotRegex(step, r"(?m)^        if:")
        self.assertEqual(positions, sorted(positions))

    def test_downloads_are_signed_and_verified_before_upload(self):
        self.assertOrder("source", "name: release-source", "release_signing.py label",
                         '--output "$labelled"', 'notes="$labelled"', "gh release create",
                         '--notes-file "$notes"')
        self.assertOrder(
            "publish-binaries", "secrets.RELEASE_PACKAGE_SIGNING_KEY", "release_signing.py sign",
            "release_signing.py verify", "gh release upload")

    def test_windows_programs_are_signed_before_packaging_and_verified_before_upload(self):
        self.assertOrder(
            "binary-windows", "cmake --build build/package --parallel", "secrets.WINDOWS_SIGNING_CERTIFICATE",
            "authenticode.py sign", "--target package", "authenticode.py verify", "name: release-windows")

    def test_secrets_reach_only_the_signing_steps(self):
        for name, job in self.jobs.items():
            for step in job.split("\n      - ")[1:]:
                if "secrets." in step:
                    with self.subTest(job=name):
                        self.assertRegex(step, r"(release_signing|authenticode)\.py sign ")
                        self.assertNotIn("cmake", step)

    def test_committed_trust_file_is_valid(self):
        signing.load_config(signing.CONFIG)
        self.assertEqual(json.loads(signing.CONFIG.read_text(encoding="utf-8"))["schema"], signing.CONFIG_SCHEMA)


if __name__ == "__main__":
    unittest.main()
