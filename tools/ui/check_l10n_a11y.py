#!/usr/bin/env python3
"""Validate localization catalogs, pseudo-locale expansion, and TTF glyph coverage.

Pure Python standard library implementation with zero external dependencies.
"""

from __future__ import annotations

import argparse
from html.parser import HTMLParser
import json
from pathlib import Path
import re
import struct
import sys


LOCALE_SCHEMA_ID = "luminumbra.locale.v1"
BASE_LOCALE_TAG = "en-US"
ALLOWED_TOP_KEYS = frozenset(
    {"schema", "locale", "display_name", "direction", "fallback", "strings"}
)
REQUIRED_TOP_KEYS = frozenset(
    {"schema", "locale", "display_name", "direction", "strings"}
)
LOCALE_TAG_RE = re.compile(r"^[a-z]{2,3}(?:-[A-Za-z0-9]{2,8})*$")
LOCALE_KEY_RE = re.compile(r"^[a-z][a-z0-9_]*(?:\.[a-z][a-z0-9_]*)*$")
PLACEHOLDER_NAME_RE = re.compile(r"^[a-z][a-z0-9_]*$")

MAX_LOCALE_FILE_BYTES = 2 * 1024 * 1024
MAX_STRING_CHARS = 512
MAX_KEY_LENGTH = 96
MAX_DISPLAY_NAME_CHARS = 64

# UI buffer budgets (in Unicode codepoints) measured on the expanded qps-ploc string.
SHORT_KEY_PREFIXES = (
    "common.",
    "controls.",
    "menu.",
    "pause.",
    "settings.",
    "subtitles.category_",
)
SHORT_BUFFER_BUDGET = 80
GENERAL_BUFFER_BUDGET = 160

# Deterministic ASCII -> Latin-1 Supplement mapping matching C++ Localization.h.
PSEUDO_MAP = {
    "a": "\u00e1",
    "e": "\u00e9",
    "i": "\u00ed",
    "o": "\u00f3",
    "u": "\u00fa",
    "y": "\u00fd",
    "n": "\u00f1",
    "c": "\u00e7",
    "A": "\u00c1",
    "E": "\u00c9",
    "I": "\u00cd",
    "O": "\u00d3",
    "U": "\u00da",
    "Y": "\u00dd",
    "N": "\u00d1",
    "C": "\u00c7",
}
PSEUDO_VOWELS = frozenset("aeiouAEIOU")

# Characters exempted from untranslated-string checks (brand names, symbols).
UNTRANSLATED_EXEMPT_KEYS = frozenset({"menu.title", "menu.version", "common.percent"})

# Printable ASCII plus extended Latin characters used across Western European locales.
EXTENDED_LATIN_REQUIRED = (
    "ÀÁÂÃÄÅÆÇÈÉÊËÌÍÎÏÑÒÓÔÕÖØÙÚÛÜÝß"
    "àáâãäåæçèéêëìíîïñòóôõöøùúûüýÿ"
    "ŒœŠšŽž—–·’‘“”…"
)
PRINTABLE_ASCII_REQUIRED = "".join(chr(code) for code in range(0x20, 0x7F))


def _load_json_no_duplicates(raw_text: str) -> tuple[object, list[str]]:
    errors: list[str] = []

    def hook(pairs: list[tuple[str, object]]) -> dict[str, object]:
        obj: dict[str, object] = {}
        seen: set[str] = set()
        for key, value in pairs:
            if key in seen:
                errors.append(f"duplicate JSON key: {key}")
            seen.add(key)
            obj[key] = value
        return obj

    data = json.loads(raw_text, object_pairs_hook=hook)
    return data, errors


def extract_placeholders(text: str) -> tuple[list[str], list[str]]:
    """Return (ordered_unique_placeholder_names, errors)."""
    names: list[str] = []
    seen: set[str] = set()
    errors: list[str] = []
    index = 0
    length = len(text)
    while index < length:
        ch = text[index]
        if ch == "{":
            if index + 1 < length and text[index + 1] == "{":
                index += 2
                continue
            close = text.find("}", index + 1)
            if close == -1:
                errors.append("unclosed format placeholder")
                break
            token = text[index + 1 : close]
            if not PLACEHOLDER_NAME_RE.fullmatch(token):
                errors.append(f"invalid format placeholder: {{{token}}}")
            elif token not in seen:
                seen.add(token)
                names.append(token)
            index = close + 1
        elif ch == "}":
            if index + 1 < length and text[index + 1] == "}":
                index += 2
                continue
            errors.append("unmatched closing brace in format string")
            index += 1
        else:
            index += 1
    return names, errors


