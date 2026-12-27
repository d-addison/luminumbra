#!/usr/bin/env python3
"""Held item regressions. Each rule first sees valid input and then a single fault."""

import json
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from check_item import canonical, check_snapshot
from item_fixtures import EXAMPLES, author, digest, packed_hand, save, switch_lamp

SCHEMA = (HERE / "item_contract.schema.json").read_bytes()


def invoke(*args):
    return subprocess.run([sys.executable, "-I", "-B", str(HERE/"check_item.py"),
                           *map(str, args)], capture_output=True, check=False)


def load(path):
    return json.loads(path.read_bytes())


class Evidence(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        author(self.root)

    def result(self, *rules, code=0, contract="bell.json", root=None):
        # Keep CLI coverage separate so the geometry cases can share one NumPy import.
        root = root or self.root
        path = root / contract
        pin = digest(path) if not rules and path.is_file() else None
        result = check_snapshot(root, contract, SCHEMA, rules, pin)
        self.assertEqual(result["status"], {0: "pass", 1: "fail", 2: "not_checked"}[code],
                         result["findings"][:3])
        if code == 2:
            for rule in rules:
                self.assertEqual(result["rules"][rule], "pass")
        return json.loads(canonical(result))

    def edit(self, file, change):
        path = self.root/file
        value = load(path)
        change(value)
        save(path, value)

    def different(self, rule, mutation):
        before = self.result(rule, code=2)
        self.assertEqual(before["rules"][rule], "pass")
        mutation()
        after = self.result(rule, code=1)
        self.assertEqual(after["rules"][rule], "fail")
        self.assertEqual({f["rule_id"] for f in after["findings"]}, {rule})
        return after

    def actor(self, rule, fault):
        return self.different(rule, lambda: author(self.root, actor_fault=fault))


class Bell(Evidence):
    def test_contract_schema(self):
        self.different("contract.schema", lambda: self.edit(
            "bell.json", lambda c: c["controls"]["pad"].pop("force_n")))

    def test_design_sources(self):
        self.different("design.sources", lambda: (self.root/"drawing.txt").write_bytes(b"revision"))

    def test_sketch_without_a_rig(self):
        data = load(self.root/"bell.json")
        fields = ("schema", "version", "id", "design", "source", "licence")
        save(self.root/"bell.json", {k: data[k] for k in fields})
        draft = self.result("design.sources", code=2)
        self.assertEqual(draft["rules"]["design.sources"], "pass")
        self.assertEqual(draft["rules"]["contract.schema"], "not_checked")
        self.result("contract.schema", code=1)

    def test_design_features(self):
        self.different("design.features", lambda: self.edit(
            "bell.json", lambda c: c["features"]["paint"].pop("decorative")))

    def test_design_sequence(self):
        self.different("design.sequence", lambda: self.edit(
            "bell.json", lambda c: c["actions"]["press"]["steps"][2].update(window=[7, 12])))

    def test_unreleased_control(self):
        self.different("design.sequence", lambda: self.edit(
            "bell.json", lambda c: c["actions"]["press"]["steps"][-1].pop("moves")))

    def test_custody_clock(self):
        self.different("design.sequence", lambda: self.edit(
            "bell.json", lambda c: c["carry"]["draw"].update(contact=3)))

    def test_model_parts(self):
        self.different("model.parts", lambda: author(self.root, model_fault="pivot"))

    def test_degenerate_triangles(self):
        self.different("model.parts", lambda: author(self.root, model_fault="no_area"))

    def test_rig_bindings(self):
        self.actor("rig.bindings", "pivot")

    def test_animation_clips(self):
        self.actor("animation.clips", "missing_clip")

    def test_animation_motion(self):
        for fault in ("axis", "early", "range", "fixed", "stuck", "late", "spring", "jump"):
            with self.subTest(fault=fault):
                author(self.root)
                self.actor("animation.motion", fault)

    def test_spline_between_keys(self):
        result = self.actor("animation.motion", "overshoot")
        self.assertTrue(any(f["field"].endswith(".Pad.range") for f in result["findings"]))

    def test_animation_contacts(self):
        result = self.actor("animation.contacts", "finger")
        self.assertTrue(any("thumb_r" in f["field"] for f in result["findings"]))

    def test_release_separates(self):
        self.actor("animation.contacts", "release")

    def test_animation_holds(self):
        self.actor("animation.holds", "hand")

    def test_forbidden_hand(self):
        self.actor("animation.holds", "left")

    def test_animation_props(self):
        result = self.actor("animation.props", "prop")
        self.assertIn("Splint", str(result["findings"]))

    def test_required_prop_absent(self):
        self.different("animation.props", lambda: self.edit(
            "bell.json", lambda c: c["actions"]["press"].update(required_props=["Bench"])))

    def sync_actions(self, change):
        self.edit("hand.actions.json", change)
        actions = load(self.root/"hand.actions.json")
        save(self.root/"hand.actions_source.json",
             dict(schema=actions["schema"], entries=actions["entries"]))
        a_sha = digest(self.root/"hand.actions.json")
        s_sha = digest(self.root/"hand.actions_source.json")
        self.edit("bell.json", lambda c: c.update(
            actions_sha256=a_sha, actions_source_sha256=s_sha))
        self.edit("bell.bindings.json", lambda w: (
            w["assets"].update(actions=a_sha, actions_source=s_sha),
            w.update(contract_sha256=digest(self.root/"bell.json"))))

    def test_action_set(self):
        result = self.different("action.set", lambda: self.sync_actions(
            lambda d: d["entries"].pop()))
        found = [f["found"] for f in result["findings"]]
        self.assertNotIn("action metadata changed", found)
        self.assertIn("incomplete or inconsistent action family", found)

    def test_action_markers(self):
        result = self.different("action.set", lambda: self.sync_actions(
            lambda d: [row["markers"][0].update(frame=3)
                       for row in d["entries"] if row["action"] == "draw"]))
        found = [f["found"] for f in result["findings"]]
        self.assertNotIn("action metadata changed", found)
        self.assertNotIn("variant disagreement", found)
        self.assertTrue(any(f["field"].endswith(".markers") and
                            f["expected"] == [{"frame": 4, "kind": "link"}] and
                            f["found"] == [{"frame": 3, "kind": "link"}]
                            for f in result["findings"]), result["findings"])

    def test_action_angle(self):
        result = self.different("action.set", lambda: self.sync_actions(
            lambda d: [row["pivots"][0]["keys"][2].__setitem__(1, 19)
                       for row in d["entries"] if row["action"] == "press"]))
        found = [f["found"] for f in result["findings"]]
        self.assertNotIn("action metadata changed", found)
        self.assertNotIn("variant disagreement", found)
        self.assertTrue(any(f["field"].endswith(".pivots.arm.keys") and
                            f["expected"] == "angle error <= 0.05 deg"
                            for f in result["findings"]), result["findings"])

    def test_effect_cues(self):
        self.different("effect.cues", lambda: self.edit(
            "bell.bindings.json", lambda w: w["cues"]["press"].pop()))

    def test_extra_effect(self):
        self.different("effect.cues", lambda: self.edit(
            "bell.bindings.json", lambda w: w["effects"].update(extra=w["effects"]["dust"])))

    def test_missing_sound(self):
        self.different("effect.cues", lambda: (self.root/"ring.wav").unlink())

    def test_missing_light_socket(self):
        self.different("effect.cues", lambda: self.edit(
            "bell.bindings.json", lambda w: w["effects"]["flash"].update(socket="Unknown")))

    def test_incompatible_effects(self):
        self.different("design.sequence", lambda: self.edit(
            "bell.json", lambda c: c.update(exclusive=[["ring", "flash"]])))

    def test_game_binding(self):
        self.different("game.binding", lambda: self.edit(
            "bell.bindings.json", lambda w: w["bindings"]["bell_press"]["steps"].pop()))

    def test_extra_state(self):
        self.different("game.binding", lambda: self.edit(
            "bell.bindings.json", lambda w: w["states"].update(ghost=[])))

    def test_contract_pin(self):
        self.different("game.binding", lambda: self.edit(
            "bell.bindings.json", lambda w: w.update(contract_sha256="0"*64)))

    def test_closed_statuses(self):
        ok = self.result()
        self.assertEqual(ok["status"], "pass")
        self.assertEqual(set(ok["rules"].values()), {"pass"})
        (self.root/"hand.glb").unlink()
        partial = self.result("design.features", code=2)
        self.assertEqual(partial["status"], "not_checked")
        self.assertEqual(partial["rules"]["animation.motion"], "not_checked")
        result = self.result(code=1)
        self.assertEqual(result["status"], "fail")
        self.assertNotEqual(result["rules"]["animation.motion"], "pass")
        self.assertIn({"path": "hand.glb", "sha256": None}, result["inputs"])

    def test_exit_codes_and_no_rule(self):
        self.result()
        self.result("contract.schema", code=2)
        missing = invoke("check", "bell.json", "--rule", "missing", "--json", "--root", self.root)
        self.assertEqual(missing.returncode, 3)
        self.result(code=1, contract="absent.json")
        no_rule = invoke("check", "bell.json", "--rule", "--json", "--root", self.root)
        self.assertEqual(no_rule.returncode, 3)
        self.assertEqual(json.loads(no_rule.stdout)["status"], "error")

    def test_json_identity(self):
        proc = invoke("check", "--json", "--root", self.root, "bell.json",
                      "--expected-contract-sha256", digest(self.root/"bell.json"))
        d = json.loads(proc.stdout)
        self.assertEqual(proc.returncode, 0)
        self.assertEqual(d["schema"], "item_check")
        self.assertEqual(d["version"], 1)
        self.assertEqual(d["checker_version"], "1.1.0")
        self.assertEqual(d["contract"], {"id": "bell", "version": 1,
                                        "sha256": digest(self.root/"bell.json")})
        desc = json.loads(invoke("describe", "--json").stdout)
        self.assertEqual({r["id"] for r in desc["rules"]}, set(d["rules"]))
        self.assertIn("actions", desc["contract_schema"]["required"])

    def test_input_hashes(self):
        before = self.result()
        expected = {p.name: digest(p) for p in self.root.iterdir() if p.is_file()}
        self.assertEqual({p["path"]: p["sha256"] for p in before["inputs"]}, expected)
        (self.root/"drawing.txt").write_bytes(b"changed")
        self.assertNotEqual(before["inputs"], self.result(code=1)["inputs"])

    def test_stable_finding(self):
        d = self.actor("animation.contacts", "finger")
        f = d["findings"][0]
        self.assertEqual(f["asset_id"], "bell")
        self.assertEqual(f["stage"], "animation")
        self.assertEqual(f["severity"], "error")
        self.assertTrue(f["step"] and f["field"] and f["file"])
        self.assertNotEqual(f["expected"], f["found"])
        self.assertTrue(f["id"].startswith(f["rule_id"]+"."))
        again = self.result("animation.contacts", code=1)
        self.assertEqual(d["findings"], again["findings"])
        text = invoke("check", "bell.json", "--root", self.root, "--rule", "animation.contacts")
        self.assertIn(f["id"].encode(), text.stdout)

    def test_selection_partition(self):
        chosen = ["model.parts", "design.features"]
        d = self.result(*chosen, code=2)
        self.assertEqual(d["requested"], sorted(chosen))
        self.assertEqual(d["omitted"], sorted(set(d["rules"])-set(chosen)))
        for name in d["omitted"]:
            self.assertEqual(d["rules"][name], "not_checked")

    def test_repeatable_bytes(self):
        author(self.root, broken=True)
        other = self.root/"another"
        shutil.copytree(self.root, other)
        args = ("check", "broken.json", "--json", "--root")
        a, b = invoke(*args, self.root), invoke(*args, other)
        self.assertEqual(a.returncode, 1)
        self.assertNotIn(str(self.root).encode(), a.stdout)
        self.assertEqual(a.stdout, b.stdout)

    def test_examples(self):
        author(self.root, broken=True)
        self.assertEqual((self.root / "bell.json").read_bytes(),
                         (EXAMPLES / "bell.json").read_bytes())
        for filename, contract, code, args in (
            ("pass", "bell.json", 0, ("--expected-contract-sha256", digest(self.root/"bell.json"))),
            ("fail", "broken.json", 1, ()),
            ("partial", "bell.json", 2, ("--rule", "design.features")),
        ):
            with self.subTest(example=filename):
                p = invoke("check", contract, "--json", "--root", self.root, *args)
                self.assertEqual(p.returncode, code, p.stdout[:4000])
                self.assertEqual(p.stdout, (EXAMPLES / (filename + ".json")).read_bytes())

    def test_bad_container(self):
        self.different("model.parts", lambda: (self.root/"bell.glb").write_bytes(b"glTF"))

    def test_duplicate_json_key(self):
        self.different("contract.schema", lambda: (self.root/"bell.json").write_bytes(
            b'{"id":"bell",'+(self.root/"bell.json").read_bytes()[1:]))

    def test_unconfined_input(self):
        self.edit("bell.json", lambda c: c["design"][0].update(file="../outside.txt"))
        result = self.result("design.sources", code=1)
        self.assertEqual(result["rules"]["contract.schema"], "fail")
        self.assertEqual(result["rules"]["design.sources"], "not_checked")
        self.assertFalse(any(".." in row["path"] for row in result["inputs"]))

    def test_design_examples(self):
        for item, root in (("bell", self.root), ("case", EXAMPLES / "case")):
            with self.subTest(item=item):
                self.result("contract.schema", "design.sources", "design.features",
                            "design.sequence", code=2, contract=item + ".json", root=root)

    def wrong_ignition(self):
        """The registry records a second hand and a match instead of a powered switch."""
        import struct
        from item_fixtures import write_glb

        c = switch_lamp(self.root)
        clip = c["actions"]["light"]["clips"]["realistic"]["full"]
        log = self.root / "history.json"
        event = dict(frame=23, kind="sound", cue="tinder")
        save(log, dict(clips=[dict(clip=clip, parts=dict(cell="removed"),
                                  hands="both", events=[event])]))
        c["inputs"]["legacy"] = log.name
        c.update(legacy_sha256=digest(log), legacy_clips=[clip])
        save(self.root / "lamp.json", c)
        actor = self.root / c["inputs"]["actor"]
        raw = actor.read_bytes()
        size, = struct.unpack_from("<I", raw, 12)
        doc = json.loads(raw[20:20+size])
        doc["scenes"][0]["nodes"].append(len(doc["nodes"]))
        doc["nodes"].append(dict(name="Splint", mesh=0))
        write_glb(actor, doc, raw[28+size:])

    def test_refused_lighting(self):
        self.wrong_ignition()
        result = self.result("animation.props", "action.set", code=1, contract="lamp.json")
        findings = result["findings"]
        self.assertTrue(any(x["part"] == "Splint" and x["action"] == "light"
                            and x["rule_id"] == "animation.props" for x in findings))
        self.assertTrue(any(x["found"] == "removed" and x["expected"] == "powered"
                            for x in findings))
        self.assertTrue(any(x["found"] == "both" and x["expected"] == "right"
                            for x in findings))
        self.assertTrue(any("tinder" in str(x["found"]) for x in findings))

    def test_lighting_transcript(self):
        self.wrong_ignition()
        output = invoke("check", "lamp.json", "--root", self.root,
                        "--rule", "action.set", "--rule", "animation.props")
        self.assertEqual(output.returncode, 1)
        for token in (b"Splint", b"removed", b"tinder", b"ignition"):
            self.assertIn(token, output.stdout)


class Published(unittest.TestCase):
    def test_installed_schema(self):
        description = json.loads(invoke("describe", "--json").stdout)
        self.assertEqual(description["contract_schema"], load(HERE / "item_contract.schema.json"))
        self.assertEqual(len(description["rules"]), 15)

    def test_receipt_inventory(self):
        passed = load(EXAMPLES / "pass.json")
        self.assertEqual(passed["schema_sha256"], digest(HERE / "item_contract.schema.json"))
        rules = {row["id"] for row in json.loads(invoke("describe", "--json").stdout)["rules"]}
        self.assertEqual(passed["rules"], dict.fromkeys(rules, "pass"))
        self.assertEqual(passed["omitted"], [])

    def test_lanim_pose_drift_with_fresh_manifest(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            author(root)
            args = ("check", "bell.json", "--root", root, "--rule", "action.set", "--json")
            packed_hand(root)
            good = invoke(*args)
            self.assertEqual(good.returncode, 2, good.stdout[:4000])
            listed = {p["path"] for p in json.loads(good.stdout)["inputs"]}
            self.assertIn("hand.press.lanim", listed)
            packed_hand(root, .01)
            bad = invoke(*args)
            self.assertEqual(bad.returncode, 1)
            self.assertTrue(any(f["field"] == "thumb_r.translation"
                                for f in json.loads(bad.stdout)["findings"]))


if __name__ == "__main__":
    unittest.main()
