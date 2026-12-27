#!/usr/bin/env python3
"""Release archive policy regressions for tar and ZIP packages."""

import contextlib
import copy
import hashlib
import io
import json
import re
import stat
import subprocess
import sys
import tarfile
import tempfile
import unittest
import zipfile
from pathlib import Path
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent))
import validate_package as validator


class PackageTests(unittest.TestCase):
    SENTINELS = ("res/shaders/g_buffer.vert", "data/common/albedo_calibration_reference.json",
                 "worlds/atlas/presets/default.json")

    def asset_members(self, root="pkg/"):
        manifest = (Path(__file__).resolve().parents[2] /
                    "config/game-asset-packs.json").read_bytes()
        members = {root + "config/game-asset-packs.json": manifest,
                   root + "tools/assets/acquire.py": b"fixture"}
        for name, pack in json.loads(manifest)["packs"].items():
            if pack["required"]:
                members.update({root + pack["install_dir"] + "/" + item["path"]: b"fixture"
                                for item in pack["files"]})
        members.update({root + name: b"fixture" for name in validator.wildlife_model_paths()})
        return members

    def test_binary_requires_manifest_repair_and_every_runtime_pack_file(self):
        for suffix, extension in ((".tar.gz", ""), (".zip", ".exe")):
            with tempfile.TemporaryDirectory() as temp:
                path = Path(temp) / ("package" + suffix)
                assets = self.asset_members()
                base = {"pkg/bin/luminumbra_client_app" + extension: b"fixture",
                        **{"pkg/" + name: b"fixture" for name in self.SENTINELS}}
                self.make_archive(path, base | assets)
                self.assertEqual(self.run_main(path)[0], 0)
                # Each required member must be checked, including licenses and metadata.
                for missing in assets:
                    with self.subTest(suffix=suffix, missing=missing):
                        self.make_archive(path, base | {name: data for name, data in assets.items()
                                                        if name != missing})
                        rc, output = self.run_main(path)
                        self.assertEqual(rc, 1, output)
                        self.assertIn(missing, output)
                with self.subTest(suffix=suffix, missing="all assets"):
                    self.make_archive(path, base)
                    rc, output = self.run_main(path)
                    self.assertEqual(rc, 1, output)
                    self.assertIn("pkg/config/game-asset-packs.json", output)
                    self.assertIn("pkg/tools/assets/acquire.py", output)

    def test_binary_runtime_layouts(self):
        for suffix, extension in ((".tar.gz", ""), (".zip", ".exe")):
            with tempfile.TemporaryDirectory() as temp:
                path = Path(temp) / ("package" + suffix)
                executables = ["pkg/bin/luminumbra_" + app + "_app" + extension
                               for app in ("client", "server")]
                cases = {
                    "old install": (executables + ["pkg/share/luminumbra/" + name
                                                  for name in self.SENTINELS
                                                  if not name.startswith("data/audio/")], False),
                    "share layout with metadata": (executables + ["pkg/share/luminumbra/" + name
                                                                for name in self.SENTINELS], False),
                    "root install": (executables + ["pkg/" + name for name in self.SENTINELS], True),
                    "split roots": (executables + ["pkg/bin/" + self.SENTINELS[0]] +
                                    ["pkg/" + name for name in self.SENTINELS[1:]], False),
                    "server outside root": ([executables[0], "other/" + executables[1]] +
                                            ["pkg/" + name for name in self.SENTINELS], False),
                    "no wrapper": ([name.removeprefix("pkg/") for name in executables] +
                                   list(self.SENTINELS), True),
                    "client only": ([executables[0]] + ["pkg/" + name for name in self.SENTINELS], True),
                    "server only": ([executables[1]] + ["pkg/" + name for name in self.SENTINELS], True),
                    "mixed case": (executables + ["pkg/" + name.upper() for name in self.SENTINELS],
                                   bool(extension)),
                }
                for missing in self.SENTINELS:
                    cases["missing " + missing] = (
                        executables + ["pkg/" + name for name in self.SENTINELS if name != missing], False)
                for label, (entries, accepted) in cases.items():
                    with self.subTest(suffix=suffix, case=label):
                        assets = self.asset_members("" if label == "no wrapper" else "pkg/")
                        self.make_archive(path, dict.fromkeys(entries, b"fixture") | assets)
                        rc, output = self.run_main(path)
                        self.assertEqual(rc, 0 if accepted else 1, output)
                        if not accepted:
                            self.assertIn("no packaged runtime root", output)

    # Content the game package is taking over. Runtime discovery must not depend on it,
    # or the content could never leave the engine tree.
    GAME_OWNED_PREFIXES = ("data/audio/", "data/common/foliage/", "data/common/creatures/",
                           "data/common/game/",
                           "data/common/structures/", "data/models/", "data/textures/",
                           "data/ui/")

    def test_runtime_sentinels_are_engine_owned(self):
        for sentinel in validator.runtime_sentinels():
            with self.subTest(sentinel=sentinel):
                self.assertFalse(sentinel.startswith(self.GAME_OWNED_PREFIXES), sentinel)

    def test_runtime_sentinels_follow_source_and_refuse_drift(self):
        self.assertEqual(validator.runtime_sentinels(), self.SENTINELS)
        source = (Path(__file__).resolve().parents[2] /
                  "src/luminumbra_client/app/RuntimeRoot.cpp").read_text(encoding="utf-8")
        # Changing both C++ paths changes archive validation without a Python list edit.
        updated = source.replace("res/shaders/g_buffer.vert", "res/shaders/weather_system.frag")
        with patch.object(Path, "read_text", return_value=updated):
            self.assertEqual(validator.runtime_sentinels()[0], "res/shaders/weather_system.frag")
            members = [("pkg/bin/luminumbra_client_app", "file")] + [
                ("pkg/" + name, "file") for name in self.SENTINELS]
            self.assertEqual(len(validator.runtime_layout_errors(members, None)), 1)
        for invalid in ("", source.replace("HasRuntimeAssets", "UnknownDiscovery"),
                        source[:source.index("std::filesystem::path ResolveRuntimeRoot")],
                        source.replace("res/shaders/g_buffer.vert", "../outside"),
                        source.replace("res/shaders/g_buffer.vert", "."),
                        source.replace("res/shaders/g_buffer.vert", ""),
                        source.replace("res/shaders/g_buffer.vert", "other", 1)):
            with self.subTest(source=invalid[:40]), patch.object(Path, "read_text", return_value=invalid):
                with self.assertRaisesRegex(ValueError, "cannot read runtime-root sentinels"):
                    validator.runtime_sentinels()
        with patch.object(Path, "read_text", side_effect=PermissionError("unreadable")):
            with self.assertRaises(PermissionError):
                validator.runtime_sentinels()

    def test_wildlife_models_follow_the_client_table_and_refuse_drift(self):
        repo = Path(__file__).resolve().parents[2]
        paths = validator.wildlife_model_paths()
        self.assertIn("data/models/creatures/grovestrider/grovestrider.lmesh", paths)
        self.assertIn("data/models/creatures/grovestrider/grovestrider.walk.lanim", paths)
        tracked = subprocess.run(["git", "-C", str(repo), "ls-files", "--", *paths],
                                 capture_output=True, text=True, check=True).stdout.split()
        # A file that exists only in one checkout never reaches a package.
        self.assertEqual(sorted(tracked), sorted(paths))
        self.assertIn(validator.WILDLIFE_TABLE, paths)
        self.assertIn("data/common/sim/distant_policy.json", paths)
        table = json.loads((repo / validator.WILDLIFE_TABLE).read_text(encoding="utf-8"))

        def read(change):
            changed = json.loads(json.dumps(table))
            change(changed)
            with patch.object(Path, "read_text", return_value=json.dumps(changed)):
                return validator.wildlife_model_paths()

        model = "grovestrider"
        self.assertIn("data/other.lmesh",
                      read(lambda t: t["models"][model].update(mesh="data/other.lmesh")))
        for message, change in (
                ("needs 'models'", lambda t: t.pop("models")),
                ("'dusk_heron' has no entry", lambda t: t["species"].pop("dusk_heron")),
                ("'dodo' is not a registered", lambda t: t["species"].update(dodo={})),
                ("unknown model", lambda t: t["species"]["dusk_heron"].update(model="none")),
                ("names no coat", lambda t: t["species"]["dusk_heron"].pop("coat")),
                ("no usable 'walk_clip'", lambda t: t["models"][model].pop("walk_clip")),
                ("no usable 'gait'", lambda t: t["models"][model].pop("gait")),
                ("no usable 'mesh'", lambda t: t["models"][model].update(mesh="data/../out"))):
            with self.subTest(message), self.assertRaisesRegex(ValueError, message):
                read(change)

    def test_package_without_the_plant_profiles_is_refused(self):
        # v0.3.3-rc.1 shipped this layout: the profiles were pinned but never packaged.
        assets = self.asset_members()
        manifest_name = "pkg/config/game-asset-packs.json"
        manifest = json.loads(assets[manifest_name])
        prefix = "pkg/" + manifest["packs"]["foliage-profiles"]["install_dir"] + "/"
        profiles = [name for name in assets if name.startswith(prefix)]
        self.assertEqual(len(profiles), 7)
        unstated = copy.deepcopy(manifest)
        del unstated["packs"]["foliage-profiles"]["required"]
        for suffix, extension in ((".tar.gz", ""), (".zip", ".exe")):
            with self.subTest(suffix=suffix), tempfile.TemporaryDirectory() as temp:
                path = Path(temp) / ("package" + suffix)
                base = {"pkg/bin/luminumbra_client_app" + extension: b"fixture",
                        **{"pkg/" + name: b"fixture" for name in self.SENTINELS}}
                self.make_archive(path, base | {name: data for name, data in assets.items()
                                                if name not in profiles})
                rc, output = self.run_main(path)
                self.assertEqual(rc, 1, output)
                for name in profiles:
                    self.assertIn(name + ": missing", output)
                self.make_archive(path, base | assets | {manifest_name: json.dumps(unstated).encode()})
                rc, output = self.run_main(path)
                self.assertEqual(rc, 1, output)
                self.assertIn("foliage-profiles must set required", output)

    def test_pack_manifest_is_bounded_and_validated_without_reading_assets(self):
        good = {"schema": "luminumbra.game.asset-packs.v1", "packs": {
            "one-runtime": {"required": True, "install_dir": "game-assets/one", "files": [{"path": "one.lmesh"}]},
            "two": {"required": True, "install_dir": "game-assets/two", "files": [{"path": "two.ltex"}]},
            "source-runtime": {"required": False, "install_dir": "game-assets/source", "files": [{"path": "source.bin"}]}}}
        bad = [b"", b"{", b"\xff", b" " * (1024 * 1024 + 1), b"[" * 2000,
               [], None, {}, {"schema": "unknown", "packs": good["packs"]},
               {"schema": good["schema"], "packs": []},
               {"schema": good["schema"], "packs": {}},
               {"schema": good["schema"], "packs": {"one-source": {}}}]
        for value in (None, [], {"install_dir": "game-assets/one", "files": []},
                      {"install_dir": "game-assets/one", "files": [None]}):
            bad.append({"schema": good["schema"], "packs": {"one-runtime": value}})
        for field in ("install_dir", "path"):
            for invalid in (None, "", ".", "..", "../outside", "/outside", "C:/outside",
                            "C:outside", "//server/share", "one/../outside", "one//two",
                            "one/./two", "one\\two", "one\x00two"):
                manifest = copy.deepcopy(good)
                target = manifest["packs"]["one-runtime"]
                (target if field == "install_dir" else target["files"][0])[field] = invalid
                bad.append(manifest)
        for suffix in (".tar.gz", ".zip"):
            with tempfile.TemporaryDirectory() as temp:
                path = Path(temp) / ("package" + suffix)
                manifest_name = "pkg/config/game-asset-packs.json"
                members = {"pkg/bin/luminumbra_client_app.exe": b"fixture",
                           **{"pkg/" + name: b"fixture" for name in self.SENTINELS},
                           "pkg/tools/assets/acquire.py": b"fixture",
                           **{"pkg/" + name: b"fixture" for name in validator.wildlife_model_paths()},
                           "pkg/game-assets/one/one.lmesh": b"not parsed or executed",
                           "pkg/game-assets/two/two.ltex": b"not parsed or executed"}
                self.make_archive(path, members | {manifest_name: json.dumps(good).encode()})
                self.assertEqual(self.run_main(path)[0], 0)
                # Every runtime pack is required; source packs are deliberately absent.
                self.make_archive(path, {key: data for key, data in members.items()
                                         if not key.startswith("pkg/game-assets/")} |
                                  {manifest_name: json.dumps(good).encode()})
                rc, output = self.run_main(path)
                self.assertEqual(rc, 1)
                self.assertIn("pkg/game-assets/one/one.lmesh", output)
                self.assertIn("pkg/game-assets/two/two.ltex", output)
                for value in bad:
                    with self.subTest(suffix=suffix, manifest=repr(value)[:100]):
                        payload = value if isinstance(value, bytes) else json.dumps(value).encode()
                        self.make_archive(path, members | {manifest_name: payload})
                        rc, output = self.run_main(path)
                        self.assertEqual(rc, 1, output)
                        self.assertIn("invalid packaged asset manifest", output)
                self.make_archive(path, members | {manifest_name: json.dumps(good).encode()})
                with patch.object(validator, "manifest_paths", side_effect=PermissionError("unreadable")):
                    rc, output = self.run_main(path)
                    self.assertEqual(rc, 1)
                    self.assertIn("unreadable", output)

    def test_manifest_size_is_checked_before_read_and_partial_reads_are_refused(self):
        manifest = b'{"schema":"luminumbra.game.asset-packs.v1","packs":' \
                   b'{"test":{"required":true,"install_dir":"game-assets/test","files":[{"path":"test"}]}}}'
        with tempfile.TemporaryDirectory() as temp:
            for suffix in (".zip", ".tar.gz"):
                with self.subTest(suffix=suffix):
                    path = Path(temp) / ("manifest" + suffix)
                    name = "config/game-asset-packs.json"
                    self.make_archive(path, {name: manifest + b" " * (1024 * 1024 - len(manifest))})
                    with validator.open_archive(path) as archive:
                        zipped = isinstance(archive, zipfile.ZipFile)
                        member = archive.infolist()[0] if zipped else archive.getmembers()[0]
                        self.assertEqual(validator.manifest_paths(archive, member)[0].as_posix(),
                                         "game-assets/test/test")
                        field, reader = ("file_size", "open") if zipped else ("size", "extractfile")
                        size = getattr(member, field)
                        setattr(member, field, size + 1)
                        with patch.object(archive, reader, side_effect=AssertionError("must not read")):
                            with self.assertRaisesRegex(ValueError, "at most 1 MiB"):
                                validator.manifest_paths(archive, member)
                        setattr(member, field, size)
                        with patch.object(archive, reader, return_value=io.BytesIO(manifest)):
                            with self.assertRaisesRegex(ValueError, "size mismatch"):
                                validator.manifest_paths(archive, member)

    def test_asset_members_must_share_the_discovered_runtime_root(self):
        for suffix in (".tar.gz", ".zip"):
            with tempfile.TemporaryDirectory() as temp:
                path = Path(temp) / ("package" + suffix)
                base = {"pkg/bin/luminumbra_client_app.exe": b"fixture",
                        **{"pkg/" + name: b"fixture" for name in self.SENTINELS}}
                for prefix in ("other/", "pkg/share/luminumbra/", "pkg/bin/"):
                    with self.subTest(suffix=suffix, prefix=prefix):
                        self.make_archive(path, base | self.asset_members(prefix))
                        self.assertEqual(self.run_main(path)[0], 1)
                # A complete outer root cannot hide an incomplete nearer root.
                nearer = {"pkg/bin/" + name: b"fixture" for name in self.SENTINELS}
                self.make_archive(path, base | self.asset_members() | nearer)
                self.assertEqual(self.run_main(path)[0], 1)
                # Case folding applies only to Windows package lookups.
                self.make_archive(path, base | self.asset_members() |
                                  {"pkg/CONFIG/game-asset-packs.json": b"invalid lookalike"})
                self.assertEqual(self.run_main(path)[0], 1)
                base["pkg/bin/luminumbra_client_app"] = base.pop("pkg/bin/luminumbra_client_app.exe")
                self.make_archive(path, base | self.asset_members() |
                                  {"pkg/CONFIG/game-asset-packs.json": b"invalid lookalike"})
                self.assertEqual(self.run_main(path)[0], 0)

    def test_runtime_paths_and_member_types(self):
        for suffix in (".tar.gz", ".zip"):
            with tempfile.TemporaryDirectory() as temp:
                path = Path(temp) / ("package" + suffix)
                valid = ["pkg/bin/luminumbra_client_app.exe", "pkg/bin/luminumbra_server_app.exe"] + [
                    "pkg/" + name for name in self.SENTINELS] + list(self.asset_members())
                for separator in ("/", "\\"):
                    for label, transform in (("identity", lambda name: name),
                                             ("dot", lambda name: "./" + name),
                                             ("backslash", lambda name: name.replace("/", "\\")),
                                             ("upper", lambda name: name.upper())):
                        with self.subTest(suffix=suffix, separator=separator, transform=label), \
                                patch.object(zipfile.os, "sep", separator):
                            self.make_archive(path, {transform(name): self.member_payload(name) for name in valid})
                            if suffix == ".zip" and separator == "\\" and label == "backslash":
                                with validator.open_archive(path) as archive:
                                    member = next(item for item in archive.infolist()
                                                  if item.orig_filename.endswith("game-asset-packs.json"))
                                    # Exercise the real Windows index mismatch: raw-name reads fail,
                                    # while the normalized name and the retained ZipInfo both work.
                                    with self.assertRaises(KeyError):
                                        archive.getinfo(member.orig_filename)
                                    self.assertIs(archive.getinfo(member.filename), member)
                                    self.assertTrue(validator.manifest_paths(archive, member))
                            code, output = self.run_main(path)
                            self.assertEqual(code, 0, output)
                self.make_archive(path, valid + ["pkg/DATA/common/albedo_calibration_reference.json"])
                self.assertEqual(self.run_main(path)[0], 1)
                for invalid in ("../pkg/bin/luminumbra_client_app.exe",
                                "/pkg/bin/luminumbra_client_app.exe",
                                "C:/pkg/bin/luminumbra_client_app.exe",
                                "C:pkg/bin/luminumbra_client_app.exe",
                                "//server/share/bin/luminumbra_client_app.exe"):
                    self.make_archive(path, valid + [invalid])
                    self.assertEqual(self.run_main(path)[0], 1, invalid)
                # A directory, link, special entry or duplicate cannot stand in for
                # a regular sentinel, executable or one of their parent directories.
                asset_targets = list(self.asset_members())[:3]
                for target in (valid[0], *valid[2:5], *asset_targets, "pkg/data", "pkg/game-assets"):
                    for kind in ("dir", "link", "special", "duplicate", "file-directory", "link-directory"):
                        with self.subTest(suffix=suffix, target=target, kind=kind):
                            members = [name for name in valid if name != target or kind == "duplicate"]
                            self.make_archive(path, members)
                            if suffix == ".zip":
                                with zipfile.ZipFile(path, "a") as archive:
                                    directory = kind in ("dir", "file-directory", "link-directory")
                                    member = zipfile.ZipInfo(target + ("/" if directory else ""))
                                    member.create_system = 3
                                    member.external_attr = {"dir": stat.S_IFDIR, "link": stat.S_IFLNK,
                                                            "special": stat.S_IFIFO,
                                                            "file-directory": stat.S_IFREG,
                                                            "link-directory": stat.S_IFLNK,
                                                            "duplicate": stat.S_IFREG}[kind] << 16
                                    # Parent duplicates need two entries to be ambiguous too.
                                    if kind == "duplicate" and target not in valid:
                                        archive.writestr(member, b"")
                                    if kind == "duplicate":
                                        with self.assertWarns(UserWarning):
                                            archive.writestr(member, b"")
                                    else:
                                        archive.writestr(member, b"")
                            else:
                                # Tar append is unavailable for gzip, so rewrite this fixture.
                                with tarfile.open(path, "w:gz") as archive:
                                    for name in members:
                                        payload = self.member_payload(name)
                                        fixture = tarfile.TarInfo(name)
                                        fixture.size = len(payload)
                                        archive.addfile(fixture, io.BytesIO(payload))
                                    member = tarfile.TarInfo(target)
                                    member.type = {"dir": tarfile.DIRTYPE, "link": tarfile.SYMTYPE,
                                                   "special": tarfile.FIFOTYPE,
                                                   "file-directory": tarfile.DIRTYPE,
                                                   "link-directory": tarfile.SYMTYPE,
                                                   "duplicate": tarfile.REGTYPE}[kind]
                                    member.linkname = "outside"
                                    if kind == "duplicate" and target not in valid:
                                        archive.addfile(member)
                                    archive.addfile(member)
                            expected = 0 if target in ("pkg/data", "pkg/game-assets") and (kind == "dir" or
                                            suffix == ".tar.gz" and kind == "file-directory") else 1
                            self.assertEqual(self.run_main(path)[0], expected)

    def test_cmake_runtime_install_keeps_metadata_and_omits_private_directories(self):
        root = Path(__file__).resolve().parents[2]
        cmake = (root / "CMakeLists.txt").read_text(encoding="utf-8")
        install = re.search(r"  install\(DIRECTORY data res worlds\b.*?\)\n", cmake, re.DOTALL)
        self.assertIsNotNone(install)
        with tempfile.TemporaryDirectory() as temp:
            source, build, stage = (Path(temp) / name for name in ("source", "build", "stage"))
            kept = (self.SENTINELS + validator.wildlife_model_paths() +
                    ("data/audio/sfx_main.bank.json", "data/audioX/keep.json",
                     "res/audioX/keep.json", "res/captures.json"))
            omitted = ("res/audio/private.bank", "captures/frame.json", "data/captures/frame.json")
            for name in kept + omitted:
                destination = source / name
                destination.parent.mkdir(parents=True, exist_ok=True)
                destination.write_text("fixture", encoding="utf-8")
            (source / "CMakeLists.txt").write_text(
                "cmake_minimum_required(VERSION 3.20)\nproject(RuntimeLayout LANGUAGES NONE)\n" +
                install[0] + "\n", encoding="utf-8")
            for command in (["cmake", "-S", str(source), "-B", str(build)],
                            ["cmake", "--install", str(build), "--prefix", str(stage)]):
                result = subprocess.run(command, capture_output=True, text=True)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            for name in kept:
                self.assertTrue((stage / name).is_file(), name)
            for name in omitted:
                self.assertFalse((stage / name).exists(), name)

    def test_cmake_game_asset_install_matches_manifest_and_refuses_partial_packs(self):
        root = Path(__file__).resolve().parents[2]
        cmake = (root / "CMakeLists.txt").read_text(encoding="utf-8")
        verify = re.search(r"\nif\(ENABLE_BINARY_RELEASES\)\n  # Verify.*?\nendif\(\)", cmake, re.DOTALL)
        self.assertIsNotNone(verify)
        self.assertLess(verify.start(), cmake.index("add_subdirectory(vendor)"))
        installs = []
        for source, destination in (("config/game-asset-packs.json", "config"),
                                    ("tools/assets/acquire.py", "tools/assets")):
            rule = re.search(r"  install\(FILES " + re.escape(source) + r" DESTINATION " +
                             re.escape(destination) + r"\)", cmake)
            self.assertIsNotNone(rule, source)
            installs.append(rule[0])
        pack_install = re.search(r"  foreach\(_binary_asset_file IN LISTS _binary_asset_files\).*?"
                                 r"  endforeach\(\)", cmake, re.DOTALL)
        self.assertIsNotNone(pack_install)
        self.assertNotIn("OPTIONAL", pack_install[0])
        with tempfile.TemporaryDirectory() as temp:
            source, build, stage = (Path(temp) / name for name in ("source", "build", "stage"))
            members = self.asset_members("")
            members["tools/assets/acquire.py"] = (root / "tools/assets/acquire.py").read_bytes()
            manifest_path = "config/game-asset-packs.json"
            manifest = json.loads(members[manifest_path])
            members["game-assets/additional/other.bin"] = b"fixture"
            manifest["packs"]["additional"] = {
                "required": True, "version": "1.0.0", "install_dir": "game-assets/additional",
                "archive": manifest["packs"]["foliage-profiles"]["archive"],
                "files": [{"path": "other.bin"}]}
            manifest["packs"]["optional"] = dict(
                manifest["packs"]["additional"], required=False, install_dir="game-assets/optional")
            runtime_paths = []
            for name, pack in manifest["packs"].items():
                if pack["required"]:
                    for item in pack["files"]:
                        relative = pack["install_dir"] + "/" + item["path"]
                        runtime_paths.append(relative)
                        item["size"] = len(members[relative])
                        item["sha256"] = hashlib.sha256(members[relative]).hexdigest()
            members[manifest_path] = json.dumps(manifest).encode()
            for name, payload in members.items():
                destination = source / name
                destination.parent.mkdir(parents=True, exist_ok=True)
                destination.write_bytes(payload)
            extra = source / Path(runtime_paths[0]).parent / "unlisted.txt"
            extra.write_text("excluded", encoding="utf-8")
            optional = source / "game-assets/optional/other.bin"
            optional.parent.mkdir()
            optional.write_bytes(b"fixture")
            (source / "CMakeLists.txt").write_text(
                "cmake_minimum_required(VERSION 3.20)\nproject(GameAssetInstall LANGUAGES NONE)\n"
                "option(ENABLE_BINARY_RELEASES \"Binary packages\" ON)\n" + verify[0] + "\n" +
                "\n".join(installs) + "\n" + pack_install[0] + "\n", encoding="utf-8")

            def configure(enabled=True):
                return subprocess.run(["cmake", "-S", str(source), "-B", str(build),
                                       "-DENABLE_BINARY_RELEASES=" + ("ON" if enabled else "OFF")],
                                      capture_output=True, text=True)

            result = configure()
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            result = subprocess.run(["cmake", "--install", str(build), "--prefix", str(stage)],
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            # This pins the installed directory and every file to the real manifest.
            # The animals install with the rest of data/, which this project omits.
            for name in members.keys() - set(validator.wildlife_model_paths()):
                self.assertEqual((stage / name).read_bytes(), members[name], name)
            self.assertFalse((stage / extra.relative_to(source)).exists())
            self.assertFalse((stage / "game-assets/optional").exists())
            result = subprocess.run([sys.executable, "-I", "-B", "tools/assets/acquire.py",
                                     "--offline", "--repair"], cwd=stage, capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual([line.split()[1] for line in result.stdout.splitlines()],
                             [name for name, pack in manifest["packs"].items() if pack["required"]])
            for name in (runtime_paths[0], runtime_paths[-1]):
                target = source / name
                original = target.read_bytes()
                for mutation in (None, b"", b"corrupt"):
                    with self.subTest(path=name, mutation=mutation):
                        if mutation is None:
                            target.unlink()
                        else:
                            target.write_bytes(mutation)
                        result = configure()
                        self.assertNotEqual(result.returncode, 0)
                        self.assertIn("tools/assets/acquire.py", result.stderr)
                        self.assertEqual(configure(enabled=False).returncode, 0)
                        target.write_bytes(original)
                target.unlink()
                target.mkdir()
                result = configure()
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("Missing game asset", result.stderr)
                target.rmdir()
                target.write_bytes(original)
            # Symlink creation is optional on Windows; refusal is always checked
            # with archive metadata above, without requiring host privileges.
            target = source / runtime_paths[0]
            original = target.read_bytes()
            target.unlink()
            try:
                target.symlink_to(extra)
            except OSError:
                self.assertEqual(sys.platform, "win32")
            else:
                result = configure()
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("Redirected game asset", result.stderr)
                target.unlink()
            target.write_bytes(original)
            for field in ("install_dir", "path"):
                for mutation in ("../outside", "/outside", "C:/outside", "bad//path", "."):
                    with self.subTest(field=field, path=mutation):
                        changed = copy.deepcopy(manifest)
                        pack = changed["packs"]["foliage-profiles"]
                        (pack if field == "install_dir" else pack["files"][0])[field] = mutation
                        (source / manifest_path).write_text(json.dumps(changed), encoding="utf-8")
                        result = configure()
                        self.assertNotEqual(result.returncode, 0)
                        self.assertIn("Invalid runtime asset path", result.stderr)
            changed = copy.deepcopy(manifest)
            for value in (None, "true", 1):
                changed["packs"]["foliage-profiles"].pop("required", None)
                if value is not None:
                    changed["packs"]["foliage-profiles"]["required"] = value
                (source / manifest_path).write_text(json.dumps(changed), encoding="utf-8")
                result = configure()
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("foliage-profiles must set required", " ".join(result.stderr.split()))
            for packs in ({}, {"test": {"required": False}},
                          {"test": {"required": True, "install_dir": "game-assets/test", "files": []}}):
                changed = {"schema": manifest["schema"], "packs": packs}
                (source / manifest_path).write_text(json.dumps(changed), encoding="utf-8")
                result = configure()
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("tools/assets/acquire.py", result.stderr)
            changed = {"schema": "unknown", "packs": manifest["packs"]}
            (source / manifest_path).write_text(json.dumps(changed), encoding="utf-8")
            result = configure()
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("Unsupported game asset manifest", result.stderr)

    def test_release_packages_must_carry_the_sounds_and_ordinary_ones_need_not(self):
        root = Path(__file__).resolve().parents[2]
        packs = json.loads((root / "config/game-asset-packs.json").read_text(encoding="utf-8"))["packs"]
        # The default install leaves the sounds out; a release package may not.
        self.assertIs(packs["sounds"]["required"], False)
        self.assertIs(packs["sounds"]["release"], True)
        sounds = {"pkg/" + packs["sounds"]["install_dir"] + "/" + item["path"]: b"fixture"
                  for item in packs["sounds"]["files"]}
        self.assertGreater(len(sounds), 100)
        for suffix, extension in ((".tar.gz", ""), (".zip", ".exe")):
            with tempfile.TemporaryDirectory() as temp:
                path = Path(temp) / ("package" + suffix)
                base = {"pkg/bin/luminumbra_client_app" + extension: b"fixture",
                        **{"pkg/" + name: b"fixture" for name in self.SENTINELS},
                        **self.asset_members()}
                self.make_archive(path, base)
                self.assertEqual(self.run_main(path)[0], 0)
                rc, output = self.run_main("--release", path)
                self.assertEqual(rc, 1, output)
                self.assertEqual(output.count("missing or non-regular required package member"),
                                 len(sounds))
                complete = base | sounds
                self.make_archive(path, complete)
                self.assertEqual(self.run_main("--release", path)[0], 0)
                self.assertEqual(self.run_main(path)[0], 0)
                self.assert_plant_and_mesh_required(path, complete, packs["foliage-profiles"],
                                                    "--release")
                # One missing recording is enough to fail the release check.
                missing = sorted(sounds)[len(sounds) // 2]
                self.make_archive(path, base | {name: data for name, data in sounds.items()
                                                if name != missing})
                rc, output = self.run_main("--release", path)
                self.assertEqual(rc, 1, output)
                self.assertIn(missing, output)

    def test_the_release_marker_must_be_a_boolean(self):
        manifest = {"schema": "luminumbra.game.asset-packs.v1", "packs": {
            "a": {"required": True, "install_dir": "game-assets/a", "files": [{"path": "a.bin"}]},
            "b": {"required": False, "release": "yes", "install_dir": "game-assets/b",
                  "files": [{"path": "b.bin"}]}}}
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "package.tar.gz"
            self.make_archive(path, {"pkg/config/game-asset-packs.json": json.dumps(manifest).encode(),
                                     "pkg/bin/luminumbra_client_app": b"fixture",
                                     **{"pkg/" + name: b"fixture" for name in self.SENTINELS}})
            rc, output = self.run_main("--release", path)
            self.assertEqual(rc, 1, output)
            self.assertIn("b must set release", output)

    def test_cmake_ships_release_packs_only_when_asked(self):
        root = Path(__file__).resolve().parents[2]
        cmake = (root / "CMakeLists.txt").read_text(encoding="utf-8")
        verify = re.search(r"\nif\(ENABLE_BINARY_RELEASES\)\n  # Verify.*?\nendif\(\)", cmake, re.DOTALL)[0]
        self.assertRegex(cmake, r'option\(LUMINUMBRA_PACKAGE_RELEASE_PACKS "[^"]+" OFF\)')

        def pack(directory, release):
            entry = {"required": release is None, "version": "1.0.0", "install_dir": directory,
                     "files": [{"path": "a.bin", "size": 7,
                                "sha256": hashlib.sha256(b"fixture").hexdigest()}]}
            if release is not None:
                entry["release"] = release
            return entry

        def configure(source, *options):
            return subprocess.run(["cmake", "-S", str(source), "-B", str(source / "build"),
                                   "-DENABLE_BINARY_RELEASES=ON", *options],
                                  capture_output=True, text=True)

        with tempfile.TemporaryDirectory() as temp:
            source = Path(temp)
            (source / "CMakeLists.txt").write_text(
                "cmake_minimum_required(VERSION 3.20)\nproject(ReleasePacks LANGUAGES NONE)\n"
                'option(LUMINUMBRA_PACKAGE_RELEASE_PACKS "x" OFF)\n' + verify + "\n",
                encoding="utf-8")
            (source / "config").mkdir()
            (source / "game-assets/core").mkdir(parents=True)
            (source / "game-assets/core/a.bin").write_bytes(b"fixture")

            def write(extra):
                manifest = {"schema": "luminumbra.game.asset-packs.v1",
                            "packs": {"core": pack("game-assets/core", None), **extra}}
                (source / "config/game-asset-packs.json").write_text(json.dumps(manifest), encoding="utf-8")

            # The release pack is absent from disk: ordinary builds do not look for it.
            write({"extra": dict(pack("game-assets/extra", True), required=False)})
            result = configure(source)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            result = configure(source, "-DLUMINUMBRA_PACKAGE_RELEASE_PACKS=ON")
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("Missing game asset: game-assets/extra/a.bin", result.stdout + result.stderr)
            # A pack that is neither required nor marked release stays out of every package.
            write({"extra": dict(pack("game-assets/extra", False), required=False)})
            self.assertEqual(configure(source, "-DLUMINUMBRA_PACKAGE_RELEASE_PACKS=ON").returncode, 0)
            write({"extra": dict(pack("game-assets/extra", "yes"), required=False)})
            result = configure(source)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("must set release to true or false", result.stdout + result.stderr)
            (source / "game-assets/extra").mkdir()
            (source / "game-assets/extra/a.bin").write_bytes(b"fixture")
            write({"extra": dict(pack("game-assets/extra", True), required=False)})
            self.assertEqual(configure(source, "-DLUMINUMBRA_PACKAGE_RELEASE_PACKS=ON").returncode, 0)

    def test_only_the_release_workflow_packs_the_release_packs(self):
        root = Path(__file__).resolve().parents[2]
        workflows = root / ".github/workflows"
        release = (workflows / "release.yml").read_text(encoding="utf-8")
        for platform in ("linux", "windows"):
            job = re.search(r"\n  binary-" + platform + r":\n(.*?)(?=\n  [a-z][\w-]*:|\Z)",
                            release, re.DOTALL)[1]
            self.assertRegex(job, r"tools/assets/acquire\.py --release\b")
            self.assertIn("-DLUMINUMBRA_PACKAGE_RELEASE_PACKS=ON", job)
            self.assertRegex(job, r"tools/release/validate_package\.py --release ")
        for name in ("ci.yml", "windows-build.yml", "native-smoke.yml", "release-records.yml"):
            text = (workflows / name).read_text(encoding="utf-8")
            self.assertNotIn("--release", text.replace("--release-", ""), name)
            self.assertNotIn("LUMINUMBRA_PACKAGE_RELEASE_PACKS", text, name)

    def test_pipeline_registers_and_runs_archive_validation_for_both_platforms(self):
        root = Path(__file__).resolve().parents[2]
        workflow = (root / ".github/workflows/release.yml").read_text(encoding="utf-8")
        for platform, suffix in (("linux", ".tar.gz"), ("windows", ".zip")):
            # Split at a sibling job, keeping the nested steps in this job.
            job = re.search(r"\n  binary-" + platform + r":\n(.*?)(?=\n  [a-z][\w-]*:|\Z)",
                            workflow, re.DOTALL)[1]
            self.assertLess(job.index("--target package"), job.index("tools/release/validate_package.py"))
            self.assertLess(job.index("tools/release/validate_package.py"), job.index("actions/attest-"))
            self.assertIn(suffix, job)
            acquire = "python" + ("3" if platform == "linux" else "") + " -I -B tools/assets/acquire.py"
            self.assertLess(job.index(acquire), job.index("cmake -S ."))
            if platform == "windows":
                self.assertIn("if ($LASTEXITCODE -ne 0) { throw 'Game asset acquisition failed' }", job)
        for filename, interpreter, build in (("ci.yml", "python3", "package-linux"),
                                              ("windows-build.yml", "python", "package-windows")):
            text = (root / ".github/workflows" / filename).read_text(encoding="utf-8")
            match = re.search(r"      - name: Validate dormant and enabled .*?packaging\n(.*?)(?=\n      -|\Z)",
                              text, re.DOTALL)
            step = match[1]
            acquire = interpreter + " -I -B tools/assets/acquire.py"
            if acquire in step:
                self.assertLess(step.index(acquire), step.index("cmake -S . -B build/" + build))
                self.assertNotIn("--root", step[step.index(acquire):].splitlines()[0])
            else:
                # Jobs that run steps inside the toolchain image acquire on the host in
                # the step right before packaging, under the same condition.
                previous = text[:match.start()].rsplit("\n      - name: ", 1)[1]
                self.assertTrue(previous.startswith("Acquire runtime assets for packaging\n"), previous)
                self.assertEqual(re.search(r"\n        if: (.*)", previous)[1],
                                 re.search(r"^        if: (.*)", step, re.MULTILINE)[1])
                self.assertNotIn("--root", previous[previous.index(acquire):].splitlines()[0])
        self.assertIn('"tools/release/test_validate_package.py",',
                      (root / "tools/ci/ci_paths.py").read_text(encoding="utf-8"))
        cmake = (root / "test/CMakeLists.txt").read_text(encoding="utf-8")
        self.assertRegex(cmake, r"add_test\(NAME ReleasePackageRuntimeLayout\s+"
                         r'COMMAND "\$\{Python3_EXECUTABLE\}" -I -B '
                         r"\$\{CMAKE_SOURCE_DIR\}/tools/release/test_validate_package.py\)")

    def assert_plant_and_mesh_required(self, path, members, foliage, *flags):
        species = "pkg/" + foliage["install_dir"] + "/data/common/foliage/species/"
        for missing in ("pkg/data/models/creatures/grovestrider/grovestrider.lmesh",
                        species + "oak.json", species + "wheat.json"):
            with self.subTest(archive=path.name, flags=flags, missing=missing):
                incomplete = members.copy()
                del incomplete[missing]
                self.make_archive(path, incomplete)
                rc, output = self.run_main(*flags, path)
                self.assertEqual(rc, 1, output)
                self.assertIn(missing + ": missing or non-regular required package member", output)

    def test_packaged_file_list_carries_six_plants_and_animal_meshes(self):
        root = Path(__file__).resolve().parents[2]
        cmake = (root / "CMakeLists.txt").read_text(encoding="utf-8")
        install = re.search(r"  install\(DIRECTORY data res worlds\b.*?\)\n", cmake, re.DOTALL)
        self.assertIsNotNone(install)
        excludes = [re.compile(pattern)
                    for pattern in re.findall(r'REGEX "([^"]+)" EXCLUDE', install[0])]
        self.assertTrue(excludes)

        manifest_bytes = (root / "config/game-asset-packs.json").read_bytes()
        manifest = json.loads(manifest_bytes)
        foliage = manifest["packs"]["foliage-profiles"]
        self.assertIs(foliage["required"], True)
        plant_files = {foliage["install_dir"] + "/" + item["path"] for item in foliage["files"]}
        expected_plants = {
            foliage["install_dir"] + "/data/common/foliage/scatter_set.json",
            *(f"{foliage['install_dir']}/data/common/foliage/species/{name}.json"
              for name in ("frostberry", "maize", "moonpetal", "oak", "sungourd", "wheat")),
        }
        self.assertEqual(plant_files, expected_plants)

        data_manifest = (root / "cmake/runtime_data_manifest.cmake").read_text(encoding="utf-8")
        wildlife_files = set(validator.wildlife_model_paths())
        self.assertIn("data/models/creatures/grovestrider/grovestrider.lmesh", wildlife_files)
        for relative in sorted(wildlife_files):
            self.assertTrue((root / relative).is_file(), relative)
            self.assertIn(f'"{relative.removeprefix("data/")}"', data_manifest)
            # CMake's DIRECTORY REGEX matches against the full source path.
            full = "/" + relative
            self.assertFalse(any(rule.search(full) for rule in excludes),
                             f"{relative} excluded by CMake install rule")

        packaged = {
            "pkg/config/game-asset-packs.json": manifest_bytes,
            "pkg/tools/assets/acquire.py": b"fixture",
            **{"pkg/" + name: b"fixture" for name in self.SENTINELS},
            **{"pkg/" + name: b"fixture" for name in plant_files},
            **{"pkg/" + name: b"fixture" for name in wildlife_files},
        }
        with tempfile.TemporaryDirectory() as temp:
            for suffix, extension in ((".tar.gz", ""), (".zip", ".exe")):
                path = Path(temp) / ("package" + suffix)
                members = packaged | {"pkg/bin/luminumbra_client_app" + extension: b"fixture",
                                      "pkg/bin/luminumbra_server_app" + extension: b"fixture"}
                self.make_archive(path, members)
                rc, output = self.run_main(path)
                self.assertEqual(rc, 0, output)
                self.assert_plant_and_mesh_required(path, members, foliage)

    def test_empty_source_and_truncated_archives(self):
        with tempfile.TemporaryDirectory() as temp:
            for suffix in (".tar.gz", ".zip"):
                path = Path(temp) / ("package" + suffix)
                self.make_archive(path, [])
                self.assertEqual(self.run_main(path)[0], 0)
                self.make_archive(path, ["pkg/bin/luminumbra_client_app"] +
                                  ["pkg/" + name for name in self.SENTINELS])
                contents = path.read_bytes()
                path.write_bytes(contents[:len(contents) // 2])
                cli = subprocess.run([sys.executable, "-I", "-B", validator.__file__, str(path)],
                                     capture_output=True, text=True)
                self.assertNotEqual(cli.returncode, 0, cli.stdout + cli.stderr)
                self.assertNotIn("PASS", cli.stdout)

    def test_forbidden_rules_and_portable_separators(self):
        paths = ["references", "references/x", "pkg/references", "pkg/references/x"]
        for rule in (".banso", "assets/audio", "res/audio", "vendor/steamworks", "worlds/saves"):
            for prefix in ("", "pkg/", "pkg/nested/"):
                paths.extend((prefix + rule, prefix + rule + "/x"))
        for suffix in ("aac", "flac", "m4a", "mp3", "ogg", "opus", "wav", "wma"):
            paths.extend(("pkg/sound." + suffix, "pkg/sound." + suffix.upper()))
        for name in paths:
            for spelling in (name, name.upper(), name.replace("/", "\\"), name.upper().replace("/", "\\")):
                with self.subTest(name=spelling):
                    self.assertTrue(validator.is_forbidden(spelling))

    def test_recordings_are_allowed_inside_the_sounds_pack_only(self):
        for name in ("game-assets/sounds/1.0.0/clips/body/breath_01.flac",
                     "pkg/game-assets/sounds/1.0.0/clips/fire.mp3",
                     "pkg\\game-assets\\sounds\\1.0.0\\clips\\fire.mp3",
                     "PKG/Game-Assets/Sounds/2.1.0/a/b.wav"):
            self.assertFalse(validator.is_forbidden(name), name)
        for name in ("pkg/game-assets/sounds/1.0.0/clips/fire.wav/../../../../x/y.wav",
                     "pkg/game-assets/other/1.0.0/fire.flac",
                     "pkg/game-assets/sounds-extra/1.0.0/fire.flac",
                     "pkg/game-assets/sounds/fire.flac",
                     "pkg/data/sounds/1.0.0/fire.flac",
                     "a/b/game-assets/sounds/1.0.0/fire.flac",
                     "pkg/res/sounds/fire.ogg",
                     "pkg/game-assets/sounds/1.0.0/res/audio/fire.flac",
                     "pkg/game-assets/sounds/1.0.0/assets/audio/fire.mp3",
                     "pkg/game-assets/sounds/1.0.0/references/x.txt"):
            self.assertTrue(validator.is_forbidden(name), name)

    def test_allowed_lookalikes_and_shader_reference_fixtures(self):
        for name in ("pkg/test/rendering/shader_scenes/references/material.ppm",
                     "test/rendering/shader_scenes/references/material.ppm",
                     "docs/references.md", "pkg/my-references/x", "pkg/referencesX/y",
                     "pkg/assets/audioX/file", "pkg/res/audio.md", "pkg/vendor/steamworks.txt",
                     "pkg/.banso-config", "pkg/sound.wav.txt", "C:/pkg/docs/readme.txt"):
            for spelling in (name, name.replace("/", "\\")):
                with self.subTest(name=spelling):
                    self.assertFalse(validator.is_forbidden(spelling))

    def test_references_ban_applies_at_any_depth(self):
        for name in ("pkg/subdir/references/x", "pkg/a/b/references/", "pkg/a/b/references",
                     "a/b/c/references/x.ppm", "pkg/docs/references/x",
                     "references/test/rendering/shader_scenes/references/x.ppm",
                     "x/y/test/rendering/shader_scenes/references/x.ppm",
                     "pkg/x/test/rendering/shader_scenes/references/x.ppm",
                     "pkg/test/rendering/other/references/x.ppm",
                     "pkg/test/rendering/shader_scenes/references/references/x.ppm",
                     "pkg/test/rendering/shader_scenes/references/sub/references/x.ppm",
                     "pkg/test/rendering/references/x.ppm",
                     "pkg/test/shader_scenes/references/x.ppm"):
            for spelling in (name, name.upper(), name.replace("/", "\\")):
                with self.subTest(name=spelling):
                    self.assertTrue(validator.is_forbidden(spelling))

    def test_shader_fixture_allowance_stays_scoped_to_one_tree(self):
        for name in ("test/rendering/shader_scenes/references",
                     "test/rendering/shader_scenes/references/",
                     "pkg/test/rendering/shader_scenes/references/",
                     "pkg/test/rendering/shader_scenes/references/sub/material.ppm",
                     "pkg/test/rendering/shader_scenes/references_old/x.ppm",
                     "pkg/test/rendering/shader_scenes/referencesX/x.ppm"):
            for spelling in (name, name.upper(), name.replace("/", "\\")):
                with self.subTest(name=spelling):
                    self.assertFalse(validator.is_forbidden(spelling))
        for name in ("pkg/test/rendering/shader_scenes/references/sound.wav",
                     "pkg/test/rendering/shader_scenes/references/.banso/state"):
            with self.subTest(name=name):
                self.assertTrue(validator.is_forbidden(name))

    def member_payload(self, name):
        if name == "pkg/config/game-asset-packs.json":
            return (Path(__file__).resolve().parents[2] / "config/game-asset-packs.json").read_bytes()
        return b"fixture"

    def make_archive(self, path, entries):
        payloads = (entries.items() if isinstance(entries, dict) else
                    ((name, self.member_payload(name)) for name in entries))
        if path.suffix == ".zip":
            with zipfile.ZipFile(path, "w") as archive:
                for name, payload in payloads:
                    # ZipInfo's constructor replaces os.sep on Windows. Preserve
                    # the exact metadata spelling, including hostile backslashes.
                    member = zipfile.ZipInfo()
                    member.filename = name
                    archive.writestr(member, payload)
        else:
            with tarfile.open(path, "w:gz") as archive:
                for name, payload in payloads:
                    member = tarfile.TarInfo(name)
                    member.size = len(payload)
                    archive.addfile(member, io.BytesIO(payload))

    def run_main(self, *paths):
        output = io.StringIO()
        with patch.object(sys, "argv", [validator.__file__, *map(str, paths)]), contextlib.redirect_stdout(output):
            result = validator.main()
        return result, output.getvalue()

    def test_fixture_preserves_archive_member_spelling(self):
        members = ["pkg/sound.WAV", "pkg\\sound.WAV"]
        with tempfile.TemporaryDirectory() as temp:
            for separator in ("/", "\\"):
                for suffix in (".tar.gz", ".zip"):
                    with self.subTest(separator=separator, suffix=suffix):
                        path = Path(temp) / ("package" + suffix)
                        with patch.object(zipfile.os, "sep", separator):
                            self.make_archive(path, members)
                            # Reading under a backslash separator replays Windows,
                            # where ZipInfo rewrites .filename on every host read.
                            self.assertEqual(validator.names(path), members)

    def assert_nul_member_refused(self, names):
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "package.zip"
            for name in names:
                for separator in ("/", "\\"):
                    with self.subTest(name=name, separator=separator), patch.object(zipfile.os, "sep", separator):
                        self.make_archive(path, [name])
                        with validator.open_archive(path) as archive:
                            member = archive.infolist()[0]
                            self.assertEqual(member.orig_filename, name)
                            self.assertEqual(member.filename, name.split("\x00")[0].replace(separator, "/"))
                        code, output = self.run_main(path)
                        self.assertEqual(code, 1, output)
                        self.assertIn("NUL in package entry", output)
                        self.assertNotIn("PASS", output)

    def test_nul_in_forbidden_extension_is_refused(self):
        self.assert_nul_member_refused(("pkg/sound.wav\x00.txt", "pkg\\sound.WAV\x00.txt",
                                        "pkg/readme\x00.txt", "\x00readme", "pkg/readme\x00"))

    def test_nul_in_forbidden_path_is_refused(self):
        self.assert_nul_member_refused(("pkg/.banso\x00suffix", "pkg\\references\x00suffix",
                                        "pkg/assets/audio\x00suffix", "pkg/res/audio\x00suffix",
                                        "pkg/vendor/steamworks\x00suffix", "pkg/dir\x00suffix/"))

    def test_main_and_cli_real_archives_and_multiple_inputs(self):
        with tempfile.TemporaryDirectory() as temp:
            paths = [Path(temp) / "source.tar.gz", Path(temp) / "package.zip"]
            clean = ["pkg/docs/readme.txt", "pkg/test/rendering/shader_scenes/references/material.ppm"]
            offenders = ["pkg/references/old.ppm", "pkg/.banso/state", "pkg\\sound.WAV"]
            for path in paths:
                self.make_archive(path, clean)
            for selected in ([paths[0]], [paths[1]], paths):
                with self.subTest(selected=selected):
                    rc, output = self.run_main(*selected)
                    self.assertEqual(rc, 0)
                    self.assertIn("PASS", output)
                    cli = subprocess.run([sys.executable, "-I", "-B", validator.__file__, *map(str, selected)],
                                         capture_output=True, text=True)
                    self.assertEqual(cli.returncode, 0, cli.stderr)
                    self.assertIn("PASS", cli.stdout)
            for index, path in enumerate(paths):
                # ZIP supports backslash member names; the policy normalizes them for either format.
                self.make_archive(path, clean + offenders)
                rc, output = self.run_main(path)
                self.assertEqual(rc, 1)
                self.assertEqual(output.count("forbidden package entry:"), len(offenders))
                self.assertNotIn("PASS", output)
                cli = subprocess.run([sys.executable, "-I", "-B", validator.__file__, *map(str, paths)],
                                     capture_output=True, text=True)
                self.assertEqual(cli.returncode, 1, cli.stderr)
                self.assertEqual(cli.stdout.count("forbidden package entry:"), (index + 1) * len(offenders))
                for name in offenders:
                    self.assertIn("forbidden package entry: " + name, output)
            rc, output = self.run_main(*paths)
            self.assertEqual(rc, 1)
            self.assertEqual(output.count("forbidden package entry:"), 2 * len(offenders))

    def test_unsupported_archive_still_raises_and_cli_fails(self):
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "unsupported.txt"
            path.write_bytes(b"not an archive")
            with self.assertRaisesRegex(ValueError, "unsupported archive"):
                validator.names(path)
            with self.assertRaisesRegex(ValueError, "unsupported archive"):
                self.run_main(path)
            cli = subprocess.run([sys.executable, "-I", "-B", validator.__file__, str(path)],
                                 capture_output=True, text=True)
            self.assertNotEqual(cli.returncode, 0)
            self.assertIn("unsupported archive", cli.stderr)


if __name__ == "__main__":
    unittest.main()
