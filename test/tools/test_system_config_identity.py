"""Independent stdlib computation of SystemConfig's canonical session identity."""

from collections import Counter
import copy
import json
import math
from pathlib import Path
import re
import struct
import unittest


ROOT = Path(__file__).resolve().parents[2]
SCHEMA = json.loads(
    (ROOT / "src/luminumbra_common/core/ConfigSchema.json").read_text(encoding="utf-8")
)
ENGINE = json.loads((ROOT / "data/common/systems.json").read_text(encoding="utf-8-sig"))
GAME = json.loads((ROOT / "data/common/game/systems.json").read_text(encoding="utf-8"))


def layered(engine, game):
    """The composed game's document: the game's fields over the engine's."""
    result = copy.deepcopy(engine)
    for section in ("sim", "render"):
        for name, entry in game.get(section, {}).items():
            if name.startswith("_"):
                continue
            target = result.setdefault(section, {}).setdefault(name, {"enabled": True})
            target.update({field: value for field, value in entry.items() if field != "params"})
            target.setdefault("params", {}).update(entry.get("params", {}))
    return result


SHIPPED = layered(ENGINE, GAME)

# Added after the slots were frozen: they follow the calendar, and only when set.
LIFETIME_PARAMS = {"ReproLifespanMinTicks", "ReproLifespanMaxTicks", "ReproOldAgePercent",
                   "EcoPredatorHungerGrowth"}
# The game's own animal lives. A bare engine keeps the short compiled ones.
GAME_LIVES = {"ReproMaturityTicks", "ReproCooldownTicks", "ReproLifespanMinTicks",
              "ReproLifespanMaxTicks", "EcoPredatorHungerGrowth"}


def canonical_bytes(document, *, finite_hydrology=True, rain_scale_mm=25,
                    region_work_limit=(1 << 64) - 1, region_hold_ticks=30,
                    region_reduced_shift=1, authority_rules_revision=None, calendar=None,
                    regional_cadence=True):
    if authority_rules_revision is None:
        active = document.get("sim", {}).get("active_regions", {}).get("enabled", True)
        authority_rules_revision = 27 if active else 22
    result = bytearray(b"system-config:v3:" if authority_rules_revision == 3 else b"system-config:v4:")
    for key_id, key in enumerate(SCHEMA["keys"]):
        if key["section"] != "sim" and key["enum"] != "RenderCircadian":
            continue
        entry = document.get(key["section"], {}).get(key["json_name"], {})
        enabled = entry.get("enabled", True)
        # Only these flags gate session simulation; other flags select fallback tuning.
        gates = {"SimHydrologyWeather", "SimWeatherEvents", "SimAetherState",
                 "SimWaterHighRes", "SimActiveRegions"}
        result.extend((key_id, int(enabled if key["enum"] in gates else True)))
        for param_id, param in enumerate(SCHEMA["params"]):
            if param["owner"] != key["enum"] or param["enum"] in LIFETIME_PARAMS:
                continue
            vector = param["type"] == "vec3"
            binary64 = param["owner"] == "SimForaging"
            ticks = param["enum"] in {
                "ReproMaturityTicks", "ReproCooldownTicks", "ReproCourtshipTicks"
            }
            result.extend((param_id, 1 if vector else 2 if binary64 else 3 if ticks else 0))
            value = param["default"]
            if enabled:
                value = entry.get("params", {}).get(param["json_name"], value)
            for component in value if vector else [value]:
                # SystemConfig stores JSON scalar inputs as binary32; ForagingParams
                # widens that resolved value to double, and tick tuning truncates to u32.
                resolved = struct.unpack("<f", struct.pack("<f", component))[0]
                if param["enum"] == "PlantMutationRate" and resolved < 0:
                    resolved = 0.0
                result.extend(struct.pack("<d" if binary64 else "<I" if ticks else "<f",
                                          int(resolved) if ticks else resolved))
    result.extend(struct.pack("<BiQIB", int(finite_hydrology), rain_scale_mm,
                              region_work_limit, region_hold_ticks, region_reduced_shift))
    if authority_rules_revision != 3:
        result.extend(struct.pack("<I", authority_rules_revision))
        # A session without a world/marker uses the legacy presentation calendar
        # when active regions are disabled. Booted sessions supply their calendar.
        if calendar is None:
            active = document.get("sim", {}).get("active_regions", {}).get("enabled", True)
            calendar = (162000, 8, 2, 3, 8) if active else (216000, 8, 1, 2, 8)
        result.extend(b"calendar-epoch:v1:")
        result.extend(struct.pack("<IIIII", *calendar))
        for param_id, param in enumerate(SCHEMA["params"]):
            if param["enum"] not in LIFETIME_PARAMS:
                continue
            key = next(key for key in SCHEMA["keys"] if key["enum"] == param["owner"])
            entry = document.get(key["section"], {}).get(key["json_name"], {})
            value = param["default"]
            if entry.get("enabled", True):
                value = entry.get("params", {}).get(param["json_name"], value)
            resolved = struct.unpack("<f", struct.pack("<f", value))[0]
            if resolved == param["default"]:
                continue
            ticks = param["owner"] == "SimReproduction"
            result.extend(b"lifetimes:v1:")
            result.append(param_id)
            result.extend(struct.pack("<I" if ticks else "<f", int(resolved) if ticks else resolved))
        if (regional_cadence and authority_rules_revision >= 9 and
                document.get("sim", {}).get("active_regions", {}).get("enabled", True)):
            result.extend(b"regional-cadence:v1:")
    return bytes(result)


