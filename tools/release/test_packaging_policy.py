#!/usr/bin/env python3
"""Offline contract between runtime archive production, user paths and the 1.0 charter."""

from __future__ import annotations

import copy
import re
import sys
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(HERE))
import verify_release as verifier  # noqa: E402


def read(path: str) -> str:
    return (ROOT / path).read_text(encoding="utf-8")


def section(document: str, heading: str) -> str:
    marker = heading + "\n"
    if document.splitlines().count(heading) != 1:
        raise AssertionError(f"expected one section {heading}")
    content = document.split(marker, 1)[1]
    return re.split(r"^#{1,3} ", content, maxsplit=1, flags=re.M)[0].strip()


def rows(section_text: str) -> list[str]:
    return [line for line in section_text.splitlines() if line.startswith("|")][2:]


def cpp_function(source: str, signature: str) -> str:
    """Limit source checks to one function with an unindented closing brace."""
    body = source.partition(signature + " {")[2].partition("\n}")[0]
    if not body:
        raise AssertionError(f"missing {signature}")
    return " ".join(re.sub(r"//[^\n]*|/\*.*?\*/", "", body, flags=re.S).split())


class PackagingPolicyContract(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.policy = verifier.gates.parse_json((HERE / "packaging_policy.json").read_bytes(), 16384)
        cls.charter = read("docs/v1-compatibility-charter.md")
        cls.release = read(".github/workflows/release.yml")
        cls.cmake = read("CMakeLists.txt")
        cls.config = read("src/luminumbra_common/core/SystemConfig.cpp")
        cls.cache = read("src/luminumbra_client/rendering/ProgramBinaryCache.cpp")
        cls.session = read("src/luminumbra_common/world/GameSession.cpp")

    def check_charter(self, policy, charter):
        self.assertEqual(policy["schema"], "luminumbra.packaging.v1")
        self.assertEqual(policy["release"], "1.0.0")
        platforms = policy["platforms"]
        self.assertEqual(set(platforms), {"windows", "linux"})
        install = section(charter, "## Packaging and installation")
        archives = []
        locations = []
        for os_name in ("windows", "linux"):
            platform = platforms[os_name]
            label = os_name.title() + " x64"
            archives.append(f"| {label} | {platform['format']} (`{platform['extension']}`) "
                            f"| {platform['excluded']} |")
            locations.append((label, platform))
        self.assertEqual(rows(install), archives)
        locations.append(("Linux fallback", platforms["linux"]["fallback"]))
        self.assertEqual(rows(section(charter, "### User data locations")), [
            f"| {label} | `{p['worlds']}` | `{p['settings']}` | `{p['shader_cache']}` |"
            for label, p in locations
        ])
        self.assertEqual(policy["install"], "separate-version-directory")
        self.assertIn("Install each version in a separate empty directory outside the user "
                      "data directories.", " ".join(install.split()))
        updates = section(charter, "### Manual updates")
        self.assertEqual(policy["updates"], {
            "mode": "manual", "background": False, "silent": False, "in_place": False,
            "verification": ["SHA-256", "signed provenance", "SBOM attestation"],
        })
        self.assertEqual(" ".join(updates.split("\n\n", 1)[0].split()),
                         "Updates are manual. There are no background checks, downloads or "
                         "silent updates. Never extract an upgrade in place over an existing "
                         "version.")
        for evidence in policy["updates"]["verification"]:
            self.assertIn(evidence, " ".join(updates.split()))
        self.assertEqual(policy["uninstall"], {
            "remove": "install-directory-only", "preserve_saves": True, "preserve_settings": True,
        })
        uninstall = section(charter, "### Uninstall")
        self.assertEqual(" ".join(uninstall.split("\n\n", 1)[0].split()),
                         "Remove only the selected install directory. Uninstall preserves "
                         "player saves, worlds and settings by default.")

    def test_charter(self):
        self.check_charter(self.policy, self.charter)
        for page in ("docs/index.md", "docs/v1-release-candidate-process.md"):
            self.assertIn("](v1-compatibility-charter.md)", read(page))

    def check_archives(self, release):
        assets = verifier.binary_assets(self.policy["release"])
        self.assertEqual(set(assets), set(self.policy["platforms"]))
        self.assertIn('if(WIN32) set(CPACK_GENERATOR "ZIP") else() set(CPACK_GENERATOR "TGZ") '
                      'endif()', " ".join(self.cmake.split()))
        for os_name, expected in (("windows", ("Portable ZIP", ".zip", "Installer")),
                                  ("linux", ("Gzip tarball", ".tar.gz", "AppImage"))):
            platform = self.policy["platforms"][os_name]
            self.assertEqual(tuple(platform[k] for k in ("format", "extension", "excluded")),
                             expected)
            extension = platform["extension"]
            self.assertTrue(assets[os_name]["package"].endswith(extension))
            job = release.split(f"\n  binary-{os_name}:\n", 1)[1]
            job = re.split(r"^  [\w-]+:", job, maxsplit=1, flags=re.M)[0]
            lines = [line.strip() for line in job.splitlines() if not line.lstrip().startswith("#")]
            archive = "build/package/luminumbra-*" + extension
            self.assertIn("-DENABLE_BINARY_RELEASES=ON", job)
            for action in ("attest-build-provenance", "attest-sbom"):
                self.assertTrue(any(line.startswith(f"- uses: actions/{action}@") for line in lines),
                                f"missing {action} for {os_name}")
            self.assertEqual([line for line in lines if line.startswith("subject-path:")],
                             ["subject-path: " + archive] * 2)
            upload = lines.index("name: release-" + os_name)
            self.assertEqual(lines[upload + 1:upload + 6], [
                "path: |", archive, "build/package/" + assets[os_name]["spdx"],
                "build/package/" + assets[os_name]["sums"], "if-no-files-found: error",
            ])
            if os_name == "windows":
                self.assertIn(f"$archive = Get-ChildItem {archive} | Select-Object -First 1", lines)
                self.assertIn("python tools/release/validate_package.py --release $archive.FullName", lines)
                self.assertIn("Get-FileHash -Path $archive.FullName, "
                              "build/package/luminumbra-windows.spdx.json -Algorithm SHA256", job)
            else:
                self.assertIn("python3 tools/release/validate_package.py --release " + archive, lines)
                self.assertIn(f"sha256sum luminumbra-*{extension} luminumbra-linux.spdx.json "
                              "> SHA256SUMS-linux", lines)

    def test_archive_production_and_verification(self):
        self.check_archives(self.release)
        verify = read(".github/workflows/verify-release.yml")
        self.assertRegex(verify, r"(?m)^ +python -I -B tools/release/verify_release\.py --repo ")
        self.assertNotIn("--source-only", verify)
        self.assertIn('REGEX "/worlds/saves(/|$)" EXCLUDE', self.cmake)

    def check_paths(self, config, cache, session):
        save = cpp_function(config, "SystemConfig::DefaultUserSaveRoot()")
        settings = cpp_function(config, "SystemConfig::DefaultUserOverlayPath()")
        world = cpp_function(session, "GameSession::GetWorldSaveDir() const")
        self.assertIn('return GetSaveRootPath() / "worlds/saves" / m_metadata.worldId;', world)
        resolve = cpp_function(cache, "ResolveCacheDirectory(const EnvironmentPaths& paths)")
        env = cpp_function(cache, "EnvironmentPaths ReadEnvironmentPaths()")
        for function in (save, settings):
            self.assertLess(function.index('UserDirectory("XDG_'),
                            function.index('UserDirectory("HOME")'))
        self.assertLess(resolve.index("paths.override_dir"), resolve.index("paths.local_app_data"))
        self.assertLess(resolve.index("paths.xdg_cache_home"), resolve.index("paths.home"))
        self.assertIn('ReadWindowsEnvironmentUtf8(L"LUMINUMBRA_SHADER_CACHE_DIR")', env)
        self.assertIn('Core::ReadEnvironment("LUMINUMBRA_SHADER_CACHE_DIR")', env)
        windows = self.policy["platforms"]["windows"]
        linux = self.policy["platforms"]["linux"]
        for paths, data_var, config_var, cache_field in (
            (windows, "local", "appdata", "local_app_data"),
            (linux, "xdg", "xdg", "xdg_cache_home"),
            (linux["fallback"], "home", "home", "home"),
        ):
            # Reconstruct the return expressions from each environment base and path component.
            for key, variable, function in (("worlds", data_var, save),
                                            ("settings", config_var, settings),
                                            ("shader_cache", cache_field, resolve)):
                spelling = paths[key]
                if key == "worlds":
                    self.assertTrue(spelling.endswith("/worlds/saves"))
                    spelling = spelling.removesuffix("/worlds/saves")
                base, *parts = spelling.split("/")
                suffix = "".join(f' / "{part}"' for part in parts)
                if paths is windows:
                    self.assertRegex(base, r"^%[A-Z]+%$")
                    literal = f'L"{base.strip("%")}"'
                    branch = "#if defined(_WIN32)"
                    reader = "ReadWindowsEnvironmentUtf8"
                else:
                    self.assertRegex(base, r"^\$[A-Z_]+$")
                    literal = f'"{base[1:]}"'
                    branch = "#else"
                    reader = "Core::ReadEnvironment"
                if key == "shader_cache":
                    expression = f"paths.{variable} = {reader}({literal});"
                    self.assertIn(expression, env.split(branch)[1].split("#")[0])
                    self.assertIn(f"return path_from_utf8(*paths.{variable}){suffix};", function)
                else:
                    expression = (f"if (const auto {variable} = UserDirectory({literal}); "
                                  f"!{variable}.empty()) {{ return {variable}{suffix}; }}")
                    self.assertIn(expression, function.split(branch)[1].split("#")[0])

    def test_runtime_paths(self):
        self.check_paths(self.config, self.cache, self.session)
        for target in ("luminumbra_client_main", "luminumbra_server_app", "luminumbra_session_world"):
            self.assertIn(f"target_compile_definitions({target} PRIVATE LUMINUMBRA_PACKAGED_RUNTIME)",
                          self.cmake)
        client = read("src/luminumbra_client/main_client.cpp")
        self.assertIn("if (path_options.save_root.empty()) path_options.save_root = "
                      "SystemConfig::DefaultUserSaveRoot();", " ".join(client.split()))
        self.assertIn("gameSession->SetSaveRootPath(path_options.save_root);", client)
        server = read("src/luminumbra_server/ServerWorldRunner.cpp")
        self.assertIn("const auto save_root = "
                      "luminumbra::core::SystemConfig::DefaultUserSaveRoot();", server)
        self.assertIn("m_session->SetSaveRootPath(save_root);", server)

    def test_policy_drift(self):
        for group, key, value in (("updates", "mode", "automatic"), ("updates", "silent", True),
                                  ("uninstall", "preserve_saves", False)):
            with self.subTest(key=key):
                policy = copy.deepcopy(self.policy)
                policy[group][key] = value
                with self.assertRaises(AssertionError):
                    self.check_charter(policy, self.charter)

    def test_document_drift(self):
        for original, changed in ((".zip", ".msi"), (".tar.gz", ".AppImage"),
                                  ("Updates are manual", "Updates are automatic"),
                                  ("Uninstall preserves", "Uninstall deletes"),
                                  ("$XDG_DATA_HOME", "$XDG_CACHE_HOME")):
            with self.subTest(original=original), self.assertRaises(AssertionError):
                self.check_charter(self.policy, self.charter.replace(original, changed))

    def test_workflow_drift(self):
        for old, new in (("*.zip", "*.msi"), ("*.tar.gz", "*.AppImage")):
            with self.subTest(old=old), self.assertRaises(AssertionError):
                self.check_archives(self.release.replace(old, new))

    def test_runtime_drift(self):
        for config, cache, session in (
            (self.config.replace("LOCALAPPDATA", "APPDATA"), self.cache, self.session),
            (self.config.replace(".config", ".local"), self.cache, self.session),
            (self.config, self.cache.replace("XDG_CACHE_HOME", "XDG_DATA_HOME"), self.session),
            (self.config, self.cache, self.session.replace("worlds/saves", "worlds/user")),
        ):
            with self.assertRaises(AssertionError):
                self.check_paths(config, cache, session)


if __name__ == "__main__":
    unittest.main()
