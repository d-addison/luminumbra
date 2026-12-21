#!/usr/bin/env python3
"""Unit tests and negative controls for tools/ui/check_l10n_a11y.py."""

from __future__ import annotations

import json
from pathlib import Path
import struct
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_l10n_a11y as checker


ROOT = Path(__file__).resolve().parents[2]


def _make_minimal_ttf_format4(codepoints: list[int]) -> bytes:
    """Build a minimal valid SFNT/TTF containing only a cmap format 4 subtable."""
    sorted_cps = sorted(set(codepoints))
    segments: list[tuple[int, int, int]] = []
    if sorted_cps:
        start = prev = sorted_cps[0]
        glyph_id = 1
        seg_start_gid = glyph_id
        for cp in sorted_cps[1:]:
            if cp == prev + 1:
                prev = cp
                glyph_id += 1
            else:
                segments.append((start, prev, (seg_start_gid - start) & 0xFFFF))
                glyph_id += 1
                start = prev = cp
                seg_start_gid = glyph_id
        segments.append((start, prev, (seg_start_gid - start) & 0xFFFF))
    segments.append((0xFFFF, 0xFFFF, 1))

    seg_count = len(segments)
    seg_count_x2 = seg_count * 2
    end_codes = b"".join(struct.pack(">H", end) for _start, end, _delta in segments)
    start_codes = b"".join(struct.pack(">H", start) for start, _end, _delta in segments)
    id_deltas = b"".join(
        struct.pack(">h", delta - 0x10000 if delta >= 0x8000 else delta)
        for _start, _end, delta in segments
    )
    id_range_offsets = b"\x00\x00" * seg_count
    sub_body = (
        struct.pack(">HHHHHHH", 4, 0, 0, seg_count_x2, 0, 0, 0)
        + end_codes
        + b"\x00\x00"
        + start_codes
        + id_deltas
        + id_range_offsets
    )
    sub_len = len(sub_body)
    subtable = sub_body[:2] + struct.pack(">H", sub_len) + sub_body[4:]

    cmap = struct.pack(">HH", 0, 1) + struct.pack(">HHI", 3, 1, 12) + subtable
    offset_table = struct.pack(">IHHHH", 0x00010000, 1, 16, 0, 0)
    cmap_offset = 12 + 16
    dir_entry = struct.pack(">4sIII", b"cmap", 0, cmap_offset, len(cmap))
    return offset_table + dir_entry + cmap


def _sample_catalog(**overrides: object) -> str:
    payload: dict[str, object] = {
        "schema": "luminumbra.locale.v1",
        "locale": "en-US",
        "display_name": "English (United States)",
        "direction": "ltr",
        "fallback": None,
        "strings": {
            "common.apply": "Apply",
            "hud.progress": "{count} / {total} goals",
        },
    }
    payload.update(overrides)
    return json.dumps(payload, indent=2)


