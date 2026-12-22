#!/usr/bin/env python3
"""Unit tests for the audio authoring pack validator and synthetic pack."""

from __future__ import annotations

import hashlib
import importlib.util
import io
import json
import os
import re
import sys
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path
from typing import Any


ROOT = Path(__file__).resolve().parents[2]
AUDIO_TOOLS = Path(__file__).resolve().parent
FIXTURE_SCRIPT = ROOT / "test" / "fixtures" / "audio_pack" / "make_audio_pack.py"

sys.path.insert(0, str(AUDIO_TOOLS))
import validate_audio_pack as validator  # noqa: E402


def _load_fixture_module() -> Any:
    spec = importlib.util.spec_from_file_location("make_audio_pack", FIXTURE_SCRIPT)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"could not load fixture module: {FIXTURE_SCRIPT}")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


MAKE_PACK = _load_fixture_module()

SCHEMA_FILES: dict[str, str] = {
    "acoustic-profile.v1.schema.json": validator.SCHEMA_ACOUSTIC_PROFILE,
    "ambient-layer.v1.schema.json": validator.SCHEMA_AMBIENT_LAYER,
    "weather-loop-set.v1.schema.json": validator.SCHEMA_WEATHER_LOOP_SET,
    "thunder-profile.v1.schema.json": validator.SCHEMA_THUNDER_PROFILE,
    "audio-bank-manifest.v1.schema.json": validator.SCHEMA_AUDIO_BANK,
}


def _codes(report: validator.Report) -> set[str]:
    return {finding.code for finding in report.findings}


def _read_json(path: Path) -> dict[str, Any]:
    return json.loads(path.read_text(encoding="utf-8"))


def _write_json(path: Path, payload: dict[str, Any]) -> None:
    path.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")


