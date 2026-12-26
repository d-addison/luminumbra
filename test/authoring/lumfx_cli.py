"""Exercise the installed-style checker without a working-tree schema at runtime."""

import copy
import hashlib
import json
import math
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import unittest

# 36 MiB pixel budget plus 4 KiB of KTX2 headers and metadata per texture (up to 16).
MAX_TOTAL_TEXTURE_BYTES = 36 * 1024 * 1024 + 16 * 4096


def image(width=4, height=2, layers=2, total=None):
    """Small linear RGBA8 KTX2 array, including a descriptor and reverse-ordered mips."""
    levels = max(width, height).bit_length()
    dfd = 80 + 24 * levels
    data = bytearray(dfd + 92)
    data[:12] = b"\xabKTX 20\xbb\r\n\x1a\n"
    struct.pack_into("<13I2Q", data, 12, 37, 1, width, height, 0, layers, 1, levels,
                     0, dfd, 92, 0, 0, 0, 0)
    struct.pack_into("<IIHH4B", data, dfd, 92, 0, 2, 88, 1, 1, 1, 0)
    data[dfd + 20] = 4
    for index, channel in enumerate((0, 1, 2, 15)):
        struct.pack_into("<HBBIII", data, dfd + 28 + 16 * index, 8 * index, 7, channel, 0, 0, 255)
    sizes = [max(1, width >> level) * max(1, height >> level) * max(1, layers) * 4
             for level in range(levels)]
    if total is not None:
        padding = total - len(data) - sum(sizes)
        struct.pack_into("<II", data, 56, len(data), padding)
        data.extend(struct.pack("<I", padding - 4) + b"k\0" + bytes(padding - 6))
    for level in reversed(range(levels)):
        size = sizes[level]
        struct.pack_into("<QQQ", data, 80 + 24 * level, len(data), size, size)
        data.extend(bytes(size))
    return data


def texture(name, data, size=(4, 2), layers=2):
    return {"id": name, "path": f"maps/{name}.ktx2", "format": "rgba8_linear",
            "sha256": hashlib.sha256(data).hexdigest(), "size": list(size), "layers": layers,
            "channels": "forward_rg_backward_ba" if name == "flow" else "emission_rgb_opacity_a"}


def write_examples(schema, folder):
    """Materialize both published examples with their pinned test textures in a new folder."""
    folder.mkdir()
    maps = folder / "maps"
    maps.mkdir()
    for index, name in enumerate(("natural", "paint", "flow", "smoke"), 1):
        swatch = image(1, 1)
        swatch[-8:] = bytes(index * 37 + i * 13 for i in range(8))
        with (maps / f"{name}.ktx2").open("xb") as stream:
            stream.write(swatch)
    for name, example in zip(("camp_fire", "torch"), schema["examples"]):
        with (folder / f"{name}.json").open("x", encoding="utf-8") as stream:
            json.dump(example, stream, indent=2)


def scene():
    return {
        "schema": "luminumbra.particle_system.v1", "id": "example", "simulation_hz": 60,
        "seed": 23, "anchor": "origin", "bounds_radius_m": 4.0, "max_particles": 32,
        "units": {"length": "m", "time": "s", "velocity": "m/s", "acceleration": "m/s2",
                  "angle": "rad", "color": "linear_rgb", "up": "+Y"},
        "parameters": {"amount": {"type": "float", "range": [0, 1], "default": 1},
                       "wind": {"type": "vec3", "default": [0, 0, 0]},
                       "phase": {"type": "enum", "values": ["on", "off"], "default": "on"}},
        "textures": [texture(name, image()) for name in ("color", "flow")],
        "flipbooks": [
            {"id": "sheet", "texture": "color", "flow_texture": "flow", "frames": 2,
             "fps": 24, "loop": True, "flow_scale_uv": 0.5, "interpolation": "bidirectional_flow"},
            {"id": "plain", "texture": "color", "frames": 2, "fps": 24, "loop": False,
             "interpolation": "linear"}],
        "emitters": [
            {"id": "body", "space": "local", "max_particles": 1, "modules": [
                {"op": "spawn", "mode": "persistent", "count": 1},
                {"op": "shape", "kind": "disc", "radius_m": 0.1},
                {"op": "bend", "wind": "$wind", "velocity": "$wind", "response": 0.5,
                 "max_offset_m": 0.5},
                {"op": "render", "kind": "flame_sheet", "flipbook": "sheet", "size_m": [1, 1],
                 "scale": "$amount", "heat": "$amount", "fuel": "$amount", "wetness": "$amount",
                 "blend": "emission_extinction"}]},
            {"id": "trail", "space": "world", "max_particles": 15, "modules": [
                {"op": "spawn", "mode": "rate", "per_second": 8, "lifetime_s": [1, 2],
                 "scale": "$amount"},
                {"op": "shape", "kind": "sphere", "radius_m": 0.5},
                {"op": "velocity", "direction": [0, 1, 0], "speed_mps": [0.5, 2]},
                {"op": "force", "acceleration": [0, -2, 0]},
                {"op": "wind", "value": "$wind", "response": 0.5},
                {"op": "drag", "per_second": 2},
                {"op": "curl", "frequency_per_m": 2, "strength_mps2": 2},
                {"op": "collision", "surface": "ground_water", "response": "die"},
                {"op": "event", "on": "ground_impact", "emit": "child", "count": 1},
                {"op": "life", "opacity": [[0, 1], [1, 0]], "size_m": [[0, 1], [1, 0]],
                 "color": [[0, [1, 1, 1]], [1, [0, 0, 0]]]},
                {"op": "render", "kind": "streak", "blend": "additive"}]},
            {"id": "child", "space": "world", "max_particles": 16, "modules": [
                {"op": "spawn", "mode": "event", "lifetime_s": [1, 2]},
                {"op": "shape", "kind": "point"},
                {"op": "render", "kind": "billboard", "flipbook": "plain",
                 "blend": "premultiplied"}]}],
        "events": [{"on": "phase_change", "from": "on", "to": "off", "emit": "child", "count": 2}],
        "attachments": [
            {"kind": "point_light", "anchor": "origin", "color": [1, 0.5, 0.1],
             "radius_m": 1, "intensity": 1, "scale": "$amount"},
            {"kind": "sound", "event": "noise", "anchor": "origin", "gain": "$amount"},
            {"kind": "distortion", "anchor": "origin", "scale": "$amount",
             "max_displacement_px": 1}],
        "editor": {"notes": "Δ", "positions": [[20, 10]], "handles": {"scale": "$arbitrary"}},
    }


