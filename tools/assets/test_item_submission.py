#!/usr/bin/env python3
"""Regression submissions for publication, measured geometry and complete receipts."""

import json
import os
import shutil
import struct
import sys
import unittest
from wave import open as open_wave
from copy import deepcopy
from pathlib import Path
from types import SimpleNamespace

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))

import item_fixtures
import test_item_admission
from check_item import Check, violations
from item_actions import pivot_frame, rig_roles
from item_geometry import Invalid, Pose, Scene, identity, posed_faces, same_mesh
from item_resources import profile
from test_check_item import Evidence, HERE, author, digest, invoke, load, save


def lamp_profile():
    return load(item_fixtures.EXAMPLES / "particles.json")


class Submission(Evidence):
    mutate_glb = test_item_admission.Admission.mutate_glb
    change = test_item_admission.Admission.change

    def node(self, name, **changes):
        def update(g):
            next(n for n in g["nodes"] if n["name"] == name).update(changes)
        self.mutate_glb("hand.glb", update)

    def publish_source(self):
        actions = load(self.root/"hand.actions.json")
        actions.pop("manifest_sha256")
        save(self.root/"hand.actions_source.json", actions)
        return digest(self.root/"hand.actions_source.json")

    def edit_scene(self, file, edit):
        path = self.root/file
        scene = Scene(path.read_bytes())
        g, blob = scene.doc, bytearray(scene.bin)

        def vectors(rows, *, indices=False, joints=False):
            component, dtype = (5121, "u1") if joints else (
                (5125, "<u4") if indices else (5126, "<f4"))
            values = np.asarray(rows, dtype=dtype)
            index = len(g["accessors"])
            kind = "SCALAR" if values.ndim == 1 else "VEC"+str(values.shape[1])
            g["accessors"].append(dict(type=kind, componentType=component,
                                       count=len(values), bufferView=len(g["bufferViews"])))
            g["bufferViews"].append(dict(buffer=0, byteOffset=len(blob), byteLength=values.nbytes))
            blob.extend(values.tobytes())
            return index

        edit(g, vectors)
        item_fixtures.write_glb(path, g, blob)

    def test_static_pad_morphs(self):
        def pad(g, prefix):
            parent = next(n for n in g["nodes"] if n["name"] == prefix+"Pad")
            parent["children"] = [len(g["nodes"])]
            g["nodes"].append(dict(name=prefix+"Face", mesh=parent.pop("mesh")))

        self.mutate_glb("bell.glb", lambda g: pad(g, ""))
        self.mutate_glb("hand.glb", lambda g: pad(g, "bell."))

        def declare(c):
            c["model_nodes"].append("Face")
            c["parts"]["button"]["surface"] = "Face"
            c.update(actor_sha256=digest(self.root/"hand.glb"),
                     model_sha256=digest(self.root/"bell.glb"))

        self.change(declare)
        self.result("rig.bindings", "animation.contacts", code=2)
        self.change(lambda c: c["probes"]["thumb_r"].update(offset_m=[.12, 0, 0]))
        self.result("animation.contacts", code=1)

        def shift(g, vectors, distance):
            delta = vectors([[distance, 0, 0]]*3)
            g["nodes"][-1].update(mesh=len(g["meshes"]), weights=[0, 1])
            g["meshes"].append(dict(primitives=[dict(attributes=dict(POSITION=0),
                                                      targets=[dict(POSITION=0),
                                                               dict(POSITION=delta)])]))

        self.edit_scene("hand.glb", lambda g, v: shift(g, v, .12))
        self.change(lambda c: c.update(actor_sha256=digest(self.root/"hand.glb")))
        rows = self.result("rig.bindings", code=1)["findings"]
        self.assertIn("missing or extra attachment transform or morph weights",
                      [r["found"] for r in rows])
        rows = self.result("animation.contacts", code=1)["findings"]
        self.assertIn("contact needs a rigid pad", [r["found"] for r in rows])
        # Identical base faces and weights, different second target.
        self.edit_scene("bell.glb", lambda g, v: shift(g, v, .01))
        self.change(lambda c: c.update(model_sha256=digest(self.root/"bell.glb")))
        rows = self.result("rig.bindings", code=1)["findings"]
        self.assertTrue(any(r["found"] == "different attachment geometry" for r in rows))

    def test_morphed_hold_surface(self):
        def morph(g):
            handle = next(n for n in g["nodes"] if n["name"] == "bell.Handle")
            handle.update(mesh=len(g["meshes"]), weights=[.25, .5])
            g["meshes"].append(dict(primitives=[dict(attributes=dict(POSITION=0),
                                                      targets=[dict(POSITION=0)]*2)]))
        result = self.different("animation.holds", lambda: self.mutate_glb("hand.glb", morph))
        self.assertIn("contact needs a rigid pad", [r["found"] for r in result["findings"]])

    def test_extracted_palette(self):
        author(self.root, actor_fault="helper_tracks")
        self.change(lambda c: [a.update(required_props=["Bench"], grip_slide_mm=2)
                               for a in c["actions"].values()])
        self.result("action.set", "animation.motion", "animation.props", code=2)
        author(self.root, actor_fault="grip_track")
        self.result("action.set", code=1)

    def test_required_world_area(self):
        author(self.root, actor_fault="prop")
        self.node("Splint", scale=[1, 0, 0])
        self.result("animation.props", code=2)
        self.node("Splint", scale=[1, 1, 0])
        self.result("animation.props", code=1)
        self.change(lambda c: [a.update(required_props=["Splint"]) for a in c["actions"].values()])
        self.result("animation.props", code=2)
        for scale in ([1, 0, 0], [1e-30, 0, 0], [1, 0, 1]):
            self.node("Splint", scale=scale)
            self.result("animation.props", code=1)
        # Inherited ancestor 1D collapse must also fail required_props.
        def collapse_parent(g):
            idx = next(i for i, n in enumerate(g["nodes"]) if n["name"] == "Splint")
            g["nodes"][idx]["scale"] = [1, 1, 1]
            g["scenes"][0]["nodes"].remove(idx)
            holder = len(g["nodes"])
            g["nodes"].append(dict(name="Holder", scale=[1, 0, 0], children=[idx]))
            g["scenes"][0]["nodes"].append(holder)
        self.mutate_glb("hand.glb", collapse_parent)
        self.result("animation.props", code=1)

    def test_tiny_required_and_near_props(self):
        author(self.root, actor_fault="prop")
        self.node("Splint", translation=[0, 0, 0])

        def need(c):
            for a in c["actions"].values():
                a.update(required_props=["Splint"])
            c["actions"]["press"]["steps"][0].update(
                near=dict(socket="grip_r", prop="Splint", max_mm=1))

        self.change(need)
        self.result("animation.props", "animation.contacts", code=2)
        self.node("Splint", scale=[1, 1, 0])
        self.result("animation.props", "animation.contacts", code=2)

        def too_small():
            rows = self.result("animation.props", code=1)["findings"]
            self.assertIn("absent or hidden", [r["found"] for r in rows])
            rows = self.result("animation.contacts", code=1)["findings"]
            self.assertIn("hidden or undersized source prop", [r["found"] for r in rows])

        self.node("Splint", scale=[3e-5]*3)
        too_small()
        self.node("Splint", scale=[10, .003, 1])
        too_small()

        def meter(g, vectors):
            pos = vectors([[0, 0, 0], [1, 0, 0], [0, 1, 0]])
            g["meshes"].append(dict(primitives=[dict(attributes=dict(POSITION=pos))]))
        self.edit_scene("hand.glb", meter)
        self.node("Splint", mesh=1, scale=[1e-6]*3)
        too_small()

    def test_prop_area_sums_deformed_faces(self):
        author(self.root, actor_fault="prop")
        self.change(lambda c: [a.update(required_props=["Splint"]) for a in c["actions"].values()])
        self.change(lambda c: c["actions"]["press"]["steps"][0].update(
            near=dict(socket="grip_r", prop="Splint", max_mm=1)))

        def faces(g, vectors):
            lower = vectors([[.009, -.009, 0], [-.009, -.009, 0], [0, -.027, 0]])
            prims = [dict(attributes=dict(POSITION=i), targets=[dict(POSITION=i)]*2)
                     for i in (0, lower)]
            g["meshes"].append(dict(primitives=prims))
        self.edit_scene("hand.glb", faces)
        # Each face covers 3.645 mm² after morphing and scaling.
        self.node("Splint", mesh=1, weights=[.25, .25], scale=[.1]*3, translation=[0]*3)
        self.result("animation.props", "animation.contacts", code=2)
        self.node("Splint", weights=[0, 0])
        self.result("animation.props", code=1)
        self.result("animation.contacts", code=1)
        self.node("Splint", weights=[.25, .25])
        self.mutate_glb("hand.glb", lambda g: g["meshes"][1]["primitives"].__setitem__(
            1, g["meshes"][1]["primitives"][0]))
        self.result("animation.props", code=1)
        self.result("animation.contacts", code=1)

    def test_repeated_world_faces(self):
        face = np.array([[0., 0., 0.], [.018, 0., 0.], [0., .018, 0.]])
        repeated = np.tile([face, face[::-1]], (12500, 1, 1))
        self.assertFalse(posed_faces(repeated*.001)[2])
        self.assertFalse(posed_faces(repeated*.15)[2])
        self.assertTrue(posed_faces(repeated*.2)[2])

    def test_exchanged_splint_faces(self):
        author(self.root, actor_fault="prop")

        def exchange(g, vectors):
            points = np.array([[0., 0., 0.], [.018, 0., 0.], [0., .018, 0.]])
            zeros = np.zeros_like(points)
            pos = vectors(np.vstack((points, zeros)))
            delta = vectors(np.vstack((-points, points)))
            prop = next(n for n in g["nodes"] if n["name"] == "Splint")
            prop.update(mesh=1, weights=[1])
            prim = dict(attributes=dict(POSITION=pos), targets=[dict(POSITION=delta)])
            g["meshes"].append(dict(primitives=[prim]))

        self.edit_scene("hand.glb", exchange)
        rows = self.result("animation.props", code=1)["findings"]
        self.assertTrue(any(r["part"] == "Splint" and r["found"]["visible"] == "Splint"
                            for r in rows))
        self.change(lambda c: [a.update(required_props=["Splint"]) for a in c["actions"].values()])
        self.result("animation.props", code=2)

    def test_skinned_face_opens(self):
        author(self.root, actor_fault="prop")

        def open_face(g, vectors):
            hand = next(i for i, n in enumerate(g["nodes"]) if n["name"] == "hand_r")
            tip = len(g["nodes"])
            g["nodes"][hand]["children"].append(tip)
            g["nodes"].append(dict(name="End", translation=[0, .018, 0]))
            g["skins"] = [dict(joints=[hand, tip])]
            attrs = dict(POSITION=vectors([[0, 0, 0], [.018, 0, 0], [0, 0, 0]]),
                         JOINTS_0=vectors([[0]*4, [0]*4, [1, 0, 0, 0]], joints=True),
                         WEIGHTS_0=vectors([[1, 0, 0, 0]]*3))
            g["meshes"].append(dict(primitives=[dict(attributes=attrs)]))
            next(n for n in g["nodes"] if n["name"] == "Splint").update(mesh=1, skin=0)

        self.edit_scene("hand.glb", open_face)
        rows = self.result("animation.props", code=1)["findings"]
        self.assertTrue(any(r["part"] == "Splint" and r["found"]["visible"] == "Splint"
                            for r in rows))
        self.change(lambda c: [a.update(required_props=["Splint"]) for a in c["actions"].values()])
        self.result("animation.props", code=2)

    def test_step_prop_edges(self):
        author(self.root, actor_fault="prop")

        def show(g, vectors):
            prop = next(i for i, n in enumerate(g["nodes"]) if n["name"] == "Splint")
            g["nodes"][prop]["scale"] = [0]*3
            times = vectors([0, .125, .25, .3125])
            scales = vectors([[0]*3, [1]*3, [0]*3, [1]*3])
            for anim in g["animations"]:
                if anim["name"].startswith("tap"):
                    anim["channels"].append(dict(sampler=len(anim["samplers"]),
                                                 target=dict(node=prop, path="scale")))
                    anim["samplers"].append(dict(input=times, output=scales, interpolation="STEP"))

        def declare(c):
            tap = c["actions"]["tap"]
            tap["rate"] = 64
            for s, window in zip(tap["steps"], ([0, 8], [8, 16], [16, 20])):
                s["window"] = window
            tap["steps"][1]["required_props"] = ["Splint"]

        self.edit_scene("hand.glb", show)
        self.change(declare)
        rows = self.result("animation.props", code=1)["findings"]
        self.assertEqual({r["found"]["by_frame"] for r in rows}, {20})
        self.change(lambda c: c["actions"]["tap"]["steps"][-1].update(window=[16, 19]))
        self.result("animation.props", code=2)

    def test_geometry_budget(self):
        author(self.root, actor_fault="prop")

        def expand(g, vectors):
            index = vectors(np.tile([0, 1, 2], 10000), indices=True)
            prim = dict(attributes=dict(POSITION=0), indices=index, targets=[dict(POSITION=0)]*16)
            g["meshes"].append(dict(primitives=[prim]*10))
            next(n for n in g["nodes"] if n["name"] == "Splint").update(mesh=1)
        self.edit_scene("hand.glb", expand)
        path = self.root/"hand.glb"
        scene = Scene(path.read_bytes())
        with self.assertRaisesRegex(Invalid, "geometry byte limit"):
            scene.triangles("Splint")

    def test_large_common_offset(self):
        def offset(g):
            body = next(i for i, n in enumerate(g["nodes"]) if n["name"] == "body")
            roots = g["scenes"][0]["nodes"]
            roots.remove(body)
            roots.append(len(g["nodes"]))
            g["nodes"].append(dict(name="Stage", translation=[1e20]*3, children=[body]))

        result = self.different("animation.contacts", lambda: self.mutate_glb("hand.glb", offset))
        self.assertIn("transform outside physical precision range",
                      [r["found"] for r in result["findings"]])

    def test_unweighted_thumb(self):
        author(self.root, actor_fault="prop")
        item_fixtures.skin_prop(self.root/"hand.glb", 5121)

        def detach(g):
            thumb = next(i for i, n in enumerate(g["nodes"]) if n["name"] == "thumb_r")
            g["nodes"][thumb].pop("mesh")
            g["skins"][0]["joints"].append(thumb)

        self.mutate_glb("hand.glb", detach)
        self.change(lambda c: (c["body_meshes"].remove("thumb_r"),
                               c["body_meshes"].append("Splint"),
                               c.update(actor_sha256=digest(self.root/"hand.glb"))))
        rows = self.result("rig.bindings", code=1)["findings"]
        self.assertIn("probe needs an effective skin influence or rigid hand",
                      [r["found"] for r in rows])

    def test_turning_arm_morph(self):
        def morph(g, vectors):
            arm = next(i for i, n in enumerate(g["nodes"]) if n["name"] == "bell.Arm")
            g["nodes"][arm].update(mesh=1)
            delta = vectors([[.1, 0, 0]]*3)
            prim = dict(attributes=dict(POSITION=0), targets=[dict(POSITION=delta)])
            g["meshes"].append(dict(primitives=[prim]))
            anim = next(a for a in g["animations"] if a["name"] == "press")
            anim["channels"].append(dict(sampler=len(anim["samplers"]),
                                         target=dict(node=arm, path="weights")))
            anim["samplers"].append(dict(input=anim["samplers"][0]["input"],
                                         output=vectors([0, 0, 1, 1, 0])))

        result = self.different("animation.motion", lambda: self.edit_scene("hand.glb", morph))
        self.assertIn("undeclared spring", [r["found"] for r in result["findings"]])

    def test_animated_probe_scale(self):
        for scale, offset in (([10]*3, -.004), ([-1, 1, 1], .04), ([2, .5, 1], -.02)):
            with self.subTest(scale=scale):
                author(self.root, actor_fault="finger")
                self.change(lambda c: c["probes"]["thumb_r"].update(offset_m=[offset, 0, 0]))

                def stretch(g, vectors):
                    thumb = next(i for i, n in enumerate(g["nodes"]) if n["name"] == "thumb_r")
                    values = vectors([scale]*5)
                    for anim in g["animations"]:
                        if anim["name"].startswith("press"):
                            anim["channels"].append(dict(sampler=len(anim["samplers"]),
                                                         target=dict(node=thumb, path="scale")))
                            anim["samplers"].append(dict(input=anim["samplers"][0]["input"],
                                                         output=values))

                self.edit_scene("hand.glb", stretch)
                rows = self.result("animation.contacts", code=1)["findings"]
                self.assertTrue(any("rigid world transform" in r["found"] for r in rows))

    def test_inherited_probe_reflection(self):
        def landmark(g, vectors):
            pos = vectors([[0, 0, 0], [.001, 0, 0], [0, .001, 0]])
            hand = next(n for n in g["nodes"] if n["name"] == "hand_l")
            hand.update(mesh=len(g["meshes"]))
            g["meshes"].append(dict(primitives=[dict(attributes=dict(POSITION=pos))]))

        def mirror(g):
            body = next(n for n in g["nodes"] if n["name"] == "body")
            idx = next(i for i, n in enumerate(g["nodes"]) if n["name"] == "hand_l")
            body["children"].remove(idx)
            body["children"].append(len(g["nodes"]))
            g["nodes"].append(dict(name="Mirror", scale=[-1, 1, 1], children=[idx]))

        self.edit_scene("hand.glb", landmark)
        result = self.different("animation.holds", lambda: self.mutate_glb("hand.glb", mirror))
        self.assertIn("probe needs a proper rigid world transform",
                      [r["found"] for r in result["findings"]])

    def test_turning_parent(self):
        parent = dict(node="Lever")
        child = dict(node="Wheel", pivot_m=[.045, 0, .045], axis=[0, 0, -1])
        c = dict(parts=dict(clutch=parent, tyre=child))
        names = ["wheel."+p["node"] for p in (parent, child)]
        parents = {names[1]: names[0], names[0]: "wheel.LOD0", "wheel.LOD0": "wheel"}
        q = np.radians(15)
        pose = SimpleNamespace(scene=SimpleNamespace(parents=parents), frames=np.array([0]),
                               get=lambda n, k: np.array([[0, 0, np.sin(q), np.cos(q)]]
                                                         if k == "rotation" else [[1, 0, 0]]))
        check = SimpleNamespace(c=c, item="wheel")
        name, point, axis = pivot_frame(check, pose, child, {"clutch", "tyre"}, 0)
        self.assertEqual(name, "clutch")
        np.testing.assert_allclose(point, child["pivot_m"])
        np.testing.assert_allclose(axis, child["axis"], atol=.0001)

    def test_pivot_lasso(self):
        def nest(g):
            arm = next(i for i, n in enumerate(g["nodes"]) if n["name"] == "bell.Arm")
            base = len(g["nodes"])
            g["nodes"][0]["children"].remove(arm)
            g["nodes"][0]["children"].append(base)
            g["nodes"].extend([dict(name="bell.Base", children=[base+1]),
                               dict(name="bell.Post", children=[arm])])

        def parts(c):
            for name, parent in (("base", None), ("post", "base")):
                c["parts"][name] = dict(c["parts"]["arm"], node=name.title(), parent=parent,
                                        surface="Arm", pivot_m=[0, 0, 0])
            c["parts"]["arm"]["parent"] = "post"

        def publish(d):
            for row in d["entries"]:
                if row["action"] == "press":
                    arm, = row["pivots"]
                    base = dict(id="base", parent=None, point_m=[0, 0, 0], axis=[0, 1, 0],
                                keys=[[0, 0], [20, 0]])
                    row["pivots"] = [base, dict(base, id="post", parent="base"),
                                     dict(arm, parent="post")]

        self.mutate_glb("hand.glb", nest)
        self.change(parts)
        self.edit("hand.actions.json", publish)
        self.publish_source()
        result = self.different("action.set", lambda: self.change(
            lambda c: c["parts"]["base"].update(parent="post")))
        self.assertNotIn("incomplete", result)
        self.assertTrue(any(r["found"] == "pivot cycle" for r in result["findings"]))

    def test_snapshot(self):
        from item_limits import Files
        snap = self.root/"snapshot"
        author(snap)
        linked = self.root/"linked"
        shutil.copytree(snap, linked, copy_function=os.link)
        (self.root/"current").symlink_to(linked, target_is_directory=True)
        for path in (linked, self.root/"current"):
            proc = invoke("check", "bell.json", "--root", path, "--expected-contract-sha256",
                          digest(path/"bell.json"))
            self.assertEqual(proc.returncode, 0, proc.stdout)
        # Hardlinked checker install (e.g. item_contract.schema.json with st_nlink == 2) works.
        schema_a = self.root/"schema_a"
        schema_b = self.root/"schema_b"
        schema_a.mkdir()
        schema_b.mkdir()
        shutil.copyfile(HERE/"item_contract.schema.json", schema_a/"item_contract.schema.json")
        os.link(schema_a/"item_contract.schema.json", schema_b/"item_contract.schema.json")
        self.assertEqual((schema_b/"item_contract.schema.json").stat().st_nlink, 2)
        self.assertTrue(Files(schema_b).read("item_contract.schema.json"))

    def test_mount_drift(self):
        for fault in ("root_flip", "root_float"):
            author(self.root)
            self.actor("animation.motion", fault)
        author(self.root, alternate=True)
        self.result("animation.holds", code=2)
        self.node("other_grip", translation=[10, 0, 0])
        self.result("animation.holds", code=1)

    def test_declared_grip_roll(self):
        def roll(g, vectors):
            root = next(i for i, n in enumerate(g["nodes"]) if n["name"] == "bell")
            half = np.radians([0, 90, 90, 45, 0])
            values = vectors([[np.sin(t), 0, 0, np.cos(t)] for t in half])
            for anim in g["animations"]:
                if anim["name"].startswith("tap"):
                    anim["channels"].append(dict(sampler=len(anim["samplers"]),
                                                 target=dict(node=root, path="rotation")))
                    anim["samplers"].append(dict(input=anim["samplers"][0]["input"],
                                                 output=values))

        self.edit_scene("hand.glb", roll)
        self.result("animation.motion", code=1)
        spec = dict(grip_roll_deg=180, roll_axis=[1, 0, 0], hit_roll_deg=180)
        actor = digest(self.root/"hand.glb")
        self.change(lambda c: (c.update(actor_sha256=actor),
                               c["actions"]["tap"].update(spec)))
        self.edit("bell.bindings.json", lambda w: (
            w["bindings"]["bell_tap"].update(spec),
            w["assets"].update(actor=actor),
            w.update(contract_sha256=digest(self.root/"bell.json"))))
        self.assertEqual(self.result()["status"], "pass")
        self.change(lambda c: c["actions"]["tap"].update(roll_axis=[0, 1, 0]))
        rows = self.result("animation.motion", code=1)["findings"]
        self.assertIn("off-axis grip swing", [r["found"] for r in rows])
        self.change(lambda c: c["actions"]["tap"].update(spec))
        self.change(lambda c: c["actions"]["tap"].update(grip_roll_deg=150))
        rows = self.result("animation.motion", code=1)["findings"]
        self.assertTrue(any(r["field"].endswith(".mount.rotation") for r in rows))
        self.change(lambda c: c["actions"]["tap"].update(grip_roll_deg=181))
        self.result("contract.schema", code=1)
        author(self.root)
        self.change(lambda c: c["actions"]["tap"].update(spec))
        rows = self.result("animation.motion", code=1)["findings"]
        self.assertIn("wrong grip roll at impact", [r["found"] for r in rows])

    def test_reacquire_alternate_grip(self):
        author(self.root, alternate=True)

        def release(g, vectors):
            other = next(i for i, n in enumerate(g["nodes"]) if n["name"] == "other_grip")
            turn = vectors([[0, 0, 0, 1]]*2 + [[1, 0, 0, 0]]*3)
            for a in g["animations"]:
                if a["name"].startswith("tap"):
                    a["channels"].append(dict(sampler=1, target=dict(node=other, path="rotation")))
                    a["samplers"].append(dict(input=a["samplers"][0]["input"], output=turn))

        self.edit_scene("hand.glb", release)
        self.result("animation.motion", code=1)
        self.change(lambda c: c["actions"]["tap"].update(holds=[
            dict(c["actions"]["tap"]["holds"][0], window=w) for w in ([0, 4], [10, 20])]))
        self.result("animation.holds", "animation.motion", code=2)

    def test_storage_custody(self):
        self.result("animation.motion", "animation.holds", code=2)
        author(self.root, actor_fault="carried_early")
        rows = self.result("animation.motion", code=1)["findings"]
        self.assertEqual({r["action"] for r in rows if "moved in storage" in str(r["found"])},
                         {"draw", "stow"})
        # Reviewer counterexample #6: storage_frame on active grip or holding-hand landmark.
        for frame in ("grip_r", "hand_r", "thumb_r"):
            with self.subTest(storage_frame=frame):
                author(self.root, actor_fault="carried_early")
                c = load(self.root/"bell.json")
                c["carry"]["storage_frame"] = frame
                self._sync_bell_bindings(c)
                result = self.result(code=1)
                self.assertEqual(result["rules"]["animation.motion"], "fail")
                self.assertTrue(any("storage frame attached to" in str(r["found"])
                                    for r in result["findings"]), result["findings"])
        # Legitimate non-hand storage frame (body root) still passes with proper transfer motion.
        author(self.root)
        c = load(self.root/"bell.json")
        c["carry"]["storage_frame"] = "body"
        self._sync_bell_bindings(c)
        self.assertEqual(self.result()["status"], "pass")

    def test_socket_fit(self):
        def loosen(c):
            for a in c["actions"].values():
                a["holds"][0]["max_mm"] = 38
                a["grip_slide_mm"] = 12
        self.change(loosen)
        self.node("bell", translation=[.012, 0, 0])
        self.result("animation.holds", code=2)
        self.node("bell", translation=[.02, 0, 0])
        rows = self.result("animation.holds", code=1)["findings"]
        self.assertTrue(any(r["expected"] == 12.05 for r in rows))

    def test_measured_action_span(self):
        self.change(lambda c: c["parts"]["button"].update(range=[0, 200]))
        rows = self.result("animation.motion", code=1)["findings"]
        self.assertIn("parts.button", [r["field"] for r in rows])

    def test_interior_stroke(self):
        def jump(g, vectors):
            anim = next(a for a in g["animations"] if a["name"] == "press")
            times = vectors([0, 7/60, 8/60, 12/60, 20/60])
            points = vectors([[.05, 0, z] for z in [0, 0, .003955, .004, 0]])
            anim["samplers"][0].update(input=times, output=points)

        self.edit_scene("hand.glb", jump)
        rows = self.result("animation.motion", code=1)["findings"]
        self.assertIn("no intermediate pose", [r["found"] for r in rows])

    def test_antipodal_auxiliary(self):
        def orient(g, vectors):
            aux = next(i for i, n in enumerate(g["nodes"]) if n["name"] == "bell.grip_r")
            anim = next(a for a in g["animations"] if a["name"] == "tap")
            values = vectors([[0, 0, 0, -1]]*5)
            anim["channels"].append(dict(sampler=1, target=dict(node=aux, path="rotation")))
            anim["samplers"].append(dict(input=anim["samplers"][0]["input"], output=values))
        self.edit_scene("hand.glb", orient)
        self.result("animation.motion", code=2)
        self.node("bell.grip_r", rotation=[1, 0, 0, 0])
        self.result("animation.motion", code=1)

    def test_control_order(self):
        for lamp in (False, True):
            if lamp:
                item_fixtures.switch_lamp(self.root)
            contract = "lamp.json" if lamp else "bell.json"
            original = load(self.root/contract)
            self.result("design.sequence", code=2, contract=contract)
            for fault in ("no contact", "early", "early unlabelled", "no drive"):
                with self.subTest(lamp=lamp, fault=fault):
                    c = deepcopy(original)
                    steps = c["actions"]["light" if lamp else "press"]["steps"]
                    if fault == "no contact":
                        steps[0]["kind"] = "reach"
                    elif fault.startswith("early"):
                        # Retain the normal heat timing. Only the first spark or flash is early.
                        cue = "miss" if lamp else "flash"
                        old = next(s for s in steps if cue in s.get("start", []))
                        old["start"].remove(cue)
                        if not old["start"]:
                            old.pop("start")
                        if fault == "early":
                            steps[1]["start"] = [cue]
                        else:
                            steps[0]["window"][0] = 1
                            steps.insert(0, dict(id="reach", kind="reach", window=[0, 1],
                                                 uses=[], start=[cue]))
                    else:
                        steps[1].pop("control")
                        steps[1].pop("moves")
                        steps[1]["kind"] = "hold"
                        steps[2].pop("control")
                    save(self.root/contract, c)
                    rows = self.result("design.sequence", code=1, contract=contract)["findings"]
                    self.assertTrue(any("travel before start" in str(r["found"]) for r in rows))

    def test_short_bell_press(self):
        def short(g, vectors):
            anim = next(a for a in g["animations"] if a["name"] == "press")
            z = [0, 0, .00375, .004, .02]
            anim["samplers"][1]["output"] = vectors([[.05, 0, h] for h in z])

        # A quarter millimetre is within the gap limit but misses the stroke endpoint.
        result = self.different("animation.contacts", lambda: self.edit_scene("hand.glb", short))
        self.assertIn("declared probe must drive control to stop",
                      [r["found"] for r in result["findings"]])

    def test_turning_control(self):
        self.change(lambda c: c["controls"]["pad"].update(part="arm", travel=20))

        def turn(g, vectors, degrees):
            # Close enough to the pivot that a stationary thumb stays within 0.5 mm.
            angle = np.radians(degrees)
            start = [-.0488, 0, 0]
            end = [-.05+.0012*np.cos(angle), 0, -.0012*np.sin(angle)]
            positions = vectors([start, start, end, end, [-.0488, 0, .02]])
            for anim in g["animations"]:
                if anim["name"].startswith("press"):
                    anim["samplers"][1]["output"] = positions

        self.edit_scene("hand.glb", lambda g, v: turn(g, v, 20))
        self.result("animation.contacts", code=2)
        self.edit_scene("hand.glb", lambda g, v: turn(g, v, 0))
        rows = self.result("animation.contacts", code=1)["findings"]
        self.assertIn("declared probe must drive control to stop", [r["found"] for r in rows])

    def test_thumb_drives_switch(self):
        for fault in ("absent", "stationary", "hover", "index", "match"):
            with self.subTest(fault=fault):
                item_fixtures.switch_lamp(self.root)

                def change(g, vectors):
                    thumb = next(i for i, n in enumerate(g["nodes"]) if n["name"] == "thumb_r")
                    if fault == "match":
                        # A match is moved onto the tip by the free hand.
                        left = next(n for n in g["nodes"] if n["name"] == "hand_l")
                        left["children"] = [len(g["nodes"])]
                        g["nodes"].append(dict(name="Match", mesh=0,
                                               translation=[-.06, 0, 0]))
                        for anim in g["animations"]:
                            if anim["name"].startswith("lamp_light"):
                                target = dict(node=len(g["nodes"])-1, path="translation")
                                anim["channels"].append(dict(sampler=len(anim["samplers"]),
                                                             target=target))
                                positions = [[x, 0, 0] for x in (0, -.03, -.06, -.06, 0)]
                                anim["samplers"].append(dict(input=anim["samplers"][0]["input"],
                                                             output=vectors(positions)))
                        return
                    if fault == "absent":
                        g["nodes"][thumb]["name"] = "unused"
                        return
                    if fault == "index":
                        palm = next(n for n in g["nodes"] if n["name"] == "hand_r")
                        palm["children"].append(len(g["nodes"]))
                        g["nodes"].append(dict(name="index_r", mesh=0))
                    for anim in g["animations"]:
                        for ch in list(anim["channels"]):
                            if ch["target"]["node"] != thumb:
                                continue
                            if fault == "index":
                                ch["target"]["node"] = len(g["nodes"])-1
                                target = dict(node=thumb, path="translation")
                                anim["channels"].append(dict(sampler=len(anim["samplers"]),
                                                             target=target))
                                heights = [.03, 0, 0, 0, .02]
                                positions = vectors([[.05, 0, h] for h in heights])
                                anim["samplers"].append(dict(input=anim["samplers"][0]["input"],
                                                             output=positions))
                            else:
                                z = (.03, -.004, -.004, -.004, .02) if fault == "stationary" else (
                                    .03, -.004, -.001, -.001, .02)
                                anim["samplers"][ch["sampler"]]["output"] = vectors(
                                    [[.05, 0, h] for h in z])

                self.edit_scene("hand.glb", change)
                rule = "animation.props" if fault == "match" else "animation.contacts"
                rows = self.result(rule, code=1, contract="lamp.json")["findings"]
                field = "Match" if fault == "match" else "thumb_r"
                self.assertTrue(any(field in r["field"] for r in rows))
                if fault == "match":
                    self.assertTrue(any(r["action"] == "light" and r["part"] == field and
                                        r["step"].endswith(".catch") for r in rows))
                if fault in ("stationary", "index"):
                    self.assertIn("declared probe must drive control to stop",
                                  [r["found"] for r in rows])

    def test_inherited_grip_scale(self):
        result = self.different("animation.motion", lambda: self.node("grip_r", scale=[1, 1, .001]))
        self.assertIn("attachment needs a proper rigid world transform",
                      [r["found"] for r in result["findings"]])

    def test_red_switch_and_attached_audio(self):
        item_fixtures.switch_lamp(self.root)
        self.assertEqual(self.result(contract="lamp.json")["status"], "pass")
        self.edit("lamp.json", lambda c: c["actions"]["light"]["steps"][2]["start"]
                  .append("fire_burn"))
        self.result("effect.cues", code=1, contract="lamp.json")
        item_fixtures.switch_lamp(self.root)
        (self.root/"burn.wav").write_bytes(b"")
        self.result("effect.cues", code=1, contract="lamp.json")
        # Attached audio backed by audio_bank.v1 passes all 15 rules.
        item_fixtures.switch_lamp(self.root)
        bank = self.root/"burn_bank.json"
        save(bank, dict(schema="audio_bank.v1", events=dict(
            fire_burn=dict(file="burn.wav", sha256=digest(self.root/"burn.wav")))))
        pin = digest(bank)
        self.edit("lamp.json", lambda c: c["effects"]["fire_burn"].update(sha256=pin))
        self.edit("bell.bindings.json", lambda w: (
            w["effects"]["fire_burn"].update(file="burn_bank.json", sha256=pin),
            w.update(contract_sha256=digest(self.root/"lamp.json"))))
        self.assertEqual(self.result(contract="lamp.json")["status"], "pass")

    def test_snuff_arrival(self):
        a = load(item_fixtures.EXAMPLES / "lamp_steps.json")["actions"]["snuff"]
        steps = a["steps"]
        self.assertEqual(steps[0]["kind"], "contact")
        self.assertEqual(steps[1]["moves"]["cap"], [112, 0])
        self.assertEqual(steps[-1]["kind"], "release")
        self.assertEqual(steps[-1]["window"][1], a["holds"][0]["window"][1])
        self.assertTrue(all(s["touch"]["probe"] == "palm_l" for s in steps))
        # Verify on a real clip starting from lit idle (hand_l 300 mm clear at frame 0).
        author(self.root)
        path = self.root/"hand.glb"
        raw = path.read_bytes()
        size, = struct.unpack_from("<I", raw, 12)
        g, blob = json.loads(raw[20:20+size]), bytearray(raw[28+size:])
        cap_idx = len(g["nodes"])
        g["nodes"][0]["children"].append(cap_idx)
        g["nodes"].append(dict(name="bell.Cap", mesh=0, translation=[0, 0, 0]))
        hand_l_idx = next(i for i, n in enumerate(g["nodes"]) if n["name"] == "hand_l")
        times = [f/60 for f in (0, 16, 34, 54, 86, 100)]
        cap_pos = [v for z in (.112, .112, 0, 0, .112, .112) for v in (0, 0, z)]
        hand_pos = [v for x, z in ((.3, .112), (0, .112), (0, 0), (0, 0), (0, .112), (.3, .112))
                    for v in (x, 0, z)]
        def add_acc(vals, kind):
            data = struct.pack("<"+"f"*len(vals), *vals)
            idx = len(g["accessors"])
            g["accessors"].append(dict(type=kind, componentType=5126,
                                       count=len(vals)//(1 if kind == "SCALAR" else 3),
                                       bufferView=len(g["bufferViews"])))
            g["bufferViews"].append(dict(buffer=0, byteOffset=len(blob), byteLength=len(data)))
            blob.extend(data)
            return idx
        t_acc = add_acc(times, "SCALAR")
        c_acc = add_acc(cap_pos, "VEC3")
        h_acc = add_acc(hand_pos, "VEC3")
        for anim in g["animations"]:
            if anim["name"].startswith("tap"):
                anim["channels"] = [
                    dict(sampler=0, target=dict(node=cap_idx, path="translation")),
                    dict(sampler=1, target=dict(node=hand_l_idx, path="translation")),
                ]
                anim["samplers"] = [dict(input=t_acc, output=c_acc),
                                    dict(input=t_acc, output=h_acc)]
        item_fixtures.write_glb(path, g, blob)
        snuff_steps = [
            dict(id="find_cap", kind="contact", window=[0, 16], uses=[],
                 touch=dict(probe="hand_l", part="cap", max_mm=28)),
            dict(id="cover", kind="travel", window=[16, 34], uses=[], moves=dict(cap=[112, 0]),
                 touch=dict(probe="hand_l", part="cap", max_mm=28)),
            dict(id="quench", kind="state", window=[34, 54], uses=[], state="ready",
                 touch=dict(probe="hand_l", part="cap", max_mm=28)),
            dict(id="cool", kind="travel", window=[54, 86], uses=[], moves=dict(cap=[0, 112]),
                 touch=dict(probe="hand_l", part="cap", max_mm=28)),
            dict(id="release_cap", kind="release", window=[86, 100], uses=[],
                 touch=dict(probe="hand_l", part="cap", max_mm=28)),
        ]
        def apply_snuff(c, step_list):
            c["model_nodes"].append("Cap")
            c["parts"]["cap"] = dict(node="Cap", surface="Cap", parent=None, pivot_m=[0, 0, 0],
                                     axis=[0, 0, 1], motion="slide", range=[0, 112], rest=0)
            tap = c["actions"]["tap"]
            tap.update(required_hands=["right", "left"], forbidden_hands=[], pose=dict(cap=112),
                       holds=[dict(window=[0, 100], probe="hand_r", part="handle",
                                   socket="grip_r", max_mm=3)],
                       steps=step_list)
            tap["interrupt"]["commit"] = "quench"
        # The hand arrives before the cap moves.
        self.change(lambda c: apply_snuff(c, snuff_steps))
        self.result("animation.contacts", "animation.motion", code=2)
        # Demanding contact from the first frame must fail on that same clip.
        old_steps = [dict(snuff_steps[1], window=[0, 34]), *snuff_steps[2:]]
        self.change(lambda c: c["actions"]["tap"].update(steps=old_steps))
        self.result("animation.contacts", code=1)

    def test_separate_measurements(self):
        result = self.actor("animation.contacts", "finger")
        steps = {r["step"].split(".")[-1] for r in result["findings"]}
        self.assertTrue({"find", "depress", "ring", "let_go"} <= steps)
        result = self.actor("animation.holds", "hand")
        self.assertEqual({r["action"] for r in result["findings"]},
                         {"tap", "stow", "press", "draw"})

    def test_remaining_surfaces_and_sockets(self):
        author(self.root, actor_fault="tip")
        self.node("bell.Arm", scale=[-1, 1, 1])
        self.node("hand_l", translation=[.05, 0, 0])
        rows = self.result("animation.holds", code=1)["findings"]
        self.assertTrue(any("Arm" in r["field"] for r in rows))
        self.assertTrue(any("Pad" in r["field"] for r in rows))
        def mutate(c):
            c["carry"]["mount"] = "absent"
            for key in ("dust", "flash"):
                c["effects"][key].update(socket="missing_"+key, part="arm")
        self.change(mutate)
        rows = self.result("model.parts", code=1)["findings"]
        for name in ("absent", "missing_dust", "missing_flash"):
            self.assertTrue(any(r["field"] == "nodes."+name and r["step"] == "model"
                                for r in rows))

    def test_complete_diffs_and_explicit_limits(self):
        names = ["shared_long_node_name_"+str(i) for i in range(500)]
        check = Check(self.root, "bell.json", [])
        check.rule = "model.parts"
        check.names(names+["Zmissing"], names+["Zextra"])
        row, = check.findings.values()
        self.assertEqual(row["found"]["extra"], ["Zextra"])
        self.assertEqual(row["found"]["missing"], ["Zmissing"])
        self.change(lambda c: c.update({"unexpected_"+str(i): i for i in range(1100)}))
        receipt = self.result("contract.schema", code=1)
        self.assertTrue(len(receipt["findings"]) == 1100 or receipt.get("incomplete"))

    def test_mechanical_sparks(self):
        c = item_fixtures.switch_lamp(self.root)
        cause = c["ignition"]["internal"]
        cause["mechanism"] = cause.pop("circuit")
        c["effects"]["glow"]["kind"] = "particle"
        c["actions"]["light"]["cell"] = "either"
        c["power"]["powered"].remove("light")
        save(self.root/"bell.json", c)
        self.result("design.sequence", code=2)
        cause["mechanism"] = ["wrap"]
        save(self.root/"bell.json", c)
        self.result("design.sequence", code=1)

    def test_decoy_area_and_offset(self):
        for fault in ("small_decoy", "remote_arm"):
            author(self.root)
            self.different("model.parts", lambda: author(self.root, model_fault=fault))

    def test_service_extent_and_rate(self):
        author(self.root, model_fault="short_service")
        self.result("animation.motion", code=1)
        self.change(lambda c: c.pop("service_rate"))
        self.result("design.sequence", code=1)
        author(self.root, model_fault="minimum_service")
        self.result("animation.motion", code=2)
        self.mutate_glb("bell.glb", lambda g: g["animations"][0]["samplers"][0]
                        .update(interpolation="STEP"))
        self.result("animation.motion", code=1)

    def test_affine_decoration_and_epsilon_hide(self):
        author(self.root, actor_fault="prop")
        self.node("Splint", scale=[1e-7]*3)
        self.result("animation.props", code=2)
        self.node("Splint", scale=[1e-5]*3)
        self.result("animation.props", code=1)
        def extra(g):
            g["nodes"][0]["children"].append(len(g["nodes"]))
            g["nodes"].append(dict(name="bell.Gem", mesh=0, scale=[.5, .25, .5]))
        self.mutate_glb("hand.glb", extra)
        self.result("animation.holds", code=2)
        self.node("bell.Gem", translation=[.3, 0, 0])
        self.result("animation.holds", code=1)

    def test_morph_palette(self):
        def levels(g):
            for level in (1, 0):
                g["scenes"][0]["nodes"].append(len(g["nodes"]))
                g["nodes"].append(dict(name="lod"+str(level), mesh=len(g["meshes"])))
                extras = dict(targetNames=["smile"])
                if level:
                    extras["body_lod"] = level
                prim = dict(attributes=dict(POSITION=0), targets=[dict(POSITION=0)])
                g["meshes"].append(dict(extras=extras, primitives=[prim]))
        self.mutate_glb("hand.glb", levels)
        path = self.root/"hand.glb"
        self.assertEqual(Scene(path.read_bytes()).morphs[identity("smile".ljust(64, "\0"))],
                         ("lod0", 1))
        for bad in (" smile", "smile ", "sm\nile"):
            self.mutate_glb(path.name, lambda g: g["meshes"][-1]["extras"].update(
                targetNames=[bad]))
            with self.assertRaises(Invalid):
                Scene(path.read_bytes())

    def test_morph_binding_traversal_order(self):
        # Finding 6: lower-detail mesh visited before LOD0 omitting body_lod must pass.
        author(self.root)
        item_fixtures.skinned_hand(self.root)
        raw = (self.root/"hand.glb").read_bytes()
        size, = struct.unpack_from("<I", raw, 12)
        g, blob = json.loads(raw[20:20+size]), bytearray(raw[28+size:])
        skin_idx = next(i for i, n in enumerate(g["nodes"]) if n["name"] == "Skin")
        skin_node = g["nodes"][skin_idx]
        skin_mesh = g["meshes"][skin_node["mesh"]]
        g["meshes"][skin_node["mesh"]] = dict(skin_mesh, weights=[0, 0])
        g["scenes"][0]["nodes"].remove(skin_idx)
        body_meshes = []
        for level in (1, 2, 3):
            m_idx = len(g["meshes"])
            extras = dict(skin_mesh["extras"], body_lod=level)
            g["meshes"].append(dict(skin_mesh, extras=extras, weights=[0, 0]))
            n_idx = len(g["nodes"])
            name = f"Skin_lod{level}"
            g["nodes"].append(dict(name=name, mesh=m_idx, skin=0))
            g["scenes"][0]["nodes"].append(n_idx)
            body_meshes.append(name)
        # Visit LOD0 (omitting body_lod, defaulting to 0) LAST.
        g["scenes"][0]["nodes"].append(skin_idx)
        body_meshes.append("Skin")
        item_fixtures.write_glb(self.root/"hand.glb", g, blob)
        self.change(lambda c: c.update(body_meshes=body_meshes))

        # Build matching 4-LOD LMS2 v3 mesh and companion visual LODs.
        base = bytearray((self.root/"hand.lmesh").read_bytes())
        v_count, i_count, j_count = struct.unpack_from("<3I", base, 8)
        verts_raw = base[36:36 + 40*v_count]
        lverts = bytearray(verts_raw)
        for v in range(v_count):
            off = 40*v + 32
            j_old = lverts[off]
            lverts[off:off+4] = bytes((1 if j_old in (1, 2) else 0, 0, 0, 0))
            lverts[off+4:off+8] = bytes((255, 0, 0, 0))
        lindices = struct.pack(f"<{i_count}I", *range(i_count))
        mesh = bytearray(base)
        struct.pack_into("<I", mesh, 4, 3)
        mesh.extend(struct.pack("<II", 0, 4))  # role=0 (player), 4 levels
        for _ in range(1, 4):
            mesh.extend(struct.pack("<3I", 2, v_count, i_count))
            mesh.extend(struct.pack("<2I", 0, 1))
            mesh.extend(lverts)
            mesh.extend(lindices)
        mesh.extend(struct.pack("<I64sf64sf", 2, b"raise", 0.0, b"flex", 0.0))
        raise_deltas = b"".join(struct.pack("<6f", 0, 0, .001 + .0001*i, 0, 0, 0) for i in range(9))
        flex_deltas = b"".join(struct.pack("<6f", .002 + .0001*i, 0, 0, 0, .01 + .001*i, 0) for i in range(9))
        for _ in range(4):  # LOD0 + 3 lower levels
            mesh.extend(raise_deltas)
            mesh.extend(flex_deltas)
        (self.root/"hand.lmesh").write_bytes(mesh)

        rig = load(self.root/"hand.body_rig.json")
        rig["visual"]["lods"] = [
            {"level": lvl, "remap": [0, 1, 1, 0], "retain": [0, 1]} for lvl in (1, 2, 3)
        ]
        self.publish_rig(rig)

        signature = identity("raise".ljust(64, "\0")+"flex".ljust(64, "\0"))
        clip = self.root/"hand.tap.lanim"
        data = bytearray(clip.read_bytes())
        struct.pack_into("<II", data, 4, 3, 2)
        data.extend(struct.pack("<5I5f10f", signature, 3, 5, 2, 2, 0, 4/60, 8/60, 12/60, 20/60,
                                1, 0, .5, .2, 0, 1, .5, .2, 1, 0))
        clip.write_bytes(data)
        self.refresh_clips()
        self.assertEqual(self.result()["status"], "pass")

    def test_extended_influences(self):
        for component in (5121, 5123):
            author(self.root, actor_fault="prop")
            item_fixtures.skin_prop(self.root/"hand.glb", component)
            scene = Scene((self.root/"hand.glb").read_bytes())
            posed = Pose(scene, "tap", 60).deformed("Splint", 0)
            base = scene.triangles("Splint", skinned=True)
            np.testing.assert_allclose(posed, base*1.5, atol=1e-7)

    def test_profile_types(self):
        for path, value in [
            (("parameters", "fuel"), dict(type="float", range=["a", "z"], default="m")),
            (("parameters", "wind", "default"), "xyz"),
            (("textures", 0, "size"), [256.5, 256.5]), (("textures", 0, "layers"), .5),
            (("max_particles",), 128.5), (("emitters", 0, "max_particles"), 2.5),
            (("flipbooks", 0, "loop"), "invalid"), (("flipbooks", 0, "interpolation"), "bad"),
        ]:
            doc = lamp_profile()
            obj = doc
            for key in path[:-1]:
                obj = obj[key]
            obj[path[-1]] = value
            with self.subTest(path=path), self.assertRaises(Invalid):
                profile(doc, doc["id"], "particle")
        doc = lamp_profile()
        doc["emitters"][0]["modules"][-1]["kind"] = "billboard"
        with self.assertRaisesRegex(Invalid, "flame sheet"):
            profile(doc, doc["id"], "particle")

    def test_empty_phase_lists(self):
        doc = lamp_profile()
        sound = next(a for a in doc["attachments"] if a["kind"] == "sound")
        for record in (sound, doc["emitters"][0]):
            with self.subTest(record=record.get("id", "sound")):
                record.pop("enabled_phases", None)
                self.assertTrue(profile(doc, doc["id"], "particle"))
                record["enabled_phases"] = []
                with self.assertRaisesRegex(Invalid, "phase list"):
                    profile(doc, doc["id"], "particle")
                record["enabled_phases"] = ["lit"]
                with self.assertRaisesRegex(Invalid, "phase list"):
                    profile(doc, doc["id"], "particle")
                record["enabled_phases"] = ["burning"]
                self.assertTrue(profile(doc, doc["id"], "particle"))

    def test_sound_gain(self):
        doc = lamp_profile()
        sound = next(a for a in doc["attachments"] if a["kind"] == "sound")
        doc["parameters"]["quiet"] = dict(type="float", default=0, range=[0, 0])
        for gain in (0, "$quiet"):
            sound["gain"] = gain
            with self.assertRaisesRegex(Invalid, "positive gain"):
                profile(doc, doc["id"], "particle")

    def test_emission_paths(self):
        doc = lamp_profile()
        self.assertTrue(profile(doc, doc["id"], "particle"))
        doc["events"].clear()
        with self.assertRaisesRegex(Invalid, "unreachable emitter"):
            profile(doc, doc["id"], "particle")
        doc = lamp_profile()
        cinder = next(e for e in doc["emitters"] if e["id"] == "cinder")
        cinder["modules"].append(dict(op="event", on="ground_impact", emit="cinder", count=1))
        with self.assertRaisesRegex(Invalid, "cyclic emitter"):
            profile(doc, doc["id"], "particle")
        doc = lamp_profile()
        body = doc["emitters"][0]
        body["modules"][0] = dict(op="spawn", mode="event")
        with self.assertRaisesRegex(Invalid, "unreachable emitter"):
            profile(doc, doc["id"], "particle")
        self.change(lambda c: c["effects"]["dust"].update(flame=True, part="arm"))
        self.edit("bell.bindings.json", lambda w: w["effects"]["dust"].update(
            flame=True, part="arm"))
        found = self.result("effect.cues", code=1)["findings"]
        self.assertIn("declared flame lacks a flame renderer", [r["found"] for r in found])

    def test_texture_layout(self):
        item_fixtures.switch_lamp(self.root)
        self.result("effect.cues", code=2, contract="lamp.json")
        source = self.root/"flame.json"
        doc = load(source)
        tex = doc["textures"][0]
        path = self.root/tex["path"]
        for bad in (b"flame", path.read_bytes()[:-1], item_fixtures.miniature_texture(2)):
            path.write_bytes(bad)
            tex["sha256"] = digest(path)
            save(source, doc)
            for file in ("lamp.json", "bell.bindings.json"):
                self.edit(file, lambda d: d["effects"]["flame"].update(sha256=digest(source)))
            found = self.result("effect.cues", code=1, contract="lamp.json")["findings"]
            self.assertTrue(any("KTX2" in str(r["found"]) for r in found))
        for field, value in (("size", [4, 4]), ("layers", 1)):
            bad = deepcopy(doc)
            bad["textures"][0][field] = value
            with self.assertRaisesRegex(Invalid, "incompatible flow|flipbook layers"):
                profile(bad, bad["id"], "particle")

    def test_shared_audio_bank(self):
        from unittest.mock import patch
        import item_resources
        import item_limits

        sample = self.root/"ring.wav"
        entry = dict(file=sample.name, sha256=digest(sample))
        events = {str(i): entry for i in range(1000)}
        events["ring"] = entry
        bank = self.root/"bank.json"
        save(bank, dict(schema="audio_bank.v1", events=events))
        check = Check(self.root, "bell.json", [])
        spec = dict(file=bank.name, sha256=digest(bank))
        with patch.object(item_resources, "pcm", wraps=item_resources.pcm) as pcm, \
                patch.object(item_limits, "sha", wraps=item_limits.sha) as hashes:
            item_resources.resource(check, "ring", "sound", spec)
            pcm.assert_called_once()
            self.assertEqual(hashes.call_count, 2)
        events["ring"] = dict(entry, sha256="0"*64)
        save(bank, dict(schema="audio_bank.v1", events=events))
        with self.assertRaisesRegex(Invalid, "changed cue"):
            item_resources.resource(Check(self.root, "bell.json", []), "ring", "sound",
                                    dict(file=bank.name, sha256=digest(bank)))

    def test_transient_exclusivity(self):
        for pair in (["tick", "glow"], ["fire_burn", "firelight"]):
            item_fixtures.switch_lamp(self.root)
            self.edit("lamp.json", lambda c: c.update(exclusive=[pair]))
            rows = self.result("design.sequence", code=1, contract="lamp.json")["findings"]
            self.assertIn("unknown or simultaneously active exclusive effects",
                          [r["found"] for r in rows])

    def test_dc_audio(self):
        for frames in (1, 400):
            with open_wave(str(self.root/"ring.wav"), "wb") as w:
                w.setparams((1, 2, 8000, 0, "NONE", ""))
                w.writeframes(b"\x01\x00"*frames)
            test_item_admission.Admission.pin_resource(self, "ring", "ring.wav")
            self.result("effect.cues", code=1)

    def test_binding_focus(self):
        self.edit("bell.bindings.json", lambda w: w["effects"].pop("dust"))
        rows = self.result("game.binding", code=1)["findings"]
        self.assertTrue(all(r["file"] == "bell.bindings.json" for r in rows))
        self.assertTrue(any(r["field"] == "effects.dust" for r in rows))

    def test_reissued_actions(self):
        approved = digest(self.root/"bell.json")
        self.assertEqual(self.result()["status"], "pass")
        self.edit("hand.actions.json", lambda d: d["entries"][0].update(
            camera=[[4, .5, 0, .1]], response=[10, 4, .03]))
        changed = digest(self.root/"hand.actions.json")
        self.edit("bell.bindings.json", lambda w: w["assets"].update(actions=changed))
        self.assertEqual(digest(self.root/"bell.json"), approved)
        result = self.result(code=1)
        self.assertEqual(result["rules"]["contract.approval"], "pass")
        self.assertEqual(result["rules"]["action.set"], "fail")
        self.assertIn(("game.binding", "actions_sha256", changed),
                      [(r["rule_id"], r["field"], r["found"]) for r in result["findings"]])
        source = self.publish_source()
        self.change(lambda c: c.update(actions_sha256=changed, actions_source_sha256=source))
        self.edit("bell.bindings.json", lambda w: w["assets"].update(actions_source=source))
        self.edit("bell.bindings.json", lambda w: w.update(
            contract_sha256=digest(self.root/"bell.json")))
        self.assertEqual(self.result()["status"], "pass")

    def test_published_contract_requires_actions_pin(self):
        for pin in ("actions_sha256", "actions_source_sha256"):
            author(self.root)
            self.different("contract.schema", lambda: self.change(lambda c: c.pop(pin)))
        author(self.root)
        self.different("contract.schema", lambda: self.change(
            lambda c: c["inputs"].pop("actions_source")))

    def test_action_source_inventory(self):
        path = self.root/"hand.actions_source.json"
        before = self.result()
        self.assertIn(dict(path=path.name, sha256=digest(path)), before["inputs"])
        self.edit(path.name, lambda d: d["entries"][0].update(response=[2, 1, 1]))
        self.edit("bell.bindings.json", lambda w: w["assets"].update(actions_source=digest(path)))
        bad = self.result(code=1)
        self.assertNotEqual(before["inputs"], bad["inputs"])
        self.assertIn("action metadata changed", [r["found"] for r in bad["findings"]])
        self.assertIn("actions_source_sha256", [r["field"] for r in bad["findings"]])
        path.unlink()
        missing = self.result("action.set", code=1)
        self.assertIn(dict(path=path.name, sha256=None), missing["inputs"])

    def test_legacy_coverage(self):
        path = self.root/"legacy.json"
        rows = []
        for row in load(self.root/"hand.actions.json")["entries"]:
            events = [dict(e, cue="ring") if e["kind"] == "sound" else e for e in row["markers"]]
            rows.append(dict(clip=row["clip"], hands="right", parts={}, events=events))
        save(path, dict(clips=rows))
        self.change(lambda c: (c["inputs"].update(legacy=path.name),
                               c.update(legacy_sha256=digest(path))))
        self.result("action.set", code=2)
        for changed in ([], [dict(rows[0], clip="foreign")], rows[1:], rows+[rows[0]]):
            save(path, dict(clips=changed))
            found = self.result("action.set", code=1)["findings"]
            self.assertIn("legacy_sha256", [r["field"] for r in found])
            self.assertIn("missing or duplicate legacy clips", [r["found"] for r in found])

    def test_upper_thumb_mask(self):
        rig = load(self.root/"hand.body_rig.json")
        rig["authority"]["roles"][1]["mass"] = 250000
        rig["authority"]["roles"].append({
            "id": "thumb", "importance": 1, "local": [50000, 0, 0, 0, 0, 0, 1000000],
            "mass": 250000, "motor": 0, "ordinal": 0, "parent": 1, "side": "none",
            "swing": 0, "twist": 0, "virtual": False,
        })
        rig["visual"]["bindings"].append({
            "hash": identity("thumb_r"), "joint": 2, "path": "body/hand_r/thumb_r", "role": 2,
        })
        self.publish_rig(rig)
        self.result("action.set", code=2)
        self.edit("hand.actions.json", lambda d: [row["mask"].update(thumb=.001)
                  for row in d["entries"] if row["variant"] == "upper"])
        self.publish_source()
        rows = self.result("action.set", code=1)["findings"]
        self.assertIn("upper mask must fully drive thumb_r", [r["found"] for r in rows])

    def test_packed_contact_limit(self):
        # The control allowance here is 0.4 mm. A legal per-component error crosses it.
        self.change(lambda c: c["probes"]["thumb_r"].update(offset_m=[0, 0, .0003]))
        self.result("animation.contacts", "action.set", code=2)
        path = self.root/"hand.press.lanim"
        data = bytearray(path.read_bytes())
        for i in range(5):
            pos = 56+12*i+8
            z, = struct.unpack_from("<f", data, pos)
            struct.pack_into("<f", data, pos, z+.00019)
        path.write_bytes(data)
        self.refresh_clips()
        rows = self.result("action.set", code=1)["findings"]
        self.assertTrue(any(r["file"] == path.name and "thumb_r" in r["field"] and
                            r["found"].get("max_mm", 0) > .4 for r in rows
                            if isinstance(r["found"], dict)))

    def refresh_clips(self):
        path = self.root/"hand.body_rig.manifest.json"
        manifest = load(path)
        manifest["source_sha256"] = digest(self.root/"hand.glb")
        mesh_path = self.root/manifest["mesh"]["file"]
        manifest["mesh"].update(sha256=digest(mesh_path), bytes=mesh_path.stat().st_size)
        for entry in manifest["clips"]:
            clip = self.root/entry["file"]
            entry.update(sha256=digest(clip), bytes=clip.stat().st_size)
        item_fixtures.refresh_publication(self.root, manifest)

    def test_published_pose_composes_small_track_errors(self):
        # These components are each below tolerance. Combined, they displace the far hand.
        clip = self.root/"hand.tap.lanim"
        data = bytearray(clip.read_bytes())
        struct.pack_into("<I", data, 8, 3)
        data.extend(struct.pack("<5I4f", identity("body"), 0, 1, 3, 2, 0, 0, .00019, 0))
        data.extend(struct.pack("<5I5f", identity("body"), 1, 1, 4, 2, 0, 0, 0, .00019, 1))
        clip.write_bytes(data)
        self.refresh_clips()
        rows = self.result("action.set", code=1)["findings"]
        self.assertIn("tap.geometry", [r["field"] for r in rows])

    def test_socket_track_needs_published_joint(self):
        def retarget(g, vectors):
            grip = next(i for i, n in enumerate(g["nodes"]) if n["name"] == "grip_r")
            for animation in g["animations"]:
                if animation["name"].startswith("tap"):
                    animation["channels"][0]["target"]["node"] = grip
                    animation["samplers"][0]["output"] = vectors(values)
                    path = self.root/("hand."+animation["name"]+".lanim")
                    data = bytearray(path.read_bytes())
                    struct.pack_into("<I", data, 16, identity("grip_r"))
                    data[56:] = np.asarray(values, dtype="<f4").tobytes()
                    path.write_bytes(data)

        values = [[0, 0, z] for z in (0, .001, .0005, 0, 0)]
        self.edit_scene("hand.glb", retarget)
        self.refresh_clips()
        self.result("animation.motion", "animation.holds", code=2)
        rows = self.result("action.set", code=1)["findings"]
        self.assertIn("LANM track missing from published skeleton", [r["found"] for r in rows])

    def test_body_clip_transform_bounds(self):
        def idle(g, vectors):
            nodes = {n["name"]: i for i, n in enumerate(g["nodes"])}
            times = vectors([0., 1.])
            anim = dict(name="idle", channels=[], samplers=[])
            for i, (joint, x) in enumerate(zip(("body", "hand_r"), offsets)):
                anim["channels"].append(dict(sampler=i, target=dict(node=nodes[joint],
                                                                   path="translation")))
                anim["samplers"].append(dict(input=times, output=vectors([[0, 0, 0], [x, 0, 0]])))
            g["animations"].append(anim)

        for offsets in ((1e30, 0), (600000, 600000), (0, 0)):
            author(self.root)
            self.edit_scene("hand.glb", idle)
            self.change(lambda c: c.update(body_clips=["idle"]))
            if any(offsets):
                rows = self.result("animation.clips", code=1)["findings"]
                self.assertIn("transform outside physical precision range",
                              [r["found"] for r in rows])
            else:
                self.result("animation.clips", code=2)
                data = bytearray((self.root/"hand.tap.lanim").read_bytes())
                struct.pack_into("<f", data, 68, 1e30)
                (self.root/"hand.idle.lanim").write_bytes(data)
                self.edit("hand.body_rig.manifest.json",
                          lambda d: d["clips"].append(dict(file="hand.idle.lanim")))
                self.refresh_clips()
                rows = self.result("action.set", code=1)["findings"]
                self.assertIn("transform outside physical precision range",
                              [r["found"] for r in rows])

    def test_alternate_scene_transform_bounds(self):
        def alternate(g, vectors):
            index = len(g["nodes"])
            g["scenes"].append(dict(nodes=[index]))
            g["nodes"].append(dict(name="Alternate"))
            anim = g["animations"][0]
            anim["channels"].append(dict(sampler=len(anim["samplers"]),
                                         target=dict(node=index, path="translation")))
            anim["samplers"].append(dict(input=vectors([0., 1.]),
                                         output=vectors([[0, 0, 0], [1e30, 0, 0]])))

        author(self.root, model_fault="frozen_service")
        self.edit_scene("bell.glb", alternate)
        self.change(lambda c: c.update(model_sha256=digest(self.root/"bell.glb"),
                                       lod_nodes=[["Alternate"]]))
        rows = self.result("model.parts", code=1)["findings"]
        self.assertIn("transform outside physical precision range", [r["found"] for r in rows])

    def _morph_tap_setup(self, *, normal_only=False, foreign=False):
        author(self.root)
        item_fixtures.skinned_hand(self.root)
        if normal_only:
            def zero_pos(g):
                prim = g["meshes"][-1]["primitives"][0]
                for target in prim["targets"]:
                    acc = g["accessors"][target["POSITION"]]
                    view = g["bufferViews"][acc["bufferView"]]
                    # Zero position deltas in place via edit_scene.
            raw = bytearray((self.root/"hand.glb").read_bytes())
            size, = struct.unpack_from("<I", raw, 12)
            g, blob = json.loads(raw[20:20+size]), bytearray(raw[28+size:])
            for target in g["meshes"][-1]["primitives"][0]["targets"]:
                acc = g["accessors"][target["POSITION"]]
                view = g["bufferViews"][acc["bufferView"]]
                blob[view["byteOffset"]:view["byteOffset"] + view["byteLength"]] = bytes(view["byteLength"])
            g["meshes"][-1]["weights"] = [0, 0]
            item_fixtures.write_glb(self.root/"hand.glb", g, blob)
        else:
            self.mutate_glb("hand.glb", lambda g: g["meshes"][-1].update(weights=[0, 0]))
        mesh = bytearray((self.root/"hand.lmesh").read_bytes())
        struct.pack_into("<I", mesh, 4, 3)
        mesh.extend(struct.pack("<III64sf64sf", 0xffffffff, 1, 2, b"raise", 0, b"flex", 0))
        if normal_only:
            mesh.extend(struct.pack("<6f", 0, 0, 0, 0, 0, 0)*9)
            for i in range(9):
                mesh.extend(struct.pack("<6f", 0, 0, 0, 0, .01 + .001*i, 0))
        else:
            for i in range(9):
                mesh.extend(struct.pack("<6f", 0, 0, .001 + .0001*i, 0, 0, 0))
            for i in range(9):
                mesh.extend(struct.pack("<6f", .002 + .0001*i, 0, 0, 0, .01 + .001*i, 0))
        (self.root/"hand.lmesh").write_bytes(mesh)
        signature = identity("raise".ljust(64, "\0")+"flex".ljust(64, "\0"))
        clip = self.root/"hand.tap.lanim"
        data = bytearray(clip.read_bytes())
        struct.pack_into("<II", data, 4, 3, 2)
        data.extend(struct.pack("<5I5f10f", signature, 3, 5, 2, 2, 0, 4/60, 8/60, 12/60, 20/60,
                                1, 0, .5, .2, 0, 1, .5, .2, 1, 0))
        clip.write_bytes(data)
        actions = load(self.root/"hand.actions.json")
        tap = [r for r in actions["entries"] if r["action"] == "tap"]
        if foreign:
            for row in tap:
                row["item"] = "other"
        else:
            actions["entries"] = [r for r in actions["entries"] if r not in tap]
        save(self.root/"hand.actions.json", actions)
        self.change(lambda c: (c["actions"].pop("tap"),
                               c["body_clips"].extend(r["clip"] for r in tap)))
        self.refresh_clips()
        self.publish_source()
        self.change(lambda c: c.update(actions_source_sha256=digest(self.root/"hand.actions_source.json"),
                                       actions_sha256=digest(self.root/"hand.actions.json")))

    def test_packed_body_and_foreign_clips(self):
        for foreign in (False, True):
            author(self.root)
            actions = load(self.root/"hand.actions.json")
            tap = [r for r in actions["entries"] if r["action"] == "tap"]
            if foreign:
                for row in tap:
                    row["item"] = "other"
            else:
                actions["entries"] = [r for r in actions["entries"] if r not in tap]
            save(self.root/"hand.actions.json", actions)
            self.publish_source()
            self.change(lambda c: (c["actions"].pop("tap"),
                                   c.update(body_clips=[r["clip"] for r in tap])))
            self.result("action.set", code=2)
            path = self.root/"hand.tap.lanim"
            path.write_bytes(path.read_bytes()[:16 if foreign else 1])
            self.refresh_clips()
            rows = self.result("action.set", code=1)["findings"]
            self.assertTrue(any(r["file"] == path.name and r["field"] == "tracks" and
                                "truncated LANM" in r["found"] for r in rows))

        # Finding 3: component parity catches morph weight 0.2 -> 0.25 on idle/body and foreign
        # clips, including normal-only morph targets and joint component errors.
        for normal_only in (False, True):
            for foreign in (False, True):
                with self.subTest(normal_only=normal_only, foreign=foreign):
                    self._morph_tap_setup(normal_only=normal_only, foreign=foreign)
                    self.result("action.set", code=2)
                    path = self.root/"hand.tap.lanim"
                    raw = bytearray(path.read_bytes())
                    # Flex weight at key 1 (0.2 -> 0.25): 4th float of 10-float weight array.
                    struct.pack_into("<f", raw, len(raw) - 4*7, 0.25)
                    path.write_bytes(raw)
                    self.refresh_clips()
                    rows = self.result("action.set", code=1)["findings"]
                    self.assertTrue(any(r["field"] == "Skin.weights" and
                                        r["expected"] == "component error <= 0.0002"
                                        for r in rows), rows)

        # Foreign clip with joint translation error must also fail component parity.
        self._morph_tap_setup(normal_only=False, foreign=True)
        path = self.root/"hand.tap.lanim"
        raw = bytearray(path.read_bytes())
        # First track is hand_r translation: 5 keys * 3 floats starting at offset 56.
        struct.pack_into("<f", raw, 56 + 12, 0.0005)
        path.write_bytes(raw)
        self.refresh_clips()
        rows = self.result("action.set", code=1)["findings"]
        self.assertTrue(any(r["field"] == "hand_r.translation" and
                            r["expected"] == "component error <= 0.0002" for r in rows), rows)

    def publish_rig(self, rig):
        path = self.root/"hand.body_rig.json"
        rig_doc, rig_bytes = item_fixtures.assemble_companion(
            rig["authority"], rig["visual"], rig["pins"])
        path.write_bytes(rig_bytes)
        manifest = self.root/"hand.body_rig.manifest.json"
        doc = load(manifest)
        doc["companion"].update(
            authority_sha256=rig_doc["authority_sha256"],
            visual_sha256=rig_doc["visual_sha256"],
            bytes=path.stat().st_size,
            sha256=digest(path),
        )
        item_fixtures.refresh_publication(self.root, doc)

    def test_socket_precision(self):
        for delta, valid in ((1e-6, True), (1.5e-6, False)):
            for field in ("offset_m", "rotation"):
                with self.subTest(field=field, delta=delta):
                    author(self.root)
                    if field == "offset_m":
                        self.node("grip_r", translation=[delta, 0, 0])
                    else:
                        self.node("grip_r", rotation=[delta, 0, 0, 1])
                    self.refresh_clips()
                    rows = self.result("action.set", code=2 if valid else 1)["findings"]
                    if not valid:
                        self.assertIn("authority.sockets.grip_r."+field,
                                      [row["field"] for row in rows])

    def test_derived_rig_authority(self):
        self.result("action.set", code=2)
        for reason, edit in (
            ("socket reach", lambda r: r["sockets"][0].update(reach=1)),
            ("protected roles", lambda r: r.update(protected=[0])),
            ("view origin", lambda r: r.update(view_origin=[1, 0, 0])),
            ("eye roles", lambda r: r.update(eye_roles=[1])),
            ("eye frame", lambda r: r.update(capabilities=["view", "item_use"])),
            ("rig plan", lambda r: r.update(plan="fish")),
            ("gait supports", lambda r: r["capabilities"].append("gait.biped")),
            ("grip socket", lambda r: r["sockets"][0].update(kind="carry")),
            ("self filter", lambda r: r.update(filter=[[0, 1], [0, 1]])),
        ):
            with self.subTest(reason=reason):
                author(self.root)
                rig = load(self.root/"hand.body_rig.json")
                edit(rig["authority"])
                self.publish_rig(rig)
                rows = self.result("action.set", code=1)["findings"]
                self.assertTrue(any(reason in str(row["found"]) for row in rows), rows)

    def test_virtual_and_anchored_sockets(self):
        rig = load(self.root/"hand.body_rig.json")
        sockets = rig["authority"]["sockets"]
        sockets.append({"chain": -1, "id": "sling", "kind": "carry",
                        "local": [20000, 30000, 0, 0, 0, 0, 1000000],
                        "occupants": 1, "reach": 0, "role": 1})
        self.publish_rig(rig)
        self.result("action.set", code=2)
        sockets.append({"chain": -1, "id": "pack", "kind": "carry",
                        "local": [300000, 0, 0, 0, 1000000, 0, 0],
                        "occupants": 1, "reach": 0, "role": 1})
        self.publish_rig(rig)
        self.result("action.set", code=2)
        # Moving grip_r's socket local offset away from the actor node must fail.
        sockets[0]["local"] = [0, 10000, 0, 0, 0, 0, 1000000]
        self.publish_rig(rig)
        self.result("action.set", code=1)

        def helper(g):
            nodes = {n["name"]: i for i, n in enumerate(g["nodes"])}
            children = g["nodes"][nodes["hand_r"]]["children"]
            children.remove(nodes["grip_r"])
            children.append(len(g["nodes"]))
            g["nodes"].append(dict(name="Fit", translation=[0, .01, 0],
                                   rotation=[0, 1, 0, 0], children=[nodes["grip_r"]]))
        self.mutate_glb("hand.glb", helper)
        # Matching composed rest frame through Fit passes (sign-normalized w>=0: [0,1,0,0]).
        sockets[0]["local"] = [0, 10000, 0, 0, 1000000, 0, 0]
        self.publish_rig(rig)
        self.result("action.set", code=2)

    def test_socket_and_support_chain(self):
        rig = load(self.root/"hand.body_rig.json")
        rig["authority"]["roles"][1]["mass"] = 250000
        rig["authority"]["roles"].append({
            "id": "foot", "importance": 1, "local": [50000, 0, 0, 0, 0, 0, 1000000],
            "mass": 250000, "motor": 0, "ordinal": 0, "parent": 1, "side": "none",
            "swing": 0, "twist": 0, "virtual": False,
        })
        rig["visual"]["bindings"].append({
            "hash": identity("thumb_r"), "joint": 2, "path": "body/hand_r/thumb_r", "role": 2,
        })
        rig["authority"]["chains"] = [{
            "extent": 0, "id": "leg_r", "kind": "limb",
            "plane": [0, 1000000, 0, 0], "pole": [0, 0, 1000000],
            "reach": 50000, "roles": [1, 2], "support": True,
        }]
        rig["authority"]["protected"] = [0, 1, 2]
        rig_doc, _ = item_fixtures.assemble_companion(rig["authority"], rig["visual"], rig["pins"])
        self.assertNotIn("operator", rig_roles(rig_doc)[2])
        rig["authority"]["chains"][0]["reach"] += 1
        rig_doc, _ = item_fixtures.assemble_companion(rig["authority"], rig["visual"], rig["pins"])
        with self.assertRaisesRegex(Invalid, "chain reach"):
            rig_roles(rig_doc)
        rig = load(self.root/"hand.body_rig.json")
        for local in ([0, 30000, 0, 0, 0, 0, 1000000], [0, 0, 0, 0, 1000000, 0, 0]):
            rig["authority"]["sockets"][0]["local"] = local
            self.publish_rig(rig)
            self.result("action.set", code=1)
        # Binding grip_r to role 0 (wrong role when local does not match or socket outside role).
        rig = load(self.root/"hand.body_rig.json")
        rig["authority"]["roles"][1]["mass"] = 250000
        rig["authority"]["roles"].append({
            "id": "left", "importance": 1, "local": [300000, 0, 0, 0, 0, 0, 1000000],
            "mass": 250000, "motor": 0, "ordinal": 0, "parent": 0, "side": "none",
            "swing": 0, "twist": 0, "virtual": False,
        })
        rig["visual"]["bindings"].append({
            "hash": identity("hand_l"), "joint": 3, "path": "body/hand_l", "role": 2,
        })
        rig["authority"]["sockets"][0]["role"] = 2
        rig["authority"]["protected"] = [0, 2]
        self.publish_rig(rig)
        rows = self.result("action.set", code=1)["findings"]
        self.assertIn("socket outside bound role", [r["found"] for r in rows])

    def test_initial_spring(self):
        c = load(self.root/"bell.json")
        a = c["actions"]["press"]
        a["pose"] = dict(button=4, arm=20)
        a["steps"] = a["steps"][2:]
        a["holds"][0]["window"][0] = 8
        save(self.root/"bell.json", c)
        self.result("design.sequence", code=1)
        # Already running on entry is valid. Starting a new cue without a stroke is not.
        a.pop("effect_controls")
        a["steps"][0].pop("start")
        a["steps"][0].pop("markers")
        a["initial"] = a["interrupt"]["before"] = "ringing"
        save(self.root/"bell.json", c)
        self.result("design.sequence", code=2)
        a["steps"][-1].pop("moves")
        save(self.root/"bell.json", c)
        self.result("design.sequence", code=1)

    def test_external_temp(self):
        self.assertNotIn(HERE, self.root.resolve().parents)

    def test_unresolved_rights_and_error_pins(self):
        for term in ("noassertion", " NOASSERTION", "none", "tBd "):
            self.change(lambda c: c.update(licence=term))
            self.assertEqual(self.result(code=1)["rules"]["contract.approval"], "fail")
        result = json.loads(invoke("--help", "--json").stdout)
        for field in ("schema_sha256", "expected_contract_sha256"):
            self.assertIsNone(result[field])

    def test_winding_and_roundoff(self):
        def mesh(tri):
            return SimpleNamespace(triangles=lambda n: tri, bends={}, morph_deltas={})
        tri = np.array([[[.49999995e-6, -1, 0], [0, 0, 0], [1, 0, 0]]])
        other = tri.copy()
        other[0, 0, 0] += 1e-13
        self.assertTrue(same_mesh(mesh(tri), mesh(other), "a", "b"))
        self.assertFalse(same_mesh(mesh(tri), mesh(other[:, ::-1]), "a", "b"))

    def test_oversized_array(self):
        schema = dict(type="array", maxItems=1, uniqueItems=True, items={"type": "integer"})
        self.assertEqual(len(list(violations(["bad", "bad"], schema, {}))), 1)

    def test_documented_publication(self):
        from item_geometry import MIN_AREA_MM2
        from profile_glb import resource

        guide = (HERE.parents[1] / "docs/item-contracts.md").read_text(encoding="utf-8")
        self.assertIn(f"at least {MIN_AREA_MM2} mm² of area", guide)
        self.assertIn("The `lanm` profile permits only `transfer`", guide)
        section = guide.split("## Direct GLB publication")[1].split("## Input budget")[0]
        blocks = section.split("```json")[1:]
        manifest, actions, tone = [json.loads(s.split("```")[0]) for s in blocks]
        container = item_fixtures.EXAMPLES / "case"
        self.assertEqual(manifest, load(container/"case.manifest.json"))
        self.assertEqual(actions, load(container/"case.actions.json"))
        path = self.root/"chime.json"

        def read_tone():
            save(path, tone)
            check = Check(self.root, "bell.json", [])
            return resource(check, "chime", "sound", dict(file=path.name, sha256=digest(path)))

        self.assertEqual(read_tone(), set())
        tone["parameters"]["gain"] = 0
        with self.assertRaisesRegex(Invalid, "invalid tone"):
            read_tone()

    def test_container(self):
        root = item_fixtures.EXAMPLES / "case"
        path = root/"case.json"
        c = load(path)
        guide = (HERE.parents[1] / "docs/item-contracts.md").read_text(encoding="utf-8")
        example = guide.split("## Lidded container")[1]
        self.assertEqual(json.loads(example.split("```json")[1].split("```")[0]), c)
        proc = invoke("check", path.name, "--root", root,
                      "--expected-contract-sha256", digest(path))
        self.assertEqual(proc.returncode, 0, proc.stdout)
        shutil.copytree(root, self.root, dirs_exist_ok=True)
        for value in ([], ""):
            self.edit("case.bindings.json", lambda w: w.update(effects=value))
            receipt = self.result("game.binding", "effect.cues", contract=path.name, code=1)
            for rule in ("game.binding", "effect.cues"):
                self.assertEqual(receipt["rules"][rule], "fail")
        self.edit("case.actions.json", lambda d: d["entries"].pop())
        self.result("action.set", contract=path.name, code=1)

    def test_skinned_prop_palette(self):
        author(self.root, actor_fault="prop")
        path = self.root/"hand.glb"
        raw = path.read_bytes()
        size, = struct.unpack_from("<I", raw, 12)
        g, blob = json.loads(raw[20:20+size]), bytearray(raw[28+size:])
        bone_idx = len(g["nodes"])
        g["nodes"].append(dict(name="PropBone", translation=[0, 0, 0]))
        g["scenes"][0]["nodes"].append(bone_idx)
        splint = next(n for n in g["nodes"] if n["name"] == "Splint")
        g["skins"] = [dict(joints=[bone_idx])]
        j_raw = struct.pack("<4B", 0, 0, 0, 0)*3
        w_raw = struct.pack("<4f", 1, 0, 0, 0)*3
        j_acc = len(g["accessors"])
        for data, comp in ((j_raw, 5121), (w_raw, 5126)):
            g["accessors"].append(dict(type="VEC4", componentType=comp, count=3,
                                       bufferView=len(g["bufferViews"])))
            g["bufferViews"].append(dict(buffer=0, byteOffset=len(blob), byteLength=len(data)))
            blob.extend(data)
        g["meshes"].append(dict(primitives=[dict(attributes=dict(POSITION=0, JOINTS_0=j_acc,
                                                                 WEIGHTS_0=j_acc+1))]))
        splint.update(skin=0, mesh=len(g["meshes"])-1)
        out_raw = struct.pack("<15f", *[v for x in (0, 0, .1, .1, 0) for v in (x, 0, 0)])
        out_acc = len(g["accessors"])
        g["accessors"].append(dict(type="VEC3", componentType=5126, count=5,
                                   bufferView=len(g["bufferViews"])))
        g["bufferViews"].append(dict(buffer=0, byteOffset=len(blob), byteLength=len(out_raw)))
        blob.extend(out_raw)
        for anim in g["animations"]:
            times_acc = anim["samplers"][0]["input"]
            anim["channels"].append(dict(sampler=len(anim["samplers"]),
                                         target=dict(node=bone_idx, path="translation")))
            anim["samplers"].append(dict(input=times_acc, output=out_acc))
        item_fixtures.write_glb(path, g, blob)
        self.change(lambda c: (c.update(actor_sha256=digest(path)),
                               [a.update(required_props=["Splint"])
                                for a in c["actions"].values()]))
        self.result("action.set", "animation.props", code=2)
        self.change(lambda c: c["probes"].update(
            prop_probe=dict(hand="left", node="PropBone", offset_m=[0, 0, 0])))
        self.result("rig.bindings", code=1)

    def test_alternate_hand_grip(self):
        author(self.root)
        for role in ("bell.glb", "hand.glb"):
            path = self.root/role
            raw = path.read_bytes()
            size, = struct.unpack_from("<I", raw, 12)
            g, blob = json.loads(raw[20:20+size]), bytearray(raw[28+size:])
            prefix = "bell." if role == "hand.glb" else ""
            handle = next(n for n in g["nodes"] if n["name"] == prefix+"Handle")
            station_idx = len(g["nodes"])
            handle.setdefault("children", []).append(station_idx)
            g["nodes"].append(dict(name=prefix+"StationL", mesh=0, translation=[.5, 0, 0],
                                   children=[station_idx+1]))
            g["nodes"].append(dict(name=prefix+"grip_l", translation=[0, 0, 0]))
            if role == "hand.glb":
                hand_l_idx = next(i for i, n in enumerate(g["nodes"]) if n["name"] == "hand_l")
                grip_l_idx = len(g["nodes"])
                g["nodes"][hand_l_idx].setdefault("children", []).append(grip_l_idx)
                g["nodes"].append(dict(name="grip_l", translation=[0, 0, 0]))
                zs = [0, .01, .005, 0, 0]
                vals = struct.pack("<15f", *[v for z in zs for v in (.5, 0, z)])
                acc = len(g["accessors"])
                g["accessors"].append(dict(type="VEC3", componentType=5126, count=5,
                                           bufferView=len(g["bufferViews"])))
                g["bufferViews"].append(dict(buffer=0, byteOffset=len(blob), byteLength=len(vals)))
                blob.extend(vals)
                for anim in g["animations"]:
                    if anim["name"].startswith("tap"):
                        t_acc = anim["samplers"][0]["input"]
                        target = dict(node=hand_l_idx, path="translation")
                        anim["channels"].append(dict(sampler=len(anim["samplers"]), target=target))
                        anim["samplers"].append(dict(input=t_acc, output=acc))
            item_fixtures.write_glb(path, g, blob)
        def update_contract(c):
            c["model_nodes"].extend(["StationL", "grip_l"])
            c["parts"]["station_l"] = dict(node="StationL", surface="StationL", parent="handle",
                                           pivot_m=[.5, 0, 0], axis=[1, 0, 0], motion="fixed",
                                           range=[0, 0], rest=0)
            c["model_sha256"] = digest(self.root/"bell.glb")
            c["actor_sha256"] = digest(self.root/"hand.glb")
            tap = c["actions"]["tap"]
            tap.update(grip="grip_l", contact="grip_l", required_hands=["left"], forbidden_hands=[],
                       holds=[dict(window=[0, 20], probe="hand_l", part="station_l",
                                   socket="grip_l", max_mm=3)])
        self.change(update_contract)
        self.result("animation.holds", "animation.motion", code=2)

        def support(c):
            tap = c["actions"]["tap"]
            tap["required_hands"].append("right")
            tap["holds"].append(dict(window=[0, 20], probe="hand_r", part="handle",
                                     socket="grip_r", max_mm=3))

        self.change(support)
        self.result("animation.holds", "animation.motion", code=2)
        self.node("grip_l", translation=[10, 0, 0])
        self.result("animation.holds", code=1)
        self.node("grip_l", translation=[0, 0, 0])

        def transfer(g, vectors):
            nodes = {n["name"]: i for i, n in enumerate(g["nodes"])}
            xs = [0, 0, .1, .2, .25]
            angles = np.radians([0, 0, 15, 30, 45])
            palm = vectors([[x, 0, z] for x, z in zip(xs, [0, .01, .005, 0, 0])])
            channels = [
                ("hand_r", "rotation", vectors([[np.sin(t), 0, 0, np.cos(t)] for t in angles])),
                ("bell", "rotation", vectors([[-np.sin(t), 0, 0, np.cos(t)] for t in angles])),
                ("bell", "translation", vectors([[-x, 0, 0] for x in xs])),
            ]
            for anim in g["animations"]:
                if anim["name"].startswith("tap"):
                    samplers = anim["samplers"]
                    samplers[0]["output"] = palm
                    for node, path, acc in channels:
                        anim["channels"].append(dict(sampler=len(samplers),
                                                     target=dict(node=nodes[node], path=path)))
                        samplers.append(dict(input=samplers[0]["input"], output=acc))

        # Both hands have the item at frame four. The right hand then turns and leaves.
        self.change(lambda c: c["actions"]["tap"]["holds"][1].update(window=[0, 4]))
        self.edit_scene("hand.glb", transfer)
        self.result("animation.holds", "animation.motion", code=2)

        def lose_grip(g):
            idx = next(i for i, n in enumerate(g["nodes"]) if n["name"] == "grip_l")
            for anim in g["animations"]:
                if anim["name"].startswith("tap"):
                    for ch in anim["channels"][-2:]:
                        target = dict(node=idx, path=ch["target"]["path"])
                        anim["channels"].append(dict(sampler=ch["sampler"], target=target))

        self.mutate_glb("hand.glb", lose_grip)
        rows = self.result("animation.motion", code=1)["findings"]
        for path in ("translation", "rotation"):
            self.assertTrue(any(r["field"].endswith(".mount."+path) for r in rows))

    def test_nested_turning_action_set(self):
        import math
        author(self.root)
        path = self.root/"hand.glb"
        raw = path.read_bytes()
        size, = struct.unpack_from("<I", raw, 12)
        g, blob = json.loads(raw[20:20+size]), bytearray(raw[28+size:])
        s2 = math.sqrt(0.5)
        lod_idx = len(g["nodes"])
        arm_idx = next(i for i, n in enumerate(g["nodes"]) if n["name"] == "bell.Arm")
        g["nodes"][0]["children"].remove(arm_idx)
        g["nodes"][0]["children"].append(lod_idx)
        g["nodes"].append(dict(name="bell.LOD0", rotation=[-s2, 0, 0, s2], children=[arm_idx]))
        tip_idx = len(g["nodes"])
        g["nodes"][arm_idx].setdefault("children", []).append(tip_idx)
        g["nodes"].append(dict(name="bell.Tip", mesh=0, translation=[.045, 0, .045]))
        a0 = math.radians(15)
        g["nodes"][arm_idx]["rotation"] = [0, 0, math.sin(a0), math.cos(a0)]
        arm_qs = [v for deg in (30, 30, 0, 0, 30)
                  for v in (0, 0, math.sin(math.radians(deg/2)), math.cos(math.radians(deg/2)))]
        tip_qs = [v for deg in (0, 0, 90, 90, 0)
                  for v in (0, 0, -math.sin(math.radians(deg/2)), math.cos(math.radians(deg/2)))]
        def add_q(vals):
            data = struct.pack("<"+"f"*len(vals), *vals)
            idx = len(g["accessors"])
            g["accessors"].append(dict(type="VEC4", componentType=5126, count=5,
                                       bufferView=len(g["bufferViews"])))
            g["bufferViews"].append(dict(buffer=0, byteOffset=len(blob), byteLength=len(data)))
            blob.extend(data)
            return idx
        aq, tq = add_q(arm_qs), add_q(tip_qs)
        for anim in g["animations"]:
            if anim["name"].startswith("press"):
                t_acc = anim["samplers"][0]["input"]
                for ch in anim["channels"]:
                    if ch["target"]["node"] == arm_idx and ch["target"]["path"] == "rotation":
                        anim["samplers"][ch["sampler"]]["output"] = aq
                anim["channels"].append(dict(sampler=len(anim["samplers"]),
                                             target=dict(node=tip_idx, path="rotation")))
                anim["samplers"].append(dict(input=t_acc, output=tq))
        item_fixtures.write_glb(path, g, blob)
        def update_c(c):
            c["parts"]["arm"].update(axis=[0, 0, 1], range=[0, 30], rest=30)
            c["parts"]["tip"] = dict(node="Tip", surface="Tip", parent="arm",
                                     pivot_m=[.045, 0, .045], axis=[0, 0, -1],
                                     motion="turn", range=[0, 90], rest=0)
            steps = c["actions"]["press"]["steps"]
            steps[1]["moves"]["arm"] = [30, 0]
            steps[1]["moves"]["tip"] = [0, 90]
            steps[3]["moves"]["arm"] = [0, 30]
            steps[3]["moves"]["tip"] = [90, 0]
        self.change(update_c)
        # Valid parent-frame child pivot (arm lifted by LOD0 -90° X; tip local to arm).
        good_pivots = [
            dict(id="arm", parent=None, axis=[0, 1, 0], point_m=[-.05, 0, 0],
                 keys=[[0, 30], [4, 30], [8, 0], [12, 0], [20, 30]]),
            dict(id="tip", parent="arm", axis=[0, 0, -1], point_m=[.045, 0, .045],
                 keys=[[0, 0], [4, 0], [8, 90], [12, 90], [20, 0]]),
        ]
        self.edit("hand.actions.json", lambda d: [
            e.update(pivots=good_pivots) for e in d["entries"] if e["action"] == "press"])
        self.publish_source()
        self.result("action.set", "animation.motion", code=2)
        # Double-transformed child pivot (baked through rotated arm + LOD0) must fail.
        bad_pivots = [good_pivots[0], dict(good_pivots[1], axis=[0, -1, 0],
                                           point_m=[-.011, .045, -.0225])]
        self.edit("hand.actions.json", lambda d: [
            e.update(pivots=bad_pivots) for e in d["entries"] if e["action"] == "press"])
        self.publish_source()
        self.result("action.set", code=1)

    def test_action_set_no_early_abort(self):
        author(self.root)
        item_fixtures.packed_hand(self.root, drift=.01)
        self.edit("hand.actions.json", lambda d: d.update(
            entries=[e for e in d["entries"] if e["action"] != "draw"]))
        self.publish_source()
        rows = self.result("action.set", code=1)["findings"]
        self.assertNotIn("action metadata changed", [r["found"] for r in rows])
        self.assertTrue(any(r["field"] == "entries" and isinstance(r["found"], dict) and
                            r["found"]["missing"] for r in rows), rows)
        self.assertTrue(any(r["field"] == "thumb_r.translation" for r in rows))
        author(self.root)
        self.edit("hand.actions.json", lambda d: [
            e["pivots"][0].update(point_m=[9, 0, 0])
            for e in d["entries"] if e["action"] == "press"])
        tap_path = self.root/"hand.tap.lanim"
        raw = bytearray(tap_path.read_bytes())
        struct.pack_into("<f", raw, 56, 0.25)
        tap_path.write_bytes(raw)
        self.edit("hand.body_rig.manifest.json", lambda m: [
            e.update(sha256=digest(tap_path)) for e in m["clips"] if e["file"] == tap_path.name])
        self.edit("hand.actions.json", lambda d: d.update(
            manifest_sha256=digest(self.root/"hand.body_rig.manifest.json")))
        self.publish_source()
        rows = self.result("action.set", code=1)["findings"]
        self.assertNotIn("action metadata changed", [r["found"] for r in rows])
        self.assertTrue(any(r["action"] == "press" and r["found"] == "wrong pivot geometry"
                            for r in rows), rows)
        self.assertTrue(any(r["action"] == "tap" and r["field"] == "hand_r.translation"
                            for r in rows))

    def fire_lighter(self):
        c = load(self.root/"bell.json")
        c["parts"]["wheel"] = dict(node="Wheel", surface="Wheel", parent=None, pivot_m=[0, 0, 0],
                                   axis=[0, 1, 0], motion="turn", range=[0, 360], rest=0)
        c["parts"]["flint"] = dict(node="Flint", surface="Flint", parent=None, pivot_m=[0, 0, 0],
                                   axis=[1, 0, 0], motion="fixed", range=[0, 0], rest=0)
        c["parts"]["tuft"] = dict(node="Tuft", surface="Tuft", parent=None, pivot_m=[0, 0, 0],
                                  axis=[1, 0, 0], motion="fixed", range=[0, 0], rest=0)
        c["controls"] = dict(wheel=dict(part="wheel", probe="thumb_r", travel=360, force_n=3,
                                        spring=False, max_mm=5))
        c["effects"] = dict(
            sparks=dict(kind="particle", socket="Flint contact", part="flint", oneshot=True),
            ember=dict(kind="particle", socket="Tuft", flame=True, part="tuft"),
        )
        c["states"] = dict(stored=[], cold=[], lit=["ember"])
        c["ignition"] = dict(flint=dict(part="tuft", control="wheel", mechanism=["wheel", "flint"],
                                        heat="sparks"))
        c["power"] = dict(powered=[], empty=["strike"])
        c["failures"] = {}
        c["features"] = dict(wheel=dict(description="Thumb wheel", control="wheel"),
                             ember=dict(description="Charred sedge", effect="ember"))
        c["actions"]["draw"].update(final="cold")
        c["actions"]["draw"]["interrupt"].update(after="cold")
        c["actions"]["draw"]["steps"][1].update(state="cold")
        c["actions"]["stow"].update(initial="cold")
        c["actions"]["stow"]["interrupt"].update(before="cold")
        c["actions"]["tap"].update(initial="lit", final="cold", cell="either")
        c["actions"]["tap"]["interrupt"].update(before="lit", after="cold")
        c["actions"]["tap"]["steps"][1].update(state="cold", stop=["ember"], markers=["flame"])
        strike = c["actions"]["strike"] = c["actions"].pop("press")
        strike["effect_controls"] = {"sparks": "wheel"}
        strike.update(game_action="lighter_strike", cell="empty", initial="cold", final="lit")
        strike["interrupt"].update(before="cold", after="lit", commit="catch")
        strike["steps"] = [
            dict(id="find", kind="contact", window=[0, 6], uses=["wheel"], control="wheel"),
            dict(id="turn", kind="travel", window=[6, 10], uses=["wheel"], control="wheel",
                 moves={"wheel": [0, 360]}),
            dict(id="spark", kind="hold", window=[10, 16], uses=["wheel"], control="wheel",
                 start=["sparks"]),
            dict(id="catch", kind="state", window=[16, 20], uses=["ember"], state="lit",
                 ignite="flint", start=["ember"], markers=["flame"]),
        ]
        return c

    def test_release_before_catch(self):
        c = self.fire_lighter()
        steps = c["actions"]["strike"]["steps"]
        steps[2]["window"] = [10, 12]
        release = dict(id="lift", kind="release", window=[12, 16], uses=["wheel"], control="wheel")
        steps.insert(3, release)
        save(self.root/"bell.json", c)
        self.result("design.sequence", code=2)
        release.pop("control")
        release["uses"] = []
        save(self.root/"bell.json", c)
        self.result("design.sequence", code=2)
        # Only persistent heat can survive a separate flight step.
        release["window"] = [12, 14]
        flight = dict(id="flight", kind="hold", window=[14, 16], uses=[])
        steps.insert(4, flight)
        save(self.root/"bell.json", c)
        self.result("design.sequence", code=1)
        c["effects"]["sparks"].pop("oneshot")
        steps[-1]["stop"] = ["sparks"]
        save(self.root/"bell.json", c)
        self.result("design.sequence", code=2)
        flight["stop"] = steps[-1].pop("stop")
        save(self.root/"bell.json", c)
        self.result("design.sequence", code=1)

        lamp = item_fixtures.switch_lamp(self.root)
        smoke = next(s for s in lamp["actions"]["light"]["steps"] if s["id"] == "smoke")
        smoke.pop("control")
        save(self.root/"bell.json", lamp)
        self.result("design.sequence", code=1)

    def test_spring_return_during_flight(self):
        c = self.fire_lighter()
        c["controls"]["wheel"]["spring"] = True
        c["effects"]["sparks"].pop("oneshot")
        steps = c["actions"]["strike"]["steps"]
        steps[2]["window"][1] = 12
        steps.insert(3, dict(id="return", kind="travel", control="wheel", uses=["wheel"],
                             moves={"wheel": [360, 0]}, window=[12, 16]))
        steps[-1]["stop"] = ["sparks"]
        save(self.root/"bell.json", c)
        self.result("design.sequence", code=2)
        steps[3]["stop"] = steps[-1].pop("stop")
        save(self.root/"bell.json", c)
        self.result("design.sequence", code=1)

    def test_fire_lighter_oneshot_sparks(self):
        c = self.fire_lighter()
        save(self.root/"bell.json", c)
        self.result("design.sequence", code=2)
        # Sparks started before travel.
        bad = deepcopy(c)
        bad["actions"]["strike"]["steps"][0]["start"] = ["sparks"]
        bad["actions"]["strike"]["steps"][2].pop("start")
        save(self.root/"bell.json", bad)
        self.result("design.sequence", code=1)
        # An idle gap separates one-shot sparks from the catch.
        bad = deepcopy(c)
        bad["actions"]["strike"]["steps"][2]["window"] = [10, 12]
        bad["actions"]["strike"]["steps"].insert(3, dict(id="gap", kind="hold", window=[12, 16],
                                                         uses=[]))
        save(self.root/"bell.json", bad)
        self.result("design.sequence", code=1)
        # The mechanism omits the flint that produces the sparks.
        bad = deepcopy(c)
        bad["ignition"]["flint"]["mechanism"] = ["wheel"]
        save(self.root/"bell.json", bad)
        self.result("design.sequence", code=1)
        # An external prop appears during internal ignition.
        bad = deepcopy(c)
        bad["actions"]["strike"]["required_props"] = ["Splint"]
        save(self.root/"bell.json", bad)
        self.result("design.sequence", code=1)

    def test_baked_root_path_and_generation_pins(self):
        rig = load(self.root/"hand.body_rig.json")
        rig["authority"]["action_paths"] = [2]
        rig_doc, rig_bytes = item_fixtures.assemble_companion(
            rig["authority"], rig["visual"], rig["pins"])
        (self.root/"hand.body_rig.json").write_bytes(rig_bytes)
        manifest = load(self.root/"hand.body_rig.manifest.json")
        manifest["companion"].update(
            authority_sha256=rig_doc["authority_sha256"],
            visual_sha256=rig_doc["visual_sha256"],
            bytes=len(rig_bytes),
            sha256=digest(self.root/"hand.body_rig.json"),
        )
        baked = {
            "action_path": 2,
            "authority_sha256": rig_doc["authority_sha256"],
            "clip": "tap",
            "clip_sha256": digest(self.root/"hand.tap.lanim"),
            "loop": False,
            "schema": "luminumbra.body_root_path.v1",
            "steps": [[0, 0, 12, 0] for _ in range(10)],
            "ticks": 10,
        }
        rp_path = self.root/"hand.root_path_2.json"
        rp_path.write_bytes(item_fixtures.canonical_bytes(baked))
        manifest["root_paths"] = [{
            "bytes": rp_path.stat().st_size,
            "definition": {
                "action_path": 2,
                "clip": "tap",
                "knots": [[0, 0, 0, 0, 0], [10, 0, 0, 120, 0]],
                "loop": False,
            },
            "file": rp_path.name,
            "sha256": digest(rp_path),
        }]
        item_fixtures.refresh_publication(self.root, manifest)
        ok = self.result()
        self.assertEqual(ok["status"], "pass")
        self.assertIn({"path": rp_path.name, "sha256": digest(rp_path)}, ok["inputs"])

        # Tampering with baked root path knot/digest, companion authority/visual pin, source digest,
        # version, or simplified companion format must all be refused.
        def check_refused(mutate, expected_substr):
            m = deepcopy(manifest)
            r = deepcopy(rig_doc)
            mutate(m, r)
            item_fixtures.refresh_publication(self.root, m)
            rows = self.result("action.set", code=1)["findings"]
            self.assertTrue(any(expected_substr in str(row["found"]) for row in rows), rows)
            # Restore canonical files.
            (self.root/"hand.body_rig.json").write_bytes(rig_bytes)
            rp_path.write_bytes(item_fixtures.canonical_bytes(baked))

        def replace_path(m, change):
            entry = m["root_paths"][0]
            value = deepcopy(baked)
            change(entry["definition"], value)
            rp_path.write_bytes(item_fixtures.canonical_bytes(value))
            entry.update(bytes=rp_path.stat().st_size, sha256=digest(rp_path))

        def short_path(definition, value):
            definition["knots"][-1][0] = 2
            value.update(ticks=2, steps=[[0, 0, 60, 0], [0, 0, 60, 0]])

        def missing_clip(definition, value):
            definition["clip"] = "absent"
            value.update(clip="absent", clip_sha256=None)

        def boolean_step(definition, value):
            value["steps"][0][0] = False

        for change, reason in ((short_path, "root path duration"),
                               (missing_clip, "root path clip missing"),
                               (boolean_step, "baked root path disagrees")):
            with self.subTest(change=change.__name__):
                check_refused(lambda m, r: replace_path(m, change), reason)

        check_refused(lambda m, r: m.update(version=1), "invalid kit manifest")
        check_refused(lambda m, r: m.update(source_sha256="bad"), "invalid kit manifest")
        check_refused(lambda m, r: m.update(rig_source_sha256="bad"), "invalid kit manifest")
        check_refused(lambda m, r: m["companion"].update(authority_sha256="0"*64),
                      "manifest companion digests disagree")
        check_refused(lambda m, r: m["root_paths"][0]["definition"]["knots"][1].__setitem__(3, 121),
                      "baked root path disagrees")
        check_refused(lambda m, r: (
            (self.root/"hand.body_rig.json").write_bytes(rig_bytes + b"\n"),
            m["companion"].update(bytes=len(rig_bytes) + 1,
                                  sha256=digest(self.root/"hand.body_rig.json"))),
            "canonical form")
        check_refused(lambda m, r: (
            (self.root/"hand.body_rig.json").write_bytes(
                item_fixtures.canonical_bytes({"authority": {"roles": [], "chains": [], "sockets": []},
                                               "visual": {"bindings": []}})),
            m["companion"].update(bytes=(self.root/"hand.body_rig.json").stat().st_size,
                                  sha256=digest(self.root/"hand.body_rig.json"))),
            "invalid companion schema")

    def test_bound_clip_residual_root_motion(self):
        # Finding 5: matching root translation added to actor and published tap after hit
        # with ten-tick baked path and refreshed pins must fail residual root motion check.
        rig = load(self.root/"hand.body_rig.json")
        rig["authority"]["action_paths"] = [2]
        rig_doc, rig_bytes = item_fixtures.assemble_companion(
            rig["authority"], rig["visual"], rig["pins"])
        (self.root/"hand.body_rig.json").write_bytes(rig_bytes)
        manifest = load(self.root/"hand.body_rig.manifest.json")
        manifest["companion"].update(
            authority_sha256=rig_doc["authority_sha256"],
            visual_sha256=rig_doc["visual_sha256"],
            bytes=len(rig_bytes),
            sha256=digest(self.root/"hand.body_rig.json"),
        )
        baked = {
            "action_path": 2,
            "authority_sha256": rig_doc["authority_sha256"],
            "clip": "tap",
            "clip_sha256": digest(self.root/"hand.tap.lanim"),
            "loop": False,
            "schema": "luminumbra.body_root_path.v1",
            "steps": [[0, 0, 12, 0] for _ in range(10)],
            "ticks": 10,
        }
        rp_path = self.root/"hand.root_path_2.json"
        rp_path.write_bytes(item_fixtures.canonical_bytes(baked))
        manifest["root_paths"] = [{
            "bytes": rp_path.stat().st_size,
            "definition": {
                "action_path": 2,
                "clip": "tap",
                "knots": [[0, 0, 0, 0, 0], [10, 0, 0, 120, 0]],
                "loop": False,
            },
            "file": rp_path.name,
            "sha256": digest(rp_path),
        }]
        # Add matching root translation to actor tap and published tap after frame 12.
        def add_root_motion(g, vectors):
            body = next(i for i, n in enumerate(g["nodes"]) if n["name"] == "body")
            anim = next(a for a in g["animations"] if a["name"] == "tap")
            vals = vectors([[0, 0, z] for z in (0, 0, 0, 0, .12)])
            anim["channels"].append(dict(sampler=len(anim["samplers"]),
                                         target=dict(node=body, path="translation")))
            anim["samplers"].append(dict(input=anim["samplers"][0]["input"], output=vals))

        self.edit_scene("hand.glb", add_root_motion)
        tap_path = self.root/"hand.tap.lanim"
        data = bytearray(tap_path.read_bytes())
        struct.pack_into("<I", data, 8, 2)
        data.extend(struct.pack("<5I5f15f", identity("body"), 0, 5, 3, 2,
                                0, 4/60, 8/60, 12/60, 20/60,
                                0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, .12))
        tap_path.write_bytes(data)
        baked["clip_sha256"] = digest(tap_path)
        rp_path.write_bytes(item_fixtures.canonical_bytes(baked))
        manifest["root_paths"][0].update(bytes=rp_path.stat().st_size, sha256=digest(rp_path))
        self.edit("hand.body_rig.manifest.json", lambda m: m.update(manifest))
        self.refresh_clips()
        rows = self.result("action.set", code=1)["findings"]
        self.assertTrue(any("residual root motion" in str(r["found"]) for r in rows), rows)

        # CUBICSPLINE root track on a bound clip must also be refused.
        data = bytearray((self.root/"hand.tap.lanim").read_bytes())
        off = len(data) - (5*4 + 15*4) - 20
        struct.pack_into("<5I", data, off, identity("body"), 0, 2, 3, 3)
        data = data[:off + 20] + struct.pack("<2f18f", 0, 20/60, *([0.0]*18))
        tap_path.write_bytes(data)
        baked["clip_sha256"] = digest(tap_path)
        rp_path.write_bytes(item_fixtures.canonical_bytes(baked))
        manifest["root_paths"][0].update(bytes=rp_path.stat().st_size, sha256=digest(rp_path))
        self.edit("hand.body_rig.manifest.json", lambda m: m.update(manifest))
        self.refresh_clips()
        rows = self.result("action.set", code=1)["findings"]
        self.assertTrue(any("LINEAR or STEP" in str(r["found"]) for r in rows), rows)

    def test_absolute_action_times_and_long_or_static_clips(self):
        # Finding 4: 60 Hz action at frames 3660..3680 passes all 15 rules.
        offset = 3660
        times = [(offset + f) / 60 for f in (0, 4, 8, 12, 20)]
        def shift_tap(g, vectors):
            t_acc = vectors(times)
            for anim in g["animations"]:
                if anim["name"].startswith("tap"):
                    for s in anim["samplers"]:
                        s["input"] = t_acc
        self.edit_scene("hand.glb", shift_tap)
        for suffix in ("", "_upper", "_alt", "_alt_upper"):
            p = self.root/f"hand.tap{suffix}.lanim"
            raw = bytearray(p.read_bytes())
            struct.pack_into("<f", raw, 12, times[-1])
            struct.pack_into("<5f", raw, 36, *times)
            p.write_bytes(raw)
        c = load(self.root/"bell.json")
        tap = c["actions"]["tap"]
        for s, w in zip(tap["steps"], ([3660, 3664], [3664, 3670], [3670, 3680])):
            s["window"] = w
        tap["holds"][0]["window"] = [3660, 3680]
        self._sync_bell_bindings(c)
        actions = load(self.root/"hand.actions.json")
        for row in actions["entries"]:
            if row["action"] == "tap":
                row.update(first=3660, last=3680, markers=[dict(frame=3664, kind="hit")])
        save(self.root/"hand.actions.json", actions)
        self.publish_source()
        self.refresh_clips()
        self.assertEqual(self.result()["status"], "pass")

        # Single-key static body clip (t=0, duration=0) and 120s body clip pass.
        def add_body_clips(g, vectors):
            hand = next(i for i, n in enumerate(g["nodes"]) if n["name"] == "hand_r")
            g["animations"].append(dict(
                name="idle_static",
                channels=[dict(sampler=0, target=dict(node=hand, path="translation"))],
                samplers=[dict(input=vectors([0.0]), output=vectors([[0, 0, 0]]))],
            ))
            g["animations"].append(dict(
                name="idle_long",
                channels=[dict(sampler=0, target=dict(node=hand, path="translation"))],
                samplers=[dict(input=vectors([0.0, 90.0, 120.0]),
                               output=vectors([[0, 0, 0], [0, 0, 0], [0, 0, 0]]))],
            ))
        self.edit_scene("hand.glb", add_body_clips)
        (self.root/"hand.idle_static.lanim").write_bytes(
            struct.pack("<4sIIf5If3f", b"LANM", 2, 1, 0.0, identity("hand_r"), 0, 1, 3, 2,
                        0.0, 0.0, 0.0, 0.0))
        (self.root/"hand.idle_long.lanim").write_bytes(
            struct.pack("<4sIIf5I3f9f", b"LANM", 2, 1, 120.0, identity("hand_r"), 0, 3, 3, 2,
                        0.0, 90.0, 120.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0))
        self.change(lambda c: c.update(body_clips=["idle_static", "idle_long"]))
        manifest = load(self.root/"hand.body_rig.manifest.json")
        manifest["clips"].extend([
            dict(file="hand.idle_static.lanim"), dict(file="hand.idle_long.lanim"),
        ])
        manifest["clips"].sort(key=lambda e: e["file"])
        self.edit("hand.body_rig.manifest.json", lambda m: m.update(manifest))
        self.refresh_clips()
        self.assertEqual(self.result()["status"], "pass")

        # Transform overflow at t=90s inside 120s clip is caught by bounded-interval validation.
        def spike_long(g, vectors):
            anim = next(a for a in g["animations"] if a["name"] == "idle_long")
            anim["samplers"][0]["output"] = vectors([[0, 0, 0], [1e7, 0, 0], [0, 0, 0]])
        self.edit_scene("hand.glb", spike_long)
        raw = bytearray((self.root/"hand.idle_long.lanim").read_bytes())
        struct.pack_into("<f", raw, 48 + 12, 1e7)
        (self.root/"hand.idle_long.lanim").write_bytes(raw)
        self.refresh_clips()
        self.assertEqual(self.result("animation.clips", code=1)["rules"]["animation.clips"], "fail")
        self.assertEqual(self.result("action.set", code=1)["rules"]["action.set"], "fail")

    def test_body_clip_duration_parity(self):
        # Finding 7: 1s idle clip with header duration changed to 2s must fail action.set.
        def add_idle(g, vectors):
            hand = next(i for i, n in enumerate(g["nodes"]) if n["name"] == "hand_r")
            g["animations"].append(dict(
                name="idle",
                channels=[dict(sampler=0, target=dict(node=hand, path="translation"))],
                samplers=[dict(input=vectors([0.0, 1.0]),
                               output=vectors([[0, 0, 0], [0, 0, 0]]))],
            ))
        self.edit_scene("hand.glb", add_idle)
        idle_path = self.root/"hand.idle.lanim"
        idle_path.write_bytes(struct.pack("<4sIIf5I2f6f", b"LANM", 2, 1, 1.0,
                                          identity("hand_r"), 0, 2, 3, 2,
                                          0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0))
        self.change(lambda c: c.update(body_clips=["idle"]))
        manifest = load(self.root/"hand.body_rig.manifest.json")
        manifest["clips"].append(dict(file="hand.idle.lanim"))
        manifest["clips"].sort(key=lambda e: e["file"])
        self.edit("hand.body_rig.manifest.json", lambda m: m.update(manifest))
        self.refresh_clips()
        self.assertEqual(self.result()["status"], "pass")

        # 1. Increase header duration from 1s to 2s while keys stay at [0, 1].
        raw = bytearray(idle_path.read_bytes())
        struct.pack_into("<f", raw, 12, 2.0)
        idle_path.write_bytes(raw)
        self.refresh_clips()
        rows = self.result("action.set", code=1)["findings"]
        self.assertIn("LANM header duration disagrees with track keys", [r["found"] for r in rows])

        # 2. Also add a held key at 2.0s so header matches keys, while actor idle ends at 1.0s.
        idle_path.write_bytes(struct.pack("<4sIIf5I3f9f", b"LANM", 2, 1, 2.0,
                                          identity("hand_r"), 0, 3, 3, 2,
                                          0.0, 1.0, 2.0, *([0.0]*9)))
        self.refresh_clips()
        rows = self.result("action.set", code=1)["findings"]
        self.assertTrue(any(r["field"] == "idle.duration" and
                            r["expected"] == "duration matches reviewed animation"
                            for r in rows), rows)

    def test_identical_batch_skips_skin_surface(self):
        # Finding 9: skip _skin_surface when corners, palettes, and morph weights match.
        from unittest.mock import patch
        import item_actions

        self._morph_tap_setup(normal_only=False, foreign=False)
        with patch.object(item_actions, "_skin_surface",
                          wraps=item_actions._skin_surface) as spy:
            self.result("action.set", code=2)
            # Only the 2 bind-pose calls in _match_body (published + source); 0 in clip parity.
            self.assertEqual(spy.call_count, 2)

        path = self.root/"hand.tap.lanim"
        raw = bytearray(path.read_bytes())
        struct.pack_into("<f", raw, len(raw) - 4*7, 0.25)
        path.write_bytes(raw)
        self.refresh_clips()
        with patch.object(item_actions, "_skin_surface",
                          wraps=item_actions._skin_surface) as spy:
            self.result("action.set", code=1)
            self.assertGreater(spy.call_count, 2)

    def _copy_case(self):
        dest = self.root/"case_copy"
        if dest.exists():
            shutil.rmtree(dest)
        shutil.copytree(item_fixtures.EXAMPLES / "case", dest)
        return dest

    def _refresh_case_pins(self, dest, c):
        actor_sha = digest(dest/"bench.glb")
        model_sha = digest(dest/"case.glb")
        m = load(dest/"case.manifest.json")
        m["actor_sha256"] = actor_sha
        save(dest/"case.manifest.json", m)
        m_sha = digest(dest/"case.manifest.json")
        a = load(dest/"case.actions.json")
        a["manifest_sha256"] = m_sha
        save(dest/"case.actions.json", a)
        a_sha = digest(dest/"case.actions.json")
        c.update(actor_sha256=actor_sha, model_sha256=model_sha,
                 manifest_sha256=m_sha, actions_sha256=a_sha)
        save(dest/"case.json", c)
        w = load(dest/"case.bindings.json")
        w["assets"].update(actor=actor_sha, model=model_sha, manifest=m_sha, actions=a_sha)
        act = deepcopy(c["actions"]["open"])
        game = act.pop("game_action")
        act["action"] = "open"
        act.setdefault("pose", {})
        w["bindings"][game] = act
        w["contract_sha256"] = digest(dest/"case.json")
        save(dest/"case.bindings.json", w)

    def test_control_must_be_driven_with_prior_contact(self):
        # Reviewer counterexample #4a: change case latch stroke to release and move finger 50 mm away.
        dest = self._copy_case()
        bench = dest/"bench.glb"
        scene = Scene(bench.read_bytes())
        g, blob = scene.doc, bytearray(scene.bin)
        pts = scene.accessor(9, "VEC3").copy()
        pts[2] = [0.0, 0.077, 0.110]
        raw = pts.astype("<f4").tobytes()
        g["accessors"][9]["bufferView"] = len(g["bufferViews"])
        g["bufferViews"].append(dict(buffer=0, byteOffset=len(blob), byteLength=len(raw)))
        blob.extend(raw)
        item_fixtures.write_glb(bench, g, blob)
        c = load(dest/"case.json")
        c["actions"]["open"]["steps"][1]["kind"] = "release"
        c["actions"]["open"]["steps"][2] = dict(id="leave", kind="reach", window=[12, 18], uses=[])
        self._refresh_case_pins(dest, c)
        r_full = self.result(code=1, contract="case.json", root=dest)
        self.assertEqual(r_full["rules"]["design.sequence"], "fail")
        self.assertEqual(r_full["rules"]["animation.contacts"], "fail")

        # Reviewer counterexample #4b: remove preceding contact declaration before driven latch stroke.
        dest2 = self._copy_case()
        c2 = load(dest2/"case.json")
        c2["actions"]["open"]["steps"][0] = dict(id="find", kind="reach", window=[0, 6], uses=[])
        self._refresh_case_pins(dest2, c2)
        r_no_contact = self.result(code=1, contract="case.json", root=dest2)
        self.assertEqual(r_no_contact["rules"]["design.sequence"], "fail")
        self.assertEqual(r_no_contact["rules"]["animation.contacts"], "fail")

    def _sync_bell_bindings(self, c):
        save(self.root/"bell.json", c)
        w = load(self.root/"bell.bindings.json")
        w["carry"] = c["carry"]
        w["states"] = c["states"]
        w["bindings"] = {}
        for name, a in c["actions"].items():
            entry = deepcopy(a)
            game = entry.pop("game_action")
            entry["action"] = name
            entry.setdefault("pose", {})
            w["bindings"][game] = entry
        w["contract_sha256"] = digest(self.root/"bell.json")
        save(self.root/"bell.bindings.json", w)

    def test_transfer_must_change_custody(self):
        # Reviewer counterexample #5: bell whose draw ends in stored (with interrupt and link step).
        c = load(self.root/"bell.json")
        draw = c["actions"]["draw"]
        draw["final"] = "stored"
        draw["interrupt"]["after"] = "stored"
        draw["steps"][1]["state"] = "stored"
        self._sync_bell_bindings(c)
        r = self.result(code=1)
        self.assertEqual(r["rules"]["design.sequence"], "fail")

        # Stow starting in stored must also fail.
        author(self.root)
        c = load(self.root/"bell.json")
        stow = c["actions"]["stow"]
        stow["initial"] = "stored"
        stow["interrupt"]["before"] = "stored"
        self._sync_bell_bindings(c)
        r = self.result("design.sequence", code=1)
        self.assertEqual(r["rules"]["design.sequence"], "fail")

        # Draw and stow aliasing the same action must fail.
        author(self.root)
        c = load(self.root/"bell.json")
        c["carry"]["stow"]["action"] = "draw"
        self._sync_bell_bindings(c)
        r = self.result("design.sequence", code=1)
        self.assertEqual(r["rules"]["design.sequence"], "fail")

        # Draw transitioning out of stored after the link step (at clear) instead of at link must fail.
        author(self.root)
        c = load(self.root/"bell.json")
        c["actions"]["draw"]["steps"][1].pop("state")
        c["actions"]["draw"]["steps"][2]["state"] = "ready"
        self._sync_bell_bindings(c)
        r = self.result("design.sequence", code=1)
        self.assertEqual(r["rules"]["design.sequence"], "fail")

        # Stow transitioning into stored before the link step (at reach) must fail.
        author(self.root)
        c = load(self.root/"bell.json")
        c["actions"]["stow"]["steps"][0]["state"] = "stored"
        self._sync_bell_bindings(c)
        r = self.result("design.sequence", code=1)
        self.assertEqual(r["rules"]["design.sequence"], "fail")

    def test_death_requires_reachable_lifetime(self):
        doc = lamp_profile()
        by_name = {e["id"]: e["modules"] for e in doc["emitters"]}
        by_name["body"][0] = dict(op="spawn", mode="event")
        smoke = by_name["smoke"]
        smoke[0] = dict(op="spawn", mode="persistent", count=1)
        smoke.append(dict(op="spawn", mode="event", lifetime_s=[.1, .2]))
        smoke.append(dict(op="event", on="death", emit="body", count=1))
        with self.assertRaisesRegex(Invalid, "death event requires"):
            profile(doc, doc["id"], "particle")
        # An incoming event can enable the finite-lived spawn only in its own phase.
        doc["events"].append(dict(on="phase_change", **{"from": "burning"},
                                  to="embers", emit="smoke", count=1))
        with self.assertRaisesRegex(Invalid, "unreachable emitter"):
            profile(doc, doc["id"], "particle")
        doc["events"][-1].update({"from": "embers", "to": "burning"})
        self.assertTrue(profile(doc, doc["id"], "particle"))

    def test_event_driven_flame_requires_valid_trigger_and_source(self):
        # Reviewer counterexample #7: event-driven flame connected with missing trigger/count,
        # invented trigger, or source that cannot produce the trigger must fail all-rules admission.
        def check_lamp_event(module, source_id="smoke"):
            item_fixtures.switch_lamp(self.root)
            doc = load(self.root/"flame.json")
            body = next(e for e in doc["emitters"] if e["id"] == "body")
            body["modules"][0] = {"op": "spawn", "mode": "event", "lifetime_s": [0.2, 0.4]}
            src = next(e for e in doc["emitters"] if e["id"] == source_id)
            src["modules"].append(module)
            save(self.root/"flame.json", doc)
            f_sha = digest(self.root/"flame.json")
            c = load(self.root/"lamp.json")
            c["effects"]["flame"]["sha256"] = f_sha
            save(self.root/"lamp.json", c)
            w = load(self.root/"bell.bindings.json")
            w["effects"]["flame"]["sha256"] = f_sha
            w["contract_sha256"] = digest(self.root/"lamp.json")
            save(self.root/"bell.bindings.json", w)
            result = self.result(code=1, contract="lamp.json")
            self.assertEqual(result["rules"]["effect.cues"], "fail")

        # 1. Neither trigger nor count.
        check_lamp_event({"op": "event", "emit": "body"})
        # 2. Invented trigger.
        check_lamp_event({"op": "event", "on": "bogus_trigger", "emit": "body", "count": 1})
        # 3. ground_impact from smoke (which has no collision module).
        check_lamp_event({"op": "event", "on": "ground_impact", "emit": "body", "count": 1},
                         source_id="smoke")
        # 4. water_impact from an emitter whose collision only hits ground.
        doc = lamp_profile()
        sparks = next(e for e in doc["emitters"] if e["id"] == "sparks")
        for m in sparks["modules"]:
            if m["op"] == "collision":
                m["surface"] = "ground"
            if m["op"] == "event":
                m["on"] = "water_impact"
        with self.assertRaises(Invalid):
            profile(doc, doc["id"], "particle")
        # 5. death trigger from a persistent emitter with no lifetime_s and no fatal collision.
        doc = lamp_profile()
        body = next(e for e in doc["emitters"] if e["id"] == "body")
        sparks = next(e for e in doc["emitters"] if e["id"] == "sparks")
        sparks["modules"] = [m for m in sparks["modules"] if m["op"] != "event"]
        body["modules"].append({"op": "event", "on": "death", "emit": "cinder", "count": 1})
        with self.assertRaises(Invalid):
            profile(doc, doc["id"], "particle")
        # 6. death trigger from smoke (which has finite lifetime_s) is valid.
        doc = lamp_profile()
        smoke = next(e for e in doc["emitters"] if e["id"] == "smoke")
        sparks = next(e for e in doc["emitters"] if e["id"] == "sparks")
        sparks["modules"] = [m for m in sparks["modules"] if m["op"] != "event"]
        smoke["modules"].append({"op": "event", "on": "death", "emit": "cinder", "count": 1})
        self.assertTrue(profile(doc, doc["id"], "particle"))

    def test_malformed_glb_attributes_and_auxiliary_transforms(self):
        # Reviewer counterexample #8a: case model with NORMAL referencing nonexistent accessor 999999.
        dest = self._copy_case()
        scene = Scene((dest/"case.glb").read_bytes())
        g, blob = scene.doc, bytearray(scene.bin)
        g["meshes"][0]["primitives"][0]["attributes"]["NORMAL"] = 999999
        item_fixtures.write_glb(dest/"case.glb", g, blob)
        c = load(dest/"case.json")
        self._refresh_case_pins(dest, c)
        r = self.result(code=1, contract="case.json", root=dest)
        self.assertEqual(r["rules"]["model.parts"], "fail")

        # Reviewer counterexample #8b: matching auxiliary mesh nodes translated by 1e30 in model & actor.
        dest2 = self._copy_case()
        for filename, parent_name, node_name in (
            ("case.glb", None, "Aux"),
            ("bench.glb", "case", "case.Aux"),
        ):
            sc = Scene((dest2/filename).read_bytes())
            gd, bd = sc.doc, bytearray(sc.bin)
            idx = len(gd["nodes"])
            gd["nodes"].append(dict(name=node_name, mesh=0, translation=[1e30, 0, 0]))
            if parent_name is None:
                gd["scenes"][0]["nodes"].append(idx)
            else:
                parent = next(n for n in gd["nodes"] if n["name"] == parent_name)
                parent.setdefault("children", []).append(idx)
            item_fixtures.write_glb(dest2/filename, gd, bd)
        c2 = load(dest2/"case.json")
        c2["model_nodes"].append("Aux")
        self._refresh_case_pins(dest2, c2)
        r2 = self.result(code=1, contract="case.json", root=dest2)
        self.assertEqual(r2["rules"]["model.parts"], "fail")
        self.assertEqual(r2["rules"]["rig.bindings"], "fail")
        self.assertTrue(any("transform outside physical precision range" in str(f["found"])
                            for f in r2["findings"]), r2["findings"])

        # Composed auxiliary transform exceeding MAX_TRANSFORM (6e5 + 6e5 = 1.2e6 > 1e6).
        dest3 = self._copy_case()
        sc = Scene((dest3/"case.glb").read_bytes())
        gd, bd = sc.doc, bytearray(sc.bin)
        p_idx = len(gd["nodes"])
        gd["nodes"].append(dict(name="AuxParent", translation=[6e5, 0, 0], children=[p_idx + 1]))
        gd["nodes"].append(dict(name="AuxChild", mesh=0, translation=[6e5, 0, 0]))
        gd["scenes"][0]["nodes"].append(p_idx)
        item_fixtures.write_glb(dest3/"case.glb", gd, bd)
        c3 = load(dest3/"case.json")
        c3["model_nodes"].extend(["AuxParent", "AuxChild"])
        self._refresh_case_pins(dest3, c3)
        r3 = self.result("model.parts", code=1, contract="case.json", root=dest3)
        self.assertTrue(any("transform outside physical precision range" in str(f["found"])
                            for f in r3["findings"]), r3["findings"])

        # Malformed morph target attribute (NORMAL referencing nonexistent accessor 999999).
        dest4 = self._copy_case()
        sc = Scene((dest4/"case.glb").read_bytes())
        gd, bd = sc.doc, bytearray(sc.bin)
        gd["meshes"][0]["primitives"][0]["targets"] = [{"POSITION": 0, "NORMAL": 999999}]
        item_fixtures.write_glb(dest4/"case.glb", gd, bd)
        c4 = load(dest4/"case.json")
        self._refresh_case_pins(dest4, c4)
        r4 = self.result("model.parts", code=1, contract="case.json", root=dest4)
        self.assertEqual(r4["rules"]["model.parts"], "fail")

    def test_invalid_transfer_contact_step_does_not_abort(self):
        # Reviewer counterexample #9: unknown draw.contact_step must not raise StopIteration
        # or abort the CLI with exit 3 / "checker unavailable".
        c = load(self.root/"bell.json")
        c["carry"]["draw"]["contact_step"] = "missing"
        self._sync_bell_bindings(c)
        result = self.result(code=1)
        self.assertEqual(result["rules"]["design.sequence"], "fail")
        self.assertEqual(result["rules"]["animation.motion"], "fail")
        self.assertEqual(result["rules"]["animation.holds"], "fail")
        self.assertTrue(result["inputs"])
        self.assertTrue(any("contact_step" in str(f["found"]) or "contact" in str(f["found"])
                            for f in result["findings"]), result["findings"])
        proc = invoke("check", "bell.json", "--root", self.root, "--json",
                      "--expected-contract-sha256", digest(self.root/"bell.json"))
        self.assertEqual(proc.returncode, 1, proc.stderr)
        payload = json.loads(proc.stdout)
        self.assertEqual(payload["status"], "fail")
        self.assertNotIn("error", payload)
        self.assertTrue(payload["findings"])
        self.assertTrue(payload["inputs"])

    def test_legacy_ignition_direction(self):
        # Reviewer counterexample #10: legacy lamp log reporting "lit" at frame 4 of extinguishing action.
        def check_legacy(clip, events, expected_code):
            item_fixtures.switch_lamp(self.root)
            log = self.root/"legacy.json"
            save(log, dict(clips=[dict(clip=clip, hands="right", parts={}, events=events)]))
            l_sha = digest(log)
            c = load(self.root/"lamp.json")
            c["inputs"]["legacy"] = log.name
            c["legacy_sha256"] = l_sha
            c["legacy_clips"] = [clip]
            save(self.root/"lamp.json", c)
            w = load(self.root/"bell.bindings.json")
            w["assets"]["legacy"] = l_sha
            w["contract_sha256"] = digest(self.root/"lamp.json")
            save(self.root/"bell.bindings.json", w)
            return self.result(code=expected_code, contract="lamp.json")

        # Wrong direction on extinguishing action ("lit" instead of "unlit").
        r_wrong_stop = check_legacy("tap", [dict(frame=4, kind="lit")], 1)
        self.assertEqual(r_wrong_stop["rules"]["action.set"], "fail")
        # Correct directional and generic events on extinguishing action.
        check_legacy("tap", [dict(frame=0, kind="lit"), dict(frame=4, kind="unlit")], 0)
        check_legacy("tap", [dict(frame=4, kind="unlit")], 0)
        check_legacy("tap", [dict(frame=4, kind="flame")], 0)
        # Duplicate initial lit marker must fail.
        check_legacy("tap", [dict(frame=0, kind="lit"), dict(frame=0, kind="lit"),
                             dict(frame=4, kind="unlit")], 1)
        # Wrong direction on igniting action ("unlit" at frame 72 or frame 84).
        light_clip = load(self.root/"lamp.json")["actions"]["light"]["clips"]["realistic"]["full"]
        base_ticks = [dict(frame=23, kind="sound", cue="tick"),
                      dict(frame=33, kind="sound", cue="tick")]
        check_legacy(light_clip, [*base_ticks, dict(frame=72, kind="unlit"),
                                  dict(frame=72, kind="sound", cue="catch"),
                                  dict(frame=84, kind="flame")], 1)
        check_legacy(light_clip, [*base_ticks, dict(frame=72, kind="lit"),
                                  dict(frame=72, kind="sound", cue="catch"),
                                  dict(frame=84, kind="unlit")], 1)
        # Valid directional and generic events on igniting action.
        check_legacy(light_clip, [*base_ticks, dict(frame=72, kind="lit"),
                                  dict(frame=72, kind="sound", cue="catch"),
                                  dict(frame=84, kind="flame")], 0)
        check_legacy(light_clip, [*base_ticks, dict(frame=72, kind="flame"),
                                  dict(frame=72, kind="sound", cue="catch"),
                                  dict(frame=84, kind="flame")], 0)

    def test_source_metadata_canonical_equality(self):
        # Reviewer counterexample #11: source operator mask JSON true vs published 1 with refreshed pins.
        src = load(self.root/"hand.actions_source.json")
        upper = next(row for row in src["entries"] if row["variant"] == "upper")
        upper["mask"]["operator"] = True
        save(self.root/"hand.actions_source.json", src)
        s_sha = digest(self.root/"hand.actions_source.json")
        self.change(lambda c: c.update(actions_source_sha256=s_sha))
        self.edit("bell.bindings.json", lambda w: (
            w["assets"].update(actions_source=s_sha),
            w.update(contract_sha256=digest(self.root/"bell.json"))))
        result = self.result(code=1)
        self.assertEqual(result["rules"]["action.set"], "fail")
        self.assertIn("action metadata changed", [f["found"] for f in result["findings"]])


if __name__ == "__main__":
    unittest.main()
