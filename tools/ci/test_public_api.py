"""Seed incompatible and additive edits in memory, including in the live source inputs."""

from __future__ import annotations

from contextlib import redirect_stderr
from copy import deepcopy
import io
import json
from pathlib import Path
import re
import sys
import unittest
from unittest.mock import patch

import jsonschema

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_public_api as gate
import public_api_snapshot as api
import ratchet


SESSION = "include/luminumbra/session/SessionHost.h"
BODY = "include/luminumbra/abi/body_feature.h"


class Inputs(ratchet.Tree):
    """Use the production JSON reader against an editable subset of the checkout."""

    def __init__(self, files):
        self.files = files.copy()
        self.paths = self.files.keys()

    def read(self, path):
        return self.files[path]

    def replace(self, path, old, new):
        if old not in self.files[path]:
            raise ValueError(f"no fixture match for {old} in {path}")
        self.files[path] = self.files[path].replace(old, new, 1)


class PublicApiCompatibility(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tree = ratchet.Tree(api.ROOT)
        paths = {"VERSION", api.SDK, api.BASELINE, api.LUA_SOURCE, api.MOD_SCHEMA,
                 api.SCRIPT_SCHEMA,
                 *api.headers(tree).values()}
        cls.files = {path: tree.read(path).replace("\r\n", "\n") for path in paths}

    def setUp(self):
        self.tree = Inputs(self.files)
        self.tree.files["VERSION"] = "1.4.0"
        self.old = api.snapshot(self.tree)
        self.tree.files[api.BASELINE] = json.dumps(self.old)

    def test_checkout_against_published_snapshot(self):
        self.assertEqual([], gate.check(Inputs(self.files)))
        self.assertIn("include/luminumbra/modules/AuthorityContributor.h", self.old["headers"])
        self.assertIn("include/luminumbra/modules/ConfigRegistry.h", self.old["headers"])
        self.assertIn("include/luminumbra/modules/ModuleRegistry.h", self.old["headers"])
        self.assertIn("include/luminumbra/core/SimulationClock.h", self.old["headers"])
        structs = self.old["abi"][api.ABI_HEADER]["structs"]
        self.assertGreaterEqual(structs["LumHostApi"]["size"], 24)
        self.assertEqual(structs["LumPluginInfo"]["alignment"], 8)
        self.assertIn("24 const char * mod_id", structs["LumPluginInfo"]["fields"])
        self.assertIn("LumBodyFeatureTable", self.old["abi"][BODY]["structs"])
        self.assertIn("world.sample_energy_field", self.old["lua"]["entries"][1]["signature"])

    def test_conditional_sdk_header_lists_are_published(self):
        services = {"Behavior", "SimulationClock", "OrderedEventBus", "CommandRegistry", "FieldService"}
        self.assertLessEqual({f"include/luminumbra/core/{name}.h" for name in services},
                             set(self.old["headers"]))
        self.tree.replace(api.SDK, "runtime_headers FieldService.h", "runtime_headers")
        self.assertIn("removed header include/luminumbra/core/FieldService.h", self.run_gate(1))

    def run_gate(self, status):
        output = io.StringIO()
        with patch.object(ratchet, "Tree", return_value=self.tree), redirect_stderr(output):
            self.assertEqual(status, gate.main([]), output.getvalue())
        return output.getvalue()

    def test_cli_breaks_on_removal_but_is_silent_on_additions(self):
        self.tree.replace(SESSION, "void tick();", "void advance();")
        self.assertIn("tick", self.run_gate(1))
        self.tree.replace(SESSION, "void advance();", "void tick();\n    void advance();")
        self.tree.files["include/luminumbra/New.h"] = "namespace Luminumbra { int New(); }"
        self.assertEqual("", self.run_gate(0))
        del self.tree.files[SESSION]
        self.assertIn(SESSION, self.run_gate(1))
        self.tree.files["VERSION"] = "2.0.0"
        self.assertEqual("", self.run_gate(0))

    def test_implementation_changes_are_quiet_but_public_access_matters(self):
        self.tree.replace(SESSION, "impl_;", "private_data_;")
        self.tree.replace(SESSION, "void tick();", "void /* internal::ignored */ tick() { }")
        self.assertEqual("", self.run_gate(0))
        self.tree.replace(SESSION, "public:", "private:")
        self.assertIn("SessionHost", self.run_gate(1))

    def test_refresh_cannot_hide_break_or_unrecorded_addition(self):
        base = Inputs(self.tree.files)
        base.replace(SESSION, "void tick();", "void tick();\n    void advance();")
        self.tree.replace(SESSION, "void tick();", "void reset();")
        self.tree.files[api.BASELINE] = json.dumps(api.snapshot(self.tree))
        self.assertEqual([], gate.check(self.tree))
        self.assertIn("tick", "\n".join(gate.check(self.tree, base)))
        self.tree.replace(SESSION, "void reset();", "void reset();\n    LUMINUMBRA_SESSION_API void tick();")
        self.assertIn("advance", "\n".join(gate.check(self.tree, base)))

    def test_internal_symbols_cannot_cross_public_boundary_even_at_major(self):
        for text in ("namespace Luminumbra::internal {}", "namespace internal { }",
                     "using X = luminumbra:: internal ::Node;", '#include "internal/Node.h"',
                     '#include <src/luminumbra_common/core/Hidden.h>'):
            with self.subTest(text=text), self.assertRaisesRegex(ValueError, "private"):
                api.public_source(SESSION, text)
        self.tree.files["VERSION"] = "2.0.0"
        self.tree.files["include/luminumbra/internal/New.h"] = "struct Hidden {};"
        self.assertIn("internal", self.run_gate(1))
        del self.tree.files["include/luminumbra/internal/New.h"]
        self.tree.replace(api.LUA_SOURCE, '{"world",', '{"internal",')
        self.assertIn("internal Lua binding", self.run_gate(1))

    def test_invalid_versions_and_unreadable_contracts_fail_closed(self):
        self.tree.files["VERSION"] = "02.0.0"
        self.assertIn("invalid version", self.run_gate(1))
        self.tree.files["VERSION"] = "1.3.9"
        self.assertIn("regressed", self.run_gate(1))
        self.tree.files["VERSION"] = "1.5.0-dev"
        self.assertEqual("", self.run_gate(0))
        self.tree.replace(api.ABI_HEADER, "uint64_t len;", "unsigned len : 32;")
        self.assertIn("unsupported ABI field", self.run_gate(1))

    def test_abi_symbols_guards_and_ordered_layouts(self):
        for path, old, new, diagnostic in (
            (api.ABI_HEADER, "luminumbra_plugin_init(", "luminumbra_plugin_begin(", "plugin_init"),
            (api.ABI_HEADER, "void** out_ctx", "void* out_ctx", "LumPluginInitFn"),
            (api.ABI_HEADER, "LUM_STATUS_OK 0", "LUM_STATUS_OK 1", "LUM_STATUS_OK"),
            (api.ABI_HEADER, "__cdecl", "__stdcall", "calling convention"),
            (api.ABI_HEADER, "#include <stdint.h>", "#pragma pack(1)", "guards"),
            (api.ABI_HEADER, "uint32_t abi_major;\n    uint32_t abi_minor;",
             "uint32_t abi_minor;\n    uint32_t abi_major;", "LumHostApi"),
            (api.ABI_HEADER, "uint64_t len;", "uint64_t len; uint8_t extra;", "LumSlice"),
            (BODY, "int32_t origin_mm[3]", "int32_t origin_mm[4]", "LumBodyQuery"),
            (BODY, "LUM_CALL* propose", "LUM_CALL* propose_next", "LumBodyFeatureTable"),
        ):
            with self.subTest(new=new):
                seeded = Inputs(self.tree.files)
                seeded.replace(path, old, new)
                self.assertIn(diagnostic, "\n".join(gate.check(seeded)))

    def test_abi_allows_negotiated_tail_and_new_symbols(self):
        _, minor = gate.abi_version(self.old["abi"][api.ABI_HEADER], "LUM_ABI")
        self.tree.replace(api.ABI_HEADER, f"LUM_ABI_MINOR {minor}u", f"LUM_ABI_MINOR {minor + 1}u")
        self.tree.replace(api.ABI_HEADER, "} LumHostApi;", "uint64_t flags; } LumHostApi;")
        self.tree.replace(api.ABI_HEADER, "typedef uint64_t LumEntityId;",
                          "typedef uint64_t LumEntityId;\ntypedef int32_t LumNewId;")
        self.tree.replace(api.ABI_HEADER, "LUM_EXPORT bool LUM_CALL luminumbra_plugin_query",
                          "LUM_EXPORT void LUM_CALL luminumbra_plugin_flush(void* ctx);\n"
                          "LUM_EXPORT bool LUM_CALL luminumbra_plugin_query")
        self.assertEqual("", self.run_gate(0))

    def test_abi_requires_both_major_bumps(self):
        self.tree.replace(api.ABI_HEADER, "uint64_t len;", "uint32_t len;")
        self.tree.files["VERSION"] = "2.0.0"
        self.assertIn("LumSlice", self.run_gate(1))
        self.tree.replace(api.ABI_HEADER, "LUM_ABI_MAJOR 1u", "LUM_ABI_MAJOR 2u")
        self.assertEqual("", self.run_gate(0))
        self.tree.files["VERSION"] = "1.5.0"
        self.assertIn("engine major", self.run_gate(1))

    def test_script_package_schema_matches_the_parser(self):
        world = api.ROOT / "src/luminumbra_common/world"
        parser = (world / "ScriptPackages.cpp").read_text(encoding="utf-8")
        module = (world / "ScriptModule.h").read_text(encoding="utf-8")
        schema = self.old["script_package"]
        rules = schema["$defs"]
        self.assertIn(f'kSchema = "{schema["properties"]["schema"]["const"]}"', parser)
        for function, rule in (("ParsePackage", schema), ("ParseScript", rules["script"]),
                               ("ParseTask", rules["task"]), ("ParseCommand", rules["command"]),
                               ("ParseLimits", schema["properties"]["limits"])):
            with self.subTest(function=function):
                body = parser[re.search(rf"^\S.* {function}\(", parser, re.M).start():]
                required, optional = re.search(
                    r"RequireKeys\(\w+,\s*\{([^}]*)\},\s*\{([^}]*)\}\)", body).groups()
                required, optional = (set(re.findall(r'"(\w+)"', keys))
                                      for keys in (required, optional))
                self.assertEqual(required, set(rule.get("required", [])))
                self.assertEqual(required | optional, set(rule["properties"]))
                self.assertIs(rule["additionalProperties"], False)
        keys = re.search(r'RequireKeys\(argument, \{([^}]*)\}\)', parser)[1]
        self.assertEqual(set(re.findall(r'"(\w+)"', keys)), set(rules["argument"]["required"]))
        entries = int(re.search(r"kMaxListEntries = (\d+)", parser)[1])
        for items in (schema["properties"]["components"], schema["properties"]["scripts"],
                      rules["script"]["properties"]["commands"], rules["names"]):
            self.assertEqual(entries, items["maxItems"])
        self.assertEqual(int(re.search(r"kMaxCommandArguments = (\d+)", module)[1]),
                         rules["command"]["properties"]["arguments"]["maxItems"])

    def test_script_package_schema_accepts_the_fixtures_and_refuses_seeded_faults(self):
        validator = jsonschema.Draft202012Validator(self.old["script_package"])
        fixtures = sorted((api.ROOT / "test/fixtures/script_packages").glob("*/scripts.json"))
        self.assertEqual(2, len(fixtures))
        for path in fixtures:
            validator.validate(json.loads(path.read_text(encoding="utf-8")))
        valid = json.loads(fixtures[0].read_text(encoding="utf-8"))
        script = ("scripts", 0)
        command = (*script, "commands", 0)
        for path, value in (
                (("schema",), "luminumbra.script_package.v2"),
                (("extra",), 1),
                (("components",), ["../ember.json"]),
                (("components",), ["/ember.json"]),
                (("components",), ["components//ember.json"]),
                (("limits", "allocation_bytes"), 1024),
                (("limits", "steps"), 0),
                ((*script, "id"), "Cool"),
                ((*script, "source"), "scripts/.hidden"),
                ((*script, "task", "function"), ""),
                ((*script, "task", "every"), 5),
                ((*command, "name"), "ember"),
                ((*command, "arguments", 0, "min"), 1.5),
                ((*command, "arguments"), [{"name": f"a{i}", "min": 0, "max": 1} for i in range(16)])):
            with self.subTest(path=path, value=value):
                changed = deepcopy(valid)
                target = changed
                for key in path[:-1]:
                    target = target[key]
                target[path[-1]] = value
                self.assertFalse(validator.is_valid(changed))

    def test_script_package_schema_is_a_published_contract(self):
        published = self.tree.files[api.SCRIPT_SCHEMA]
        self.tree.replace(api.SCRIPT_SCHEMA, '"maxItems": 15', '"maxItems": 14')
        self.assertIn("script_package.$defs.command.properties.arguments.maxItems", self.run_gate(1))
        self.tree.files[api.SCRIPT_SCHEMA] = published
        self.assertEqual("", self.run_gate(0))
        del self.tree.files[api.SCRIPT_SCHEMA]
        self.tree.paths = self.tree.files.keys()
        self.assertIn("removed schema", self.run_gate(1))

    def test_mod_schema_matches_parser_vocabulary(self):
        schema = self.old["mod"]
        source = (api.ROOT / "src/luminumbra_common/mods/ModManifest.cpp").read_text(encoding="utf-8")
        self.assertEqual(set(schema["required"]), set(re.findall(r'document\.at\("(\w+)"\)', source)))
        props = schema["properties"]
        self.assertIn('"' + props["schema"]["const"] + '"', source)
        self.assertEqual(set(props["tier"]["enum"]), set(re.findall(r'tier_name == "(\w+)"', source)))
        self.assertEqual(set(props["load_order"]["properties"]),
                         set(re.findall(r'ReadHints\(\*order, "(\w+)"', source)))
        self.assertEqual({"dependencies", "incompatible_with"},
                         set(re.findall(r'ReadRelations\(document, "(\w+)"', source)))
        self.assertFalse(props["dependencies"]["items"]["properties"]["optional"]["default"])
        self.assertRegex("1.0.0-rc.2+local", props["version"]["pattern"])
        self.assertNotRegex("1.0.0-rc.02", props["version"]["pattern"])
        self.assertRegex("example.mod_id", schema["$defs"]["id"]["pattern"])
        self.assertNotRegex("example..mod", schema["$defs"]["id"]["pattern"])

    def test_schema_optionals_are_quiet_and_nested_breaks_require_major(self):
        schema = deepcopy(self.old["mod"])
        schema["properties"]["summary"] = {"type": "string"}
        schema["properties"]["tier"]["enum"].append("new_tier")
        schema["$defs"]["hints"]["maxItems"] += 1
        self.tree.files[api.MOD_SCHEMA] = json.dumps(schema)
        self.assertEqual("", self.run_gate(0))
        schema["required"].append("summary")
        del schema["properties"]["load_order"]["properties"]["before"]
        schema["$defs"]["relation"]["properties"]["version"]["type"] = "number"
        schema["$defs"]["id"]["maxLength"] -= 1
        schema["properties"]["tier"]["enum"].remove("sim_native")
        self.tree.files[api.MOD_SCHEMA] = json.dumps(schema)
        errors = self.run_gate(1)
        for key in ("summary", "before", "version.type", "maxLength", "tier.enum"):
            self.assertIn(key, errors)
        self.tree.files["VERSION"] = "2.0.0"
        self.assertEqual("", self.run_gate(0))

    def test_lua_source_signature_kind_and_additive_binding(self):
        self.tree.replace(api.LUA_SOURCE, '{"world",',
                          '{"sky", "time", "function", "sky.time() -> number", "Time"},\n'
                          '{"world",')
        self.assertEqual("", self.run_gate(0))
        self.tree.replace(api.LUA_SOURCE, '"function",', '"variable",')
        self.assertIn("kind", self.run_gate(1))
        self.tree.replace(api.LUA_SOURCE, '"variable",', '"function",')
        self.tree.replace(api.LUA_SOURCE, '-> number"', '-> string"')
        self.assertIn("sample_energy_field", self.run_gate(1))
        self.tree.replace(api.LUA_SOURCE, '"sky", "time"', '"world", "sample_energy_field"')
        self.assertIn("duplicate", self.run_gate(1))

    def test_major_removal_requires_prior_full_minor_notice(self):
        old = self.old["lua"]
        new = deepcopy(old)
        new["manifest_version"] = "2.0.0"
        new["entries"].pop(0)
        self.assertIn("no prior", " ".join(gate.lua_changes(old, new, True)))
        alias = old["entries"][0]
        alias.update(deprecated_since="1.1.0", replacement="world.sample_energy_field",
                     removal_version="2.0.0")
        old["manifest_version"] = "1.1.9"
        self.assertIn("one full", " ".join(gate.lua_changes(old, new, True)))
        old["manifest_version"] = "1.2.0"
        self.assertTrue(list(gate.lua_changes(old, new, False)))
        self.assertEqual([], list(gate.lua_changes(old, new, True)))
        alias["removal_version"] = "3.0.0"
        self.assertTrue(list(gate.lua_changes(old, new, True)))
        new["manifest_version"] = "1.3.0"
        self.assertIn("major", " ".join(gate.lua_changes(old, new, True)))

    def test_signature_retirement_uses_published_notice(self):
        self.tree.replace(api.LUA_SOURCE, 'world.sample_energy_field."},',
                          'world.sample_energy_field.", "1.1.0", '
                          '"world.sample_energy_field", "2.0.0"},')
        published = api.lua_manifest(self.tree.read(api.LUA_SOURCE))
        self.assertEqual(published["entries"][0]["deprecated_since"], "1.1.0")
        revised = deepcopy(self.old["lua"])
        revised["manifest_version"] = "2.0.0"
        revised["entries"][0]["signature"] = "sample_energy_field() -> number"
        self.assertIn("one full", " ".join(gate.lua_changes(published, revised, True)))
        published["manifest_version"] = "1.2.0"
        self.assertEqual([], list(gate.lua_changes(published, revised, True)))

    def test_notice_cannot_be_backdated_or_silently_rewritten(self):
        old = self.old["lua"]
        new = deepcopy(old)
        new["manifest_version"] = "1.2.0"
        alias = new["entries"][0]
        alias.update(deprecated_since="1.1.0", replacement="world.sample_energy_field",
                     removal_version="2.0.0")
        self.assertIn("backdated", " ".join(gate.lua_changes(old, new, False)))
        alias["deprecated_since"] = "1.2.0"
        self.assertEqual([], list(gate.lua_changes(old, new, False)))
        self.assertIn("notice changed", " ".join(gate.lua_changes(new, old, False)))
        alias["replacement"] = ""
        with self.assertRaisesRegex(ValueError, "incomplete"):
            list(gate.lua_changes(old, new, False))


if __name__ == "__main__":
    unittest.main()