class AudioPackValidatorTests(unittest.TestCase):
    def _make_pack(self) -> tuple[tempfile.TemporaryDirectory[str], Path]:
        temp = tempfile.TemporaryDirectory(prefix="lum-audio-pack-")
        pack_dir = Path(temp.name) / "pack"
        MAKE_PACK.materialize_pack(pack_dir)
        return temp, pack_dir

    def test_public_synthetic_pack_passes(self) -> None:
        temp, pack_dir = self._make_pack()
        try:
            report = validator.validate_pack(pack_dir)
            self.assertTrue(report.valid, json.dumps(report.to_dict(), indent=2))
            self.assertEqual(report.acoustic_profiles, 1)
            self.assertEqual(report.ambient_layers, 1)
            self.assertEqual(report.weather_loop_sets, 1)
            self.assertEqual(report.thunder_profiles, 1)
            self.assertEqual(report.audio_banks, 1)
            self.assertEqual(report.assets_checked, 9)
        finally:
            temp.cleanup()

    def test_synthetic_pack_wav_generation_is_deterministic(self) -> None:
        temp_a, pack_a = self._make_pack()
        temp_b, pack_b = self._make_pack()
        try:
            for rel_wav, _, _ in MAKE_PACK.SYNTHETIC_WAVS:
                digest_a = hashlib.sha256((pack_a / rel_wav).read_bytes()).hexdigest()
                digest_b = hashlib.sha256((pack_b / rel_wav).read_bytes()).hexdigest()
                self.assertEqual(digest_a, digest_b, rel_wav)
        finally:
            temp_a.cleanup()
            temp_b.cleanup()

    def test_schemas_are_draft_2020_12_and_client_cosmetic(self) -> None:
        for filename, expected_const in SCHEMA_FILES.items():
            schema_path = ROOT / "docs" / "schemas" / filename
            with self.subTest(schema=filename):
                schema = _read_json(schema_path)
                self.assertEqual(schema.get("$schema"), "https://json-schema.org/draft/2020-12/schema")
                self.assertFalse(schema.get("additionalProperties", True))
                self.assertEqual(schema["properties"]["schema"], {"const": expected_const})
                self.assertEqual(schema["properties"]["tier"], {"const": "client_cosmetic"})
                self.assertIn("tier", schema["required"])

    def test_python_and_cpp_client_cosmetic_schema_lists_match(self) -> None:
        header = (ROOT / "src" / "luminumbra_common" / "mods" / "ModManifest.h").read_text(encoding="utf-8")
        match = re.search(
            r"kClientCosmeticAudioSchemas\s*=\s*std::to_array<std::string_view>\(\{(.*?)\}\);",
            header,
            re.DOTALL,
        )
        self.assertIsNotNone(match, "kClientCosmeticAudioSchemas not found in ModManifest.h")
        assert match is not None
        cpp_schemas = tuple(re.findall(r'"([^"]+)"', match.group(1)))
        self.assertEqual(cpp_schemas, validator.CLIENT_COSMETIC_AUDIO_SCHEMAS)

    def test_rejects_missing_required_field(self) -> None:
        temp, pack_dir = self._make_pack()
        try:
            target = pack_dir / "profiles" / "clearing.acoustic.json"
            data = _read_json(target)
            del data["reverb"]
            _write_json(target, data)
            report = validator.validate_pack(pack_dir)
            self.assertFalse(report.valid)
            self.assertIn("schema-required", _codes(report))
        finally:
            temp.cleanup()

    def test_rejects_unknown_bus(self) -> None:
        temp, pack_dir = self._make_pack()
        try:
            target = pack_dir / "layers" / "meadow_bed.ambient.json"
            data = _read_json(target)
            data["bus"] = "narration"
            _write_json(target, data)
            report = validator.validate_pack(pack_dir)
            self.assertFalse(report.valid)
            self.assertIn("unknown-bus", _codes(report))
        finally:
            temp.cleanup()

    def test_rejects_non_finite_gain(self) -> None:
        for bad_token in ("NaN", "Infinity", "-Infinity"):
            with self.subTest(token=bad_token):
                temp, pack_dir = self._make_pack()
                try:
                    target = pack_dir / "layers" / "meadow_bed.ambient.json"
                    text = target.read_text(encoding="utf-8")
                    mutated = text.replace('"gain": 0.35', f'"gain": {bad_token}', 1)
                    self.assertNotEqual(text, mutated)
                    target.write_text(mutated, encoding="utf-8")
                    report = validator.validate_pack(pack_dir)
                    self.assertFalse(report.valid)
                    self.assertIn("invalid-json", _codes(report))
                finally:
                    temp.cleanup()

    def test_rejects_bool_or_out_of_range_gain(self) -> None:
        temp, pack_dir = self._make_pack()
        try:
            layer_path = pack_dir / "layers" / "meadow_bed.ambient.json"
            data = _read_json(layer_path)
            data["gain"] = True
            _write_json(layer_path, data)
            report = validator.validate_pack(pack_dir)
            self.assertFalse(report.valid)
            self.assertIn("non-finite-number", _codes(report))

            data["gain"] = -0.1
            _write_json(layer_path, data)
            report = validator.validate_pack(pack_dir)
            self.assertFalse(report.valid)
            self.assertIn("schema-range", _codes(report))
        finally:
            temp.cleanup()

    def test_rejects_impulse_response_path_escape(self) -> None:
        escape_paths = (
            "../outside.wav",
            "samples/../../outside.wav",
            "/tmp/outside.wav",
            "samples\\ir_clearing.wav",
            "C:ir_clearing.wav",
        )
        for bad_path in escape_paths:
            with self.subTest(path=bad_path):
                temp, pack_dir = self._make_pack()
                try:
                    target = pack_dir / "profiles" / "clearing.acoustic.json"
                    data = _read_json(target)
                    data["impulse_response"]["path"] = bad_path
                    _write_json(target, data)
                    report = validator.validate_pack(pack_dir)
                    self.assertFalse(report.valid)
                    self.assertIn("ir-path-escape", _codes(report))
                finally:
                    temp.cleanup()

    def test_rejects_impulse_response_symlink_escape(self) -> None:
        temp, pack_dir = self._make_pack()
        try:
            outside = Path(temp.name) / "outside_ir.wav"
            MAKE_PACK.write_wav(outside, MAKE_PACK.encode_pcm16_wav_bytes("impulse", 0.0))
            link_path = pack_dir / "samples" / "escaped_ir.wav"
            try:
                os.symlink(outside, link_path)
            except (OSError, NotImplementedError):
                self.skipTest("symlinks unavailable on this platform")
            target = pack_dir / "profiles" / "clearing.acoustic.json"
            data = _read_json(target)
            data["impulse_response"]["path"] = "samples/escaped_ir.wav"
            _write_json(target, data)
            report = validator.validate_pack(pack_dir)
            self.assertFalse(report.valid)
            self.assertIn("ir-path-escape", _codes(report))
        finally:
            temp.cleanup()

    def test_rejects_wrong_sample_rate(self) -> None:
        temp, pack_dir = self._make_pack()
        try:
            target = pack_dir / "profiles" / "clearing.acoustic.json"
            data = _read_json(target)
            data["impulse_response"]["sample_rate"] = 44100
            _write_json(target, data)
            report = validator.validate_pack(pack_dir)
            self.assertFalse(report.valid)
            self.assertIn("sample-rate-mismatch", _codes(report))

            data["impulse_response"]["sample_rate"] = 12345
            _write_json(target, data)
            report = validator.validate_pack(pack_dir)
            self.assertFalse(report.valid)
            self.assertIn("invalid-sample-rate", _codes(report))
        finally:
            temp.cleanup()

    def test_rejects_wrong_impulse_response_channels(self) -> None:
        temp, pack_dir = self._make_pack()
        try:
            target = pack_dir / "profiles" / "clearing.acoustic.json"
            data = _read_json(target)
            data["impulse_response"]["channels"] = 2
            _write_json(target, data)
            report = validator.validate_pack(pack_dir)
            self.assertFalse(report.valid)
            self.assertIn("channel-mismatch", _codes(report))
        finally:
            temp.cleanup()

    def test_rejects_invalid_wav_header(self) -> None:
        corrupt_payloads = {
            "too_short": b"RIFF",
            "bad_magic": b"NOTAWAVE" + b"\x00" * 64,
            "truncated_pcm": b"RIFF\x64\x00\x00\x00WAVEfmt \x10\x00\x00\x00\x01\x00\x01\x00"
            + b"\x80\xbb\x00\x00\x00\x77\x01\x00\x02\x00\x10\x00data\x40\x00\x00\x00\x00\x00",
        }
        for name, payload in corrupt_payloads.items():
            with self.subTest(case=name):
                temp, pack_dir = self._make_pack()
                try:
                    (pack_dir / "samples" / "ir_clearing.wav").write_bytes(payload)
                    report = validator.validate_pack(pack_dir)
                    self.assertFalse(report.valid)
                    self.assertIn("invalid-wav", _codes(report))
                finally:
                    temp.cleanup()

    def test_rejects_unknown_acoustic_profile_reference(self) -> None:
        temp, pack_dir = self._make_pack()
        try:
            target = pack_dir / "thunder" / "distant_storm.thunder.json"
            data = _read_json(target)
            data["variants"][0]["acoustic_profile_id"] = "missing_cavern"
            _write_json(target, data)
            report = validator.validate_pack(pack_dir)
            self.assertFalse(report.valid)
            self.assertIn("unknown-acoustic-profile", _codes(report))
        finally:
            temp.cleanup()

    def test_rejects_non_client_cosmetic_tier_and_sim_path(self) -> None:
        temp, pack_dir = self._make_pack()
        try:
            mod_path = pack_dir / "mod.json"
            mod_data = _read_json(mod_path)
            mod_data["tier"] = "sim_data"
            _write_json(mod_path, mod_data)

            weather_path = pack_dir / "weather" / "temperate.weather.json"
            weather_data = _read_json(weather_path)
            weather_data["tier"] = "sim_data"
            weather_data["loops"][0]["asset"] = "sim/audio/forbidden.wav"
            _write_json(weather_path, weather_data)

            report = validator.validate_pack(pack_dir)
            self.assertFalse(report.valid)
            codes = _codes(report)
            self.assertIn("invalid-tier", codes)
            self.assertIn("invalid-tier-path", codes)
        finally:
            temp.cleanup()

    def test_rejects_unknown_field_and_duplicate_key(self) -> None:
        temp, pack_dir = self._make_pack()
        try:
            bank_path = pack_dir / "synthetic.bank.json"
            bank_data = _read_json(bank_path)
            bank_data["unexpected"] = 1
            _write_json(bank_path, bank_data)
            report = validator.validate_pack(pack_dir)
            self.assertFalse(report.valid)
            self.assertIn("schema-field", _codes(report))

            profile_path = pack_dir / "profiles" / "clearing.acoustic.json"
            text = profile_path.read_text(encoding="utf-8")
            profile_path.write_text(text.replace('"id": "clearing",', '"id": "clearing",\n  "id": "dup",', 1), encoding="utf-8")
            report = validator.validate_pack(pack_dir)
            self.assertFalse(report.valid)
            self.assertIn("invalid-json", _codes(report))
        finally:
            temp.cleanup()

    def test_rejects_inverted_distance_and_intensity_ranges(self) -> None:
        temp, pack_dir = self._make_pack()
        try:
            layer_path = pack_dir / "layers" / "meadow_bed.ambient.json"
            layer_data = _read_json(layer_path)
            layer_data["spatial"]["min_distance_m"] = 50.0
            layer_data["spatial"]["max_distance_m"] = 10.0
            _write_json(layer_path, layer_data)

            weather_path = pack_dir / "weather" / "temperate.weather.json"
            weather_data = _read_json(weather_path)
            weather_data["loops"][0]["min_intensity"] = 0.8
            weather_data["loops"][0]["max_intensity"] = 0.2
            _write_json(weather_path, weather_data)

            report = validator.validate_pack(pack_dir)
            self.assertFalse(report.valid)
            codes = _codes(report)
            self.assertIn("schema-distance", codes)
            self.assertIn("schema-range", codes)
        finally:
            temp.cleanup()

    def test_cli_exit_codes_and_json_output(self) -> None:
        temp, pack_dir = self._make_pack()
        try:
            out_buf = io.StringIO()
            with redirect_stdout(out_buf):
                code = validator.main([str(pack_dir), "--json"])
            self.assertEqual(code, 0)
            payload = json.loads(out_buf.getvalue())
            self.assertTrue(payload["valid"])
            self.assertEqual(payload["summary"]["findings"], 0)

            (pack_dir / "samples" / "tone_440.wav").unlink()
            out_err = io.StringIO()
            with redirect_stdout(out_err):
                bad_code = validator.main([str(pack_dir), "--json"])
            self.assertEqual(bad_code, 1)
            bad_payload = json.loads(out_err.getvalue())
            self.assertFalse(bad_payload["valid"])
            self.assertGreater(bad_payload["summary"]["findings"], 0)

            stderr_buf = io.StringIO()
            with redirect_stderr(stderr_buf):
                missing_code = validator.main([str(pack_dir / "does_not_exist")])
            self.assertEqual(missing_code, 1)
            self.assertIn("pack-root", stderr_buf.getvalue())
        finally:
            temp.cleanup()


if __name__ == "__main__":
    unittest.main()