def _strip_placeholders_for_length(text: str) -> int:
    """Count visible codepoints excluding {placeholder} tokens."""
    count = 0
    index = 0
    length = len(text)
    while index < length:
        ch = text[index]
        if ch == "{":
            if index + 1 < length and text[index + 1] == "{":
                count += 1
                index += 2
                continue
            close = text.find("}", index + 1)
            if close != -1:
                index = close + 1
                continue
        elif ch == "}" and index + 1 < length and text[index + 1] == "}":
            count += 1
            index += 2
            continue
        count += 1
        index += 1
    return count


def generate_pseudo_locale(text: str) -> str:
    """Generate deterministic qps-ploc string matching Localization.h."""
    parts: list[str] = []
    visible_chars = 0
    index = 0
    length = len(text)
    while index < length:
        ch = text[index]
        if ch == "{":
            if index + 1 < length and text[index + 1] == "{":
                parts.append("{{")
                visible_chars += 1
                index += 2
                continue
            close = text.find("}", index + 1)
            if close != -1:
                parts.append(text[index : close + 1])
                index = close + 1
                continue
        elif ch == "}" and index + 1 < length and text[index + 1] == "}":
            parts.append("}}")
            visible_chars += 1
            index += 2
            continue
        mapped = PSEUDO_MAP.get(ch)
        if mapped is not None:
            parts.append(mapped)
            if ch in PSEUDO_VOWELS:
                parts.append(mapped)
        else:
            parts.append(ch)
        visible_chars += 1
        index += 1

    body = "".join(parts)
    current_non_placeholder = _strip_placeholders_for_length(body)
    target_extra = (visible_chars * 35 + 99) // 100
    desired_total = visible_chars + target_extra
    desired_body = max(0, desired_total - 2)
    pad_needed = max(0, desired_body - current_non_placeholder)
    pad_chars = ["~" if i % 2 == 0 else "\u00e9" for i in range(pad_needed)]
    return "[" + body + "".join(pad_chars) + "]"


def validate_locale_data(
    raw_text: str,
    base_strings: dict[str, str] | None = None,
    *,
    is_base: bool = False,
) -> tuple[dict[str, str] | None, list[str]]:
    """Validate a single locale catalog JSON text."""
    findings: list[str] = []
    if len(raw_text.encode("utf-8")) > MAX_LOCALE_FILE_BYTES:
        return None, [f"locale file exceeds {MAX_LOCALE_FILE_BYTES} bytes"]
    try:
        data, dup_errors = _load_json_no_duplicates(raw_text)
    except json.JSONDecodeError as exc:
        return None, [f"invalid JSON: {exc}"]
    findings.extend(dup_errors)
    if not isinstance(data, dict):
        findings.append("locale root must be a JSON object")
        return None, findings

    keys = set(data.keys())
    extra_keys = sorted(keys - ALLOWED_TOP_KEYS)
    missing_keys = sorted(REQUIRED_TOP_KEYS - keys)
    if extra_keys:
        findings.append(f"unexpected top-level keys: {', '.join(extra_keys)}")
    if missing_keys:
        findings.append(f"missing required top-level keys: {', '.join(missing_keys)}")

    if data.get("schema") != LOCALE_SCHEMA_ID:
        findings.append(f"schema must equal {LOCALE_SCHEMA_ID!r}")

    locale_tag = data.get("locale")
    if (
        not isinstance(locale_tag, str)
        or len(locale_tag) > 35
        or not LOCALE_TAG_RE.fullmatch(locale_tag)
    ):
        findings.append(f"invalid locale tag: {locale_tag!r}")

    display_name = data.get("display_name")
    if (
        not isinstance(display_name, str)
        or not display_name.strip()
        or len(display_name) > MAX_DISPLAY_NAME_CHARS
    ):
        findings.append("display_name must be a non-empty string up to 64 characters")

    if data.get("direction") not in ("ltr", "rtl"):
        findings.append("direction must be 'ltr' or 'rtl'")

    fallback = data.get("fallback")
    if fallback is not None and (
        not isinstance(fallback, str)
        or len(fallback) > 35
        or not LOCALE_TAG_RE.fullmatch(fallback)
    ):
        findings.append(f"invalid fallback locale tag: {fallback!r}")

    strings = data.get("strings")
    if not isinstance(strings, dict) or not strings:
        findings.append("strings must be a non-empty object")
        return None, findings

    string_keys = list(strings.keys())
    if string_keys != sorted(string_keys):
        for prev, curr in zip(string_keys, string_keys[1:]):
            if curr < prev:
                findings.append(f"strings keys are not sorted: {curr!r} follows {prev!r}")
                break

    for key, value in strings.items():
        if len(key) > MAX_KEY_LENGTH or not LOCALE_KEY_RE.fullmatch(key):
            findings.append(f"invalid locale key: {key!r}")
        if not isinstance(value, str) or not value or not value.strip():
            findings.append(f"empty or non-string value for key {key!r}")
            continue
        if len(value) > MAX_STRING_CHARS:
            findings.append(f"value exceeds {MAX_STRING_CHARS} characters for key {key!r}")
        placeholders, ph_errors = extract_placeholders(value)
        for err in ph_errors:
            findings.append(f"key {key!r}: {err}")
        if base_strings is not None and not is_base and key in base_strings:
            base_ph, _ = extract_placeholders(base_strings[key])
            if set(placeholders) != set(base_ph):
                findings.append(
                    f"key {key!r}: placeholder mismatch (expected {sorted(base_ph)}, got {sorted(placeholders)})"
                )
            if (
                key not in UNTRANSLATED_EXEMPT_KEYS
                and value == base_strings[key]
                and locale_tag != BASE_LOCALE_TAG
            ):
                findings.append(f"key {key!r}: untranslated string matches {BASE_LOCALE_TAG}")

    return strings, findings