class Lumfx(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.file = self.root / "effects" / "éffect.json"
        self.maps = self.file.parent / "maps"
        self.maps.mkdir(parents=True)
        for name in ("color", "flow"):
            (self.maps / f"{name}.ktx2").write_bytes(image())
        self.source = scene()
        self.save()

    def save(self):
        self.file.write_bytes(json.dumps(self.source).encode("utf-8"))

    def command(self, *args, success=True):
        result = subprocess.run([BINARY, *args, "--json"], cwd=self.root, capture_output=True,
                                check=False, timeout=60)
        self.assertEqual(result.returncode, 0 if success else 1, result)
        output = json.loads(result.stdout)
        if args[0] != "schema":
            self.assertEqual(output["ok"], success)
            self.assertEqual(bool(output["diagnostics"]), not success)
            for error in output["diagnostics"]:
                self.assertEqual(set(error), {"file", "code", "severity", "pointer", "message",
                                              "allowed"})
                self.assertEqual(error["severity"], "error")
                self.assertTrue(error["message"] and error["allowed"])
        return output

    def reject(self, code, pointer, action="check"):
        self.save()
        original = self.file.read_bytes()
        errors = self.command(action, self.file, success=False)["diagnostics"]
        self.assertIn((code, pointer, self.file.as_posix()),
                      [(e["code"], e["pointer"], e["file"]) for e in errors])
        self.assertEqual(original, self.file.read_bytes())

    def test_published_examples(self):
        folder = self.root / "examples"
        write_examples(self.command("schema"), folder)
        for name in ("camp_fire", "torch"):
            source = folder / (name + ".json")
            output = source.with_suffix(".lfxb")
            self.source = json.loads(source.read_bytes())
            self.assertEqual(self.source["id"], name)
            self.assertEqual(self.source["parameters"]["look"]["values"], ["realistic", "painted"])
            emitters = {row["id"]: row for row in self.source["emitters"]}
            self.assertEqual(emitters["flame"]["enabled_looks"], ["realistic"])
            self.assertEqual(emitters["painted_flame"]["enabled_looks"], ["painted"])
            self.assertNotEqual(emitters["flame"]["modules"][-1]["flipbook"],
                                emitters["painted_flame"]["modules"][-1]["flipbook"])
            self.assertEqual(emitters["smoke"]["modules"][0]["per_second"]["input"], "$rain")
            self.assertEqual(emitters["coals"]["enabled_phases"], ["embers"])
            self.assertEqual(emitters["coals"]["modules"][-1]["emission_gain"], "$ember")
            transitions = {(row["from"], row["to"], row["emit"]) for row in self.source["events"]}
            self.assertIn(("burning", "doused", "steam"), transitions)
            self.assertIn(("starved", "embers", "sparks"), transitions)
            self.assertIn(("doused", "burning", "sparks"), transitions)
            light = next(a for a in self.source["attachments"] if a.get("casts_shadow"))
            self.assertEqual(light["shadow_minimum_quality"], "high")
            haze = next(a for a in self.source["attachments"] if a["kind"] == "distortion")
            self.assertEqual(haze["wind"], "$wind")
            self.assertNotIn("doused", haze["enabled_phases"])
            self.command("check", source)
            self.command("bake", source, output)
            baked = output.read_bytes()
            self.assert_tables(baked, *struct.unpack_from("<3I", baked, 76))
            self.command("verify", output, source)
            self.command("bake", source, output)
            self.assertEqual(output.read_bytes(), baked)

    def test_schema_embedded_as_individual_bytes(self):
        # The schema exceeds a concatenated MSVC literal. Also catch raw CR or delimiters.
        header = HEADER.read_text(encoding="ascii")
        embedded = bytes(int(pair, 16) for pair in re.findall(r"0x([0-9a-f]{2}),", header))
        self.assertEqual(embedded, SCHEMA.read_bytes())

    def test_schema_drives_every_operation_and_attachment(self):
        schema = self.command("schema")
        self.assertEqual(schema, json.loads(SCHEMA.read_text(encoding="utf-8")))
        example = SCHEMA.with_name("particle-system.v1.example.json")
        self.command("check", example)
        defs = schema["$defs"]
        # Include one concrete instance of every discriminated branch.
        extra = [
            {"op": "spawn", "mode": "burst", "count": 2, "lifetime_s": [0.2, 0.6]},
            {"op": "shape", "kind": "box", "extent_m": [1, 1, 1]},
            {"op": "shape", "kind": "cone", "radius_m": 1, "height_m": 2},
            {"op": "shape", "kind": "ring", "radius_m": 0.25},
            {"op": "render", "kind": "grounded_mark", "blend": "additive",
             "flipbook": "plain"}]
        self.source["max_particles"] += 2
        self.source["emitters"].append({"id": "marks", "space": "world",
                                        "max_particles": 2, "modules": extra})
        life = self.source["emitters"][1]["modules"][-2]
        for field in ("rotation_rad", "angular_velocity_rad_s", "emissive", "flipbook_phase"):
            life[field] = [[0, 0], [1, 1]]
        expected = {ref["$ref"].split("/")[-1] for group in ("module", "attachment")
                    for ref in defs[group]["oneOf"]}
        expected.add("phaseChange")
        locations = [(f"/emitters/{i}/modules/{j}", module)
                     for i, emitter in enumerate(self.source["emitters"])
                     for j, module in enumerate(emitter["modules"])]
        locations.extend((f"/attachments/{i}", row)
                         for i, row in enumerate(self.source["attachments"]))
        locations.append(("/events/0", self.source["events"][0]))
        seen = set()
        numeric = []

        def collect(pointer, row, key, rule):
            if "$ref" in rule:
                rule = defs[rule["$ref"].split("/")[-1]]
            if "x-parameter" in rule:
                self.assertEqual(rule["anyOf"][1], {"$ref": "#/$defs/binding"})
                rule = rule["anyOf"][0]
            elif "x-input-curve" in rule:
                rule = rule["anyOf"][0]
            if "maximum" in rule:
                self.assertIn("x-unit", rule)
                numeric.append((pointer, row, key, rule))
            elif rule["type"] == "array":
                for i in range(len(row[key])):
                    item = rule["items"] if "items" in rule else rule["prefixItems"][i]
                    collect(f"{pointer}/{i}", row[key], i, item)

        branches = []
        for index, (pointer, row) in enumerate(locations):
            matched = [name for name in expected if all(
                row.get(key) == rule["const"]
                for key, rule in defs[name]["properties"].items()
                if key in ("op", "kind", "mode", "on") and "const" in rule)]
            self.assertEqual(len(matched), 1, (pointer, matched))
            name = matched[0]
            seen.add(name)
            row["id"] = f"node_{index}"
            properties = defs[name]["properties"]
            branches.append((pointer, row, properties))
            for key, rule in properties.items():
                if "default" in rule:
                    row.setdefault(key, rule["default"])
                if "x-parameter" in rule:
                    parameter = rule["x-parameter"]
                    if parameter == "vec3":
                        row[key] = "$wind"
                    else:
                        literal = rule["anyOf"][0]
                        row[key] = "$positive" if literal["minimum"] > 0 else "$amount"
                self.assertIn(key, row, (name, key))
            self.assertEqual(set(properties), set(row))
        self.assertEqual(seen, expected)
        self.source["parameters"]["positive"] = {"type": "float", "range": [0.5, 1], "default": 1}
        self.save()
        self.command("check", self.file)
        for pointer, row, properties in branches:
            for key, rule in properties.items():
                if "x-parameter" in rule:
                    row[key] = [0, 0, 0] if rule["x-parameter"] == "vec3" else 1
                collect(pointer + "/" + key, row, key, rule)
        self.save()
        self.command("check", self.file)
        self.assertGreater(len(numeric), 80)
        for bound, delta in (("minimum", -1), ("maximum", 1)):
            # Intervals can collapse to either endpoint. Keep the two required age
            # endpoints and capacity-dependent counts intact for these positive cases.
            restore = []
            for _, row, key, rule in numeric:
                if rule["x-unit"] not in ("normalized_age", "particles"):
                    restore.append((row, key, row[key]))
                    row[key] = rule[bound]
            self.save()
            self.command("check", self.file)
            for row, key, saved in restore:
                row[key] = saved

            for index in range(0, len(numeric), 32):
                batch = numeric[index:index + 32]
                restore = [(row, key, row[key]) for _, row, key, _ in batch]
                for _, row, key, rule in batch:
                    value = rule[bound]
                    if rule["type"] == "integer":
                        row[key] = value + delta
                    else:
                        row[key] = (math.nextafter(value, delta * math.inf)
                                    if value else delta * 1e-12)
                self.save()
                errors = self.command("check", self.file, success=False)["diagnostics"]
                actual = {(e["pointer"], e["code"]) for e in errors}
                for pointer, *_ in batch:
                    self.assertIn((pointer, "range"), actual)
                for row, key, saved in restore:
                    row[key] = saved

        # Every input curve must accept exactly the same outputs as its literal site.
        for _, row, properties in branches:
            for key, rule in properties.items():
                if not rule.get("x-input-curve"):
                    continue
                literal = rule["anyOf"][0]
                response = defs[rule["anyOf"][-1]["$ref"].split("/")[-1]]
                points = response["properties"]["curve"]
                self.assertEqual(points["items"]["prefixItems"][1], literal)
                if literal["type"] == "array":
                    values = [[0, 0, 0], [1, 1, 1]]
                else:
                    values = [literal["minimum"], literal["maximum"]]
                row[key] = {"input": "$amount", "curve": [[0, values[0]], [1, values[1]]]}
        self.save()
        self.command("check", self.file)

    def assert_tables(self, baked, modules, curves, assets):
        # Decode using the published layout, independently of the C++ writer and loader.
        at = modules

        def unpack(fmt):
            nonlocal at
            values = struct.unpack_from("<" + fmt, baked, at)
            at += struct.calcsize("<" + fmt)
            return values

        def string():
            count, = unpack("I")
            return unpack(f"{count}s")[0].decode("utf-8")

        self.assertEqual(unpack("I"), (len(self.source["emitters"]),))
        records = []
        for emitter in self.source["emitters"]:
            self.assertEqual((string(), string()), (emitter["id"], emitter["space"]))
            self.assertEqual(unpack("II"), (emitter["max_particles"], len(emitter["modules"])))
            for module in emitter["modules"]:
                self.assertEqual((string(), string()), (module["op"], module.get("id", "")))
                fields = sorted((k, v["curve"] if isinstance(v, dict) else v)
                                for k, v in module.items()
                                if (module["op"] == "life" and isinstance(v, list))
                                or isinstance(v, dict) and "curve" in v)
                self.assertEqual(unpack("II"), (len(records), len(fields)))
                records.extend(fields)
        self.assertEqual(at, curves)
        for name, points in records:
            self.assertEqual(string(), name)
            components = 3 if name in ("color", "tint") else 1
            self.assertEqual(unpack("II"), (components, len(points)))
            for age, value in points:
                self.assertEqual(unpack("d"), (age,))
                expected = tuple(value) if components == 3 else (value,)
                self.assertEqual(unpack("d" * components), expected)
        self.assertEqual(at, assets)
        self.assertEqual(unpack("I"), (len(self.source["textures"]),))
        for asset in self.source["textures"]:
            for key in ("id", "path", "sha256", "channels"):
                self.assertEqual(string(), asset[key])
            self.assertEqual(unpack("III"), (*asset["size"], asset["layers"]))
        self.assertEqual(at, len(baked))

    def test_format_refresh_and_bake_are_repeatable(self):
        output = self.file.with_suffix(".lfxb")
        self.command("bake", self.file, output)
        baked = output.read_bytes()
        self.assertEqual(baked[:8], b"LFXB\x01\0\0\0")
        self.assertNotIn(b"editor", baked)
        start, modules, curves, assets, end = struct.unpack_from("<5I", baked, 72)
        self.assertEqual(baked[8:72], hashlib.sha256(baked[start:modules]).hexdigest().encode())
        self.assertLess(modules, curves)
        self.assertLess(curves, assets)
        self.assertEqual(end, len(baked))
        self.assert_tables(baked, modules, curves, assets)
        self.assertIn(self.source["textures"][0]["sha256"].encode(), baked[assets:])
        self.command("verify", output, self.file)
        self.command("fmt", self.file)
        formatted = self.file.read_bytes()
        self.assertEqual(json.loads(formatted), self.source)
        self.assertTrue(formatted.startswith(b'{\n  "anchor":'))
        self.assertIn(b'"bounds_radius_m": 4,', formatted)
        self.assertNotIn(b"\r", formatted)
        self.command("fmt", self.file)
        self.assertEqual(self.file.read_bytes(), formatted)
        self.command("bake", self.file, output)
        self.assertEqual(output.read_bytes(), baked)

        color = self.maps / "color.ktx2"
        changed = image()
        changed[-1] ^= 1
        color.write_bytes(changed)
        failed = self.command("verify", output, success=False)
        self.assertEqual(failed["diagnostics"][0]["code"], "checksum")
        self.reject("checksum", "/textures/0/sha256")
        self.reject("checksum", "/textures/0/sha256", "fmt")
        self.command("refresh", self.file)
        self.source["textures"][0]["sha256"] = hashlib.sha256(changed).hexdigest()
        self.assertEqual(json.loads(self.file.read_bytes()), self.source)
        self.command("check", self.file)
        self.command("bake", self.file, output)
        self.assertNotEqual(output.read_bytes(), baked)

    def test_paths_cannot_leave_the_effect_directory(self):
        (self.root / "outside.ktx2").write_bytes(image())
        for path in ("../outside.ktx2", "maps/../../outside.ktx2", r"..\outside.ktx2",
                     "C:/outside.ktx2", "//host/outside.ktx2", "/outside.ktx2",
                     "maps/./color.ktx2", "maps//color.ktx2", "maps/color.ktx2\0"):
            with self.subTest(path=path):
                self.source["textures"][0]["path"] = path
                self.reject("invalid_string", "/textures/0/path", "refresh")
        self.source["textures"][0]["path"] = "a" * 235 + ".ktx2"
        self.reject("asset_io", "/textures/0/path")
        self.source["textures"][0]["path"] = "a" * 236 + ".ktx2"
        self.reject("invalid_string", "/textures/0/path")
        self.source["textures"][0]["path"] = "missing_dir/color.ktx2"
        self.reject("asset_io", "/textures/0/path")
        (self.file.parent / "notadir").write_bytes(b"x")
        self.source["textures"][0]["path"] = "notadir/color.ktx2"
        self.reject("asset_io", "/textures/0/path")
        (self.maps / "subdir.ktx2").mkdir()
        self.source["textures"][0]["path"] = "maps/subdir.ktx2"
        self.reject("asset_io", "/textures/0/path")
        if os.name == "posix":
            (self.maps / "link.ktx2").symlink_to(self.root / "outside.ktx2")
            self.source["textures"][0]["path"] = "maps/link.ktx2"
            self.reject("path", "/textures/0/path")
            (self.maps / "dangling.ktx2").symlink_to(self.root / "absent.ktx2")
            self.source["textures"][0]["path"] = "maps/dangling.ktx2"
            self.reject("path", "/textures/0/path")
            (self.file.parent / "escape").symlink_to(self.root, target_is_directory=True)
            self.source["textures"][0]["path"] = "escape/outside.ktx2"
            self.reject("path", "/textures/0/path", "refresh")
            self.source["textures"][0]["path"] = "escape/missing.ktx2"
            self.reject("path", "/textures/0/path", "refresh")
            (self.file.parent / "dangling_dir").symlink_to(self.root / "absent_dir",
                                                           target_is_directory=True)
            self.source["textures"][0]["path"] = "dangling_dir/outside.ktx2"
            self.reject("path", "/textures/0/path", "refresh")

    def test_asset_references_and_index_ranges(self):
        self.command("check", self.file)
        self.source["textures"][0]["sha256"] = "a" * 63
        self.reject("invalid_string", "/textures/0/sha256")
        del self.source["textures"][0]["sha256"]
        self.save()
        self.command("refresh", self.file)
        self.command("check", self.file)
        self.source = scene()
        self.source["textures"][0]["size"][0] += 1
        self.reject("dimensions", "/textures/0/size", "refresh")
        self.source = scene()
        self.source["textures"][0]["layers"] = 1
        self.reject("dimensions", "/textures/0/layers")
        self.source = scene()
        self.source["flipbooks"][0]["frames"] = 1
        self.reject("dimensions", "/flipbooks/0/frames")
        self.source["flipbooks"][0]["frames"] = 2
        self.source["flipbooks"][0]["flow_texture"] = "missing"
        self.reject("reference", "/flipbooks/0/flow_texture")
        self.source["flipbooks"][0]["flow_texture"] = "color"
        self.reject("channels", "/flipbooks/0/flow_texture")
        self.source["flipbooks"][0]["flow_texture"] = "flow"
        self.source["flipbooks"][1]["texture"] = "flow"
        self.reject("channels", "/flipbooks/1/texture")

        data = image(width=2)
        flow = self.maps / "flow.ktx2"
        flow.write_bytes(data)
        self.source = scene()
        self.source["textures"][1] = texture("flow", data, (2, 2))
        self.reject("dimensions", "/flipbooks/0/flow_texture")
        self.source = scene()
        for at in (0, 12, 16, 20, 24, 28, 32, 36, 40, 44, 48, 52, 56, 60, 64, 72,
                   87, 88, 96, 152, 156, 159, 160, 162, 164, 166, 167, 168, 172, 176,
                   180, 182, 183, 184, 188, 192, 199, 215, 231, 240):
            with self.subTest(offset=at):
                data = image()
                data[at] ^= 1
                flow.write_bytes(data)
                self.reject("texture", "/textures/1/path", "refresh")
        data = image()
        data[165] = 0
        flow.write_bytes(data)
        self.save()
        self.command("refresh", self.file)
        self.command("check", self.file)
        data[165] = 2
        flow.write_bytes(data)
        self.reject("texture", "/textures/1/path", "refresh")
        for data in (image()[:79], image()[:104], image()[:-1], image() + b"\0"):
            flow.write_bytes(data)
            self.reject("texture", "/textures/1/path", "refresh")

    def test_texture_and_book_limits(self):
        for index in range(14):
            extra = copy.deepcopy(self.source["textures"][0])
            extra["id"] = f"tex{index}"
            extra["path"] = f"maps/tex{index}.ktx2"
            (self.file.parent / extra["path"]).write_bytes(image())
            self.source["textures"].append(extra)
            book = copy.deepcopy(self.source["flipbooks"][1])
            book["id"] = f"book{index}"
            self.source["flipbooks"].append(book)
        self.save()
        self.command("check", self.file)
        self.source["textures"].append(dict(extra, id="extra"))
        self.reject("capacity", "/textures")
        self.source["textures"].pop()
        self.source["flipbooks"].append(dict(book, id="extra"))
        self.reject("capacity", "/flipbooks")

        for width, height, layers in ((2048, 1, 1), (1, 2048, 1), (1, 1, 256)):
            data = image(width, height, layers)
            (self.maps / "color.ktx2").write_bytes(data)
            self.source = scene()
            self.source["textures"] = [texture("color", data, (width, height), layers)]
            book = self.source["flipbooks"][1]
            book["frames"] = layers
            self.source["flipbooks"] = [book]
            self.source["emitters"][0]["modules"][-1]["flipbook"] = "plain"
            self.save()
            self.command("check", self.file)
            if layers == 256:
                book["frames"] += 1
                self.reject("range", "/flipbooks/0/frames")
                book["frames"] -= 1
                self.source["textures"][0]["layers"] += 1
                self.reject("range", "/textures/0/layers")
            else:
                axis = int(height > width)
                self.source["textures"][0]["size"][axis] += 1
                self.reject("range", f"/textures/0/size/{axis}")

    def test_texture_byte_limit(self):
        data = image(total=32 * 1024 * 1024)
        color = self.maps / "color.ktx2"
        color.write_bytes(data)
        self.source["textures"][0] = texture("color", data)
        self.save()
        self.command("check", self.file)
        with color.open("ab") as stream:
            stream.write(b"\0")
        self.reject("size", "/textures/0/path")

    def test_asset_budget_includes_every_unique_file(self):
        color = self.maps / "color.ktx2"
        flow = self.maps / "flow.ktx2"
        self.source["textures"][1]["path"] = "maps/color.ktx2"
        self.reject("duplicate_value", "/textures/1/path")
        alias = self.maps / "alias.ktx2"
        os.link(color, alias)
        self.source["textures"][1]["path"] = "maps/alias.ktx2"
        self.reject("duplicate_value", "/textures/1/path")
        self.assertEqual(self.command("schema")["x-maxTotalTextureBytes"], MAX_TOTAL_TEXTURE_BYTES)
        smoke = self.maps / "smoke.ktx2"
        flame_data = image(256, 256, 48)
        flow_data = image(256, 256, 48)
        smoke_data = image(128, 128, 48)
        self.assertGreater(len(flame_data) + len(flow_data) + len(smoke_data), 36 * 1024 * 1024)
        color.write_bytes(flame_data)
        flow.write_bytes(flow_data)
        smoke.write_bytes(smoke_data)
        self.source = scene()
        self.source["textures"] = [
            texture("color", flame_data, (256, 256), 48),
            texture("flow", flow_data, (256, 256), 48),
            dict(texture("smoke", smoke_data, (128, 128), 48), channels="density_rgb_opacity_a"),
        ]
        for book in self.source["flipbooks"]:
            book["frames"] = 48
        self.save()
        self.command("check", self.file)
        smoke.unlink()

        self.source = scene()
        for path, size in ((color, 32 * 1024 * 1024),
                           (flow, MAX_TOTAL_TEXTURE_BYTES - 32 * 1024 * 1024)):
            path.write_bytes(image(total=size))
        self.save()
        self.command("refresh", self.file)
        self.command("check", self.file)
        with flow.open("ab") as stream:
            stream.write(b"x")
        self.reject("size", "/textures/1/path", "refresh")

    def test_texture_layout_and_non_array(self):
        flow = self.maps / "flow.ktx2"

        def with_kvd(kvd):
            data = image()
            data[244:244] = kvd
            struct.pack_into("<II", data, 56, 244, len(kvd))
            for level in range(3):
                offset = 80 + 24 * level
                struct.pack_into("<Q", data, offset,
                                 struct.unpack_from("<Q", data, offset)[0] + len(kvd))
            return data

        data = image()
        data[244:244] = b"junk"
        for level in range(3):
            offset = 80 + 24 * level
            struct.pack_into("<Q", data, offset, struct.unpack_from("<Q", data, offset)[0] + 4)
        flow.write_bytes(data)
        self.reject("texture", "/textures/1/path", "refresh")
        flow.write_bytes(with_kvd(struct.pack("<I", 3) + b"k\0v\0"))
        self.save()
        self.command("refresh", self.file)
        self.command("check", self.file)
        for label, bad_kvd in (
            ("short_header", b"\0\0"),
            ("short_entry", struct.pack("<I", 1) + b"k\0\0\0"),
            ("oversize_entry", struct.pack("<I", 0xffffffff) + b"k\0\0\0"),
            ("empty_key", struct.pack("<I", 2) + b"\0a\0\0"),
            ("missing_nul", struct.pack("<I", 2) + b"ab\0\0"),
            ("short_padding", struct.pack("<I", 3) + b"k\0v"),
            ("nonzero_padding", struct.pack("<I", 3) + b"k\0v\x01"),
        ):
            with self.subTest(kvd=label):
                flow.write_bytes(with_kvd(bad_kvd))
                self.reject("texture", "/textures/1/path", "refresh")
        data = image(layers=0)
        for asset in self.source["textures"]:
            (self.file.parent / asset["path"]).write_bytes(data)
            asset.update(layers=1, sha256=hashlib.sha256(data).hexdigest())
        for book in self.source["flipbooks"]:
            book["frames"] = 1
        self.save()
        self.command("check", self.file)

    def test_bake_verification_and_bounds(self):
        output = self.file.with_suffix(".lfxb")
        self.command("bake", self.file, output)
        self.command("verify", output)
        self.source["editor"]["notes"] = "edited"
        self.save()
        self.command("verify", output, self.file)
        self.source["seed"] += 1
        self.save()
        failure = self.command("verify", output, self.file, success=False)
        self.assertEqual(failure["diagnostics"][0]["code"], "stale_bake")
        content = bytearray(output.read_bytes())
        content[-1] ^= 1
        output.write_bytes(content)
        failure = self.command("verify", output, success=False)
        self.assertEqual(failure["diagnostics"][0]["code"], "bake_tables")
        with output.open("r+b") as stream:
            stream.truncate(8 * 1024 * 1024 + 1)
        failure = self.command("verify", output, success=False)
        self.assertEqual(failure["diagnostics"][0]["code"], "bake_bounds")

    def test_cli_errors_and_publication(self):
        for args, code in ((("unknown",), "usage"), (("check", "missing.json"), "source_io"),
                           (("verify", "missing.lfxb"), "source_io")):
            failure = self.command(*args, success=False)
            self.assertEqual(failure["diagnostics"][0]["code"], code)
        old = Path(str(self.file) + ".lumfx.tmp")
        old.mkdir()
        self.command("fmt", self.file)
        self.assertTrue(old.is_dir())
        color = self.maps / "color.ktx2"
        alias = self.file.with_suffix(".lfxb")
        os.link(color, alias)
        source_alias = self.file.parent / "source.lfxb"
        os.link(self.file, source_alias)
        original = self.file.read_bytes()
        outputs = [color, alias, source_alias, self.maps]
        if os.name == "posix":
            link = self.file.parent / "redirect.lfxb"
            link.symlink_to(color)
            outputs.append(link)
        for output in outputs:
            before = set(self.file.parent.rglob("*"))
            failure = self.command("bake", self.file, output, success=False)
            self.assertEqual(failure["diagnostics"][0]["code"], "output")
            self.assertEqual(set(self.file.parent.rglob("*")), before)
            self.assertEqual(color.read_bytes(), image())
            self.assertTrue(os.path.samefile(color, alias))
            self.assertEqual(self.file.read_bytes(), original)
            self.assertTrue(os.path.samefile(self.file, source_alias))
        target = self.file.parent / "invalid.lfxb"
        target.mkdir()
        before = set(self.file.parent.iterdir())
        failure = self.command("bake", self.file, target, success=False)
        self.assertEqual(failure["diagnostics"][0]["code"], "output")
        self.assertEqual(set(self.file.parent.iterdir()), before)

    def test_publication_near_legacy_path_limit(self):
        # A valid output with no room to append a staging suffix under MAX_PATH.
        length = max(1, min(240, 250 - len(str(self.file.parent))))
        output = self.file.parent / ("x" * length + ".lfxb")
        self.command("bake", self.file, output)
        self.command("verify", output, self.file)

    @unittest.skipUnless(os.name == "posix", "requires a per-process file size limit")
    def test_failed_write_removes_only_its_own_stage(self):
        import resource
        import signal

        def short_write():
            signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
            resource.setrlimit(resource.RLIMIT_FSIZE, (16, 16))

        original = self.file.read_bytes()
        before = set(self.file.parent.iterdir())
        result = subprocess.run([BINARY, "fmt", self.file], cwd=self.root, capture_output=True,
                                check=False, timeout=60, preexec_fn=short_write)
        self.assertEqual(result.returncode, 1, result)
        self.assertEqual(json.loads(result.stdout)["diagnostics"][0]["code"], "output")
        self.assertEqual(self.file.read_bytes(), original)
        self.assertEqual(set(self.file.parent.iterdir()), before)

    def test_redirected_folders_and_case(self):
        expected = "path" if (self.file.parent / "Maps/color.ktx2").exists() else "asset_io"
        for spelling in ("maps/Color.ktx2", "Maps/color.ktx2"):
            with self.subTest(spelling=spelling):
                self.source["textures"][0]["path"] = spelling
                self.reject(expected, "/textures/0/path")
        self.source = scene()
        self.save()
        link = self.root / "alias"
        redirect = self.file.parent / "escape"
        leaf_redirect = self.maps / "link.ktx2"
        if os.name == "nt":
            for folder, target in ((link, self.file.parent), (redirect, self.root),
                                   (leaf_redirect, self.root)):
                subprocess.run(["cmd", "/c", "mklink", "/J", folder, target],
                               check=True, capture_output=True)
                self.addCleanup(folder.rmdir)
        else:
            link.symlink_to(self.file.parent, target_is_directory=True)
            redirect.symlink_to(self.root, target_is_directory=True)
            leaf_redirect.symlink_to(self.root / "outside.ktx2")
        self.command("check", link / self.file.name)
        self.source["textures"][0]["path"] = "escape/absent.ktx2"
        self.reject("path", "/textures/0/path")
        self.source["textures"][0]["path"] = "maps/link.ktx2"
        self.reject("path", "/textures/0/path")

    def test_compact_format_is_stable(self):
        # A compact, valid curve-heavy file whose indented form exceeds the source limit.
        samples = [[i / 32, 1] for i in range(31)] + [[1, 0]]
        emitter = {"space": "local", "max_particles": 1,
                   "modules": [{"op": "spawn", "mode": "persistent", "count": 1}] +
                   [{"op": "life", "opacity": samples}] * 30 +
                   [{"op": "render", "kind": "billboard", "blend": "additive"}]}
        self.source["emitters"] = [dict(emitter, id=f"row{i}") for i in range(32)]
        self.source["events"] = []
        self.assertGreater(len(json.dumps(self.source, indent=2)), 1_000_000)
        self.save()
        self.command("fmt", self.file)
        compact = self.file.read_bytes()
        self.assertNotIn(b"\n", compact)
        self.assertEqual(json.loads(compact), self.source)
        self.command("fmt", self.file)
        self.assertEqual(self.file.read_bytes(), compact)

    def test_cli_refuses_to_replace_the_input_with_a_bake(self):
        original = self.file.read_bytes()
        result = self.command("bake", self.file, self.file, success=False)
        self.assertEqual(result["diagnostics"][0]["code"], "output")
        self.assertEqual(self.file.read_bytes(), original)
        self.file.write_bytes(original.ljust(1_000_000))
        self.command("check", self.file)
        self.file.write_bytes(original.ljust(1_000_001))
        result = self.command("check", self.file, success=False)
        self.assertEqual(result["diagnostics"][0]["code"], "size")


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "--examples":
        schema = Path(__file__).resolve().parents[2] / "docs/schemas/particle-system.v1.schema.json"
        write_examples(json.loads(schema.read_bytes()), Path(sys.argv[2]))
        sys.exit(0)
    BINARY = Path(sys.argv.pop(1)).resolve()
    SCHEMA = Path(sys.argv.pop(1)).resolve()
    HEADER = Path(sys.argv.pop(1)).resolve()
    unittest.main()
