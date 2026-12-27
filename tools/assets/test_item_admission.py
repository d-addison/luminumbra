#!/usr/bin/env python3
"""Small acceptance and refusal cases for the shared evidence format."""

import json
import os
import struct
import sys
import unittest
import wave
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))

from test_check_item import Evidence, author, digest, invoke, load, save
from item_fixtures import EXAMPLES, encoded, flame_burst, miniature_texture, switch_lamp
from item_geometry import Invalid, Pose, Scene, displacement


class Admission(Evidence):
    def change(self, change):
        self.edit("bell.json", change)

    def mutate_glb(self, name, edit):
        path = self.root/name
        data = path.read_bytes()
        size = struct.unpack_from("<I", data, 12)[0]
        g = json.loads(data[20:20+size])
        edit(g)
        chunk = encoded(g)
        chunk += b" "*(-len(chunk) % 4)
        tail = data[20+size:]
        path.write_bytes(struct.pack("<4sIII4s", b"glTF", 2, 20+len(chunk)+len(tail),
                                     len(chunk), b"JSON") + chunk + tail)

    def test_provenance(self):
        for field in ("source", "licence"):
            author(self.root)
            self.different("contract.schema", lambda: self.change(lambda c: c.pop(field)))

    def test_socket_only(self):
        result = self.actor("animation.holds", "socket")
        self.assertTrue(any(89 < f["found"] < 91 for f in result["findings"]))

    def test_flat_or_scaled_prop(self):
        for fault in ("card", "tiny_scale"):
            author(self.root)
            self.actor("animation.props", fault)

    def test_unreviewed_body(self):
        def merge(g):
            g["nodes"].append({"name": "helper"})
            g["scenes"][0]["nodes"].append(len(g["nodes"])-1)
            g["meshes"][0]["primitives"] *= 2

        self.different("rig.bindings", lambda: self.mutate_glb("hand.glb", merge))

    def test_tip_on_auxiliary_surface(self):
        self.actor("animation.holds", "tip")

    def test_cause_is_functional(self):
        lamp = switch_lamp(self.root)
        save(self.root/"bell.json", lamp)
        self.result("design.sequence", code=2)
        light = lamp["actions"]["light"]
        catch = next(s for s in light["steps"] if s["id"] == "catch")
        cause = catch.pop("ignite")
        save(self.root/"bell.json", lamp)
        self.result("design.sequence", code=1)
        catch["ignite"] = cause
        light["required_props"] = ["innocent"]
        save(self.root/"bell.json", lamp)
        self.result("design.sequence", code=1)
        light["required_props"] = []
        lamp["ignition"][cause]["control"] = "slide"
        save(self.root/"bell.json", lamp)
        self.result("design.sequence", code=1)

    def test_decoy(self):
        self.different("model.parts", lambda: author(self.root, model_fault="decoy"))

    def node_levels(self, edit=None):
        def install(g):
            g["extensionsUsed"] = ["MSFT_lod"]
            g["nodes"][2]["extensions"] = {"MSFT_lod": {"ids": [4, 5]}}
            g["nodes"].extend([{"name": "Small", "mesh": 0}, {"name": "Culled"}])
            if edit:
                edit(g)

        self.mutate_glb("bell.glb", install)
        levels = [["Handle", "grip_r", "Arm", replacement] for replacement in ("Small", "Culled")]
        self.change(lambda c: c.update(model_sha256=digest(self.root/"bell.glb"),
                                       lod_nodes=levels))

    def test_node_levels_need_exact_inventories(self):
        self.node_levels()
        self.different("model.parts", lambda: self.change(lambda c: c["lod_nodes"].reverse()))
        self.change(lambda c: c["lod_nodes"].pop())
        self.result("model.parts", code=1)

    def test_alternate_level_decodes_its_own_animation(self):
        def add_track(g):
            channels = g["animations"][0]["channels"]
            channels.append(dict(sampler=0, target=dict(node=4, path="translation")))

        def corrupt_track():
            self.mutate_glb("bell.glb", lambda g: g["animations"][0]["channels"][-1]
                            .update(sampler=7))
            self.change(lambda c: c.update(model_sha256=digest(self.root/"bell.glb")))

        author(self.root, model_fault="frozen_service")
        self.node_levels(add_track)
        result = self.different("model.parts", corrupt_track)
        self.assertEqual([f["found"] for f in result["findings"]], ["invalid index"])

    def test_invalid_node_levels(self):
        def replace(ids):
            return lambda g: g["nodes"][2]["extensions"].update(MSFT_lod={"ids": ids})

        def unequal(g):
            g["nodes"].append({"name": "Tiny"})
            g["nodes"][3]["extensions"] = {"MSFT_lod": {"ids": [6]}}

        def nested(g):
            g["nodes"].extend([{"name": "A"}, {"name": "B"}])
            g["nodes"][3]["extensions"] = {"MSFT_lod": {"ids": [6, 7]}}
            g["scenes"][0]["nodes"].remove(3)
            g["nodes"][2]["children"] = [3]

        for reason, edit in (
            ("unsupported glTF version or required extension",
             lambda g: g.update(extensionsRequired=["MSFT_lod"])),
            ("invalid node LOD declaration", lambda g: g.pop("extensionsUsed")),
            ("invalid node LOD declaration", lambda g: g.update(extensionsUsed="MSFT_lod")),
            ("invalid node LOD declaration", lambda g: g["scenes"].append({"nodes": [0]})),
            ("invalid node LOD count", replace([])),
            ("invalid node LOD count", replace(list(range(8)))),
            ("invalid index", replace([-1, 5])),
            ("invalid index", replace([True, 5])),
            ("invalid index", replace([6, 5])),
            ("node LOD also in hierarchy", replace([3, 5])),
            ("shared node LOD", replace([5, 5])),
            ("unequal node LOD counts", unequal),
            ("nested or unreachable node LOD", nested),
            ("invalid index", lambda g: g["nodes"][4].update(mesh=99)),
            ("unlisted model nodes", lambda g: g["nodes"].append({"name": "Hidden"})),
            ("shared node LOD", lambda g: g["nodes"][3].update(
                extensions={"MSFT_lod": {"ids": [4, 5]}})),
        ):
            with self.subTest(reason=reason, edit=edit):
                author(self.root)
                self.node_levels(edit)
                findings = self.result("model.parts", code=1)["findings"]
                self.assertIn(reason, [f["found"] for f in findings])

    def test_external_images_need_an_embedded_generation(self):
        self.mutate_glb("bell.glb", lambda g: g.update(images=[{"uri": "color.png"}]))
        self.change(lambda c: c.update(model_sha256=digest(self.root/"bell.glb")))
        rows = self.result("model.parts", code=1)["findings"]
        self.assertEqual([r["found"] for r in rows], ["external GLB resource"])

    def test_frozen_service(self):
        author(self.root, model_fault="frozen_service")
        self.result("animation.motion", code=1)

    def test_absent_actor_does_not_hide_unlisted_service_clip(self):
        author(self.root, model_fault="frozen_service")
        self.result("animation.clips", code=2)
        (self.root / "hand.glb").unlink()
        self.change(lambda c: c.update(service_clips=[]))
        findings = self.result("animation.clips", code=1)["findings"]
        self.assertEqual({row["file"] for row in findings}, {"hand.glb", "bell.glb"})
        service = next(row for row in findings if row["file"] == "bell.glb")
        self.assertEqual(service["found"]["extra"], ["repair"])

    def test_teleport_and_paper_use(self):
        self.actor("animation.motion", "jump_arm")
        author(self.root)
        self.different("design.features", lambda: self.change(
            lambda c: c["features"]["pad"].update(control="unknown")))

    def test_no_publication(self):
        self.change(lambda c: c["inputs"].pop("manifest"))
        self.edit("hand.actions.json", lambda d: d.pop("manifest_sha256"))
        self.assertNotEqual(self.result(code=1)["rules"]["action.set"], "pass")

    def test_unpacked_grip(self):
        d = self.actor("action.set", "grip_track")
        self.assertTrue(any(f["field"] == "grip_r.translation" for f in d["findings"]))

    def test_approval(self):
        args = ("check", "bell.json", "--root", self.root, "--json")
        unpinned = invoke(*args)
        self.assertEqual(unpinned.returncode, 2)
        self.assertEqual(json.loads(unpinned.stdout)["status"], "not_checked")
        old = digest(self.root/"bell.json")
        self.change(lambda c: c["features"]["paint"].update(description="Revised"))
        self.edit("bell.bindings.json", lambda w: w.update(
            contract_sha256=digest(self.root/"bell.json")))
        refused = invoke(*args, "--expected-contract-sha256", old)
        self.assertEqual(refused.returncode, 1)
        self.assertEqual(json.loads(refused.stdout)["rules"]["contract.approval"], "fail")

    def test_line_breaks(self):
        for path in ("bad\n", "a/", "a\n/../b", "a\tb"):
            author(self.root)
            self.change(lambda c: c["inputs"].update(model=path))
            self.result("contract.schema", code=1)
        author(self.root)
        self.change(lambda c: c.update(id="bell\n"))
        self.result("contract.schema", code=1)

    def test_aliases(self):
        base = self.root
        (base/"dir").mkdir()
        (base/"dir/reference").write_bytes((base/"drawing.txt").read_bytes())
        (base/"leaf").symlink_to("drawing.txt")
        (base/"alias").symlink_to("dir")
        os.link(base/"dir/reference", base/"hard")
        self.change(lambda c: c["design"].append(dict(c["design"][0], file="dir/reference")))
        for name in ("leaf", "alias/reference", "hard"):
            self.change(lambda c: c["design"][0].update(file=name))
            self.result("design.sources", code=1)

    def test_limits(self):
        for n in (1e20, 10**400):
            self.change(lambda c: c["controls"]["pad"].update(force_n=n))
            d = self.result("contract.schema", code=1)
            self.assertNotIn("KeyError", str(d["findings"]))
        author(self.root)
        with (self.root/"bell.glb").open("ab") as f:
            f.truncate(129 << 20)
        d = self.result("model.parts", code=1)
        self.assertIn("limit", str(d["findings"]))

    def test_hostile_glb(self):
        for data in (b"", b"glTF", b"null", b'{"nodes":['*2000):
            (self.root/"hand.glb").write_bytes(data)
            self.result("animation.props", code=1)
        author(self.root)
        self.mutate_glb("hand.glb", lambda g: g["accessors"][1].update(count=1000000))
        self.result("animation.clips", code=1)

    def test_silent_rebound_wav(self):
        with wave.open(str(self.root/"ring.wav"), "wb") as w:
            w.setparams((1, 2, 8000, 0, "NONE", ""))
            w.writeframes(bytes(256))
        self.pin_resource("ring", "ring.wav")
        result = self.result("effect.cues", code=1)
        self.assertIn("silent PCM", str(result["findings"]))

    def test_flame_marker(self):
        self.different("design.sequence", lambda: self.change(
            lambda c: c["actions"]["tap"]["steps"][1]["markers"].append("flame")))

    def test_registration_fields(self):
        for key in ("rate", "clips", "forbidden_props", "required_hands"):
            author(self.root)
            self.edit("bell.bindings.json", lambda w: w["bindings"]["bell_press"].pop(key))
            self.result("game.binding", code=1)
        for key in ("power", "failures"):
            author(self.root)
            self.edit("bell.bindings.json", lambda w: w.pop(key))
            self.result("game.binding", code=1)

    def test_attachment(self):
        self.actor("rig.bindings", "detached")
        author(self.root)
        self.actor("animation.holds", "mirror")
        author(self.root)
        self.actor("animation.motion", "idle")

    def test_location_and_grouping(self):
        f, = self.result(code=1, contract="missing.json")["findings"]
        self.assertTrue(f["asset_id"] and f["step"])
        d = self.actor("animation.contacts", "finger")
        self.assertTrue(any(f["count"] >= 4 for f in d["findings"]))
        self.assertTrue(all(f["part"] and f["expected"] != f["found"] for f in d["findings"]))

    def test_unknown_and_transitive(self):
        self.edit("hand.body_rig.manifest.json", lambda d: d.update(extra=0))
        self.edit("hand.actions.json", lambda d: d.update(
            manifest_sha256=digest(self.root/"hand.body_rig.manifest.json")))
        self.result("action.set", code=1)
        self.edit("bell.bindings.json", lambda w: w["effects"]["dust"].pop("file"))
        d = self.result("design.features", code=2)
        self.assertIn("ring.wav", {r["path"] for r in d["inputs"]})

    def test_second_scene(self):
        def other(g):
            g["scenes"].append({"nodes": [len(g["nodes"])]})
            g["nodes"].append({"name": "extra", "mesh": 0})
        self.mutate_glb("bell.glb", other)
        self.change(lambda c: c.update(model_sha256=digest(self.root/"bell.glb"),
                                       lod_nodes=[["extra"]]))
        self.different("model.parts", lambda: self.change(lambda c: c.pop("lod_nodes")))

    def test_state_and_custody(self):
        for change in (
            lambda c: c["actions"]["press"]["steps"][2]["start"].append("unknown"),
            lambda c: c["actions"]["press"]["steps"][-1]["stop"].remove("ring"),
            lambda c: c["actions"]["press"]["interrupt"].update(before="stored"),
            lambda c: c["states"]["stored"].append("ring"),
            lambda c: c["actions"]["draw"]["steps"][1].pop("markers"),
        ):
            author(self.root)
            self.different("design.sequence", lambda: self.change(change))

    def test_usage(self):
        for flag in (["--help"], ["--rule", "unknown"]):
            p = invoke("check", "bell.json", "--json", *flag)
            self.assertEqual(p.returncode, 3)
            self.assertEqual(json.loads(p.stdout)["status"], "error")

    def test_reach(self):
        author(self.root, actor_fault="reach")
        self.result("animation.contacts", code=2)
        self.actor("animation.contacts", "finger")

    def test_unpowered(self):
        author(self.root, rigid=True)
        self.assertEqual(self.result()["status"], "pass")
        self.change(lambda c: c["power"]["powered"].append("draw"))
        self.result("design.sequence", code=1)

    def test_restart_and_one_shot(self):
        c = load(self.root/"bell.json")
        steps = c["actions"]["press"]["steps"]
        c["effects"]["dust"]["oneshot"] = True
        c["states"]["ringing"].remove("dust")
        steps[-1]["stop"].remove("dust")
        steps.insert(2, dict(id="first", kind="hold", uses=["pad"], control="pad",
                             window=[8, 10], start=["flash"]))
        steps[3]["window"][0] = 10
        steps[3]["stop"] = ["flash"]
        save(self.root/"bell.json", c)
        self.result("design.sequence", code=2)
        steps[3].pop("stop")
        save(self.root/"bell.json", c)
        self.result("design.sequence", code=1)

    def test_particles_and_bank(self):
        from item_resources import profile
        system = load(EXAMPLES / "particles.json")
        self.assertTrue(profile(system, system["id"], "particle"))
        system["emitters"][0]["modules"][-1]["extra"] = 1
        with self.assertRaises(Invalid):
            profile(system, system["id"], "particle")
        bank = self.root/"bank.json"
        save(bank, {"schema": "audio_bank.v1", "events": {
            "ring": {"file": "ring.wav", "sha256": digest(self.root/"ring.wav")}}})
        self.pin_resource("ring", "bank.json")
        self.result("effect.cues", code=2)
        (self.root/"ring.wav").write_bytes(b"")
        self.result("effect.cues", code=1)

    def test_rest_and_group(self):
        author(self.root, model_fault="group")
        self.change(lambda c: c["model_nodes"].append("group"))
        self.result("model.parts", code=2)
        author(self.root, model_fault="diagonal")
        self.change(lambda c: c["parts"]["arm"].update(
            rest=180, axis=[.57735]*3, range=[0, 180]))
        self.result("model.parts", code=2)

    def test_equivalent_export(self):
        author(self.root, actor_fault="reorder")
        self.result("rig.bindings", code=2)
        self.actor("rig.bindings", "pivot")

    def test_arc(self):
        scene = Scene((self.root/"hand.glb").read_bytes())
        pose = Pose(scene, "tap", 60)
        node = "bell.Handle"
        part = dict(motion="bow", pivot_m=[0, 0, 0], axis=[0, 1, 0])
        scene.triangles(node)
        scene.trs[node]["weights"] = np.array([1.])
        scene.bends[node] = np.array([[.00036, .006, 0]])
        self.assertAlmostEqual(displacement(pose, node, part)[0], 6)
        scene.bends[node] *= [10, 1, 1]
        with self.assertRaises(Invalid):
            displacement(pose, node, part)

    def test_roles_and_grips(self):
        author(self.root, alternate=True)
        self.result("action.set", code=2)
        self.edit("hand.actions.json", lambda d: [
            row.update(mask={"root": 1}) for row in d["entries"]
            if row["action"] == "draw" and row["variant"] == "upper"])
        actions = load(self.root/"hand.actions.json")
        save(self.root/"hand.actions_source.json",
             dict(schema=actions["schema"], entries=actions["entries"]))
        a_sha = digest(self.root/"hand.actions.json")
        s_sha = digest(self.root/"hand.actions_source.json")
        self.change(lambda c: c.update(actions_sha256=a_sha, actions_source_sha256=s_sha))
        self.edit("bell.bindings.json", lambda w: (
            w["assets"].update(actions=a_sha, actions_source=s_sha),
            w.update(contract_sha256=digest(self.root/"bell.json"))))
        result = self.result("action.set", code=1)
        found = [f["found"] for f in result["findings"]]
        self.assertNotIn("action metadata changed", found)
        self.assertNotIn("incomplete or inconsistent action family", found)
        self.assertIn("invalid role mask", found)

    def test_morph_track(self):
        from item_actions import decoded_tracks, identity
        scene = Scene((self.root/"hand.glb").read_bytes())
        scene.morphs = {identity("bend".ljust(64, "\0")): ("thumb_r", 1)}
        data = struct.pack("<4sIIf5I4f", b"LANM", 3, 1, 1, *scene.morphs, 3, 2, 1, 2,
                           0, 1, 0, 1)
        self.assertIn(("thumb_r", "weights"), decoded_tracks(scene, data))
        with self.assertRaises(Invalid):
            decoded_tracks(scene, data[:4]+struct.pack("<I", 2)+data[8:])

    def test_custom_transfer(self):
        c = load(self.root/"bell.json")
        a = c["actions"]["take"] = c["actions"].pop("draw")
        a["interrupt"]["commit"] = "catch"
        a.update(rate=24, forbidden_hands=[])
        a["steps"][1].update(id="catch")
        a["steps"][2].update(id="free")
        c["carry"]["draw"].update(action="take", contact_step="catch", clear_step="free",
                                  contact=5, clear=12, ready=25)
        save(self.root/"bell.json", c)
        self.result("design.sequence", code=2)
        self.change(lambda d: d["carry"]["draw"].update(clear=10))
        self.result("design.sequence", code=1)

    def test_transfer_commit(self):
        for fault in ("commit", "twice", "late"):
            author(self.root)

            def change(c):
                draw = c["actions"]["draw"]
                if fault == "commit":
                    draw["interrupt"]["commit"] = "clear"
                elif fault == "twice":
                    draw["steps"][2]["markers"] = ["link"]
                else:
                    draw["holds"][0]["window"][0] = 5
            self.different("design.sequence", lambda: self.change(change))

    def test_free_hand_and_early_return(self):
        self.change(lambda c: c["actions"]["tap"].update(forbidden_hands=[]))
        self.result("animation.holds", code=2)
        c = load(self.root/"bell.json")
        steps = c["actions"]["press"]["steps"]
        last = steps[-1]
        steps.insert(-1, dict(last, id="return", window=[12, 16], kind="travel"))
        steps[-1] = dict(id="lift", window=[16, 20], kind="release", control="pad", uses=[])
        save(self.root/"bell.json", c)
        self.result("design.sequence", code=2)

    def test_feature_draft(self):
        c = load(self.root/"bell.json")
        save(self.root/"bell.json", {k: c[k] for k in
                                    ("schema", "version", "id", "source", "licence", "features")})
        self.result("design.features", code=2)

    def test_static_matrix_and_optional_node(self):
        def change(g):
            g["nodes"][1]["matrix"] = np.eye(4).flatten().tolist()
            g["animations"][0]["channels"].append(
                {"sampler": 0, "target": {"path": "translation"}})
        self.mutate_glb("hand.glb", change)
        self.result("animation.clips", code=2)

    def test_new_switch_and_cap(self):
        c = switch_lamp(self.root)
        self.assertIn("Switch pad", c["model_nodes"])
        self.assertEqual(c["controls"]["press"]["part"], "press")
        a = load(EXAMPLES / "lamp_steps.json")["actions"]["snuff"]
        self.assertEqual(len(a["required_hands"]), 2)
        self.assertTrue(all(s["touch"]["part"] == "cap" for s in a["steps"]))

    def pin_resource(self, name, file):
        pin = digest(self.root/file)
        self.change(lambda c: c["effects"][name].update(sha256=pin))
        self.edit("bell.bindings.json", lambda w: w["effects"][name].update(
            file=file, sha256=pin))

    def test_texture_pin(self):
        texture = self.root/"map.bin"
        texture.write_bytes(miniature_texture())
        self.edit("dust.json", lambda d: d.update(
            textures=[dict(path=texture.name, sha256=digest(texture))]))
        self.pin_resource("dust", "dust.json")
        receipt = self.result("effect.cues", code=2)
        self.assertIn({"path": texture.name, "sha256": digest(texture)}, receipt["inputs"])
        texture.write_bytes(b"changed")
        self.result("effect.cues", code=1)

    def test_invalid_light(self):
        for bad in (dict(parameters=dict(lumens=0)), dict(unknown=True)):
            author(self.root)
            self.edit("flash.json", lambda d: d.update(bad))
            self.pin_resource("flash", "flash.json")
            self.result("effect.cues", code=1)

    def test_nested_pivot(self):
        from item_actions import pivot_frame
        from types import SimpleNamespace

        check = SimpleNamespace(item="bell", c=load(self.root/"bell.json"))
        scene = Scene((self.root/"hand.glb").read_bytes())
        scene.parents["bell.Arm"] = "bell.Pad"
        scene.parents["bell.Pad"] = "bell.Handle"
        scene.trs["bell.Handle"]["rotation"] = np.array([0., 0., 1., 0.])
        pose = Pose(scene, "press", 60)
        parent, point, axis = pivot_frame(check, pose, check.c["parts"]["arm"],
                                          {"arm"}, 8)
        self.assertIsNone(parent)
        np.testing.assert_allclose(point, [0, 0, .004], atol=1e-7)
        np.testing.assert_allclose(axis, [0, -1, 0])

    def test_mixed_targets(self):
        def change(g):
            primitives = g["meshes"][0]["primitives"]
            primitives.append(dict(attributes={"POSITION": 0}, targets=[{"POSITION": 0}]))
        self.mutate_glb("hand.glb", change)
        scene = Scene((self.root/"hand.glb").read_bytes())
        scene.triangles("bell.Handle")
        self.assertFalse(scene.bends["bell.Handle"][0].any())
        self.assertTrue(scene.bends["bell.Handle"][1].any())

    def test_skinned_prop(self):
        author(self.root, actor_fault="prop")

        def change(g):
            j = next(i for i, n in enumerate(g["nodes"]) if n["name"] == "hand_r")
            g["skins"] = [dict(joints=[j])]
            prop = next(n for n in g["nodes"] if n["name"] == "Splint")
            prop.update(skin=0, mesh=1)
            accessor = len(g["accessors"])
            offset = g["buffers"][0]["byteLength"]
            for size, component in ((12, 5121), (48, 5126)):
                g["accessors"].append(dict(type="VEC4", componentType=component, count=3,
                                           bufferView=len(g["bufferViews"])))
                g["bufferViews"].append(dict(buffer=0, byteOffset=offset, byteLength=size))
                offset += size
            g["buffers"][0]["byteLength"] = offset
            attrs = dict(POSITION=0, JOINTS_0=accessor, WEIGHTS_0=accessor+1)
            g["meshes"].append(dict(primitives=[dict(attributes=attrs)]))

        self.mutate_glb("hand.glb", change)
        path = self.root/"hand.glb"
        data = bytearray(path.read_bytes()) + bytes(12) + struct.pack("<4f", 1, 0, 0, 0)*3
        offset = 20 + struct.unpack_from("<I", data, 12)[0]
        struct.pack_into("<I", data, 8, len(data))
        struct.pack_into("<I", data, offset, len(data)-offset-8)
        path.write_bytes(data)
        self.change(lambda c: [a.update(required_props=["Splint"]) for a in c["actions"].values()])
        self.result("animation.props", code=2)
        self.change(lambda c: c["actions"]["draw"].update(required_props=[]))
        self.result("animation.props", code=1)

    def test_no_mislabelled_source(self):
        c = switch_lamp(self.root)
        c["ignition"]["internal"].update(part="wrap")
        save(self.root/"bell.json", c)
        self.result("design.sequence", code=1)

    def test_reissued_manifest(self):
        manifest = self.root/"hand.body_rig.manifest.json"
        doc = load(manifest)
        doc["rig_source_sha256"] = "b" * 64
        manifest.write_bytes(encoded(doc))
        self.edit("hand.actions.json", lambda a: a.update(manifest_sha256=digest(manifest)))
        self.edit("bell.bindings.json", lambda w: w["assets"].update(
            manifest=digest(manifest), actions=digest(self.root/"hand.actions.json")))
        d = self.result(code=1)
        self.assertEqual(d["rules"]["action.set"], "pass")
        self.assertEqual(d["rules"]["game.binding"], "fail")

    def test_false_usage(self):
        self.change(lambda c: c["actions"]["tap"]["steps"][1].update(uses=["pad"]))
        self.result("design.features", code=1)

    def test_extra_hand(self):
        def hand(c):
            c["probes"]["third"] = dict(node="hand_l", hand="auxiliary", tip=True,
                                         offset_m=[0, .01, 0])
            c["actions"]["tap"]["forbidden_hands"].append("auxiliary")
        self.change(hand)
        self.result("animation.holds", code=2)
        self.change(lambda c: c["probes"]["third"].update(tip=False))
        self.result("animation.holds", code=1)

    def test_malformed_documents(self):
        for raw in (b'{"a":NaN}', b'{"a":1e500}', b'["\\ud800"]', b'null', b'{}', b'[]',
                    b'['*1000+b'0'+b']'*1000):
            (self.root/"bell.json").write_bytes(raw)
            record = self.result(code=1)
            self.assertEqual(record["rules"]["contract.schema"], "fail")
            self.assertTrue(record["findings"])

    def test_wired_flame(self):
        c = load(self.root/"bell.json")
        w = load(self.root/"bell.bindings.json")
        actions = load(self.root/"hand.actions.json")
        c["ignition"] = {"heat": dict(part="arm", control="pad", circuit=["arm"], heat="flash")}
        flame_burst(self.root, "dust")
        w["ignition"] = c["ignition"]
        for table in (c, w):
            table["effects"]["dust"].update(
                flame=True, part="arm", sha256=digest(self.root/"dust.json"))
            table["states"]["ringing"].remove("dust")
        steps = c["actions"]["press"]["steps"]
        steps[2]["window"][1] = 10
        steps[2]["start"].remove("dust")
        steps.insert(3, dict(id="catch", kind="hold", control="pad", window=[10, 12],
                             uses=["pad"], ignite="heat", start=["dust"], markers=["flame"]))
        steps[-1]["markers"] = ["flame"]
        w["bindings"]["bell_press"]["steps"] = steps
        cue = next(e for e in w["cues"]["press"] if e["effect"] == "dust" and e["op"] == "start")
        cue.update(step="catch", frame=10, ignite="heat")
        for row in actions["entries"]:
            if row["action"] == "press":
                row["markers"].extend([dict(frame=i, kind="flame") for i in (10, 12)])
        save(self.root/"hand.actions.json", actions)
        save(self.root/"hand.actions_source.json",
             dict(schema=actions["schema"], entries=actions["entries"]))
        w["assets"]["actions_source"] = digest(self.root/"hand.actions_source.json")
        c["actions_source_sha256"] = w["assets"]["actions_source"]
        w["assets"]["actions"] = digest(self.root/"hand.actions.json")
        c["actions_sha256"] = w["assets"]["actions"]
        save(self.root/"bell.json", c)
        w["contract_sha256"] = digest(self.root/"bell.json")
        save(self.root/"bell.bindings.json", w)
        self.assertEqual(self.result()["status"], "pass")
        cue.pop("ignite")
        save(self.root/"bell.bindings.json", w)
        self.result("effect.cues", code=1)
        w["ignition"] = {}
        save(self.root/"bell.bindings.json", w)
        self.result("game.binding", code=1)

    def _refresh_manifest_pins(self, manifest_doc):
        manifest = self.root/"hand.body_rig.manifest.json"
        manifest.write_bytes(encoded(manifest_doc))
        m_sha = digest(manifest)
        self.edit("hand.actions.json", lambda a: a.update(manifest_sha256=m_sha))
        a_sha = digest(self.root/"hand.actions.json")
        self.change(lambda c: c.update(manifest_sha256=m_sha, actions_sha256=a_sha))
        self.edit("bell.bindings.json", lambda w: (
            w["assets"].update(manifest=m_sha, actions=a_sha),
            w.update(contract_sha256=digest(self.root/"bell.json"))))

    def test_published_mesh(self):
        data = (self.root/"hand.lmesh").read_bytes()
        magic, version, v_count, i_count, j_count = struct.unpack_from("<4sIIII", data, 0)
        self.assertEqual((magic, version, v_count, i_count, j_count), (b"LMS2", 1, 9, 9, 4))
        self.assertEqual(len(data), 36 + 40 * v_count + 4 * i_count + 112 * j_count)
        # Truncated mesh with refreshed pins must fail in LMS2 decode, not hash check.
        (self.root/"hand.lmesh").write_bytes(data[:-1])
        m = load(self.root/"hand.body_rig.manifest.json")
        m["mesh"].update(bytes=len(data) - 1, sha256=digest(self.root/"hand.lmesh"))
        self._refresh_manifest_pins(m)
        result = self.result("action.set", code=1)
        found = [f["found"] for f in result["findings"]]
        self.assertNotIn("action asset hash or size mismatch", found)
        self.assertIn("truncated LMS2 payload", found)

    def test_invalid_published_mesh_with_refreshed_pins(self):
        # Reviewer counterexample #3: 1-byte mesh, unsupported .stl, shifted vertex, bad joint.
        def check_bad(filename, content, expected_substr, *, refresh_companion_projection=False):
            author(self.root)
            mesh = self.root/filename
            mesh.write_bytes(content)
            m = load(self.root/"hand.body_rig.manifest.json")
            m["mesh"] = {"bytes": len(content), "file": filename, "sha256": digest(mesh)}
            if refresh_companion_projection:
                from item_fixtures import assemble_companion
                rig = load(self.root/"hand.body_rig.json")
                j_off = 36 + 40 * 9 + 4 * 9
                import hashlib
                rig["pins"]["projection_sha256"] = hashlib.sha256(content[j_off:]).hexdigest()
                rig_doc, rig_bytes = assemble_companion(rig["authority"], rig["visual"], rig["pins"])
                (self.root/"hand.body_rig.json").write_bytes(rig_bytes)
                m["companion"].update(
                    bytes=len(rig_bytes), sha256=digest(self.root/"hand.body_rig.json"),
                    authority_sha256=rig_doc["authority_sha256"],
                    visual_sha256=rig_doc["visual_sha256"])
            self._refresh_manifest_pins(m)
            result = self.result(code=1)
            self.assertEqual(result["rules"]["action.set"], "fail")
            self.assertTrue(any(expected_substr in str(f["found"]) for f in result["findings"]),
                            result["findings"])

        # 1. One-byte published mesh.
        check_bad("hand.lmesh", b"x", "truncated published mesh")
        # 2. Unsupported .stl format with valid binary STL bytes.
        stl = bytearray(struct.pack("<80sI", b"Rigid landmarks", 1))
        stl.extend(struct.pack("<12fH", 0, 0, 1, -9, -9, 0, 9, -9, 0, 0, 9, 0, 0))
        check_bad("hand.stl", bytes(stl), "unsupported published mesh format")
        # 3. Corrupted geometry (shifted vertex position) with valid LMS2 structure.
        author(self.root)
        shifted = bytearray((self.root/"hand.lmesh").read_bytes())
        x0, = struct.unpack_from("<f", shifted, 36)
        struct.pack_into("<f", shifted, 36, x0 + 0.05)
        check_bad("hand.lmesh", bytes(shifted), "published mesh geometry disagrees with actor body")
        # 4. Corrupted joint pose in LMS2 with refreshed projection_sha256.
        author(self.root)
        bad_joint = bytearray((self.root/"hand.lmesh").read_bytes())
        j2_t_off = 36 + 40 * 9 + 4 * 9 + 112 * 2 + 72
        struct.pack_into("<f", bad_joint, j2_t_off, 0.25)
        check_bad("hand.lmesh", bytes(bad_joint), "published mesh joint pose disagrees with actor",
                  refresh_companion_projection=True)


if __name__ == "__main__":
    unittest.main()
