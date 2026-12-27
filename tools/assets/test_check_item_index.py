#!/usr/bin/env python3
"""Catalogue-driven admission, including missing generations and partial results."""

from __future__ import annotations

import json
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import check_item_index as gate
from item_fixtures import EXAMPLES, digest, load, save


class Catalogue(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.delivery = self.root / gate.MODELS / "case"
        shutil.copytree(EXAMPLES / "case", self.delivery)
        self.contract = self.delivery / "case.json"
        self.approvals = self.root / gate.APPROVALS
        self.catalogue = self.root / gate.CATALOGUE
        self.approvals.parent.mkdir(parents=True)
        self.catalogue.parent.mkdir(parents=True)
        self.library = self.root / "parts-library"
        (self.library / "manifests").mkdir(parents=True)
        save(self.library / "pins.json", {})
        self.row = dict(id="case", mass_g=100, volume_ml=200, payload=0, despawn_after=900)
        self.write_catalogue(self.row)
        self.approve(case=digest(self.contract))

    def write_catalogue(self, *rows):
        save(self.catalogue, dict(schema="luminumbra.game.items.v1", items=rows))

    def approve(self, **pins):
        save(self.approvals, dict(schema=gate.SCHEMA, items=pins))

    def refused(self, reason):
        with self.assertRaisesRegex(ValueError, reason):
            gate.check_repository(self.root)

    def test_missing_contract_and_missing_folder(self):
        self.assertEqual(gate.check_repository(self.root), (1, 0))
        self.contract.unlink()
        self.refused("checker refused")
        self.delivery.rename(self.root / "removed")
        self.refused("missing item delivery")
        self.approve()
        self.refused("missing independent contract approval")

    def test_missing_or_stale_approval(self):
        self.approve()
        self.refused("missing independent contract approval")
        self.approve(case=None)
        self.refused("invalid approval digest")
        self.approve(case="0"*64)
        self.refused("checker refused")

    def test_all_approved_roles_and_fits_are_required(self):
        original = self.delivery.rename(self.root / "source")
        pin = digest(original / "case.json")
        approvals = {"player": {"short": pin, "tall": pin}, "visitor": {"short": pin}}
        self.approve(case=approvals)
        shutil.copytree(original, self.delivery / "player/short")
        self.refused("role directories differ")
        shutil.copytree(original, self.delivery / "visitor/short")
        self.refused("fit directories differ")
        shutil.copytree(original, self.delivery / "player/tall")
        self.assertEqual(gate.check_repository(self.root), (1, 0))
        (self.delivery / "visitor/short/design.txt").write_bytes(b"changed")
        self.refused("case/visitor/short: checker refused")
        (self.delivery / "player/unreviewed").mkdir()
        self.refused("fit directories differ")

    def test_invalid_role_or_fit(self):
        original = self.delivery.rename(self.root / "source")
        pin = digest(original / "case.json")
        self.delivery.mkdir()
        self.approve(case={})
        self.refused("empty or invalid role")
        role = self.delivery / "unknown"
        role.mkdir()
        self.approve(case={"unknown": {"fit": pin}})
        self.refused("unknown character role")
        role = role.rename(self.delivery / "player")
        self.approve(case={"player": {}})
        self.refused("empty or invalid fit")
        fit = role / "bad name"
        fit.mkdir()
        self.approve(case={"player": {fit.name: pin}})
        self.refused("invalid fit name")
        fit.rename(self.root / "removed")
        (role / "small").symlink_to(original, target_is_directory=True)
        self.approve(case={"player": {"small": pin}})
        self.refused("invalid fit directory")

    def test_no_empty_duplicate_or_extra_items(self):
        self.write_catalogue()
        self.refused("empty item catalogue")
        self.write_catalogue(self.row, self.row)
        self.refused("duplicate catalogue item")
        self.write_catalogue(dict(self.row, id="other"))
        self.refused("unknown catalogue items")
        self.write_catalogue(self.row)
        self.approve(case=digest(self.contract), extra="a"*64)
        self.refused("unknown catalogue items")

    def test_invalid_documents_and_paths(self):
        self.approvals.write_bytes(b'{"items":{},"items":{}}')
        self.refused("duplicate object member")
        save(self.approvals, dict(schema="unreleased", items={}))
        self.refused("invalid item approval index")
        self.approve(case=digest(self.contract))
        (self.delivery.parent / "extra").symlink_to(self.delivery, target_is_directory=True)
        self.refused("invalid delivery")
        parent = self.delivery.parent
        source = parent.rename(self.root / "source")
        parent.symlink_to(source, target_is_directory=True)
        self.refused("linked item directory")

    def test_cannot_borrow_approved_contract(self):
        pin = digest(self.contract)
        self.contract.rename(self.delivery / "other.json")
        self.delivery.rename(self.delivery.parent / "other")
        self.write_catalogue(dict(self.row, id="other"))
        self.approve(other=pin)
        self.refused("mismatched checker result")

    def test_fallback_is_bound_to_original_content(self):
        row = dict(id="berries", kind="food", food_state="raw", keep_ticks=162000,
                   mass_g=120, volume_ml=200, despawn_after=18000, payload=0,
                   sound="gourd_shell", fallback="berries", food_milli=120, stack=20)
        self.delivery.rename(self.root / "removed")
        self.approve()
        self.write_catalogue(row)
        self.assertEqual(gate.check_repository(self.root), (0, 1))
        self.write_catalogue(dict(row, mass_g=row["mass_g"] + 1))
        self.refused("missing independent contract approval")
        self.write_catalogue(dict(row, render={"model_id": "kit-v1:part", "material_id": 0}))
        self.refused("missing independent contract approval")
        self.write_catalogue(row)
        (self.delivery.parent / row["id"]).mkdir()
        self.refused("missing independent contract approval")

    def test_invalid_contract_with_new_pin(self):
        doc = load(self.contract)
        doc["controls"]["slide"].pop("force_n")
        save(self.contract, doc)
        self.approve(case=digest(self.contract))
        self.refused("checker refused")

    def test_unregistered_extra_and_edited_evidence(self):
        extra = self.delivery / "other.glb"
        extra.write_bytes(b"mesh")
        self.refused("unregistered delivery file")
        extra.unlink()
        (self.delivery / "design.txt").write_bytes(b"changed")
        self.refused("checker refused")

    def test_unpinned_and_linked_kit_manifests(self):
        folder = self.library / "manifests"
        save(folder / "kit-v1.json", {"parts": []})
        self.refused("kit manifests differ from pins")
        save(self.library / "pins.json", {"kit-v1": {}})
        other = folder.rename(self.root / "elsewhere")
        folder.symlink_to(other, target_is_directory=True)
        self.refused("linked kit manifest directory")

    def test_invalid_kit_key(self):
        save(self.library / "manifests/bad.json", {})
        save(self.library / "pins.json", {"bad": {}})
        self.refused("invalid kit key")

    def test_rendered_model_comes_from_the_pinned_kit(self):
        self.write_catalogue(dict(self.row, render=dict(model_id="kit-v1:box", material_id=1)))
        library = self.library
        manifest = library / "manifests/kit-v1.json"
        model = digest(self.delivery / "case.glb")
        part = dict(id="box", detail_role="placed", lods=[dict(level=0, glb="near.glb")])
        save(manifest, dict(parts=[part], glbs={"near.glb": model}))

        def pin(near):
            members = {"manifest.json": dict(sha256=digest(manifest), size=manifest.stat().st_size),
                       "near.glb": dict(sha256=near)}
            save(library / "pins.json", {"kit-v1": dict(members=members)})

        pin(model)
        self.assertEqual(gate.check_repository(self.root), (1, 0))
        save(manifest, dict(parts=[part, part], glbs={"near.glb": model}))
        pin(model)
        self.refused("duplicate kit part")
        part["detail_role"] = "unknown"
        save(manifest, dict(parts=[part], glbs={"near.glb": model}))
        pin(model)
        self.refused("invalid kit part role")
        part["detail_role"] = "held"
        save(manifest, dict(parts=[part], glbs={"near.glb": model}))
        pin(model)
        self.refused("held part needs hand custody")
        self.write_catalogue(self.row)
        self.refused("held kit parts missing from catalogue")
        self.write_catalogue(dict(self.row, render=dict(model_id="kit-v1:box", material_id=1)))
        pin("0"*64)
        self.refused("stale kit model")
        save(manifest, dict(parts=[part], glbs={"near.glb": "0"*64}))
        self.refused("stale kit manifest")
        pin("0"*64)
        self.refused("model differs from the rendered kit part")

    def test_missing_model_registration(self):
        self.write_catalogue(dict(self.row, render=dict(model_id="kit-v1:missing", material_id=1)))
        self.refused("unknown rendered kit part")

    def test_reference_approval_is_independent(self):
        examples = self.root / "test/fixtures/item_contracts"
        shutil.copytree(EXAMPLES, examples)
        gate.admit_examples(self.root)
        (examples / "bell.json").write_bytes(b"{}")
        with self.assertRaisesRegex(ValueError, "stale bell example"):
            gate.admit_examples(self.root)

    def test_incomplete_or_inconsistent_receipt(self):
        baseline = subprocess.run(
            [sys.executable, "-I", "-B", str(HERE / "check_item.py"), "check", "case.json",
             "--root", str(self.delivery), "--json", "--expected-contract-sha256",
             digest(self.contract)], check=True, capture_output=True)
        receipt = json.loads(baseline.stdout)
        for key, value in (
            ("version", True),
            ("checker_version", "obsolete"),
            ("schema_sha256", "0"*64),
            ("expected_contract_sha256", "0"*64),
            ("requested", []),
            ("omitted", ["animation.motion"]),
            ("incomplete", {}),
            ("findings", [{"field": "grip"}]),
            ("rules", dict(receipt["rules"], **{"animation.contacts": "not_checked"})),
        ):
            with self.subTest(key=key):
                changed = dict(receipt, **{key: value})
                output = subprocess.CompletedProcess(baseline.args, 0, json.dumps(changed).encode())
                with patch.object(gate.subprocess, "run", return_value=output):
                    self.refused("incomplete")
        with patch.object(gate.subprocess, "run", return_value=baseline):
            self.assertEqual(gate.check_repository(self.root), (1, 0))

    def test_changed_after_check(self):
        run = subprocess.run

        def change(*args, **kwargs):
            result = run(*args, **kwargs)
            self.assertEqual(result.returncode, 0)
            (self.delivery / "bench.glb").write_bytes(b"changed")
            return result

        with patch.object(gate.subprocess, "run", change):
            self.refused("input inventory changed")


if __name__ == "__main__":
    unittest.main()
