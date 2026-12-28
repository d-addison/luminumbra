"""Exercise the public commands and replay real evidence in a temporary project."""

from contextlib import redirect_stderr, redirect_stdout
from io import StringIO
import json
import os
from pathlib import Path
import shlex
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch
import wave
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from tools.ci.ci_shell import bash_executable
from tools.golden_path import addons, brief, loop, media, runner
from tools.golden_path.addons import delivery, gate
from tools.golden_path.__main__ import main
from tools.golden_path.common import HERE, digest, read, save, sha
from tools.golden_path.evidence import artifact
from tools.golden_path.addons.game import CONTRACT, ROOT, Game
from tools.golden_path.path import freeze, load
from tools.golden_path.record import Journal, start
from tools.golden_path.test_evidence import glb_mesh, png_image

WHEN = "2025-01-01T00:00:00+00:00"


def workflow_golden_path_script():
    text = (ROOT / ".github/workflows/ci.yml").read_text(encoding="utf-8")
    section = text.split("      - name: Check golden path records\n", 1)[1]
    lines = section.split("        run: |\n", 1)[1].splitlines()
    body = []
    for line in lines:
        if line and not line.startswith("          "):
            break
        body.append(line[10:])
    return "\n".join(body) + "\n"


class Workflow(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name).resolve()
        self.binding = "data/foliage.json"
        self.data = {"id": "ivy", "status": "final"}
        save(self.root / self.binding, self.data)
        save(self.root / gate.CATALOGUE, {"items": [{"id": "old", "fallback": "box"}]})
        save(self.root / gate.LEGACY, ["old"])
        save(self.root / gate.FINALS, {})
        self.base = self.project()
        self.journal = start(self.root, "ivy", "plant").prepare()
        self.serial = 0

    def command(self, *args, code=0):
        stream = StringIO()
        with redirect_stdout(stream), redirect_stderr(stream):
            result = main(args, self.root)
        self.assertEqual(result, code, stream.getvalue())
        return stream.getvalue()

    def file(self, data, suffix=None):
        self.serial += 1
        if isinstance(data, bytes):
            ext = suffix or ".bin"
            name = f"proof-{self.serial}{ext}"
            (self.root / name).write_bytes(data)
        else:
            name = f"proof-{self.serial}.json"
            save(self.root / name, data)
        return name

    def image(self):
        return self.file(png_image(self.serial + 1), ".png")

    def mesh(self):
        return self.file(glb_mesh(self.serial + 1), ".glb")

    def audio(self):
        self.serial += 1
        name = f"clip-{self.serial}.wav"
        n = 480
        samples = (b"\x00\x00" + (self.serial % 30000 + 1).to_bytes(2, "little")) * (n // 2)
        with wave.open(str(self.root / name), mode="wb") as stream:
            stream.setparams((1, 2, 48000, 0, "NONE", ""))
            stream.writeframes(samples)
        return name

    def receipt(self, **changes):
        kind, edits = changes.pop("kind", None), changes.pop("record", {})
        self.journal = self.journal.prepare()
        task = self.journal.task()
        data = brief.form(task)
        actor = {"owner": "owner", "tool": "maker", "independent": "reviewer"}[task["role"]]
        data.update(actor=actor, tool="studio", version="1", settings="default",
                    when=WHEN, notes="Observed at matching scale.", passed=True)
        if task["step"] == "look":
            data["max_bytes"] = 8192
        if "method" in data:
            data["method"] = "sculpt"
        if "scores" in data:
            data["scores"] = dict.fromkeys(task["criteria"], 8)
        for role in data["outputs"]:
            if role == "parts":
                name = self.file({"parts": [dict(id=key, what=key, joins="root", budget="20")
                                            for key in ("stem", "leaf", "bud")]})
            elif role == "binding":
                name = self.binding
            elif role == "contract":
                name = self.file({"id": task["item"]})
            elif role == "validation":
                name = self.file(dict(passed=True, schema_sha256=sha(self.root / CONTRACT),
                                      contract_sha256=data["outputs"]["contract"]["sha256"]))
            elif role.endswith("_report"):
                assembly = next(row for row in task["inputs"] if row["role"] == "assembly")
                if task["step"] == "budgets":
                    size = (self.root / assembly["path"]).stat().st_size
                    meas = dict(path=assembly["path"], sha256=assembly["sha256"],
                                checker="bytes", value=size)
                elif task["step"] == "sound" or task["sample"] == "audio/wav":
                    ev = self.audio()
                    meas = dict(path=ev, sha256=sha(self.root / ev), checker="frames", value=480)
                else:
                    ev = self.image()
                    meas = dict(path=ev, sha256=sha(self.root / ev), checker="pixels", value=256)
                name = self.file(dict(item=task["item"], step=task["step"], passed=True,
                                      input_hash=task["input_hash"],
                                      assembly_sha256=assembly["sha256"],
                                      measurement=meas,
                                      observations="Within the agreed limit."))
            elif task["outputs"][role] == "application/json":
                name = self.file(self.document(role, task))
            elif task["outputs"][role] == "image/png":
                name = self.image()
            elif task["outputs"][role] == "audio/wav":
                name = self.audio()
            elif task["outputs"][role] == "model/gltf-binary":
                name = self.mesh()
            else:
                name = self.file(f"{role} {self.serial}".encode())
            data["outputs"][role] = dict(path=name, sha256=sha(self.root / name))
        if task["step"] == "integrate" and "binding" in data["outputs"]:
            assembly = next(row for row in task["inputs"] if row["role"] == "assembly")
            binding_ref = data["outputs"]["binding"]
            capture_ref = data["outputs"]["capture"]
            try:
                refs = delivery.dependencies(self.root, task["item"], binding_ref["path"], assembly)
            except (OSError, ValueError, KeyError):
                refs = []
            pins = {row["path"]: row["sha256"] for row in refs}
            data["capture_of"] = dict(assembly=assembly["sha256"], binding=binding_ref["sha256"],
                                      capture=capture_ref["sha256"], dependencies=pins)
            suffix = {"model/gltf-binary": ".glb", "image/png": ".png", "audio/wav": ".wav"}
            direct = [v for k, v in pins.items() if k.endswith(suffix[assembly["media_type"]])]
            if not direct and "parts-library/pins.json" not in pins:
                compiled = {k: v for k, v in pins.items()
                            if k.lower().endswith(delivery.COMPILED)}
                data["conversion"] = dict(source=assembly["sha256"],
                                          outputs=compiled or {binding_ref["path"]: binding_ref["sha256"]})
        if "record" in data:
            data["record"] = dict(self.attempt(task, actor, changes.get("outputs", data["outputs"]),
                                               passed=changes.get("passed", True), kind=kind), **edits)
        return dict(data, **changes)

    def head(self):
        """The commit of the temporary project, or a fixed one while it has no history."""
        git = self.root / ".git"
        try:
            ref = (git / "HEAD").read_text(encoding="utf-8").strip()
            if ref.startswith("ref: "):
                ref = (git / ref[5:]).read_text(encoding="utf-8").strip()
        except OSError:
            return "1" * 40
        return ref

    def attempt(self, task, actor, outputs, passed=True, kind=None):
        """The record of an attempt: independent work is judged by its reviewer. Unless told
        otherwise the maker is of the kind the ladder asks for in this round."""
        rungs = dict(program="program", small="small_model", large="large_model")
        who = dict(kind=kind or rungs.get(task.get("rung"), "large_model"), name=actor, version="1")
        maker = dict(kind="program", name="maker", version="1") if task["role"] == "independent" else who
        return dict(result="passed" if passed else "failed", reason="Checked against the brief.",
                    limit=None, commit=self.head(), maker=maker,
                    judge=who if task["role"] == "independent" else None,
                    usage=dict(waiting_seconds=None, tokens=None, cost=None, peak_memory=None),
                    checked=dict.fromkeys(outputs, 1) if passed else {}, findings=[])

    def document(self, role, task):
        """The JSON a generic node delivers, valid for its program."""
        if role == "job_size":
            return dict(size=self.journal.path.get("sizes", ["normal"])[0] if "sizes" in self.journal.path else "normal",
                        reason="A new item with a visible result.")
        if role == "project_profile":
            return addons.PROFILE.build(self.root)
        if role == "contracts":
            return dict(
                sections=dict(mechanism=dict(emits=["use"], terms=dict(use="button"), units=dict(span="mm")),
                              motion=dict(handles=["use"], terms=dict(use="button"), units=dict(span="mm"))),
                events=[dict(id="use", sender="mechanism", receivers=["motion"])])
        if role == "checks":
            log = self.file(b"3 tests passed\n", ".log")
            return dict(tests_run=3, exit_code=0, command="run the tests",
                        log=dict(path=log, sha256=sha(self.root / log)))
        if role == "saved_path":
            return dict(path_version=self.journal.path["hash"],
                        nodes=[step["id"] for step in self.journal.path["steps"]][:-1],
                        answers=[], costs=[], failures=[])
        return {role: self.serial}

    def advance(self, **changes):
        path = self.file(self.receipt(**changes))
        self.journal = self.journal.record(path)

    def until(self, step):
        for _ in range(70):
            due = self.journal.due()
            if (due[0]["id"] if due else None) == step:
                return
            self.advance()
        self.fail(f"never reached {step}")

    def assert_valid_schema(self, journal):
        import jsonschema

        schema = read(HERE / "record.schema.json")
        validator = jsonschema.validators.validator_for(schema)
        validator(schema).validate(read(journal.file))

    def test_complete_record_binds_final_game_row_and_owner(self):
        self.assertIn("incomplete", self.command("check", code=1))
        self.until("accept")
        with self.assertRaisesRegex(ValueError, "role"):
            self.advance(role="tool")
        self.advance()
        self.assertTrue(self.journal.complete())
        self.assert_valid_schema(self.journal)
        self.assertIn("complete", self.command("status"))
        self.assertIn("legacy  old", self.command("check"))
        self.assertIn("complete", self.command("next", "ivy"))
        # Admission explicitly requires an owner-approved accept even if due() were empty.
        with patch.object(Journal, "due", return_value=None):
            del self.journal.done["accept", None]
            self.assertFalse(self.journal.complete())
        self.journal = Journal(self.root, "ivy")
        row = self.journal.done["accept", None]
        (self.root / row["receipt"]["path"]).write_bytes(b"{}")
        self.assertIn("outdated", self.command("check", code=1))

    def test_catalogue_and_sidecar_cannot_hide_missing_evidence(self):
        # Fallback-only AND bare catalogue items outside legacy.json both require records.
        for extra in ({"id": "new", "final": True},
                      {"id": "new-fb", "fallback": "box"},
                      {"id": "bare-item"}):
            with self.subTest(item=extra["id"]):
                save(self.root / gate.CATALOGUE, {"items": [
                    {"id": "old", "fallback": "box"}, extra]})
                self.assertIn(f"{extra['id']} has no record", self.command("check", code=1))
        save(self.root / gate.CATALOGUE, {"items": [{"id": "old", "fallback": "box"}]})
        save(self.root / gate.FINALS, {"absent": self.binding})
        self.assertIn("no matching game data", self.command("check", code=1))
        with self.assertRaisesRegex(ValueError, "grew"):
            gate.check(self.root, previous=[])
        save(self.root / gate.FINALS, {"ivy": self.binding})
        save(self.root / self.binding, {"id": "ivy"})
        self.assertIn("outdated", self.command("check", code=1))
        save(self.root / gate.CATALOGUE, {"items": []})
        self.assertIn("leave the legacy list", self.command("check", code=1))

    def test_marker_removal_and_non_catalogue_additions_and_legacy_kind_binding(self):
        # Removing a sidecar marker fails if the asset remains, and passes only when removed too.
        save(self.root / self.binding, {"id": "ivy"})
        save(self.root / gate.FINALS, {"ivy": self.binding})
        self.journal = Journal(self.root, "ivy").prepare()
        self.until(None)
        prev = dict(legacy=["old"], finals={"ivy": self.binding}, catalogues=set())
        gate.check(self.root, previous=prev)
        save(self.root / gate.FINALS, {})
        with self.assertRaisesRegex(ValueError, "final marker removed for retained asset ivy"):
            gate.check(self.root, previous=prev)
        save(self.root / self.binding, {"id": "other"})
        gate.check(self.root, previous=prev)
        # Adding a non-catalogue creature without any final marker fails against prior catalogues.
        save(self.root / gate.CREATURES, {"species": {"wolf": {"model": "wolf"}}})
        with self.assertRaisesRegex(ValueError, "wolf has no record"):
            gate.check(self.root, previous=prev)
        (self.root / gate.CREATURES).unlink()
        # Removing a legacy item cannot be satisfied by a complete record of the wrong kind/binding.
        save(self.root / "data/old_plant.json", {"id": "old"})
        self.binding = "data/old_plant.json"
        self.journal = start(self.root, "old", "plant").prepare()
        self.until(None)
        save(self.root / gate.LEGACY, [])
        with self.assertRaisesRegex(ValueError, "no evidence for data/common/items/items.json"):
            gate.check(self.root, previous=prev)

    def test_catalogue_entry_with_a_record_stays_covered_after_the_adding_change(self):
        # Entries of the creature catalogue are only new in the change which adds them.
        save(self.root / "data/foliage.json", {"id": "ivy"})
        save(self.root / gate.CREATURES, {"species": {"wolf": {"model": "wolf"}}})
        self.binding = gate.CREATURES
        self.journal = start(self.root, "wolf", "plant").prepare()
        self.until(None)
        adding = dict(legacy=["old"], finals={}, catalogues=set())
        later = dict(adding, catalogues={("wolf", gate.CREATURES)})
        for previous in (adding, later):
            gate.check(self.root, previous=previous)
        save(self.root / gate.CREATURES, {"species": {"wolf": {"model": "wolf", "scale": 2}}})
        for name, previous in (("adding", adding), ("later", later)):
            with self.subTest(change=name), self.assertRaisesRegex(
                    ValueError, "wolf has outdated evidence"):
                gate.check(self.root, previous=previous)

    def test_unfinished_record_of_an_existing_entry_does_not_block_the_change(self):
        save(self.root / "data/foliage.json", {"id": "ivy"})
        save(self.root / gate.CREATURES, {"species": {"wolf": {"model": "wolf"}}})
        start(self.root, "wolf", "plant").prepare()
        previous = dict(legacy=["old"], finals={}, catalogues={("wolf", gate.CREATURES)})
        gate.check(self.root, previous=previous)

    def test_kit_manifest_entry_can_be_marked_final(self):
        manifest = "parts-library/manifests/kit.json"
        save(self.root / manifest, {"parts": [{"id": "cup"}]})
        save(self.root / gate.FINALS, {"cup": manifest})
        self.assertEqual(gate.finals(self.root)["cup"], manifest)
        with self.assertRaisesRegex(ValueError, "cup has no record"):
            gate.check(self.root, previous=dict(legacy=["old"], catalogues=set()))

    def test_catalogue_item_needs_a_hand_item_record(self):
        # A complete record of another kind can bind the catalogue file, but the catalogue's
        # hand items are held to the hand-item contract.
        save(self.root / "data/foliage.json", {"id": "ivy"})
        save(self.root / gate.CATALOGUE, {"items": [
            {"id": "old", "fallback": "box"}, {"id": "tool", "fallback": "box"}]})
        self.binding = gate.CATALOGUE
        self.journal = start(self.root, "tool", "plant").prepare()
        self.until(None)
        with self.assertRaisesRegex(ValueError, "tool requires a hand-item contract"):
            gate.check(self.root, previous=dict(legacy=["old"], catalogues=set()))

    def test_catalogue_promotion_and_legacy_deletion(self):
        save(self.root / gate.LEGACY, [])
        with self.assertRaisesRegex(ValueError, "old has no record"):
            gate.check(self.root, previous=["old"])
        save(self.root / gate.LEGACY, ["old"])
        save(self.root / gate.CATALOGUE, {"items": [{"id": "old", "render": {"model_id": "gear"}}]})
        self.assertIn("old must leave the legacy list", self.command("check", code=1))

    def test_measurements_and_binary_evidence_are_enforced(self):
        self.until("build")
        # Arbitrary non-GLB bytes cannot pass as a component.
        data = self.receipt()
        fake = self.file(b"not a glb file", ".glb")
        data["outputs"]["component"] = dict(path=fake, sha256=sha(self.root / fake))
        with self.assertRaisesRegex(ValueError, "GLB"):
            self.journal.record(self.file(data))
        self.until("budgets")
        # Budget report cannot exceed owner max_bytes or report wrong byte count.
        data = self.receipt()
        report_path = self.root / data["outputs"]["budgets_report"]["path"]
        report = read(report_path)
        bad_report = dict(report, measurement=dict(report["measurement"], value=1))
        save(report_path, bad_report)
        data["outputs"]["budgets_report"]["sha256"] = sha(report_path)
        with self.assertRaisesRegex(ValueError, "budget or wrong measurement"):
            self.journal.record(self.file(data))
        # Exceeding max_bytes fails even with accurate size measurement.
        self.journal.done["look", None]["max_bytes"] = 10
        with self.assertRaisesRegex(ValueError, "budget or wrong measurement"):
            self.advance()
        self.journal = Journal(self.root, "ivy")
        self.advance()  # budgets passes
        # Visual measurement cannot reuse an input image or report wrong pixel count.
        data = self.receipt()
        report_path = self.root / data["outputs"]["motion_report"]["path"]
        report = read(report_path)
        save(report_path, dict(report, assembly_sha256="0" * 64))
        data["outputs"]["motion_report"]["sha256"] = sha(report_path)
        with self.assertRaisesRegex(ValueError, "wrong measurement subject"):
            self.journal.record(self.file(data))
        save(report_path, dict(report, measurement=dict(report["measurement"], value=999)))
        data["outputs"]["motion_report"]["sha256"] = sha(report_path)
        with self.assertRaisesRegex(ValueError, "wrong measurement"):
            self.journal.record(self.file(data))
        self.advance()  # motion passes
        # Modifying pinned measurement evidence invalidates on replay.
        ev = next(out for out in self.journal.done["motion", None]["outputs"]
                  if out["role"] == "motion_evidence")
        (self.root / ev["path"]).write_bytes(png_image(999))
        self.assertEqual(Journal(self.root, "ivy").outdated[0], ("look", None))

    def test_evidence_of_an_earlier_step_cannot_serve_a_later_step(self):
        self.until("motion")
        self.advance()
        shown = next(o for o in self.journal.done["motion", None]["outputs"]
                     if o["role"] == "motion_evidence")
        self.until("wear")
        data = self.receipt()
        role = next(name for name in data["outputs"] if name.endswith("_report"))
        report_path = self.root / data["outputs"][role]["path"]
        copy = self.root / "motion-again.png"
        copy.write_bytes((self.root / shown["path"]).read_bytes())
        report = read(report_path)
        save(report_path, dict(report, measurement=dict(path=copy.name, sha256=shown["sha256"],
                                                        checker="pixels", value=256)))
        data["outputs"][role]["sha256"] = sha(report_path)
        with self.assertRaisesRegex(ValueError, "repeated measurement evidence"):
            self.journal.record(self.file(data))

    def test_the_same_picture_in_other_bytes_cannot_serve_a_later_step(self):
        self.until("motion")
        self.advance()
        shown = next(o for o in self.journal.done["motion", None]["outputs"]
                     if o["role"] == "motion_evidence")
        self.until("wear")
        original = (self.root / shown["path"]).read_bytes()
        end = len(original) - 12
        again = original[:end] + struct.pack(">I", 4) + b"tEXt" + b"k\0v!" + struct.pack(
            ">I", zlib.crc32(b"tEXt" + b"k\0v!")) + original[end:]
        data = self.receipt()
        role = next(name for name in data["outputs"] if name.endswith("_report"))
        report_path = self.root / data["outputs"][role]["path"]
        copy = self.root / "motion-again.png"
        copy.write_bytes(again)
        self.assertNotEqual(sha(copy), shown["sha256"])
        report = read(report_path)
        save(report_path, dict(report, measurement=dict(path=copy.name, sha256=sha(copy),
                                                        checker="pixels", value=256)))
        data["outputs"][role]["sha256"] = sha(report_path)
        with self.assertRaisesRegex(ValueError, "repeated measurement evidence"):
            self.journal.record(self.file(data))

    def test_delivered_dependencies_including_ltex_reopen_approval(self):
        (self.root / "data/models/creatures/lynx").mkdir(parents=True)
        (self.root / "data/textures/creatures/lynx").mkdir(parents=True)
        lmesh = "data/models/creatures/lynx/lynx.lmesh"
        ltex = "data/textures/creatures/lynx/lynx_albedo.ltex"
        (self.root / lmesh).write_bytes(b"LMESH\x01\x02")
        (self.root / ltex).write_bytes(b"LTEX\x01\x02")
        self.binding = "data/common/creatures/presentation.json"
        save(self.root / self.binding, {
            "models": {"lynx": {"mesh": lmesh, "albedo": ltex}},
            "species": {"lynx": {"model": "lynx", "status": "final"}},
        })
        self.commit(lmesh, ltex, self.binding)
        self.journal = start(self.root, "lynx", "animal").prepare()
        # Discovery itself now includes .ltex textures.
        gathered = {e["path"] for e in self.journal.events[0]["entries"] if e["path"]}
        self.assertIn(ltex, gathered)
        self.until("integrate")
        # Missing capture_of fails.
        bad = self.receipt()
        bad["capture_of"] = {}
        with self.assertRaisesRegex(ValueError, "capture must cover"):
            self.journal.record(self.file(bad))
        # Missing conversion fails for compiled assets.
        bad2 = self.receipt()
        bad2.pop("conversion", None)
        with self.assertRaisesRegex(ValueError, "conversion"):
            self.journal.record(self.file(bad2))
        self.until(None)
        self.assertTrue(self.journal.complete())
        # Changing an unmentioned .ltex dependency reopens look approval.
        (self.root / ltex).write_bytes(b"LTEX\x99\x88")
        reloaded = Journal(self.root, "lynx")
        self.assertEqual(reloaded.outdated[0], ("look", None))
        self.assertIn("dependency changed", reloaded.outdated[1])

    def test_sound_uses_recordings_and_listening_criteria(self):
        self.binding = "data/audio_clip.json"
        save(self.root / self.binding, {"id": "clip", "status": "final"})
        self.journal = start(self.root, "clip", "sound")
        self.until(None)
        judgment = self.journal.done["judge_assembly", None]
        self.assertIn("pitch", judgment["scores"])
        self.assertEqual(judgment["inputs"][2]["media_type"], "audio/wav")
        self.assertEqual(self.journal.done["compare", None]["outputs"][0]["media_type"],
                         "image/png")

    def test_unrelated_complete_record_is_not_a_binding(self):
        self.binding = self.file({"id": "ivy"})
        self.until(None)
        self.assertIn("no evidence for data/foliage.json", self.command("check", code=1))

    def test_commands_gather_repeat_and_detect_source_change(self):
        self.command("start", "reed", "plant")
        self.command("start", "reed", "plant", code=1)
        self.command("start", "../other", "plant", code=1)
        original = self.journal.events
        self.assertIn("look (owner)", self.command("next", "ivy"))
        self.command("next", "ivy")
        self.assertEqual(Journal(self.root, "ivy").events, original)
        folder = self.root / "build/golden_path/ivy"
        self.assertIn(self.binding, (folder / "brief.md").read_text(encoding="utf-8"))
        receipt = self.file(self.receipt())
        self.assertIn("size", self.command("record", "ivy", receipt))
        self.command("next", "ivy")
        journal = Journal(self.root, "ivy")
        self.assertEqual([e["event"] for e in journal.events], ["gather", "attempt", "gather"])
        save(self.root / self.binding, {"id": "ivy", "height": 6})
        self.assertIn("existing work changed", self.command("status"))
        self.assertIn("look (owner)", self.command("next", "ivy"))

    def test_false_evidence_cannot_advance(self):
        data = self.receipt()
        entry = data["outputs"]["look"]
        entry["sha256"] = "0" * 64
        self.assertIn("wrong digest", self.command("record", "ivy", self.file(data), code=1))
        entry["path"] = "../outside"
        self.command("record", "ivy", self.file(data), code=1)
        for changes in ({"input_hash": "0" * 64}, {"passed": False}, {"outputs": {}},
                        {"item": "other"}, {"step": "accept"}, {"role": "tool"}):
            with self.subTest(changes=changes), self.assertRaises(ValueError):
                self.advance(**changes)
        save(self.journal.file, dict(read(self.journal.file), item="other"))
        self.assertIn("invalid item record", self.command("check", code=1))

    def test_only_the_matching_independent_judgment_counts(self):
        self.until("judge")
        scores = dict.fromkeys(self.journal.path["criteria"], 10)
        for changes in (dict(actor="maker"), dict(scores={}), dict(scores=dict(scores, wear=11)),
                        dict(scores=dict(scores, wear=True))):
            with self.subTest(changes=changes), self.assertRaises(ValueError):
                self.advance(**changes)
        self.advance(scores=dict(scores, contact=7))
        self.assertEqual(self.journal.due()[0]["id"], "build")
        self.advance()
        self.advance()
        self.assertEqual(self.journal.due()[1], "leaf")
        data = read(self.journal.file)
        data["events"][-1]["target_hash"] = "0" * 64
        save(self.journal.file, data)
        with self.assertRaisesRegex(ValueError, "disagrees"):
            Journal(self.root, "ivy")

    def test_retry_changes_method_and_assembly_has_its_own_loop(self):
        self.until("build")
        for _ in range(3):
            self.advance()
            self.advance(scores=dict.fromkeys(self.journal.path["criteria"], 7))
        self.journal = self.journal.prepare()
        self.assertEqual(self.journal.task()["flat"], 2)
        with self.assertRaisesRegex(ValueError, "change the method"):
            self.advance()
        with self.assertRaisesRegex(ValueError, "three"):
            self.advance(method="carve", trials={"carve": self.image()})
        self.advance(method="carve", trials={k: self.image() for k in ("cut", "cast", "carve")})
        self.until("judge_assembly")
        self.advance(scores=dict.fromkeys(self.journal.path["criteria"], 0))
        self.assertEqual(self.journal.due()[0]["id"], "assemble")
        self.assertEqual(len(self.journal.prepare().task()["inputs"]), 9)
        self.journal = Journal(self.root, "ivy")
        self.advance()
        self.advance()
        self.assertEqual(self.journal.due()[0]["id"], "budgets")

    def test_changed_target_and_implementation_both_reopen_design(self):
        self.until("assemble")
        before = self.journal.events
        for step in ("target", "build"):
            output = self.journal.done[step, "leaf"]["outputs"][0]
            file = self.root / output["path"]
            original = file.read_bytes()
            file.write_bytes(original + b"change")
            with self.subTest(step=step):
                journal = Journal(self.root, "ivy")
                self.assertEqual(journal.outdated[0], ("target", "leaf"))
                self.assertIn("target/leaf", self.command("status"))
            file.write_bytes(original)
        # Simultaneous receipt and component changes must still reopen target, not only build.
        build_row = self.journal.done["build", "leaf"]
        receipt_file = self.root / build_row["receipt"]["path"]
        comp_file = self.root / build_row["outputs"][0]["path"]
        orig_receipt, orig_comp = receipt_file.read_bytes(), comp_file.read_bytes()
        receipt_file.write_bytes(b"{}")
        comp_file.write_bytes(orig_comp + b"change")
        both = Journal(self.root, "ivy")
        self.assertEqual(both.outdated[0], ("target", "leaf"))
        receipt_file.write_bytes(orig_receipt)
        self.command("next", "ivy")
        journal = Journal(self.root, "ivy")
        self.assertEqual(journal.events[:len(before)], before)
        self.assertEqual(journal.task()["part"], "leaf")
        self.assertNotIn(("judge", "bud"), journal.done)
        self.assertIn(("judge", "stem"), journal.done)

    def test_restart_cannot_discard_failed_judgment_or_reset_flat_rounds(self):
        self.until("build")
        for _ in range(2):
            self.advance()
            self.advance(scores=dict.fromkeys(self.journal.path["criteria"], 7))
        # Append an unverified restart targeting the last judge gather: must be rejected.
        judge_gather = next(i for i in range(len(self.journal.events) - 1, -1, -1)
                            if self.journal.events[i]["event"] == "gather"
                            and self.journal.events[i]["for_step"] == "judge")
        raw = read(self.journal.file)
        bad = dict(raw, events=raw["events"] + [self.journal.event(event="restart", before=judge_gather)])
        save(self.journal.file, bad)
        with self.assertRaisesRegex(ValueError, "unverified restart"):
            Journal(self.root, "ivy")
        save(self.journal.file, raw)
        # Even if the judge receipt file is tampered with and restarted, the failed judgment
        # remains bound to the unchanged build and flat-round history is not reset.
        last_judge = next(e for e in reversed(self.journal.events) if e["event"] == "judge")
        (self.root / last_judge["receipt"]["path"]).write_bytes(b"{}")
        restarted = Journal(self.root, "ivy").prepare()
        self.assertEqual(restarted.due()[0]["id"], "build")
        self.assertEqual(len(restarted.rounds["build", "stem"]), 2)
        self.assertEqual(restarted.task()["flat"], 1)

    def finding(self, affects="target"):
        return dict(id="travel", what="Contact clips.", proof=self.file(b"contact trace"),
                    proposed_change="Move the join.", affects=affects)

    def resolve(self, state, actor="owner", role="owner", reason="Clearance measured.", name="travel"):
        finding = self.journal.open[name]
        data = dict(finding_hash=digest(finding), actor=actor, role=role, when=WHEN,
                    state=state, reason=reason)
        self.journal = self.journal.record(self.file(data))

    def test_blocking_finding_rejection_and_failed_attempt(self):
        self.until("build")
        self.advance(passed=False, outputs={}, findings=[self.finding()])
        self.assertIn("resolve travel", self.command("next", "ivy"))
        self.command("check", code=1)
        self.assertNotIn(("build", "stem"), self.journal.done)
        with self.assertRaises(ValueError):
            self.resolve("rejected", reason="  ")
        with self.assertRaises(ValueError):
            self.resolve("rejected", actor="maker")
        self.resolve("rejected", actor="reviewer", role="independent")
        self.assertFalse(self.journal.open)
        self.assertEqual(self.journal.due()[0]["id"], "build")

    def test_completed_path_with_unresolved_finding_is_rejected(self):
        self.until("accept")
        self.advance(findings=[self.finding(affects="look")])
        # Every step is done (due() is None, outdated is None), yet the open finding blocks CI.
        self.assertIsNone(self.journal.due())
        self.assertIsNone(self.journal.outdated)
        self.assertIn("travel", self.journal.open)
        self.assertFalse(self.journal.complete())
        self.assertIn("unresolved finding", self.command("check", code=1))

    def test_accepted_change_reopens_approved_target(self):
        self.until("build")
        self.advance(findings=[self.finding()])
        with self.assertRaisesRegex(ValueError, "owner"):
            self.resolve("accepted", actor="reviewer", role="independent")
        self.resolve("accepted")
        self.assertEqual(self.journal.due()[0]["id"], "target")
        self.assertEqual(self.journal.prepare().task()["attempt"], 2)

    def test_changed_finding_proof_reopens_decision(self):
        self.until("build")
        self.advance(findings=[self.finding()])
        proof_path = self.journal.open["travel"]["evidence"][0]["path"]
        self.resolve("accepted")
        # Immediately after acceptance (originating build cut, no new gather yet), changing
        # the proof must still be detected independently of active attempts and reopen it.
        (self.root / proof_path).write_bytes(b"replaced before next gather")
        stale0 = Journal(self.root, "ivy")
        self.assertTrue(stale0.outdated)
        self.assertIn("finding proof changed", stale0.outdated[1])
        self.journal = stale0.prepare()
        self.assertIn("travel", self.journal.open)
        self.resolve("accepted", reason="Re-evaluated updated proof.")
        # Advance target so active replay continues after the new decision, then change proof again.
        self.advance()
        self.assertEqual(self.journal.due()[0]["id"], "build")
        (self.root / proof_path).write_bytes(b"different contact trace")
        stale = Journal(self.root, "ivy")
        self.assertTrue(stale.outdated)
        self.assertIn("finding proof changed", stale.outdated[1])
        self.assertIn("outdated", self.command("check", code=1))
        reopened = stale.prepare()
        self.assertIn("travel", reopened.open)
        self.assertEqual(reopened.open["travel"]["evidence"][0]["sha256"],
                         sha(self.root / proof_path))
        self.journal = reopened
        self.resolve("rejected", reason="New proof shows clearance holds.")
        self.assertFalse(self.journal.open)
        self.assert_valid_schema(self.journal)

    def test_changed_proof_of_an_open_or_rejected_finding_reopens_it(self):
        self.until("build")
        self.advance(findings=[self.finding()])
        proof_path = self.journal.open["travel"]["evidence"][0]["path"]
        # Open: the attempt which raised the finding is still active.
        (self.root / proof_path).write_bytes(b"replaced while open")
        stale = Journal(self.root, "ivy")
        self.assertEqual(stale.outdated[1], "finding proof changed")
        with self.assertRaisesRegex(ValueError, "outdated evidence"):
            stale.record(proof_path)
        self.journal = stale.prepare()
        self.assertEqual(self.journal.open["travel"]["evidence"][0]["sha256"],
                         sha(self.root / proof_path))
        self.resolve("rejected", actor="reviewer", role="independent")
        # Rejected: the attempt stays active and later work follows the decision.
        self.journal = self.journal.prepare()
        (self.root / proof_path).write_bytes(b"replaced after rejection")
        stale = Journal(self.root, "ivy")
        self.assertEqual(stale.outdated[1], "finding proof changed")
        self.journal = stale.prepare()
        self.assertIn("travel", self.journal.open)
        self.resolve("rejected", actor="reviewer", role="independent", reason="Still holds.")
        self.assertIsNone(Journal(self.root, "ivy").outdated)
        self.assert_valid_schema(self.journal)

    def test_removed_proof_of_an_open_finding_is_reported_not_fatal(self):
        self.until("build")
        self.advance(findings=[self.finding()])
        proof = self.root / self.journal.open["travel"]["evidence"][0]["path"]
        original = proof.read_bytes()
        proof.unlink()
        stale = Journal(self.root, "ivy")
        self.assertEqual(stale.outdated[1], "finding proof changed")
        proof.write_bytes(original)
        self.assertIsNone(Journal(self.root, "ivy").outdated)

    def build_and_tamper_receipt(self):
        self.until("judge")
        self.advance()
        build = next(e for e in self.journal.events
                     if e["event"] == "attempt" and e["step"] == "build")
        receipt = self.root / build["receipt"]["path"]
        original = receipt.read_bytes()
        receipt.write_bytes(b"{}")
        return build, receipt, original

    def test_rebuild_into_the_same_component_path_keeps_the_restart_valid(self):
        build, _, _ = self.build_and_tamper_receipt()
        component = next(o for o in build["outputs"] if o["role"] == "component")
        self.journal = Journal(self.root, "ivy").prepare()
        self.assertEqual(self.journal.due()[0]["id"], "build")
        data = self.receipt()
        (self.root / component["path"]).write_bytes(glb_mesh(777))
        data["outputs"]["component"] = dict(path=component["path"],
                                            sha256=sha(self.root / component["path"]))
        self.journal = self.journal.record(self.file(data))
        self.assertEqual(Journal(self.root, "ivy").due()[0]["id"], "judge")

    def test_restart_stays_valid_after_the_changed_file_is_put_back(self):
        _, receipt, original = self.build_and_tamper_receipt()
        self.journal = Journal(self.root, "ivy").prepare()
        receipt.write_bytes(original)
        self.assertEqual(Journal(self.root, "ivy").due()[0]["id"], "build")

    def test_restart_needs_the_files_it_names_to_explain_the_cut(self):
        build, receipt, _ = self.build_and_tamper_receipt()
        judge = next(e for e in self.journal.events if e["event"] == "judge")
        self.journal = Journal(self.root, "ivy").prepare()
        raw = read(self.journal.file)
        index = next(i for i, e in enumerate(raw["events"]) if e["event"] == "restart")
        seen = raw["events"][index]["observed"]
        self.assertEqual(list(seen), [build["receipt"]["path"]])
        forged = {
            "unrelated file": {"proof-0.bin": "1" * 64},
            "only a later step": {judge["receipt"]["path"]: "1" * 64},
            "an earlier step too": dict(seen, **{self.journal.events[0]["entries"][0]["path"]
                                                 or self.binding: "1" * 64}),
            "no observation": None,
        }
        for name, observed in forged.items():
            with self.subTest(name):
                event = dict(raw["events"][index])
                event.pop("observed")
                if observed:
                    event["observed"] = observed
                events = list(raw["events"])
                events[index] = event
                save(self.journal.file, dict(raw, events=events))
                with self.assertRaisesRegex(ValueError, "unverified restart"):
                    Journal(self.root, "ivy")
        save(self.journal.file, raw)
        Journal(self.root, "ivy")

    def test_cut_failed_judgments_still_count_when_the_whole_build_is_cut(self):
        self.until("build")
        for _ in range(3):
            self.advance()
            self.advance(scores=dict.fromkeys(self.journal.path["criteria"], 7))
        first = next(e for e in self.journal.events
                     if e["event"] == "attempt" and e["step"] == "build")
        (self.root / first["receipt"]["path"]).write_bytes(b"{}")
        restarted = Journal(self.root, "ivy").prepare()
        self.assertEqual(restarted.task()["flat"], 2)
        self.assertEqual(restarted.task()["previous_method"], "sculpt")
        self.journal = restarted
        with self.assertRaisesRegex(ValueError, "change the method"):
            self.advance()

    def test_failed_judgments_are_counted_in_order_when_a_proof_change_cuts_after_a_decision(self):
        self.until("build")
        criteria = self.journal.path["criteria"]
        self.advance()
        self.advance(scores=dict.fromkeys(criteria, 6))
        self.advance(findings=[self.finding()])
        proof = self.journal.open["travel"]["evidence"][0]["path"]
        self.resolve("rejected", actor="reviewer", role="independent")
        self.advance(scores=dict.fromkeys(criteria, 7))
        (self.root / proof).write_bytes(b"replaced after the second review")
        journal = Journal(self.root, "ivy").prepare()
        self.assertIn("travel", journal.open)
        totals = [sum(row["scores"].values()) for row in journal.rounds["build", "stem"]]
        self.assertEqual(totals, [6 * len(criteria), 7 * len(criteria)])
        # Rising scores are not a flat run: the order they happened in decides that.
        self.assertEqual(loop.flat_rounds(journal.rounds["build", "stem"]), 0)
        self.assertEqual(Journal(self.root, "ivy").outdated, None)

    def test_next_brief_survives_a_changed_review_receipt(self):
        self.until("build")
        for _ in range(2):
            self.advance()
            self.advance(scores=dict.fromkeys(self.journal.path["criteria"], 7))
        last_judge = next(e for e in reversed(self.journal.events) if e["event"] == "judge")
        receipt = self.root / last_judge["receipt"]["path"]
        for damage in (lambda: receipt.write_bytes(b"{}"), receipt.unlink):
            with self.subTest(damage=damage):
                damage()
                restarted = Journal(self.root, "ivy").prepare()
                text = (self.root / brief.write(restarted)).read_text(encoding="utf-8")
                self.assertIn("its receipt changed or is missing", text)
                self.assertTrue(all(row["path"] != last_judge["receipt"]["path"]
                                    for row in restarted.pending["entries"]))

    def test_reopen_must_follow_a_restart_and_carry_real_digests(self):
        self.until("build")
        self.advance(findings=[self.finding()])
        proof_path = self.journal.open["travel"]["evidence"][0]["path"]
        self.resolve("rejected", actor="reviewer", role="independent")
        self.journal = self.journal.prepare()
        (self.root / proof_path).write_bytes(b"replaced after rejection")
        reopen = dict(event="reopen", id="travel", reason="finding proof changed",
                      evidence=[artifact(self.root, "proof", proof_path,
                                         "application/octet-stream")])
        raw = read(self.journal.file)
        cases = {
            "no restart before it": dict(raw, events=raw["events"] + [self.journal.event(**reopen)]),
            "digest is not a digest": dict(raw, events=raw["events"] + [
                self.journal.event(**dict(reopen, evidence=[dict(reopen["evidence"][0],
                                                                 sha256="not a digest")]))]),
        }
        for name, forged in cases.items():
            with self.subTest(name):
                save(self.journal.file, forged)
                with self.assertRaisesRegex(ValueError, "invalid reopen|restart first"):
                    Journal(self.root, "ivy")
        save(self.journal.file, raw)

    def test_stale_finding_is_reopened_before_a_changed_output_gather(self):
        self.until("build")
        self.advance(findings=[self.finding()])
        proof_path = self.journal.open["travel"]["evidence"][0]["path"]
        component = next(o for o in self.journal.done["build", "stem"]["outputs"]
                         if o["role"] == "component")
        self.resolve("rejected", actor="reviewer", role="independent")
        self.journal = self.journal.prepare()
        (self.root / proof_path).write_bytes(b"replaced after rejection")
        (self.root / component["path"]).write_bytes(glb_mesh(555))
        stale = Journal(self.root, "ivy")
        self.assertTrue(stale.stale_findings and stale.outdated)
        before = len(stale.events)
        prepared = stale.prepare()
        self.assertIn("travel", prepared.open)
        self.assertEqual([e["event"] for e in prepared.events[before:]],
                         ["restart", "reopen"])

    def test_assembly_budget_must_be_a_positive_whole_number(self):
        self.until("look")
        data = self.receipt()
        for limit in (0, -1, True, None, 8192.5, "8192"):
            with self.subTest(limit=limit):
                data["max_bytes"] = limit
                with self.assertRaisesRegex(ValueError, "positive assembly byte budget"):
                    self.journal.record(self.file(data))
        data["max_bytes"] = 8192
        self.journal.record(self.file(data))
        self.assertEqual(Journal(self.root, "ivy").done["look", None]["max_bytes"], 8192)

    def test_owner_decision_after_a_second_earlier_change(self):
        self.until("build")
        self.advance(findings=[self.finding()])
        target = self.journal.done["look", None]["outputs"][0]
        (self.root / target["path"]).write_bytes(b"changed")
        self.journal = Journal(self.root, "ivy").prepare()
        self.assertIn("travel", self.journal.open)
        self.resolve("owner")
        self.assertEqual(self.journal.due()[0]["id"], "look")

    def test_brief_carries_approved_notes_finding_dispositions_and_persisted_survey(self):
        survey = [
            {"path": self.binding, "decision": "keep", "reason": "Preserve ivy scale."},
            {"path": None, "decision": "missing", "reason": "Need close frond photo."},
        ]
        self.journal = start(self.root, "fern-test", "plant").prepare(survey)
        self.advance(notes="Keep height at 280 mm and thin ribs.")
        self.until("build")
        self.advance(passed=False, outputs={}, findings=[self.finding()])
        self.resolve("rejected", actor="reviewer", role="independent", reason="Clearance measured.")
        self.journal = self.journal.prepare()
        path = brief.write(self.journal)
        text = (self.root / path).read_text(encoding="utf-8")
        self.assertIn("Keep height at 280 mm and thin ribs.", text)
        self.assertIn("max_bytes=8192", text)
        self.assertIn("finding travel [rejected] on target/stem", text)
        self.assertIn("Rejected proposal for travel (target part stem)", text)
        self.assertIn("Preserve ivy scale.", text)
        # Restarting the initial survey preserves the reviewed source decisions.
        save(self.root / self.binding, {"id": "ivy", "status": "final", "height": 290})
        restarted = Journal(self.root, "fern-test").prepare()
        self.assertTrue(any(e["source"] == "reviewed" and e["path"] == self.binding
                            for e in restarted.pending["entries"]))
        text2 = (self.root / brief.write(restarted)).read_text(encoding="utf-8")
        self.assertIn("Preserve ivy scale.", text2)

    def test_reviewed_missing_does_not_suppress_discovery_and_rejects_empty_gather(self):
        reviewed = [{"path": None, "decision": "missing", "reason": "No reference yet."}]
        save(self.root / "data/ivy_check2.json", {"id": "ivy-check2"})
        self.commit("data/ivy_check2.json")
        journal = start(self.root, "ivy-check2", "plant").prepare(reviewed)
        self.assertEqual(journal.events[0]["settings"], "reviewed+search")
        self.assertEqual(journal.events[0]["entries"][0]["decision"], "missing")
        self.assertIn("data/ivy_check2.json", {e["path"] for e in journal.events[0]["entries"]})
        # Hand-crafting an evidence-free gather while a matching file exists is rejected.
        forged = self.forge(self.journal, self.base)
        self.assertEqual(forged.outdated[1], "existing work changed")
        self.assertIn("ivy gather missed existing keep work", self.gate_text())

    def git(self, *args):
        return subprocess.check_output(["git", *args], cwd=self.root, encoding="utf-8").strip()

    def commit(self, *names, message="base"):
        """Commit files of the temporary project and return the commit id."""
        if not (self.root / ".git").exists():
            self.git("init", "-q", "-b", "main")
            self.git("config", "user.name", "Test")
            self.git("config", "user.email", "test@example.com")
        self.git("add", "--", *names)
        self.git("commit", "-q", "-m", message)
        return self.git("rev-parse", "HEAD")

    def project(self):
        return self.commit(self.binding, gate.CATALOGUE, gate.LEGACY, gate.FINALS)

    def landed(self, *names, message="lands in devel"):
        """Files which reach the integration branch while the work stays on its own branch."""
        self.git("checkout", "-q", "main")
        tip = self.commit(*names, message=message)
        self.git("checkout", "-q", "work")
        self.git("merge", "-q", "--no-edit", "main")
        return tip

    def gate_text(self, previous=None):
        """What the gate refuses, as text. The item `ivy` of the fixture is never complete."""
        with self.assertRaises(ValueError) as caught:
            gate.check(self.root, previous or dict(legacy=["old"]))
        return str(caught.exception)

    def forge(self, journal, base, path=None, source="reviewed", rows=3):
        """Replace a started journal by one hand-written gather which lists only `path`."""
        item, empty = journal.item, digest([])
        file = (path, sha(self.root / path)) if path else (None, empty)
        entries = [dict(item=item, source=source if path else "search", decision=kind,
                        reason="Looked at it.", path=file[0], sha256=file[1])
                   for kind in ("keep", "reuse", "change", "keep")[:rows]]
        entries.append(dict(item=item, source="path", decision="missing",
                            reason="Still due for look: look", path=None, sha256=empty))
        raw = read(journal.file)
        raw["events"] = [journal.gathered(("look", None), 1, entries, WHEN, WHEN, base)]
        save(journal.file, raw)
        return Journal(self.root, item)

    def test_a_survey_is_judged_by_the_commit_it_recorded_and_by_nothing_else(self):
        self.git("checkout", "-q", "-b", "work")
        self.journal = start(self.root, "reed2", "plant").prepare()
        recorded = self.journal.events[0]["base"]
        self.assertEqual((recorded, self.journal.events[0]["version"]), (self.base, 2))
        self.advance()
        self.advance()
        self.assertEqual(len(self.journal.done), 2)
        # The change adds files of its own after the survey: its own work, not a miss.
        save(self.root / "docs/reed2_notes.json", {"id": "reed2"})
        save(self.root / "data/reed2.json", {"id": "reed2"})
        own = Journal(self.root, "reed2")
        self.assertEqual((own.outdated, own.missed, len(own.done)), (None, [], 2))
        # Devel lands a file naming the item, a text mention and a better name, and the
        # record lands too; the survey stays good against every base, for as long as it lives.
        self.landed("data/reed2.json", message="a name hit")
        save(self.root / "docs/mention.md", {"text": "see reed2"})
        tip = self.landed("docs/mention.md", message="a text mention")
        self.git("add", "--", "tools/golden_path/records/reed2.json")
        self.git("commit", "-q", "-m", "the record lands")
        for base in (None, tip, self.base):
            again = Journal(self.root, "reed2", base=base)
            self.assertEqual((again.outdated, again.missed, len(again.done)), (None, [], 2))
        kinds = [event["event"] for event in Journal(self.root, "reed2").prepare().events]
        self.assertEqual(kinds, [event["event"] for event in own.events] + ["gather"])
        self.assertNotIn("reed2", self.gate_text())
        for old in (self.base, tip):
            self.assertNotIn("reed2", self.gate_text(gate.history(self.root, old)))
        # `next` keeps the recorded survey; a newer survey records the newer base.
        self.assertEqual(Journal(self.root, "reed2").events[0]["base"], self.base)

    def test_next_never_writes_a_survey_the_check_then_refuses(self):
        for name in "abcd":
            save(self.root / f"data/reed7_{name}.json", {"id": "reed7"})
        self.commit(*(f"data/reed7_{name}.json" for name in "abcd"))
        self.git("checkout", "-q", "-b", "work")
        # The change adds a file which ranks before the base files, and curated rows name one.
        save(self.root / "data/reed7_0.json", {"id": "reed7"})
        curated = [dict(path="data/reed7_a.json", decision="keep", reason="Looked at it.")]
        journal = start(self.root, "reed7", "plant").prepare(curated)
        listed = {row["path"] for row in journal.events[0]["entries"] if row["path"]}
        self.assertEqual(listed, {f"data/reed7_{name}.json" for name in "abcd"})
        self.assertEqual((journal.outdated, journal.missed), (None, []))
        for _ in range(2):
            journal = Journal(self.root, "reed7").prepare()
        self.assertEqual([event["event"] for event in journal.events], ["gather"])
        self.assertNotIn("reed7", self.gate_text())

    def test_a_survey_which_lists_less_than_its_base_holds_is_refused(self):
        self.git("checkout", "-q", "-b", "work")
        cases = {"reedn": dict(), "reedo": dict(path=self.binding),
                 "reedc": dict(path=self.binding, source="data", rows=4)}
        for item in cases:
            save(self.root / f"data/{item}.json", {"id": item})
        tip = self.landed(*(f"data/{item}.json" for item in cases), message="the data lands first")
        # Nothing listed, only unrelated files listed, or four unrelated rows claiming the
        # folder: each leaves the keep work out.
        for item, how in cases.items():
            with self.subTest(item):
                forged = self.forge(start(self.root, item, "plant"), tip, **how)
                self.assertEqual(forged.outdated, (("look", None), "existing work changed"))
                self.assertIn(f"{item} gather missed existing keep work", self.gate_text())
                with self.assertRaisesRegex(ValueError, "outdated evidence"):
                    forged.record(self.binding)
        # The redone survey lists the file; the forged one stays in the journal.
        redone = Journal(self.root, "reedn").prepare()
        self.assertEqual([e["event"] for e in redone.events], ["gather", "restart", "gather"])
        self.assertIn("data/reedn.json", {e["path"] for e in redone.pending["entries"]})
        self.assertEqual((redone.outdated, redone.missed), (None, []))
        # The restart is verified by what the first survey missed, and stays so once the
        # record has landed.
        self.git("add", "--", "tools/golden_path/records/reedn.json")
        self.git("commit", "-q", "-m", "the record lands")
        later = Journal(self.root, "reedn")
        self.assertEqual((later.outdated, later.missed, len(later.events)), (None, [], 3))

    def test_a_survey_must_name_a_base_of_this_history(self):
        save(self.root / "data/reedx.json", {"id": "reedx"})
        self.commit("data/reedx.json")
        self.git("checkout", "-q", "-b", "work")
        stranger = self.git("commit-tree", "-m", "elsewhere", self.git("rev-parse", "HEAD:"))
        for name, base in (("a branch name", "main"),):
            with self.subTest(name), self.assertRaisesRegex(ValueError, "survey base"):
                self.journal.gathered(("look", None), 1, self.journal.events[0]["entries"], WHEN, WHEN, base)
        for name, base, message in (("no such commit", "0" * 40, "unknown comparison base"),
                                    ("a commit of other history", stranger, "no integration branch")):
            with self.subTest(name), self.assertRaisesRegex(ValueError, message):
                start(self.root, f"reed-{len(name)}", "plant", base=base).prepare()
        # The first format named no base and cannot be judged: it is redone, not trusted.
        old = self.forge(start(self.root, "reedx", "plant"), None)
        self.assertEqual((old.outdated, old.events[0]["version"], "base" in old.events[0]),
                         ((("look", None), "existing work changed"), 2, False))
        self.assertIn("reedx gather missed a survey base which was never recorded; run: "
                      "python3 -m tools.golden_path next reedx --base $(git merge-base HEAD origin/devel)",
                      self.gate_text())
        fresh = old.prepare()
        self.assertEqual((fresh.outdated, [e["event"] for e in fresh.events]),
                         (None, ["gather", "restart", "gather"]))
        self.assertEqual(fresh.events[2]["version"], 2)

    def test_no_comparison_base_is_an_error_not_the_branch_itself(self):
        repo = self.root / "lonely"
        repo.mkdir()
        for args in (("init", "-q", "-b", "side"), ("config", "user.name", "Test"),
                     ("config", "user.email", "test@example.com")):
            subprocess.check_output(["git", *args], cwd=repo)
        (repo / "keep.txt").write_text("x", encoding="utf-8")
        for args in (("add", "."), ("commit", "-q", "-m", "x")):
            subprocess.check_output(["git", *args], cwd=repo)
        save(repo / gate.CATALOGUE, {"items": []})
        with self.assertRaisesRegex(ValueError, "no comparison base"):
            start(repo, "reed8", "plant").prepare()
        with self.assertRaisesRegex(ValueError, "no integration branch"):
            start(repo, "reed9", "plant", base="HEAD").prepare()
        subprocess.check_output(["git", "branch", "main"], cwd=repo)
        self.assertEqual(start(repo, "reed10", "plant", base="HEAD").prepare().events[0]["version"], 2)

    def test_a_legacy_list_which_the_base_never_had_cannot_have_grown(self):
        nothing = self.git("commit-tree", "-m", "before the golden path",
                           self.git("hash-object", "-t", "tree", "/dev/null"))
        self.assertIsNone(gate.history(self.root, nothing)["legacy"])
        self.assertNotIn("legacy list grew", self.gate_text(gate.history(self.root, nothing)))
        with self.assertRaisesRegex(ValueError, "legacy list grew"):
            gate.check(self.root, dict(legacy=[]))

    def test_a_picture_is_decoded_once_however_often_the_journal_is_replayed(self):
        self.until("target")
        with patch.object(media, "_lines", wraps=media._lines) as spy:
            for _ in range(2):
                self.assertIsNone(Journal(self.root, "ivy").outdated)
        self.assertEqual(spy.call_count, 0)

    def test_git_history_and_trusted_base_ci_enforcement(self):
        script = workflow_golden_path_script()
        repo = self.root / "git-repo"
        repo.mkdir()

        def git(*args, cwd=repo):
            return subprocess.check_output(["git", *args], cwd=cwd, encoding="utf-8")

        git("init", "-q", "-b", "main")
        git("config", "user.name", "Test")
        git("config", "user.email", "test@example.com")
        shutil.copytree(ROOT / "tools/golden_path", repo / "tools/golden_path",
                        ignore=shutil.ignore_patterns("__pycache__", "records"))
        (repo / "tools/blender").mkdir(parents=True)
        shutil.copy2(ROOT / "tools/blender/validate_glb.py", repo / "tools/blender/validate_glb.py")
        save(repo / gate.CATALOGUE, {"items": [{"id": "old", "fallback": "box"}]})
        save(repo / gate.LEGACY, ["old"])
        save(repo / gate.FINALS, {})
        git("add", ".")
        git("commit", "-q", "-m", "the project")
        start(repo, "ivy", "plant").prepare()
        git("add", ".")
        git("commit", "-q", "-m", "base")
        base_sha = git("rev-parse", "HEAD").strip()

        bash = bash_executable()
        py = shlex.quote(Path(sys.executable).as_posix())
        portable_script = script.replace("python3 ", f"{py} ")

        def run_step(cwd, event, base_env):
            temp_dir = self.root / f"runner-temp-{self.serial}"
            self.serial += 1
            temp_dir.mkdir(exist_ok=True)
            script_file = temp_dir / "check.sh"
            script_file.write_bytes(portable_script.encode("utf-8"))
            env = {**os.environ, "CI_EVENT": event, "CI_BASE_SHA": base_env,
                   "GITHUB_WORKSPACE": str(cwd), "RUNNER_TEMP": str(temp_dir)}
            return subprocess.run([bash, "--noprofile", "--norc", "-e", script_file.as_posix()],
                                  cwd=cwd, env=env, capture_output=True, text=True, encoding="utf-8")

        # 1. Fork/PR weakening candidate gate.py cannot bypass trusted base enforcement.
        (repo / "tools/golden_path/addons/gate.py").write_text(
            "def history(*a, **k): return None\ndef check(*a, **k): pass\n", encoding="utf-8")
        save(repo / gate.CATALOGUE, {"items": [
            {"id": "old", "fallback": "box"}, {"id": "sneak", "fallback": "box"}]})
        git("add", ".")
        git("commit", "-q", "-m", "weaken checker and skip item")
        pr_res = run_step(repo, "pull_request", base_sha)
        self.assertNotEqual(pr_res.returncode, 0, pr_res.stdout + pr_res.stderr)
        self.assertIn("sneak has no record", pr_res.stderr)

        # 2. Multi-commit push deleting a record in commit 1 of 2 is caught against before SHA.
        repo2 = self.root / "git-push"
        shutil.copytree(repo, repo2)
        git("-c", "advice.detachedHead=false", "checkout", "-q", base_sha, cwd=repo2)
        (repo2 / "tools/golden_path/records/ivy.json").unlink()
        git("add", "-A", cwd=repo2)
        git("commit", "-q", "-m", "delete record", cwd=repo2)
        (repo2 / "README.txt").write_text("unrelated\n", encoding="utf-8")
        git("add", "README.txt", cwd=repo2)
        git("commit", "-q", "-m", "second commit", cwd=repo2)
        push_res = run_step(repo2, "push", base_sha)
        self.assertNotEqual(push_res.returncode, 0, push_res.stdout + push_res.stderr)
        self.assertIn("missing or linked file", push_res.stderr)

        # 2b. Rewriting an event already on the base is refused; appending one is not.
        repo4 = self.root / "git-rewrite"
        shutil.copytree(repo, repo4)
        git("-c", "advice.detachedHead=false", "checkout", "-q", base_sha, cwd=repo4)
        record = repo4 / "tools/golden_path/records/ivy.json"
        saved = read(record)
        saved["events"][0]["ended"] = "2030-01-01T00:00:00+00:00"
        save(record, saved)
        git("add", "-A", cwd=repo4)
        git("commit", "-q", "-m", "rewrite", cwd=repo4)
        with self.assertRaisesRegex(ValueError, "history rewritten in tools/golden_path/records/ivy.json"):
            gate.history(repo4, base_sha)
        saved["events"][0]["ended"] = read(repo / "tools/golden_path/records/ivy.json")["events"][0]["ended"]
        save(record, saved)
        git("add", "-A", cwd=repo4)
        git("commit", "-q", "-m", "restore", cwd=repo4)
        gate.history(repo4, base_sha)

        # 3. Depth-1 shallow clone fails closed.
        shallow = self.root / "git-shallow"
        subprocess.check_output(["git", "clone", "-q", "--depth=1", repo2.as_uri(), str(shallow)],
                                encoding="utf-8")
        shallow_res = run_step(shallow, "workflow_dispatch", "")
        self.assertNotEqual(shallow_res.returncode, 0)
        self.assertIn("full history", shallow_res.stderr)
        with self.assertRaisesRegex(ValueError, "full git history required"):
            gate.history(shallow, "HEAD^")

        # 4. Missing/unavailable comparison base fails closed.
        missing_res = run_step(repo2, "pull_request", "deadbeef" * 5)
        self.assertNotEqual(missing_res.returncode, 0)

        # 5. Clean commit passes under push event.
        repo3 = self.root / "git-clean"
        shutil.copytree(repo, repo3)
        git("-c", "advice.detachedHead=false", "checkout", "-q", base_sha, cwd=repo3)
        (repo3 / "README.txt").write_text("clean\n", encoding="utf-8")
        git("add", "README.txt", cwd=repo3)
        git("commit", "-q", "-m", "clean change", cwd=repo3)
        ok_res = run_step(repo3, "push", base_sha)
        self.assertEqual(ok_res.returncode, 0, ok_res.stdout + ok_res.stderr)

    def test_runner_does_not_publish_bad_output(self):
        self.until("split")

        def malformed(argv, **kwargs):
            (self.root / argv[-1]).write_bytes(b"{")

        with patch.object(subprocess, "run", side_effect=malformed) as invoke:
            for _ in range(2):
                with self.assertRaises(ValueError):
                    runner.run(Journal(self.root, "ivy"), "worker {brief} {receipt}")
            self.assertEqual(invoke.call_count, 2)
        self.assertEqual(Journal(self.root, "ivy").due()[0]["id"], "split")

    def test_runner_crash_does_not_repeat_a_saved_result(self):
        self.until("split")
        data = self.receipt()

        def produce(argv, **kwargs):
            save(self.root / argv[-1], data)

        command = 'worker "{brief}" "{receipt}"'
        with patch.object(subprocess, "run", side_effect=produce) as invoke:
            with patch.object(Journal, "record", side_effect=InterruptedError):
                with self.assertRaises(InterruptedError):
                    runner.run(self.journal, command)
            resumed = runner.run(Journal(self.root, "ivy"), command)
            invoke.assert_called_once()
        self.assertEqual(resumed.task()["step"], "target")
        self.assertEqual(resumed.task()["attempt"], 1)
        with self.assertRaisesRegex(ValueError, "journal changed"):
            self.journal.record(self.file(data))

    def test_runner_reserves_before_launch_and_replaces_stale_cache(self):
        self.until("split")
        data = self.receipt()
        command = "worker {brief} {receipt}"

        def produce(argv, **kwargs):
            if invoke.call_count == 1:
                with self.assertRaises(OSError):
                    runner.run(self.journal, command)
            save(self.root / argv[-1], data)

        with patch.object(subprocess, "run", side_effect=produce) as invoke:
            with patch.object(Journal, "record", side_effect=InterruptedError):
                with self.assertRaises(InterruptedError):
                    runner.run(self.journal, command)
            self.assertEqual(invoke.call_count, 1)
            (self.root / data["outputs"]["parts"]["path"]).unlink()
            data = self.receipt()
            resumed = runner.run(self.journal, command)
            self.assertEqual(invoke.call_count, 2)
            self.assertEqual(resumed.task()["step"], "target")

    def test_path_upgrade_preserves_old_check_and_appends_migration(self):
        game = Game(paths=self.root / "flows", records="history", work="work",
                    receipts="reviews", sources=(("data", "keep"),), glb_check=None)
        for kind in ("plant", "base"):
            save(game.paths / f"{kind}.json", read(HERE / "paths" / f"{kind}.json"))
        self.journal = start(self.root, "ivy", "plant", game).prepare()
        self.advance()
        old = read(self.root / "history/ivy.json")
        self.assertEqual(freeze("plant", game.paths), old["path_version"])
        base = read(game.paths / "base.json")
        base["steps"][1]["check"] += " Record scale."
        save(game.paths / "base.json", base)
        previous = Journal(self.root, "ivy", game)
        self.assertEqual(previous.due()[0]["id"], "size")
        current = previous.migrate().prepare()
        self.assertEqual(current.events[:len(old["events"])], old["events"])
        self.assertEqual(current.events[-2]["event"], "migrate")
        self.assertEqual(current.task()["step"], "look")
        self.assertIn("Record scale.", current.task()["check"])
        self.assertEqual(read(current.file)["path_version"], old["path_version"])
        self.assertEqual(brief.write(current), "work/ivy/brief.md")
        self.assert_valid_schema(current)

    def test_interrupted_atomic_replace_keeps_previous_journal(self):
        path = self.file(self.receipt())
        before = self.journal.file.read_bytes()
        with patch("os.replace", side_effect=InterruptedError):
            with self.assertRaises(InterruptedError):
                self.journal.record(path)
        self.assertEqual(self.journal.file.read_bytes(), before)
        self.assertEqual(Journal(self.root, "ivy").record(path).due()[0]["id"], "size")

    def test_all_paths_resolve_and_schema_pin_is_required(self):
        for file in (HERE / "paths").glob("*.json"):
            path = load(file.stem)
            self.assertEqual(path["steps"][-1]["approve"], "owner")
            for step in path["steps"]:
                if step["id"].startswith("judge"):
                    self.assertEqual(step["approve"], "independent")
        self.assertEqual(load("sound")["sample"], "audio/wav")
        self.binding = "data/case.json"
        save(self.root / self.binding, {"id": "case", "status": "final"})
        self.journal = start(self.root, "case", "hand-item")
        self.until("integrate")
        self.journal = self.journal.prepare()
        with self.assertRaisesRegex(ValueError, "missing"):
            self.journal.task()
        save(self.root / CONTRACT, {"type": "object", "required": ["mechanism"]})
        with self.assertRaisesRegex(ValueError, "schema validation failed"):
            self.advance()
        save(self.root / CONTRACT, {"type": "object"})
        data = self.receipt()
        report = data["outputs"]["validation"]
        file = self.root / report["path"]
        save(file, dict(read(file), schema_sha256="0" * 64))
        report["sha256"] = sha(file)
        with self.assertRaisesRegex(ValueError, "validation"):
            self.journal.record(self.file(data))
        self.advance()
        save(self.root / CONTRACT, {"type": "array"})
        self.assertEqual(Journal(self.root, "case").outdated[0], ("integrate", None))


    def test_an_attempt_record_cannot_pass_empty_or_judge_itself(self):
        self.until("look")
        cases = (
            ("nothing really checked", lambda r: r.update(checked={"look": 0}), "checked at least one"),
            ("no result named", lambda r: r.update(result=None), "result must say"),
            ("a pass called failed", lambda r: r.update(result="failed"), "exactly when"),
            ("no exact commit", lambda r: r.update(commit="main"), "exact commit"),
        )
        for name, edit, message in cases:
            with self.subTest(name):
                data = self.receipt()
                edit(data["record"])
                with self.assertRaisesRegex(ValueError, message):
                    self.journal.record(self.file(data))
        self.until("judge")
        cases = (
            ("the judge is the maker", lambda r: r.update(judge=dict(r["maker"])), "judge their own work"),
            ("the maker is declared under the reviewer's name, of another kind",
             lambda r: r.update(maker=dict(r["judge"], kind="program")), "judge their own work"),
            ("no judge is named for independent work", lambda r: r.update(judge=None),
             "signed the receipt as judge"),
            ("another name is signed for the judge", lambda r: r["judge"].update(name="somebody"),
             "signed the receipt as judge"),
        )
        for name, edit, message in cases:
            with self.subTest(name):
                data = self.receipt()
                edit(data["record"])
                with self.assertRaisesRegex(ValueError, message):
                    self.journal.record(self.file(data))

    def test_what_a_newer_writer_added_survives_at_every_level(self):
        self.until("look")
        data = self.receipt()
        data["record"]["tool_trace"] = {"calls": 3}
        data["record"]["maker"]["build"] = "b7"
        data["record"]["findings"] = [dict(id="spot", severity="low", place="the edge", state="open",
                                           ticket="note-9")]
        self.journal = self.journal.record(self.file(data))
        stored = read(self.journal.file)
        first = next(event for event in stored["events"] if "node_attempt" in event)
        first["node_attempt"]["proofs"][0]["media"] = "text"
        first["node_attempt"]["inputs"][0]["origin"] = "other"
        first["node_attempt"]["judge"] = None
        first["outputs"][0]["origin"] = "other tool"
        first["inputs"][0]["origin"] = "other tool"
        stored["newer_field"] = {"keep": True}
        save(self.journal.file, stored)
        self.journal = Journal(self.root, "ivy")
        self.advance()
        rewritten = read(self.journal.file)
        self.assertEqual(rewritten["newer_field"], {"keep": True})
        blocks = [event["node_attempt"] for event in rewritten["events"] if "node_attempt" in event]
        self.assertEqual(blocks[0]["tool_trace"], {"calls": 3})
        self.assertEqual(blocks[0]["maker"]["build"], "b7")
        self.assertEqual(blocks[0]["findings"][0]["ticket"], "note-9")
        self.assertEqual(blocks[0]["proofs"][0]["media"], "text")
        self.assertEqual([block["number"] for block in blocks if block["node"] == "look"], [1])
        self.assert_valid_schema(self.journal)

    def small_job(self, item, until):
        """A small job, recorded as far as the node `until`; the profile reads a preset file."""
        save(self.root / "CMakePresets.json", {"configurePresets": [{"name": "debug"}]})
        self.journal = start(self.root, item, "small")
        self.until(until)

    def test_accepted_required_item_stays_complete_after_repo_wide_profile_source_changes(self):
        # Populate realistic repo-wide profile sources before running the required plant item.
        save(self.root / "CMakePresets.json", {"configurePresets": [{"name": "debug"}]})
        (self.root / "CMakeLists.txt").write_text("set(CMAKE_CXX_STANDARD 20)\n", encoding="utf-8")
        (self.root / ".github/workflows").mkdir(parents=True)
        (self.root / ".github/workflows/ci.yml").write_text("runs: clang-18\n", encoding="utf-8")
        (self.root / "include/luminumbra/core").mkdir(parents=True)
        (self.root / "include/luminumbra/core/a.h").write_text("// header\n", encoding="utf-8")
        (self.root / "tools/ci").mkdir(parents=True)
        (self.root / "tools/ci/check_a.py").write_text("# check\n", encoding="utf-8")
        self.until("accept")
        self.advance()
        self.assertTrue(self.journal.complete())
        self.assertIn("1 required", self.command("check", code=0))
        # Unrelated repo-wide edits to every profile source must not invalidate an accepted item.
        save(self.root / "CMakePresets.json", {"configurePresets": [{"name": "release"}]})
        (self.root / "CMakeLists.txt").write_text("set(CMAKE_CXX_STANDARD 23)\n", encoding="utf-8")
        (self.root / ".github/workflows/ci.yml").write_text("runs: gcc-14\n", encoding="utf-8")
        (self.root / "include/luminumbra/core/a.h").write_text("// changed\n", encoding="utf-8")
        (self.root / "include/luminumbra/core/b.h").write_text("// added\n", encoding="utf-8")
        (self.root / "tools/ci/check_b.py").write_text("# added\n", encoding="utf-8")
        reloaded = Journal(self.root, "ivy")
        self.assertIsNone(reloaded.outdated)
        self.assertTrue(reloaded.complete())
        self.assertIn("1 required", self.command("check", code=0))
        # Changing the item's own file (its delivered profile document) still marks it outdated.
        prof_path = reloaded.done["profile", None]["outputs"][0]["path"]
        (self.root / prof_path).write_text('{"entries":{},"unknown":[]}\n', encoding="utf-8")
        broken = Journal(self.root, "ivy")
        self.assertEqual(broken.outdated, (("size", None), "project_profile changed"))
        self.assertFalse(broken.complete())
        self.assertIn("ivy has outdated evidence", self.command("check", code=1))

    def test_a_file_a_check_read_may_change_later_and_the_node_is_outdated_not_unreadable(self):
        self.small_job("two", "accept")
        self.advance()
        self.assertTrue(self.journal.complete())
        name = self.journal.done["check", None]["outputs"][0]["path"]
        document = read(self.root / name)
        (self.root / document["log"]["path"]).write_text("", encoding="utf-8")
        journal = Journal(self.root, "two")
        self.assertEqual(journal.outdated, (("check", None), "files it checked changed"))
        self.assertFalse(journal.complete())
        self.command("next", "two")
        self.journal = Journal(self.root, "two")
        self.assertEqual(self.journal.due()[0]["id"], "check")
        self.until("accept")
        self.advance()
        self.assertTrue(self.journal.complete())

    def test_in_progress_profile_source_change_redoes_profile_alone_unless_profile_content_changes(self):
        (self.root / "CMakeLists.txt").write_bytes(b"set(CMAKE_CXX_STANDARD 20)\n")
        (self.root / "include/luminumbra/core").mkdir(parents=True)
        (self.root / "include/luminumbra/core/a.h").write_bytes(b"// v1\n")
        self.small_job("prog", "review")
        self.journal = self.journal.prepare()  # leave gather(review) pending to exercise pending drop
        self.assertEqual(self.journal.due()[0]["id"], "review")
        change_ev = self.journal.done["change", None]
        check_ev = self.journal.done["check", None]

        # 1. CRLF-only line ending change on text sources produces the same digest: not outdated.
        (self.root / "CMakeLists.txt").write_bytes(b"set(CMAKE_CXX_STANDARD 20)\r\n")
        (self.root / "include/luminumbra/core/a.h").write_bytes(b"// v1\r\n")
        crlf_check = Journal(self.root, "prog")
        self.assertIsNone(crlf_check.outdated)
        self.assertEqual(crlf_check.due()[0]["id"], "review")

        # 2. Comment/body edit changes source digest, but extracted profile content is identical:
        #    profile alone is redone; change and check stay done without being redone.
        (self.root / "CMakeLists.txt").write_bytes(b"# comment\nset(CMAKE_CXX_STANDARD 20)\n")
        (self.root / "include/luminumbra/core/a.h").write_bytes(b"// v2 body edit\n")
        stale = Journal(self.root, "prog")
        self.assertEqual(stale.outdated, (("profile", None), "files it checked changed"))
        self.assertEqual(stale.due()[0]["id"], "profile")
        self.assertFalse(stale.complete())
        self.command("next", "prog")
        self.journal = Journal(self.root, "prog")
        self.assertIsNone(self.journal.outdated)
        self.assertEqual(self.journal.due()[0]["id"], "profile")
        self.assertIn(("change", None), self.journal.done)
        self.assertIn(("check", None), self.journal.done)
        self.advance()  # record profile attempt 2 with unchanged content
        self.assertIsNone(self.journal.outdated)
        self.assertEqual(self.journal.due()[0]["id"], "review")
        self.assertEqual(self.journal.done["change", None], change_ev)
        self.assertEqual(self.journal.done["check", None], check_ev)
        self.assertEqual(self.journal.tries["profile", None], 2)
        self.assertEqual(self.journal.tries["change", None], 1)

        # 3. Real profile content change (C++ standard 20 -> 23 and new header):
        #    profile is redone first, then downstream nodes (change, check) are dropped and redone.
        (self.root / "CMakeLists.txt").write_bytes(b"set(CMAKE_CXX_STANDARD 23)\n")
        (self.root / "include/luminumbra/core/b.h").write_bytes(b"// new header\n")
        stale2 = Journal(self.root, "prog")
        self.assertEqual(stale2.outdated, (("profile", None), "files it checked changed"))
        self.command("next", "prog")
        self.journal = Journal(self.root, "prog")
        self.assertEqual(self.journal.due()[0]["id"], "profile")
        self.advance()  # record profile attempt 3 with changed content
        self.assertIsNone(self.journal.outdated)
        self.assertIn(("size", None), self.journal.done)
        self.assertIn(("profile", None), self.journal.done)
        self.assertNotIn(("change", None), self.journal.done)
        self.assertNotIn(("check", None), self.journal.done)
        self.assertEqual(self.journal.due()[0]["id"], "change")
        self.until("accept")
        self.advance()
        self.assertTrue(self.journal.complete())
        self.assert_valid_schema(self.journal)
        # After acceptance, another repo-wide edit leaves prog complete.
        (self.root / "CMakeLists.txt").write_bytes(b"set(CMAKE_CXX_STANDARD 26)\n")
        self.assertTrue(Journal(self.root, "prog").complete())
        self.assertIsNone(Journal(self.root, "prog").outdated)

    def test_profile_redo_reusing_same_output_path_or_deleting_superseded_file_stays_readable(self):
        def record_fixed_profile(out_path):
            # Mimic `python3 -m tools.golden_path profile --out <out_path>` overwriting in place.
            self.command("profile", "--out", out_path)
            self.journal = Journal(self.root, self.journal.item)
            rec = self.receipt()
            rec["outputs"]["project_profile"] = dict(
                path=out_path, sha256=sha(self.root / out_path))
            self.journal = self.journal.record(self.file(rec))

        # Part A: fixed output path on base path (`plant`, where `contracts` has `needs: {profile}`).
        save(self.root / "CMakePresets.json", {"configurePresets": [{"name": "debug"}]})
        (self.root / "CMakeLists.txt").write_bytes(b"set(CMAKE_CXX_STANDARD 20)\n")
        self.until("profile")
        record_fixed_profile("fixed-profile.json")
        # Also write contracts to a fixed path so A2 verifies overwriting dropped downstream too.
        rec_c = self.receipt()
        c_doc = read(self.root / rec_c["outputs"]["contracts"]["path"])
        save(self.root / "fixed-contracts.json", c_doc)
        rec_c["outputs"]["contracts"] = dict(
            path="fixed-contracts.json", sha256=sha(self.root / "fixed-contracts.json"))
        self.journal = self.journal.record(self.file(rec_c))
        contracts_ev = self.journal.done["contracts", None]
        self.assertEqual(self.journal.due()[0]["id"], "split")

        # A1. Repo-wide comment edit (unchanged profile content) overwriting same fixed path:
        #     downstream `contracts` stays done and journal reloads cleanly.
        (self.root / "CMakeLists.txt").write_bytes(b"# comment\nset(CMAKE_CXX_STANDARD 20)\n")
        self.assertEqual(Journal(self.root, "ivy").outdated,
                         (("profile", None), "files it checked changed"))
        self.command("next", "ivy")
        record_fixed_profile("fixed-profile.json")
        reloaded = Journal(self.root, "ivy")
        self.assertIsNone(reloaded.outdated)
        self.assertEqual(reloaded.done["contracts", None], contracts_ev)
        self.assertEqual(reloaded.due()[0]["id"], "split")

        # A2. Real profile content change (20 -> 23) overwriting the EXACT SAME fixed path
        #     BEFORE record(): journal must not wedge, downstream `contracts` is dropped.
        (self.root / "CMakeLists.txt").write_bytes(b"set(CMAKE_CXX_STANDARD 23)\n")
        self.assertEqual(Journal(self.root, "ivy").outdated,
                         (("profile", None), "files it checked changed"))
        self.command("next", "ivy")
        record_fixed_profile("fixed-profile.json")
        reloaded = Journal(self.root, "ivy")
        self.assertIsNone(reloaded.outdated)
        self.assertIn(("look", None), reloaded.done)
        self.assertIn(("size", None), reloaded.done)
        self.assertIn(("profile", None), reloaded.done)
        self.assertNotIn(("contracts", None), reloaded.done)
        self.assertEqual(reloaded.due()[0]["id"], "contracts")
        self.journal = reloaded
        # Overwriting the dropped downstream output path in place also works cleanly.
        rec_c2 = self.receipt()
        c_doc2 = dict(read(self.root / rec_c2["outputs"]["contracts"]["path"]),
                      sections=dict(mechanism=dict(emits=["use"], terms=dict(use="lever"),
                                                   units=dict(span="mm")),
                                    motion=dict(handles=["use"], terms=dict(use="lever"),
                                                units=dict(span="mm"))))
        save(self.root / "fixed-contracts.json", c_doc2)
        rec_c2["outputs"]["contracts"] = dict(
            path="fixed-contracts.json", sha256=sha(self.root / "fixed-contracts.json"))
        self.journal = self.journal.record(self.file(rec_c2))
        self.until("accept")
        self.advance()
        self.assertTrue(self.journal.complete())
        self.assert_valid_schema(self.journal)

        # Part B: distinct output paths + deleting the superseded profile file after redo.
        # B1: unchanged content on plant (contracts needs profile) -> deleting old profile file
        #     keeps journal readable and contracts preserved.
        (self.root / "CMakeLists.txt").write_bytes(b"set(CMAKE_CXX_STANDARD 20)\n")
        self.journal = start(self.root, "reed", "plant")
        self.until("split")
        old_profile_1 = self.journal.done["profile", None]["outputs"][0]["path"]
        contracts_reed = self.journal.done["contracts", None]
        (self.root / "CMakeLists.txt").write_bytes(b"# harmless\nset(CMAKE_CXX_STANDARD 20)\n")
        self.command("next", "reed")
        self.journal = Journal(self.root, "reed")
        self.advance()  # writes a new profile file with the same content digest
        active_profile_2 = self.journal.done["profile", None]["outputs"][0]["path"]
        self.assertNotEqual(old_profile_1, active_profile_2)
        (self.root / old_profile_1).unlink()
        reloaded_reed = Journal(self.root, "reed")
        self.assertIsNone(reloaded_reed.outdated)
        self.assertEqual(reloaded_reed.done["contracts", None], contracts_reed)
        self.assertEqual(reloaded_reed.due()[0]["id"], "split")

        # B2: changed content + deleting the superseded profile file keeps journal readable and
        #     drops downstream; deleting the CURRENT active profile file still marks it outdated.
        (self.root / "CMakeLists.txt").write_bytes(b"set(CMAKE_CXX_STANDARD 23)\n")
        self.command("next", "reed")
        self.journal = Journal(self.root, "reed")
        self.advance()
        active_profile_3 = self.journal.done["profile", None]["outputs"][0]["path"]
        (self.root / active_profile_2).unlink()
        reloaded_reed = Journal(self.root, "reed")
        self.assertIsNone(reloaded_reed.outdated)
        self.assertNotIn(("contracts", None), reloaded_reed.done)
        self.assertEqual(reloaded_reed.due()[0]["id"], "contracts")
        # Deleting the currently active profile file must still trigger outdated.
        (self.root / active_profile_3).unlink()
        broken_reed = Journal(self.root, "reed")
        self.assertEqual(broken_reed.outdated, (("size", None), "project_profile changed"))
        self.assertFalse(broken_reed.complete())

    def test_replay_rechecks_pure_programs_and_recorded_read_paths(self):
        from tools.golden_path import programs

        self.small_job("tamper", "check")
        self.advance()  # complete check
        raw = read(self.journal.file)

        # 1. Tampered counted on a pure program (size) is caught on replay.
        bad_count = json.loads(json.dumps(raw))
        size_ev = next(e for e in bad_count["events"] if e.get("step") == "size")
        size_ev["program"]["counted"] = 99
        save(self.journal.file, bad_count)
        with self.assertRaisesRegex(ValueError, "evidence disagrees with the journal"):
            Journal(self.root, "tamper")

        # 2. Stripped reads on a live-file program (profile or check) is caught on replay.
        for step_name in ("profile", "check"):
            with self.subTest(stripped_reads=step_name):
                stripped = json.loads(json.dumps(raw))
                ev = next(e for e in stripped["events"] if e.get("step") == step_name)
                ev["program"]["reads"] = []
                save(self.journal.file, stripped)
                with self.assertRaisesRegex(ValueError, "the check of this node was not recorded"):
                    Journal(self.root, "tamper")
        save(self.journal.file, raw)
        self.assertIsNone(Journal(self.root, "tamper").outdated)

        # 3. A bogus job_size smuggled past a patched program is refused on replay with real program.
        self.journal = start(self.root, "bogus", "small")
        self.journal = self.journal.prepare()
        rec = self.receipt()
        size_path = self.root / rec["outputs"]["job_size"]["path"]
        save(size_path, {"size": "bogus", "reason": ""})
        rec["outputs"]["job_size"]["sha256"] = sha(size_path)
        with patch.dict(programs.REGISTRY, {"size": lambda *a: 1}):
            self.journal = self.journal.record(self.file(rec))
        with self.assertRaisesRegex(ValueError, "size must be one of small"):
            Journal(self.root, "bogus")

    def test_the_ladder_decides_which_kind_of_maker_may_answer_a_node(self):
        def fail(kind, n, **record):
            self.advance(kind=kind, passed=False, outputs={}, record=record,
                         findings=[dict(self.finding("look"), id=f"spot{n}")])
            if not record:
                self.resolve("rejected", actor="reviewer", role="independent", name=f"spot{n}")

        self.small_job("lad", "change")  # the ladder of this node: small model, then large model
        for case, kind in (("a program has no turn here", "program"),
                           ("the large model may not skip the small one", "large_model")):
            with self.subTest(case), self.assertRaisesRegex(ValueError, "this round is for small"):
                self.advance(kind=kind)
        fail("small_model", 1)
        fail("small_model", 2)
        with self.assertRaisesRegex(ValueError, "this round is for large"):
            self.advance(kind="small_model")  # a rung which has been tried and failed
        self.advance(kind="large_model")
        self.assertEqual(self.journal.due()[0]["id"], "check")
        # A refused submission (zero tests ran) is not recorded and does not advance the ladder.
        bad = self.receipt(kind="program")
        bad_path = self.root / bad["outputs"]["checks"]["path"]
        save(bad_path, dict(read(bad_path), tests_run=0))
        bad["outputs"]["checks"]["sha256"] = sha(bad_path)
        with self.assertRaisesRegex(ValueError, "zero tests ran"):
            self.journal.record(self.file(bad))
        self.assertEqual(self.journal.fails.get(("check", None), 0), 0)
        # a node only a program may answer: used up after two failed rounds
        fail("program", 3)
        fail("program", 4)
        with self.assertRaisesRegex(ValueError, "ladder is used up"):
            self.advance(kind="program")
        fail("program", 5, result="limit_reached", limit="two rounds")
        self.assertEqual(self.journal.due()[0]["id"], "check")
        self.assertEqual(self.journal.tries["check", None], 3)


if __name__ == "__main__":
    unittest.main()