def identity(document, **session_options):
    value = 14695981039346656037
    for byte in canonical_bytes(document, **session_options):
        value = ((value ^ byte) * 1099511628211) & ((1 << 64) - 1)
    return f"{value:016x}"


def applied_setting_variants():
    """Mirror the effective inputs, independently of the C++ digest literals."""
    def binary32(value):
        return struct.unpack("<f", struct.pack("<f", value))[0]

    for key in SCHEMA["keys"]:
        if key["enum"] in {"SimHydrologyWeather", "SimWeatherEvents", "SimAetherState",
                           "SimWaterHighRes", "SimActiveRegions"}:
            yield key["json_name"], {key["section"]: {key["json_name"]: {"enabled": False}}}
    for param in SCHEMA["params"]:
        key = next(key for key in SCHEMA["keys"] if key["enum"] == param["owner"])
        if key["section"] != "sim" and key["enum"] != "RenderCircadian":
            continue
        value = param["default"]
        # The C++ fixture adds 1.0f to a binary32 default before JSON serialization.
        value = ([binary32(binary32(value[0]) + 1), *value[1:]] if isinstance(value, list)
                 else binary32(binary32(value) + 1))
        yield param["json_name"], {
            key["section"]: {key["json_name"]: {"params": {param["json_name"]: value}}}
        }