def check_pseudo_expansion(
    strings: dict[str, str],
    *,
    short_budget: int = SHORT_BUFFER_BUDGET,
    general_budget: int = GENERAL_BUFFER_BUDGET,
) -> list[str]:
    """Verify qps-ploc pseudo-locale expansion preserves placeholders and fits budgets."""
    findings: list[str] = []
    for key, value in sorted(strings.items()):
        pseudo = generate_pseudo_locale(value)
        if not (pseudo.startswith("[") and pseudo.endswith("]")):
            findings.append(f"key {key!r}: pseudo-locale output missing bracket delimiters")
        base_ph, base_err = extract_placeholders(value)
        pseudo_ph, pseudo_err = extract_placeholders(pseudo)
        if base_err or pseudo_err or set(base_ph) != set(pseudo_ph):
            findings.append(f"key {key!r}: pseudo-locale altered format placeholders")
        base_len = _strip_placeholders_for_length(value)
        pseudo_len = _strip_placeholders_for_length(pseudo)
        if base_len >= 4 and pseudo_len < int(base_len * 1.25):
            findings.append(
                f"key {key!r}: pseudo-locale expansion below 25% ({base_len} -> {pseudo_len})"
            )
        budget = short_budget if key.startswith(SHORT_KEY_PREFIXES) else general_budget
        if len(pseudo) > budget:
            findings.append(
                f"key {key!r}: pseudo-locale length {len(pseudo)} exceeds UI buffer budget {budget}"
            )
    return findings


class _RmlL10nScanner(HTMLParser):
    def __init__(self) -> None:
        super().__init__(convert_charrefs=True)
        self.key_refs: list[str] = []
        self.hardcoded_text: list[str] = []
        self._skip_depth = 0
        self._has_l10n_key_stack: list[bool] = []

    def handle_starttag(self, tag: str, attrs: list[tuple[str, str | None]]) -> None:
        attr_map = dict(attrs)
        if tag in ("head", "title", "style", "script"):
            self._skip_depth += 1
        key = attr_map.get("data-l10n-key")
        has_key = bool(key)
        if key:
            self.key_refs.append(key)
        self._has_l10n_key_stack.append(has_key)

    def handle_endtag(self, tag: str) -> None:
        if tag in ("head", "title", "style", "script") and self._skip_depth > 0:
            self._skip_depth -= 1
        if self._has_l10n_key_stack:
            self._has_l10n_key_stack.pop()

    def handle_data(self, data: str) -> None:
        if self._skip_depth > 0:
            return
        text = data.strip()
        if not text:
            return
        if not any(ch.isalpha() for ch in text):
            return
        if not (self._has_l10n_key_stack and self._has_l10n_key_stack[-1]):
            self.hardcoded_text.append(text)