class LocalizationAccessibilityTests(unittest.TestCase):
    def test_repository_catalogs_and_shipped_fonts_pass(self) -> None:
        ok, findings = checker.run_repository_checks(ROOT)
        self.assertTrue(ok, "\n".join(findings))
        self.assertEqual(findings, [])

    def test_schema_file_matches_validator_contract(self) -> None:
        schema_path = ROOT / "docs" / "schemas" / "locale.v1.schema.json"
        schema = json.loads(schema_path.read_text(encoding="utf-8"))
        self.assertEqual(schema["properties"]["schema"]["const"], checker.LOCALE_SCHEMA_ID)
        self.assertEqual(set(schema["required"]), checker.REQUIRED_TOP_KEYS)

    def test_pseudo_locale_is_deterministic_and_preserves_placeholders(self) -> None:
        source = "Press {key} to capture {count} photos"
        first = checker.generate_pseudo_locale(source)
        second = checker.generate_pseudo_locale(source)
        self.assertEqual(first, second)
        self.assertTrue(first.startswith("[") and first.endswith("]"))
        self.assertIn("{key}", first)
        self.assertIn("{count}", first)
        self.assertGreater(len(first), len(source))

    def test_negative_unsorted_keys_rejected(self) -> None:
        raw = (
            '{"schema":"luminumbra.locale.v1","locale":"en-US",'
            '"display_name":"English","direction":"ltr","strings":'
            '{"zeta.label":"Z","alpha.label":"A"}}'
        )
        _strings, findings = checker.validate_locale_data(raw, is_base=True)
        self.assertTrue(any("not sorted" in msg for msg in findings), findings)

    def test_negative_duplicate_keys_rejected(self) -> None:
        raw = (
            '{"schema":"luminumbra.locale.v1","locale":"en-US",'
            '"display_name":"English","direction":"ltr","strings":'
            '{"alpha.label":"First","alpha.label":"Second"}}'
        )
        _strings, findings = checker.validate_locale_data(raw, is_base=True)
        self.assertTrue(any("duplicate JSON key" in msg for msg in findings), findings)

    def test_negative_invalid_key_and_empty_value_rejected(self) -> None:
        raw = _sample_catalog(strings={"Bad-Key": "Valid", "common.empty": "   "})
        _strings, findings = checker.validate_locale_data(raw, is_base=True)
        self.assertTrue(any("invalid locale key" in msg for msg in findings), findings)
        self.assertTrue(any("empty or non-string value" in msg for msg in findings), findings)

    def test_negative_broken_and_mismatched_placeholders_rejected(self) -> None:
        bad_base = _sample_catalog(strings={"hud.progress": "{count} / {total"})
        _strings, findings = checker.validate_locale_data(bad_base, is_base=True)
        self.assertTrue(any("unclosed format placeholder" in msg for msg in findings), findings)

        base_strings = {"hud.progress": "{count} / {total} goals"}
        secondary = _sample_catalog(
            locale="fr-FR",
            display_name="Francais",
            fallback="en-US",
            strings={"hud.progress": "{count} objectifs"},
        )
        _sec_strings, sec_findings = checker.validate_locale_data(
            secondary, base_strings=base_strings, is_base=False
        )
        self.assertTrue(any("placeholder mismatch" in msg for msg in sec_findings), sec_findings)

    def test_negative_untranslated_string_in_secondary_locale_rejected(self) -> None:
        base_strings = {"common.apply": "Apply"}
        secondary = _sample_catalog(
            locale="fr-FR",
            display_name="Francais",
            fallback="en-US",
            strings={"common.apply": "Apply"},
        )
        _strings, findings = checker.validate_locale_data(
            secondary, base_strings=base_strings, is_base=False
        )
        self.assertTrue(any("untranslated string" in msg for msg in findings), findings)

    def test_negative_pseudo_locale_buffer_overflow_rejected(self) -> None:
        too_long = {"common.apply": "A" * 70}
        findings = checker.check_pseudo_expansion(too_long)
        self.assertTrue(any("exceeds UI buffer budget" in msg for msg in findings), findings)

    def test_negative_hardcoded_and_unknown_rml_key_rejected(self) -> None:
        known = {"menu.new_world"}
        rml = (
            '<body><button data-l10n-key="menu.new_world">New World</button>'
            '<button data-l10n-key="menu.missing">Missing</button>'
            "<span>Untranslated literal</span></body>"
        )
        findings = checker.check_rml_localization(rml, known_keys=known)
        self.assertTrue(any("unknown data-l10n-key" in msg for msg in findings), findings)
        self.assertTrue(any("hard-coded unlocalized" in msg for msg in findings), findings)

    def test_negative_font_coverage_fails_on_missing_glyph(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            font_path = Path(temp) / "tiny.ttf"
            font_path.write_bytes(_make_minimal_ttf_format4([ord("A"), ord("B")]))
            self.assertEqual(checker.check_font_coverage(font_path, {"A", "B"}), [])
            missing = checker.check_font_coverage(font_path, {"A", "B", "\u00e9"})
            self.assertTrue(any("U+00E9" in msg for msg in missing), missing)


if __name__ == "__main__":
    unittest.main()