class SystemConfigIdentityTest(unittest.TestCase):
    def test_cpp_frozen_setting_vectors_match_independent_encoding(self):
        source = (ROOT / "test/common/SystemConfig_test.cpp").read_text(encoding="utf-8")
        table = source.split("constexpr Vector vectors[]{", 1)[1].split("};", 1)[0]
        rows = re.findall(r'\{"([^"]+)",\s*\{([^}]+)\}\}', table)
        variants = list(applied_setting_variants())
        self.assertEqual(len(rows), len(variants))
        for (name, literals), (expected_name, config) in zip(rows, variants):
            with self.subTest(setting=name):
                self.assertEqual(name, expected_name)
                expected = []
                for regions in (False, True):
                    document = copy.deepcopy(config)
                    document.setdefault("sim", {}).setdefault("active_regions", {})[
                        "enabled"] = regions
                    expected.extend(identity(document, authority_rules_revision=revision)
                                    for revision in (3, 27 if regions else 22))
                self.assertEqual(re.findall(r'"([0-9a-f]{16})"', literals), expected)

    def test_cpp_frozen_session_vectors_match_independent_encoding(self):
        source = (ROOT / "test/common/SystemConfig_test.cpp").read_text(encoding="utf-8")
        table = source.split("constexpr std::array<const char*, 2> expected[]{", 1)[1].split("};", 1)[0]
        expected = []
        for regions in (False, True):
            document = {"sim": {"active_regions": {"enabled": regions}}}
            for options in ({"finite_hydrology": False}, {"rain_scale_mm": 26},
                            {"rain_scale_mm": -(1 << 31)},
                            {"region_work_limit": (1 << 64) - 2},
                            {"region_hold_ticks": 31}, {"region_reduced_shift": 2}):
                expected.extend(identity(document, authority_rules_revision=revision, **options)
                                for revision in (3, 27 if regions else 22))
        self.assertEqual(re.findall(r'"([0-9a-f]{16})"', table), expected)

    def test_the_game_file_changes_only_animal_lives(self):
        game_only = {"sim": {"ecology", "wildlife_foliage", "thirst", "scavenging",
                             "reproduction", "foraging"},
                     "render": {"creature_spawn", "foraging_colony"}}
        keys = {(key["section"], key["json_name"]) for key in SCHEMA["keys"]}
        for section, names in game_only.items():
            named = {name for name in GAME[section] if not name.startswith("_")}
            self.assertEqual(named, names)
            self.assertFalse(names & ENGINE[section].keys())
            for name in names:
                self.assertIn((section, name), keys)
                # Turning a system off stays with the engine's file, which opt-outs edit.
                self.assertNotIn("enabled", GAME[section][name])
        # Every key is still stated by one of the two files, with its compiled default value.
        self.assertEqual({(section, name) for section in game_only for name in SHIPPED[section]
                          if not name.startswith("_")}, keys)
        owners = {key["enum"]: key for key in SCHEMA["keys"]}
        for param in SCHEMA["params"]:
            key = owners[param["owner"]]
            stated = SHIPPED[key["section"]][key["json_name"]].get("params", {})
            if param["enum"] in GAME_LIVES:
                self.assertNotEqual(stated[param["json_name"]], param["default"], param["enum"])
            elif param["json_name"] in stated:
                self.assertEqual(stated[param["json_name"]], param["default"], param["enum"])
        without_lives = copy.deepcopy(SHIPPED)
        for param in SCHEMA["params"]:
            if param["enum"] in GAME_LIVES:
                key = owners[param["owner"]]
                del without_lives[key["section"]][key["json_name"]]["params"][param["json_name"]]
        self.assertEqual(canonical_bytes(ENGINE), canonical_bytes(without_lives))
        self.assertEqual(identity(ENGINE), "bf6db63ff12b73ff")
        self.assertEqual(identity(SHIPPED), "6afa26bda775db78")

    def test_literal_ctest_names_are_unique_in_each_registration_directory(self):
        # Check each first-party registration directory separately: CTest names
        # are directory-scoped. Variable-generated names are reviewed at their
        # foreach source; this check covers explicit NAME registrations.
        for relative in ("test/CMakeLists.txt", "tools/CMakeLists.txt",
                         "tools/static_preview/CMakeLists.txt"):
            with self.subTest(path=relative):
                source = (ROOT / relative).read_text(encoding="utf-8")
                names = re.findall(
                    r'(?im)^\s*add_test\s*\(\s*NAME\s+"?([^\s"$()]+)"?\s', source)
                self.assertTrue(names, "No literal CTest registrations found")
                duplicates = sorted(name for name, count in Counter(names).items() if count > 1)
                self.assertEqual(duplicates, [], f"Duplicate CTest names in {relative}")

    def test_identity_ctest_retains_isolation_and_properties(self):
        source = (ROOT / "test/CMakeLists.txt").read_text(encoding="utf-8")
        normalized = " ".join(source.split())
        registration = (
            'add_test(NAME SystemConfigIdentityPython COMMAND "${Python3_EXECUTABLE}" -I -B '
            '"${CMAKE_SOURCE_DIR}/test/tools/test_system_config_identity.py") '
            'set_tests_properties(SystemConfigIdentityPython PROPERTIES LABELS "tools" TIMEOUT 60)'
        )
        self.assertIn(registration, normalized)
        self.assertEqual(source.count("/test/tools/test_system_config_identity.py"), 1)
        self.assertLess(normalized.index("find_package(Python3 COMPONENTS Interpreter REQUIRED)"),
                        normalized.index(registration))

    def test_historical_workload_explicitly_covers_every_registered_flag(self):
        historical = json.loads(
            (ROOT / "test/fixtures/historical-defaults-off.json").read_text(encoding="utf-8")
        )
        render_on = {"far_world_ladder", "plant_procgen", "sky_lut_gpu",
                     "live_weather", "aether_tap", "snow_cover"}
        for section in ("sim", "render"):
            keys = [key["json_name"] for key in SCHEMA["keys"] if key["section"] == section]
            self.assertEqual(set(historical[section]), set(keys))
            for name in keys:
                with self.subTest(section=section, name=name):
                    self.assertIs(historical[section][name]["enabled"],
                                  section == "render" and name in render_on)
        expected = {"sim": {key["json_name"]: {"enabled": False}
                            for key in SCHEMA["keys"] if key["section"] == "sim"},
                    "render": {"circadian": {"enabled": False}}}
        self.assertEqual(canonical_bytes(historical), canonical_bytes(expected))
        self.assertNotEqual(identity(historical), identity(SHIPPED))

    def test_frozen_historical_bytes_cover_both_region_profiles(self):
        # Fixed pre-revision-field bytes; neither current encoder computes this oracle.
        frozen = (
            bytes.fromhex(
                "73797374656d2d636f6e6669673a76333a00010000cdcc4c3d010102010300a69bc43b04000ad7a33d05000ad7233e06"
                "000ad7a33c07000000003f08009a99993e0900cdcccc3d0a00cdcc4c3f0b000000003f0c00cdcc0c400d00cdcc4c3f0e"
                "00000040410f000000404010009a99193f11003333b33f03011200000040401300cdcc4c3d14000ad7233c15000ad7a3"
                "3c040116000ad7233d17000000003f18009a99993e050119009a99993e1a000000c03f1b00cdcc4c3d06011c035a0000"
                "001d032c0100001e000000003f1f000000344220006666264021035a00000022009a99993f07012302000000000000f0"
                "3f240200000000000020402502000000000000f03f080109010a010b010c00120126000000803f0119000000ffffffff"
                "ffffffff1e00000001"
            ),
            bytes.fromhex(
                "73797374656d2d636f6e6669673a76333a00010000cdcc4c3d010102010300a69bc43b04000ad7a33d05000ad7233e06"
                "000ad7a33c07000000003f08009a99993e0900cdcccc3d0a00cdcc4c3f0b000000003f0c00cdcc0c400d00cdcc4c3f0e"
                "00000040410f000000404010009a99193f11003333b33f03011200000040401300cdcc4c3d14000ad7233c15000ad7a3"
                "3c040116000ad7233d17000000003f18009a99993e050119009a99993e1a000000c03f1b00cdcc4c3d06011c035a0000"
                "001d032c0100001e000000003f1f000000344220006666264021035a00000022009a99993f07012302000000000000f0"
                "3f240200000000000020402502000000000000f03f080109010a010b010c01120126000000803f0119000000ffffffff"
                "ffffffff1e00000001"
            ),
        )
        for regions, expected in zip((False, True), frozen):
            document = copy.deepcopy(ENGINE)
            document["sim"]["active_regions"]["enabled"] = regions
            self.assertEqual(canonical_bytes(document, authority_rules_revision=3), expected)
            self.assertEqual(canonical_bytes(document, authority_rules_revision=5), b"system-config:v4:" + expected[17:] + b"\x05\0\0\0" +
                             b"calendar-epoch:v1:" + struct.pack("<IIIII", *(
                                 (162000, 8, 2, 3, 8) if regions else (216000, 8, 1, 2, 8))))
        source = (ROOT / "src/luminumbra_common/core/SystemConfig.cpp").read_text(encoding="utf-8")
        self.assertIn('legacy ? "system-config:v3:" : "system-config:v4:"', source)
        self.assertRegex(source, r"if \(!legacy\)\s*\{\s*integer\(revision, 32\);")

    def test_exact_revision5_shipping_pin(self):
        self.assertEqual(len(canonical_bytes(ENGINE)), 359)
        self.assertEqual(identity(ENGINE, authority_rules_revision=3), "60ab3c242d54ce89")
        self.assertEqual(identity(ENGINE, authority_rules_revision=5), "35e233a89e8c87b1")
        self.assertEqual(identity(ENGINE, authority_rules_revision=6), "b439df88e7c3623a")
        self.assertEqual(identity(ENGINE, authority_rules_revision=7), "bf3da613768a50cb")
        self.assertEqual(identity(ENGINE, authority_rules_revision=8), "45664f7615d96904")
        self.assertEqual(identity(ENGINE, authority_rules_revision=9, regional_cadence=False), "bf48b15682a969bd")
        self.assertEqual(canonical_bytes({}), canonical_bytes(ENGINE))

    def test_authority_rules_revision_is_bound(self):
        self.assertEqual(len(canonical_bytes(ENGINE, authority_rules_revision=3)), 297)
        self.assertEqual(canonical_bytes(ENGINE)[297:301], struct.pack("<I", 27))
        self.assertNotEqual(identity(ENGINE), identity(ENGINE, authority_rules_revision=1))
        self.assertNotEqual(identity(ENGINE), identity(ENGINE, authority_rules_revision=2))
        header = (ROOT / "src/luminumbra_common/core/SystemConfig.h").read_text(encoding="utf-8")
        self.assertIn("kAuthorityRulesRevision = 27;", header)
        self.assertIn("kNonRegionalAuthorityRulesRevision = 22;", header)
        self.assertIn("kWaterScheduleEnvelopeAuthorityRulesRevision = 13;", header)
        self.assertEqual(identity(ENGINE, authority_rules_revision=12), "8f3c209a22e1ba6c")
        disabled = {"sim": {"active_regions": {"enabled": False}}}
        self.assertEqual(identity(disabled, authority_rules_revision=12), "52219fa3a23b5b01")
        for document, previous in ((ENGINE, "d927d41f80a63381"),
                                   (disabled, "f3262c50214c5f40")):
            with self.subTest(previous=previous):
                self.assertEqual(identity(document, authority_rules_revision=13), previous)
                self.assertNotEqual(identity(document), previous)
        for document, previous in ((ENGINE, "458db7209241a996"),
                                   (disabled, "c9bde1ac55e9be1f")):
            with self.subTest(previous=previous):
                self.assertEqual(identity(document, authority_rules_revision=14), previous)
                self.assertNotEqual(identity(document), previous)
        for document, previous in ((ENGINE, "342142f30fc7d753"),
                                   (disabled, "50ee4cebf51212de")):
            with self.subTest(previous=previous):
                self.assertEqual(identity(document, authority_rules_revision=15), previous)
                self.assertNotEqual(identity(document), previous)
        for document, previous in ((ENGINE, "2f9b14f07886cb10"),
                                   (disabled, "5fd11664db9fcaad")):
            with self.subTest(previous=previous):
                self.assertEqual(identity(document, authority_rules_revision=16), previous)
                self.assertNotEqual(identity(document), previous)
        for document, previous in ((ENGINE, "76ed4b4f10779f45"),
                                   (disabled, "55226f4e073e8f0c")):
            with self.subTest(previous=previous):
                self.assertEqual(identity(document, authority_rules_revision=17), previous)
                self.assertNotEqual(identity(document), previous)
                # Both profiles move; only the revision word differs from revision 17.
                old = canonical_bytes(document, authority_rules_revision=17)
                current = 27 if document is ENGINE else 22
                self.assertEqual(canonical_bytes(document),
                                 old[:297] + struct.pack("<I", current) + old[301:])
        self.assertEqual(identity(ENGINE, authority_rules_revision=20), "85ad75eb0241b724")
        self.assertEqual(identity(ENGINE, authority_rules_revision=21), "150e44861315f399")
        self.assertEqual(identity(disabled, authority_rules_revision=20), "777187cfc7a26889")
        self.assertNotEqual(identity(disabled), "777187cfc7a26889")
        self.assertEqual(identity(ENGINE, authority_rules_revision=22), "20d5aab174fec48e")
        self.assertEqual(identity(ENGINE, authority_rules_revision=23), "0a43814eb2168d0b")
        self.assertEqual(identity(ENGINE, authority_rules_revision=25), "8beb22a82a91d65d")
        self.assertEqual(identity(ENGINE, authority_rules_revision=26), "e036440a9367a6d2")
        self.assertEqual(identity(disabled, authority_rules_revision=21), "d1a78ca3525730e8")
        self.assertEqual(identity(disabled, authority_rules_revision=20), "777187cfc7a26889")
        self.assertNotEqual(identity(ENGINE), "8beb22a82a91d65d")
        self.assertNotEqual(identity(disabled), "777187cfc7a26889")
        self.assertEqual(identity(disabled, authority_rules_revision=18), "da1805258fa4487b")
        self.assertEqual(identity(disabled, authority_rules_revision=19), "b796dfbcb733780a")
        self.assertEqual(identity(ENGINE, authority_rules_revision=18), "c77b015c7d1db61a")
        self.assertEqual(identity(ENGINE, authority_rules_revision=19), "817f21186553d7c7")
        self.assertNotEqual(identity(ENGINE), "817f21186553d7c7")
        self.assertNotEqual(identity(ENGINE), "85ad75eb0241b724")
        self.assertNotEqual(identity(ENGINE), "150e44861315f399")
        self.assertNotEqual(identity(ENGINE), "20d5aab174fec48e")
        self.assertNotEqual(identity(ENGINE), "0a43814eb2168d0b")
        self.assertNotEqual(identity(disabled), "b796dfbcb733780a")
        self.assertNotEqual(identity(ENGINE), identity(ENGINE, authority_rules_revision=5))
        self.assertNotEqual(identity(ENGINE), identity(ENGINE, authority_rules_revision=6))
        self.assertNotEqual(identity(ENGINE), identity(ENGINE, authority_rules_revision=7))
        self.assertNotEqual(identity(ENGINE), identity(ENGINE, authority_rules_revision=8))
        self.assertNotEqual(identity(ENGINE), identity(ENGINE, authority_rules_revision=9))
        self.assertNotEqual(identity(ENGINE), identity(ENGINE, authority_rules_revision=10))
        self.assertNotEqual(identity(ENGINE), identity(ENGINE, authority_rules_revision=11))
        self.assertEqual(identity(ENGINE, authority_rules_revision=10), "a281d995a5f63702")
        self.assertEqual(identity(ENGINE, authority_rules_revision=11), "b371f110a92c82ef")
        self.assertNotEqual(identity(ENGINE), identity(ENGINE, authority_rules_revision=12))
        self.assertEqual(identity(ENGINE, authority_rules_revision=12), "8f3c209a22e1ba6c")
        # The previously admitted shipping rules must fail compatibility.
        self.assertNotEqual(identity(ENGINE), "60ab3c242d54ce89")
        self.assertNotEqual(identity(ENGINE), "2f2a9405252345a8")  # revision 4

    def test_disabled_new_world_hello_and_replay_identity(self):
        disabled = {"sim": {"active_regions": {"enabled": False}}}
        calendar = (162000, 8, 2, 3, 8)
        self.assertEqual(identity(disabled, calendar=calendar, authority_rules_revision=17),
                         "00ada289355652b6")
        current = identity(disabled, calendar=calendar)
        self.assertEqual(current, "8995d19e15986649")
        source = (ROOT / "test/common/ReplayModeAdmission_test.cpp").read_text(encoding="utf-8")
        self.assertIn('"' + current + '"', source.split(
            "DisabledRegionsPreserveHelloAndReplayIdentityBytes)", 1)[1].split("\n}", 1)[0])

    def test_activation_revision_is_shared_by_identity_and_replay_capture(self):
        header = (ROOT / "src/luminumbra_common/core/SystemConfig.h").read_text(encoding="utf-8")
        source = (ROOT / "src/luminumbra_common/core/SystemConfig.cpp").read_text(encoding="utf-8")
        replay = (ROOT / "src/luminumbra_common/replay/SessionReplay.cpp").read_text(encoding="utf-8")
        self.assertRegex(header, r"kRegionalActivationAuthorityRulesRevision\s*=\s*9;")
        self.assertIn("kPreActivationAuthorityRulesRevision = 8;", header)
        selector = source.split("SimulationIdentityValues::EffectiveAuthorityRulesRevision() const {", 1)[1].split("}", 1)[0]
        self.assertIn("return kAuthorityRulesRevision;", selector)
        self.assertIn("boot.authority_rules_revision = values.EffectiveAuthorityRulesRevision();", replay)

    def test_plant_rules_replace_revision8_off_bytes_for_every_setting(self):
        for name, config in applied_setting_variants():
            with self.subTest(setting=name):
                config.setdefault("sim", {}).setdefault("active_regions", {})["enabled"] = False
                self.assertNotEqual(canonical_bytes(config),
                                    canonical_bytes(config, authority_rules_revision=8))
        disabled = {"sim": {"active_regions": {"enabled": False}}}
        self.assertNotEqual(identity(disabled), "bafe22eabc5fc385")
        self.assertEqual(canonical_bytes(disabled)[297:301], struct.pack("<I", 22))

    def test_regional_cadence_authority_identity(self):
        source = (ROOT / "src/luminumbra_common/core/SystemConfig.cpp").read_text(encoding="utf-8")
        self.assertRegex(source, r'if \(revision >= kRegionalActivationAuthorityRulesRevision &&\s*'
                         r'enabled\[static_cast<std::size_t>\(SysKey::SimActiveRegions\)\]\) \{')
        self.assertIn('std::string("regional-cadence:v1:")', source)
        self.assertEqual(identity(ENGINE, authority_rules_revision=17), "76ed4b4f10779f45")
        self.assertEqual(identity(ENGINE, authority_rules_revision=18), "c77b015c7d1db61a")
        self.assertEqual(identity(ENGINE, authority_rules_revision=21), "150e44861315f399")
        self.assertEqual(identity(ENGINE, authority_rules_revision=22), "20d5aab174fec48e")
        self.assertEqual(identity(ENGINE, authority_rules_revision=23), "0a43814eb2168d0b")
        self.assertEqual(identity(ENGINE, authority_rules_revision=24), "51ac3566060bf9a8")
        self.assertEqual(identity(ENGINE), "bf6db63ff12b73ff")
        disabled = {"sim": {"active_regions": {"enabled": False}}}
        self.assertEqual(len(canonical_bytes(disabled)), 339)
        self.assertEqual(identity(disabled), "9efc075f55a44727")
        for name, config in applied_setting_variants():
            with self.subTest(setting=name):
                for regions in (False, True):
                    config.setdefault("sim", {}).setdefault("active_regions", {})["enabled"] = regions
                    previous = canonical_bytes(config, regional_cadence=False)
                    self.assertEqual(canonical_bytes(config), previous +
                                     (b"regional-cadence:v1:" if regions else b""))
                    self.assertEqual(canonical_bytes(config, authority_rules_revision=3),
                                     canonical_bytes(config, authority_rules_revision=3,
                                                     regional_cadence=False))

    def test_revision5_profile_pins_are_independently_encoded(self):
        historical = json.loads((ROOT / "test/fixtures/historical-defaults-off.json").read_text(encoding="utf-8"))
        self.assertEqual(identity(ENGINE, authority_rules_revision=5), "35e233a89e8c87b1")
        self.assertEqual(identity(historical, authority_rules_revision=3), '74f285c5fa387d66')
        self.assertEqual(identity(historical, authority_rules_revision=5), "a73bf062e167d55c")
        self.assertEqual(identity(historical, authority_rules_revision=17), "0bb22949f8386508")
        self.assertEqual(identity(historical, authority_rules_revision=20), "c1990d0be08c03cd")
        self.assertEqual(identity(historical), "3516c62c76ef0a1b")
        self.assertEqual(canonical_bytes(ENGINE, authority_rules_revision=3)[17:],
                         canonical_bytes(ENGINE, authority_rules_revision=5)[17:297])
        source = (ROOT / "src/luminumbra_common/core/SystemConfig.cpp").read_text(encoding="utf-8")
        self.assertIn("return ComputeIdentityForRevision(EffectiveAuthorityRulesRevision());", source)
        self.assertIn("return ComputeIdentityForRevision(kLegacyAuthorityRulesRevision);", source)
        self.assertIn("integer(revision, 32);", source)
        self.assertNotIn("water_scheduler_cursor", source)

    def test_every_applied_flag_and_parameter(self):
        baseline = identity(ENGINE)
        for key in SCHEMA["keys"]:
            if key["section"] != "sim" and key["enum"] != "RenderCircadian":
                continue
            with self.subTest(flag=key["enum"]):
                changed = copy.deepcopy(ENGINE)
                changed[key["section"]].setdefault(key["json_name"], {})["enabled"] = False
                if key["enum"] in {"SimHydrologyWeather", "SimWeatherEvents", "SimAetherState",
                                   "SimWaterHighRes", "SimActiveRegions"}:
                    self.assertNotEqual(identity(changed), baseline)
                else:
                    self.assertEqual(identity(changed), baseline)
            for param in SCHEMA["params"]:
                if param["owner"] != key["enum"]:
                    continue
                with self.subTest(param=param["enum"]):
                    changed = copy.deepcopy(ENGINE)
                    value = param["default"]
                    value = [value[0] + 1, *value[1:]] if isinstance(value, list) else value + 1
                    changed[key["section"]].setdefault(key["json_name"], {}).setdefault("params", {})[
                        param["json_name"]
                    ] = value
                    self.assertNotEqual(identity(changed), baseline)

    def test_exact_effective_precision(self):
        self.assertNotEqual(struct.pack("<d", 1.0), struct.pack("<d", math.nextafter(1.0, 2.0)))
        self.assertEqual(struct.pack("<f", 1.0), struct.pack("<f", math.nextafter(1.0, 2.0)))
        self.assertNotEqual(struct.pack("<I", (1 << 32) - 1), struct.pack("<I", (1 << 32) - 2))
        fractional_ticks = {"sim": {"reproduction": {"params": {"maturity_ticks": 90.75}}}}
        self.assertEqual(identity(fractional_ticks), identity({}))

    def test_session_options_change_identity_independently(self):
        baseline = identity(SHIPPED)
        for options in ({"finite_hydrology": False}, {"rain_scale_mm": 26},
                        {"rain_scale_mm": -(1 << 31)},
                        {"region_work_limit": (1 << 64) - 2},
                        {"region_hold_ticks": 31}, {"region_reduced_shift": 2}):
            with self.subTest(options=options):
                self.assertNotEqual(identity(SHIPPED, **options), baseline)
        self.assertEqual(identity(SHIPPED, finite_hydrology=True, rain_scale_mm=25,
                                  region_work_limit=(1 << 64) - 1, region_hold_ticks=30,
                                  region_reduced_shift=1), baseline)

    def test_presentation_does_not_change_identity(self):
        changed = copy.deepcopy(SHIPPED)
        changed["render"]["moonlight"]["enabled"] = False
        changed["render"]["moonlight"]["params"]["color"] = [0.1, 0.2, 0.3]
        changed["user"] = {"video": {"fov": 90}}
        self.assertEqual(identity(changed), identity(SHIPPED))

    def test_each_resolved_calendar_field_changes_identity(self):
        baseline = identity(SHIPPED)
        for calendar in ((162001, 8, 2, 3, 8), (162000, 9, 2, 3, 8),
                         (162000, 8, 1, 3, 8), (162000, 8, 2, 5, 8),
                         (162000, 8, 2, 3, 9), (216000, 8, 1, 2, 8)):
            with self.subTest(calendar=calendar):
                self.assertNotEqual(identity(SHIPPED, calendar=calendar), baseline)
        self.assertEqual(identity(SHIPPED, calendar=(162000, 8, 2, 3, 8)), baseline)

    def test_disabled_tuning_uses_compiled_default(self):
        disabled = {"sim": {"ecology": {"enabled": False}}}
        changed = copy.deepcopy(disabled)
        changed["sim"]["ecology"]["params"] = {"herd_weight": 0.9}
        self.assertEqual(identity(disabled), identity(changed))


    def test_terrain_goldens_share_one_value_across_toolchains(self):
        # Authority revision 14 made MSVC terrain arithmetic match GCC/Clang. A
        # per-toolchain golden let the stale MSVC values keep failing on Windows
        # after that fix, and would let one toolchain drift unnoticed.
        pattern = re.compile(rb"\bToolchain\w*Hash\b|#if(?:def)?\s+_MSC_VER\b[^#]*?\breturn\s+msvc\b")
        offenders = [path.relative_to(ROOT).as_posix()
                     for path in sorted((ROOT / "test").rglob("*"))
                     if path.suffix in {".cpp", ".h", ".hpp"} and pattern.search(path.read_bytes())]
        self.assertEqual(offenders, [], "terrain and mesh goldens must be one value for every toolchain")


if __name__ == "__main__":
    unittest.main()