def check_rml_localization(
    rml_text: str,
    known_keys: set[str],
    *,
    reject_hardcoded: bool = True,
) -> list[str]:
    """Validate data-l10n-key references and optionally reject hard-coded text."""
    scanner = _RmlL10nScanner()
    scanner.feed(rml_text)
    findings: list[str] = []
    for key in scanner.key_refs:
        if key not in known_keys:
            findings.append(f"unknown data-l10n-key reference: {key!r}")
    if reject_hardcoded:
        for literal in scanner.hardcoded_text:
            findings.append(f"hard-coded unlocalized UI string: {literal!r}")
    return findings


def parse_ttf_cmap(font_bytes: bytes) -> set[int]:
    """Extract Unicode codepoints mapped by a TrueType font's cmap table."""
    if len(font_bytes) < 12:
        raise ValueError("font data too short for SFNT header")
    _sfnt_version, num_tables = struct.unpack_from(">IH", font_bytes, 0)
    table_dir_end = 12 + num_tables * 16
    if table_dir_end > len(font_bytes):
        raise ValueError("SFNT table directory truncated")

    cmap_offset: int | None = None
    cmap_length = 0
    for i in range(num_tables):
        entry_off = 12 + i * 16
        tag = font_bytes[entry_off : entry_off + 4]
        _checksum, offset, length = struct.unpack_from(">III", font_bytes, entry_off + 4)
        if tag == b"cmap":
            cmap_offset = offset
            cmap_length = length
            break
    if cmap_offset is None or cmap_offset + cmap_length > len(font_bytes) or cmap_length < 4:
        raise ValueError("font missing valid cmap table")

    _version, num_records = struct.unpack_from(">HH", font_bytes, cmap_offset)
    if cmap_offset + 4 + num_records * 8 > len(font_bytes):
        raise ValueError("cmap encoding records truncated")

    best_score = -1
    best_subtable: int | None = None
    for i in range(num_records):
        rec_off = cmap_offset + 4 + i * 8
        platform_id, encoding_id, sub_offset = struct.unpack_from(">HHI", font_bytes, rec_off)
        abs_off = cmap_offset + sub_offset
        if abs_off + 2 > len(font_bytes):
            continue
        score = -1
        if platform_id == 3 and encoding_id == 10:
            score = 4
        elif platform_id == 3 and encoding_id == 1:
            score = 3
        elif platform_id == 0:
            score = 2
        if score > best_score:
            best_score = score
            best_subtable = abs_off

    if best_subtable is None:
        raise ValueError("font has no supported Unicode cmap subtable")

    sub_format = struct.unpack_from(">H", font_bytes, best_subtable)[0]
    codepoints: set[int] = set()
    if sub_format == 4:
        if best_subtable + 14 > len(font_bytes):
            raise ValueError("cmap format 4 header truncated")
        _fmt, length, _lang, seg_count_x2 = struct.unpack_from(">HHHH", font_bytes, best_subtable)
        seg_count = seg_count_x2 // 2
        end_codes_off = best_subtable + 14
        start_codes_off = end_codes_off + seg_count_x2 + 2
        id_delta_off = start_codes_off + seg_count_x2
        id_range_off = id_delta_off + seg_count_x2
        if id_range_off + seg_count_x2 > best_subtable + length or best_subtable + length > len(font_bytes):
            raise ValueError("cmap format 4 segment arrays truncated")
        for seg in range(seg_count):
            end_code = struct.unpack_from(">H", font_bytes, end_codes_off + seg * 2)[0]
            start_code = struct.unpack_from(">H", font_bytes, start_codes_off + seg * 2)[0]
            id_delta = struct.unpack_from(">h", font_bytes, id_delta_off + seg * 2)[0]
            id_range = struct.unpack_from(">H", font_bytes, id_range_off + seg * 2)[0]
            if start_code == 0xFFFF and end_code == 0xFFFF:
                continue
            for cp in range(start_code, end_code + 1):
                if id_range == 0:
                    glyph_id = (cp + id_delta) & 0xFFFF
                else:
                    glyph_pos = id_range_off + seg * 2 + id_range + (cp - start_code) * 2
                    if glyph_pos + 2 > best_subtable + length:
                        continue
                    raw_glyph = struct.unpack_from(">H", font_bytes, glyph_pos)[0]
                    glyph_id = (raw_glyph + id_delta) & 0xFFFF if raw_glyph != 0 else 0
                if glyph_id != 0:
                    codepoints.add(cp)
        return codepoints

    if sub_format == 12:
        if best_subtable + 16 > len(font_bytes):
            raise ValueError("cmap format 12 header truncated")
        _fmt, _reserved, length, _lang, num_groups = struct.unpack_from(
            ">HHIII", font_bytes, best_subtable
        )
        groups_off = best_subtable + 16
        if groups_off + num_groups * 12 > best_subtable + length or best_subtable + length > len(font_bytes):
            raise ValueError("cmap format 12 groups truncated")
        for group in range(num_groups):
            start_cp, end_cp, start_gid = struct.unpack_from(">III", font_bytes, groups_off + group * 12)
            if start_gid == 0 and end_cp > start_cp:
                start_cp += 1
            if start_gid != 0 or end_cp >= start_cp:
                for cp in range(start_cp, end_cp + 1):
                    codepoints.add(cp)
        return codepoints

    raise ValueError(f"unsupported cmap subtable format: {sub_format}")


