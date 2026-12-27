"""Exercise the public commands and replay real evidence in a temporary project."""

from contextlib import redirect_stderr, redirect_stdout
from io import StringIO
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch
import wave

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from tools.golden_path import brief, gate, runner
from tools.golden_path.__main__ import main
from tools.golden_path.common import HERE, digest, read, save, sha
from tools.golden_path.path import CONTRACT, load
from tools.golden_path.record import Journal, start
from tools.golden_path.test_evidence import sample

WHEN = "2025-01-01T00:00:00+00:00"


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
        save(self.root / gate.HOME / "final.json", {})
        self.journal = start(self.root, "ivy", "plant").prepare()
        self.serial = 0

    def command(self, *args, code=0):
        stream = StringIO()
        with redirect_stdout(stream), redirect_stderr(stream):
            result = main(args, self.root)
        self.assertEqual(result, code, stream.getvalue())
        return stream.getvalue()

    def file(self, data):
        self.serial += 1
        if isinstance(data, bytes):
            name = f"proof-{self.serial}.bin"
            (self.root / name).write_bytes(data)
        else:
            name = f"proof-{self.serial}.json"
            save(self.root / name, data)
        return name

    def image(self):
        return self.file(sample(bytes([0]) + self.serial.to_bytes(3, "big")))

    def audio(self):
        self.serial += 1
        name = f"clip-{self.serial}.wav"
        with wave.open(str(self.root / name), mode="wb") as stream:
            stream.setparams((1, 2, 48000, 0, "NONE", ""))
            stream.writeframes(b"\0\0" + self.serial.to_bytes(2, "little"))
        return name

    def receipt(self, **changes):
        self.journal = self.journal.prepare()
        task = self.journal.task()
        data = brief.form(task)
        actor = {"owner": "owner", "tool": "maker", "independent": "reviewer"}[task["role"]]
        data.update(actor=actor, tool="studio", version="1", settings="default",
                    when=WHEN, notes="Observed at matching scale.", passed=True)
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
                name = self.file(dict(item=task["item"], step=task["step"], passed=True,
                                      input_hash=task["input_hash"],
                                      observations="Within the agreed limit."))
            elif task["outputs"][role] == "image/png":
                name = self.image()
            elif task["outputs"][role] == "audio/wav":
                name = self.audio()
            else:
                name = self.file(f"{role} {self.serial}".encode())
            data["outputs"][role] = dict(path=name, sha256=sha(self.root / name))
        return dict(data, **changes)

    def advance(self, **changes):
        path = self.file(self.receipt(**changes))
        self.journal = self.journal.record(path)

    def until(self, step):
        for _ in range(40):
            due = self.journal.due()
            if (due[0]["id"] if due else None) == step:
                return
            self.advance()
        self.fail(f"never reached {step}")

    def test_complete_record_binds_final_game_row_and_owner(self):
        self.assertIn("incomplete", self.command("check", code=1))
        self.until("accept")
        with self.assertRaisesRegex(ValueError, "role"):
            self.advance(role="tool")
        self.advance()
        self.assertIn("complete", self.command("status"))
        self.assertIn("legacy  old", self.command("check"))
        self.assertIn("complete", self.command("next", "ivy"))
        row = self.journal.done["accept", None]
        (self.root / row["receipt"]["path"]).write_bytes(b"{}")
        self.assertIn("outdated", self.command("check", code=1))

    def test_catalogue_and_sidecar_cannot_hide_missing_evidence(self):
        save(self.root / gate.CATALOGUE, {"items": [
            {"id": "old", "fallback": "box"}, {"id": "new", "final": True}]})
        self.assertIn("new has no record", self.command("check", code=1))
        save(self.root / gate.HOME / "final.json", {"absent": self.binding})
        self.assertIn("no matching game data", self.command("check", code=1))
        with self.assertRaisesRegex(ValueError, "grew"):
            gate.check(self.root, previous=[])
        save(self.root / gate.HOME / "final.json", {"ivy": self.binding})
        save(self.root / self.binding, {"id": "ivy"})
        self.assertIn("incomplete", self.command("check", code=1))
        save(self.root / gate.CATALOGUE, {"items": []})
        self.assertIn("leave the legacy list", self.command("check", code=1))

    def test_catalogue_promotion_and_legacy_deletion(self):
        save(self.root / gate.LEGACY, [])
        with self.assertRaisesRegex(ValueError, "unfinished fallback"):
            gate.check(self.root, previous=["old"])
        save(self.root / gate.CATALOGUE, {"items": [{"id": "old", "render": {"model_id": "gear"}}]})
        self.assertIn("old has no record", self.command("check", code=1))

    def test_parent_history_preserves_each_event(self):
        name = self.journal.file.relative_to(self.root).as_posix()
        old = read(self.journal.file)
        self.advance()
        replies = [name, json.dumps(old), gate.LEGACY, '["old"]']
        with patch.object(subprocess, "check_output", side_effect=replies):
            self.assertEqual(gate.parent_history(self.root), ["old"])
        old["events"][0]["entries"][0]["reason"] = "Other decision"
        with patch.object(subprocess, "check_output", side_effect=[name, json.dumps(old)]):
            with self.assertRaisesRegex(ValueError, "history rewritten"):
                gate.parent_history(self.root)

    def test_sound_uses_recordings_and_listening_criteria(self):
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
        self.assertIn("split", self.command("record", "ivy", receipt))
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
        save(self.journal.file, dict(read(self.journal.file), done=True))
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
        for _ in range(4):
            self.advance()
            self.advance(scores=dict.fromkeys(self.journal.path["criteria"], 7))
        self.journal = self.journal.prepare()
        self.assertEqual(self.journal.task()["flat"], 3)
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
        file.write_bytes(original + b"change")
        self.command("next", "ivy")
        journal = Journal(self.root, "ivy")
        self.assertEqual(journal.events[:len(before)], before)
        self.assertEqual(journal.task()["part"], "leaf")
        self.assertNotIn(("judge", "bud"), journal.done)
        self.assertIn(("judge", "stem"), journal.done)

    def finding(self):
        return dict(id="travel", what="Contact clips.", proof=self.file(b"contact trace"),
                    proposed_change="Move the join.", affects="target")

    def resolve(self, state, actor="owner", role="owner", reason="Clearance measured."):
        finding = self.journal.open["travel"]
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

    def test_accepted_change_reopens_approved_target(self):
        self.until("build")
        self.advance(findings=[self.finding()])
        with self.assertRaisesRegex(ValueError, "owner"):
            self.resolve("accepted", actor="reviewer", role="independent")
        self.resolve("accepted")
        self.assertEqual(self.journal.due()[0]["id"], "target")
        self.assertEqual(self.journal.prepare().task()["attempt"], 2)

    def test_owner_decision_after_a_second_earlier_change(self):
        self.until("build")
        self.advance(findings=[self.finding()])
        target = self.journal.done["look", None]["outputs"][0]
        (self.root / target["path"]).write_bytes(b"changed")
        self.journal = Journal(self.root, "ivy").prepare()
        self.assertIn("travel", self.journal.open)
        self.resolve("owner")
        self.assertEqual(self.journal.due()[0]["id"], "look")

    def test_runner_does_not_publish_bad_output(self):
        self.advance()

        def malformed(argv, **kwargs):
            (self.root / argv[-1]).write_bytes(b"{")

        with patch.object(subprocess, "run", side_effect=malformed) as invoke:
            for _ in range(2):
                with self.assertRaises(ValueError):
                    runner.run(Journal(self.root, "ivy"), "worker {brief} {receipt}")
            self.assertEqual(invoke.call_count, 2)
        self.assertEqual(Journal(self.root, "ivy").due()[0]["id"], "split")

    def test_runner_crash_does_not_repeat_a_saved_result(self):
        self.advance()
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

    def test_interrupted_atomic_replace_keeps_previous_journal(self):
        path = self.file(self.receipt())
        before = self.journal.file.read_bytes()
        with patch("os.replace", side_effect=InterruptedError):
            with self.assertRaises(InterruptedError):
                self.journal.record(path)
        self.assertEqual(self.journal.file.read_bytes(), before)
        self.assertEqual(Journal(self.root, "ivy").record(path).due()[0]["id"], "split")

    def test_all_paths_resolve_and_schema_pin_is_required(self):
        for file in (HERE / "paths").glob("*.json"):
            path = load(file.stem)
            self.assertEqual(path["steps"][-1]["approve"], "owner")
            for step in path["steps"]:
                if step["id"].startswith("judge"):
                    self.assertEqual(step["approve"], "independent")
        self.assertEqual(load("sound")["sample"], "audio/wav")
        self.journal = start(self.root, "case", "hand-item")
        self.until("integrate")
        self.journal = self.journal.prepare()
        with self.assertRaisesRegex(ValueError, "missing"):
            self.journal.task()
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


if __name__ == "__main__":
    unittest.main()