def check_font_coverage(font_path: Path, required_chars: set[str]) -> list[str]:
    """Verify a TTF font covers every non-control character in required_chars."""
    try:
        covered = parse_ttf_cmap(font_path.read_bytes())
    except (OSError, ValueError) as exc:
        return [f"{font_path.name}: failed to parse font cmap: {exc}"]
    missing = sorted(
        ch for ch in required_chars if ord(ch) >= 0x20 and ord(ch) not in covered
    )
    if missing:
        sample = "".join(missing[:20])
        codes = ", ".join(f"U+{ord(ch):04X}" for ch in missing[:10])
        return [f"{font_path.name}: missing {len(missing)} required glyphs ({sample} / {codes})"]
    return []


def collect_required_chars(catalog_strings: list[dict[str, str]]) -> set[str]:
    required = set(PRINTABLE_ASCII_REQUIRED)
    required.update(EXTENDED_LATIN_REQUIRED)
    for mapping in catalog_strings:
        for text in mapping.values():
            required.update(text)
            required.update(generate_pseudo_locale(text))
    return required


def run_repository_checks(
    root: Path,
    locale_dir: Path | None = None,
    font_paths: list[Path] | None = None,
) -> tuple[bool, list[str]]:
    findings: list[str] = []
    locales_root = locale_dir if locale_dir is not None else root / "data" / "locales"
    base_file = locales_root / f"{BASE_LOCALE_TAG}.json"
    if not base_file.is_file():
        return False, [f"missing base locale file: {base_file}"]

    base_raw = base_file.read_text(encoding="utf-8")
    base_strings, base_errors = validate_locale_data(base_raw, is_base=True)
    findings.extend(f"{base_file.name}: {err}" for err in base_errors)
    if base_strings is None:
        return False, findings

    all_catalogs: list[dict[str, str]] = [base_strings]
    findings.extend(
        f"{base_file.name}: {err}" for err in check_pseudo_expansion(base_strings)
    )

    for candidate in sorted(locales_root.glob("*.json")):
        if candidate == base_file:
            continue
        raw = candidate.read_text(encoding="utf-8")
        strings, errs = validate_locale_data(raw, base_strings=base_strings, is_base=False)
        findings.extend(f"{candidate.name}: {err}" for err in errs)
        if strings is not None:
            all_catalogs.append(strings)
            findings.extend(
                f"{candidate.name}: {err}" for err in check_pseudo_expansion(strings)
            )

    fonts = (
        font_paths
        if font_paths is not None
        else sorted((root / "data" / "fonts" / "Lora" / "static").glob("*.ttf"))
    )
    if not fonts:
        findings.append("no TTF fonts found for glyph coverage check")
    else:
        required_chars = collect_required_chars(all_catalogs)
        for font_path in fonts:
            findings.extend(check_font_coverage(font_path, required_chars))

    return (len(findings) == 0), findings


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Check Luminumbra localization and font coverage.")
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parents[2])
    parser.add_argument("--locale-dir", type=Path, default=None)
    parser.add_argument("--fonts", type=Path, nargs="*", default=None)
    parser.add_argument("--json-out", type=Path, default=None)
    args = parser.parse_args(argv)

    ok, findings = run_repository_checks(
        args.root, locale_dir=args.locale_dir, font_paths=args.fonts
    )
    if args.json_out is not None:
        args.json_out.write_text(
            json.dumps({"ok": ok, "findings": findings}, indent=2) + "\n",
            encoding="utf-8",
        )
    if not ok:
        for msg in findings:
            print(f"FAIL: {msg}", file=sys.stderr)
        return 1
    print("OK: localization catalogs, pseudo-locale expansion, and font coverage verified")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
