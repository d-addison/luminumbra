#!/usr/bin/env python3
"""Validate a voice pack folder: pack.json, voices.json, lines/*.flac, lines/*.perf, text/*.json.

    voice_pack.py PACK_DIR [--decode] [--json]

A voice pack is data. This tool and the engine know the rules below and no voice,
speaker, feeling, mask or language by name; every such name comes from the pack's
own files. Without --decode it reads every file and checks hashes, the FLAC header
and the performance data. With --decode it also decodes every clip and measures it.
The layout is described in docs/audio-voice-packs.md.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import re
import sys
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Sequence

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
import flac_codec  # noqa: E402
import voice_loudness  # noqa: E402
import voice_perf  # noqa: E402

PACK_SCHEMA = "luminumbra.voice_pack.v1"
VOICES_SCHEMA = "luminumbra.voice_set.v1"
LOCALE_SCHEMA = "luminumbra.locale.v1"
LOUDNESS_METER = "bs1770-4-dual-mono"
SAMPLE_RATE = 48000
MAX_JSON_BYTES = 16 * 1024 * 1024
MAX_CLIPS = 20000
MAX_VOICES = 64
MAX_MASKS = 16
# The runtime filter a voice's mask may state (slice 9 of #3055): playback rate (pitch and speed
# together, like a slower tape), a low-pass cutoff and a gain offset. The engine applies exactly these.
FILTER_PITCH_RATIO = (0.5, 2.0)
FILTER_LOWPASS_HZ = (200.0, 20000.0)  # 20000 is "open": no filtering
FILTER_GAIN_DB = (-24.0, 12.0)
MAX_CAPTION_BYTES = 240  # SubtitleQueue text limit (ui/AccessibilityModel.h)
BYTES_PER_MS = SAMPLE_RATE * 4 // 1000  # decoded 32 bit float mono, as the engine holds a clip
MAX_RESIDENT_LIMIT_BYTES = 256 * 1024 * 1024
# Room the client keeps for the object that carries a line (kVoiceClipObjectMaxBytes).
CLIP_OBJECT_BYTES = 4096
LOUDNESS_RECHECK_LU = 0.05

# Caption timing, measured against the last audible sample of the clip (the last sample at or
# above LAST_AUDIBLE_DB re the clip's peak). A file end is not the anchor: a clip carries
# deliberate padding. The limits come from the 156 clips of the first real language (see
# docs/audio-voice-packs.md, "Caption timing"): they stand a little outside what was seen
# among well-aligned clips and flag the clips whose words are clearly out of step with the voice.
LAST_AUDIBLE_DB = -40.0
WORD_LATE_MS = 200  # the last word may end this long after the voice stopped
CAPTION_EARLY_MS = 100  # the caption may end this long before the voice stopped
DEAD_TAIL_MS = 600  # silence after the last audible sample, at most

CLIP_ID = re.compile(r"[a-z][a-z0-9_]{0,63}")
# File names Windows keeps for devices, with or without an extension: no clip may be called one.
RESERVED_CLIP_IDS = frozenset(
    {"con", "prn", "aux", "nul"} | {f"{device}{number}" for device in ("com", "lpt") for number in range(1, 10)})
SHA256 = re.compile(r"[0-9a-f]{64}")
LOCALE_ID = re.compile(r"[a-z]{2,3}(?:-[A-Za-z0-9]{2,8})*")

_PACK_KEYS = {"schema", "pack_id", "revision", "sample_rate", "loudness_meter", "loudness_ref_lufs",
              "loudness_tolerance_lu", "peak_ceiling_dbfs", "max_clip_ms", "resident_limit_bytes",
              "locales", "clips"}
_CLIP_KEYS = {"id", "line", "take", "kind", "voice", "mask", "feeling", "frames", "audio_sha256",
              "perf_sha256", "loudness_lufs", "peak_dbfs"}


@dataclass(frozen=True)
class Finding:
    code: str
    where: str
    message: str

    def __str__(self) -> str:
        return f"{self.code}: {self.where}: {self.message}"


def valid_clip_id(value: Any) -> bool:
    """A clip or line id: lower-case letters, digits and _, 1..64 long, not a Windows device name."""
    return isinstance(value, str) and CLIP_ID.fullmatch(value) is not None and value not in RESERVED_CLIP_IDS


def _is_int(value: Any) -> bool:
    return isinstance(value, int) and not isinstance(value, bool)


def _is_number(value: Any) -> bool:
    return isinstance(value, (int, float)) and not isinstance(value, bool) and math.isfinite(value)


def _identifier(value: Any) -> bool:
    return isinstance(value, str) and voice_perf.IDENTIFIER.fullmatch(value) is not None


def clip_paths(clip_id: str) -> tuple[str, str]:
    """Where the audio and performance file of a clip live, relative to the pack folder."""
    return f"lines/{clip_id}.flac", f"lines/{clip_id}.perf"


def _object_pairs(pairs: list[tuple[str, Any]]) -> dict[str, Any]:
    result: dict[str, Any] = {}
    for key, value in pairs:
        if key in result:
            raise ValueError(f"duplicate JSON key '{key}'")
        result[key] = value
    return result


def _refuse_constant(token: str) -> Any:
    raise ValueError(f"non-finite JSON number '{token}'")


def load_json(path: Path) -> Any:
    """Reads a JSON file, refusing duplicate keys, NaN and Infinity and files over 16 MiB."""
    if path.stat().st_size > MAX_JSON_BYTES:
        raise ValueError(f"file is over {MAX_JSON_BYTES} bytes")
    return json.loads(path.read_text(encoding="utf-8"), object_pairs_hook=_object_pairs,
                      parse_constant=_refuse_constant)


def _keys(owner: Any, keys: set[str], where: str, findings: list[Finding],
          optional: frozenset[str] = frozenset()) -> bool:
    if not isinstance(owner, dict):
        findings.append(Finding("bad-field", where, "must be an object"))
        return False
    for name in sorted(keys - owner.keys()):
        findings.append(Finding("bad-field", where, f"missing field '{name}'"))
    for name in sorted(owner.keys() - keys - optional):
        findings.append(Finding("bad-field", where, f"unknown field '{name}'"))
    return keys <= owner.keys() and owner.keys() <= keys | optional


def validate_voice_set(doc: Any) -> list[Finding]:
    """voices.json: each voice names its performance channels and the masks it can wear."""
    findings: list[Finding] = []
    if not _keys(doc, {"schema", "voices"}, "voices.json", findings):
        return findings
    if doc["schema"] != VOICES_SCHEMA:
        findings.append(Finding("bad-schema", "voices.json", f"schema must be '{VOICES_SCHEMA}'"))
    voices = doc["voices"]
    if not isinstance(voices, list) or not 1 <= len(voices) <= MAX_VOICES:
        findings.append(Finding("bad-field", "voices.json", f"voices must be a list of 1..{MAX_VOICES}"))
        return findings
    seen: set[str] = set()
    for number, voice in enumerate(voices):
        where = f"voices[{number}]"
        if not _keys(voice, {"id", "channels", "masks"}, where, findings, frozenset({"mask_filters"})):
            continue
        if not _identifier(voice["id"]):
            findings.append(Finding("bad-field", where, "id must be an identifier"))
        elif voice["id"] in seen:
            findings.append(Finding("duplicate-voice", where, f"voice '{voice['id']}' is listed twice"))
        else:
            seen.add(voice["id"])
        _names(voice["channels"], 1, voice_perf.MAX_CHANNELS, "channels", "duplicate-channel", where, findings)
        _names(voice["masks"], 0, MAX_MASKS, "masks", "duplicate-mask", where, findings)
        if "mask_filters" in voice:
            _check_mask_filters(voice["mask_filters"], voice["masks"], where, findings)
    return findings


def _check_mask_filters(filters: Any, masks: Any, where: str, findings: list[Finding]) -> None:
    """`mask_filters`: for some of the voice's masks, the runtime filter that stands in for a rendered variant."""
    where = f"{where}.mask_filters"
    if not isinstance(filters, dict):
        findings.append(Finding("bad-field", where, "must be an object"))
        return
    declared = set(masks) if isinstance(masks, list) and all(isinstance(m, str) for m in masks) else set()
    for mask, entry in filters.items():
        here = f"{where}[{mask!r}]"
        if mask not in declared:
            findings.append(Finding("unknown-mask", here, "filter for a mask the voice does not declare"))
        if not _keys(entry, {"pitch_ratio", "lowpass_hz", "gain_db"}, here, findings):
            continue
        for name, (low, high) in (("pitch_ratio", FILTER_PITCH_RATIO), ("lowpass_hz", FILTER_LOWPASS_HZ),
                                  ("gain_db", FILTER_GAIN_DB)):
            if not _is_number(entry[name]) or not low <= entry[name] <= high:
                findings.append(Finding("bad-field", here, f"{name} must be a number in {low}..{high}"))


def _names(items: Any, low: int, high: int, what: str, duplicate: str, where: str,
           findings: list[Finding]) -> None:
    if not isinstance(items, list) or not low <= len(items) <= high:
        findings.append(Finding("bad-field", where, f"{what} must be a list of {low}..{high} names"))
        return
    seen: set[str] = set()
    for name in items:
        if not _identifier(name):
            findings.append(Finding("bad-field", where, f"{what} entry must be an identifier"))
        elif name in seen:
            findings.append(Finding(duplicate, where, f"'{name}' is listed twice"))
        else:
            seen.add(name)


def validate_pack_document(doc: Any, voices_doc: Any) -> list[Finding]:
    """pack.json on its own, plus every reference into voices.json."""
    findings: list[Finding] = []
    if not _keys(doc, _PACK_KEYS, "pack.json", findings):
        return findings
    if doc["schema"] != PACK_SCHEMA:
        findings.append(Finding("bad-schema", "pack.json", f"schema must be '{PACK_SCHEMA}'"))
    if not _identifier(doc["pack_id"]):
        findings.append(Finding("bad-field", "pack.json", "pack_id must be an identifier"))
    if not _is_int(doc["revision"]) or doc["revision"] < 1:
        findings.append(Finding("bad-field", "pack.json", "revision must be an integer from 1"))
    if doc["sample_rate"] != SAMPLE_RATE or not _is_int(doc["sample_rate"]):
        findings.append(Finding("bad-field", "pack.json", f"sample_rate must be {SAMPLE_RATE}"))
    if doc["loudness_meter"] != LOUDNESS_METER:
        findings.append(Finding("bad-field", "pack.json", f"loudness_meter must be '{LOUDNESS_METER}'"))
    _number_in(doc, "loudness_ref_lufs", -70.0, 0.0, findings)
    _number_in(doc, "loudness_tolerance_lu", 0.01, 3.0, findings)
    _number_in(doc, "peak_ceiling_dbfs", -30.0, -0.1, findings)
    max_ms = doc["max_clip_ms"]
    if not _is_int(max_ms) or not 1 <= max_ms <= voice_perf.MAX_DURATION_MS:
        findings.append(Finding("bad-field", "pack.json", f"max_clip_ms must be 1..{voice_perf.MAX_DURATION_MS}"))
        max_ms = 0
    limit = doc["resident_limit_bytes"]
    if not _is_int(limit) or not 1 <= limit <= MAX_RESIDENT_LIMIT_BYTES:
        findings.append(Finding("bad-field", "pack.json",
                                f"resident_limit_bytes must be 1..{MAX_RESIDENT_LIMIT_BYTES}"))
    elif max_ms and limit < max_ms * BYTES_PER_MS + voice_perf.MAX_RESIDENT_BYTES + CLIP_OBJECT_BYTES:
        least = max_ms * BYTES_PER_MS + voice_perf.MAX_RESIDENT_BYTES + CLIP_OBJECT_BYTES
        findings.append(Finding("limit-too-small", "pack.json",
                                f"resident_limit_bytes {limit} cannot hold one clip of max_clip_ms "
                                f"({least} bytes: decoded samples, the most memory a performance "
                                f"can hold, and the object that carries them)"))
    locales = doc["locales"]
    if not isinstance(locales, list) or not 1 <= len(locales) <= 32 \
            or not all(isinstance(item, str) and LOCALE_ID.fullmatch(item) for item in locales) \
            or len(set(locales)) != len(locales):
        findings.append(Finding("bad-field", "pack.json", "locales must be 1..32 distinct locale ids"))
    voice_table = _voice_table(voices_doc)
    clips = doc["clips"]
    if not isinstance(clips, list) or not 1 <= len(clips) <= MAX_CLIPS:
        findings.append(Finding("bad-field", "pack.json", f"clips must be a list of 1..{MAX_CLIPS}"))
        return findings
    ids: set[str] = set()
    takes: set[tuple[Any, str, Any, int]] = set()
    for number, clip in enumerate(clips):
        where = f"clips[{number}]"
        if not _keys(clip, _CLIP_KEYS, where, findings):
            continue
        _check_clip(clip, where, doc, voice_table, ids, takes, findings)
    return findings


def _number_in(doc: dict[str, Any], name: str, low: float, high: float, findings: list[Finding]) -> None:
    if not _is_number(doc[name]) or not low <= doc[name] <= high:
        findings.append(Finding("bad-field", "pack.json", f"{name} must be a number in {low}..{high}"))


def _voice_table(voices_doc: Any) -> dict[str, dict[str, Any]]:
    if validate_voice_set(voices_doc):
        return {}
    return {voice["id"]: voice for voice in voices_doc["voices"]}


def _check_clip(clip: dict[str, Any], where: str, doc: dict[str, Any],
                voices: dict[str, dict[str, Any]], ids: set[str], takes: set[tuple[Any, str, Any, int]],
                findings: list[Finding]) -> None:
    clip_id = clip["id"]
    if not isinstance(clip_id, str) or not valid_clip_id(clip_id):
        findings.append(Finding("bad-field", where, "id must be lower-case letters, digits and _, and not a Windows device name"))
        return
    where = f"clip '{clip_id}'"
    if clip_id in ids:
        findings.append(Finding("duplicate-id", where, "id is used by an earlier clip"))
    ids.add(clip_id)
    voice_key = clip["voice"] if isinstance(clip["voice"], str) else None
    mask_key = clip["mask"] if isinstance(clip["mask"], str) else None
    if not isinstance(clip["line"], str) or not valid_clip_id(clip["line"]) \
            or not _is_int(clip["take"]) or not 0 <= clip["take"] <= 255:
        findings.append(Finding("bad-field", where, "line must be an id and take 0..255"))
    elif (voice_key, clip["line"], mask_key, clip["take"]) in takes:
        findings.append(Finding("duplicate-take", where,
                                f"voice '{voice_key}' line '{clip['line']}' take {clip['take']} is listed twice in one mask"))
    else:
        takes.add((voice_key, clip["line"], mask_key, clip["take"]))
    for name in ("kind", "feeling"):
        if not _identifier(clip[name]):
            findings.append(Finding("bad-field", where, f"{name} must be an identifier"))
    if clip["mask"] is not None and not _identifier(clip["mask"]):
        findings.append(Finding("bad-field", where, "mask must be an identifier or null"))
    voice = voices.get(clip["voice"]) if isinstance(clip["voice"], str) else None
    if voices and voice is None:
        findings.append(Finding("unknown-voice", where, f"voice {clip['voice']!r} is not in voices.json"))
    elif voice is not None and clip["mask"] is not None and clip["mask"] not in voice["masks"]:
        findings.append(Finding("unknown-mask", where, f"mask {clip['mask']!r} is not declared for the voice"))
    frames = clip["frames"]
    max_ms = doc["max_clip_ms"]
    if not _is_int(frames) or frames < 1:
        findings.append(Finding("bad-field", where, "frames must be a positive integer"))
    elif _is_int(max_ms) and frames * 1000 > max_ms * SAMPLE_RATE:
        findings.append(Finding("clip-too-long", where, f"{frames} frames is longer than max_clip_ms {max_ms}"))
    for name in ("audio_sha256", "perf_sha256"):
        if not isinstance(clip[name], str) or not SHA256.fullmatch(clip[name]):
            findings.append(Finding("bad-field", where, f"{name} must be 64 lower-case hex digits"))
    if not _is_number(clip["loudness_lufs"]) or not _is_number(clip["peak_dbfs"]):
        findings.append(Finding("bad-field", where, "loudness_lufs and peak_dbfs must be numbers"))
        return
    ref, tolerance = doc["loudness_ref_lufs"], doc["loudness_tolerance_lu"]
    if _is_number(ref) and _is_number(tolerance) and abs(clip["loudness_lufs"] - ref) > tolerance:
        findings.append(Finding("loudness-off", where,
                                f"{clip['loudness_lufs']:.2f} LUFS is {abs(clip['loudness_lufs'] - ref):.2f} LU "
                                f"from the reference {ref} (tolerance {tolerance})"))
    ceiling = doc["peak_ceiling_dbfs"]
    if _is_number(ceiling) and clip["peak_dbfs"] > ceiling:
        findings.append(Finding("peak-too-high", where,
                                f"peak {clip['peak_dbfs']:.2f} dBFS is above the ceiling {ceiling}"))


def sha256_hex(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def validate_pack_dir(root: Path, decode: bool = False) -> list[Finding]:
    """The whole folder. Reports every problem found, not only the first."""
    findings: list[Finding] = []
    try:
        pack = load_json(root / "pack.json")
        voices = load_json(root / "voices.json")
    except (OSError, ValueError) as error:
        return [Finding("unreadable-json", "pack.json or voices.json", str(error))]
    findings += validate_voice_set(voices)
    findings += validate_pack_document(pack, voices)
    if not isinstance(pack, dict) or not isinstance(pack.get("clips"), list) or not isinstance(voices, dict):
        return findings
    voice_table = _voice_table(voices)
    locales = pack.get("locales") if isinstance(pack.get("locales"), list) else []
    captions = _load_captions(root, [item for item in locales if isinstance(item, str)], findings)
    expected_files = {"lines/" + name for clip in pack["clips"] if isinstance(clip, dict)
                      and isinstance(clip.get("id"), str) and valid_clip_id(clip["id"])
                      for name in (f"{clip['id']}.flac", f"{clip['id']}.perf")}
    for clip in pack["clips"]:
        if isinstance(clip, dict) and isinstance(clip.get("id"), str) and valid_clip_id(clip["id"]):
            _check_clip_files(root, pack, clip, voice_table, captions, decode, findings)
    lines = root / "lines"
    if lines.is_dir():
        for path in sorted(lines.iterdir()):
            if f"lines/{path.name}" not in expected_files:
                findings.append(Finding("stray-file", f"lines/{path.name}", "no clip in pack.json uses this file"))
    return findings


def _load_captions(root: Path, locales: list[str], findings: list[Finding]) -> dict[str, dict[str, str]]:
    tables: dict[str, dict[str, str]] = {}
    for locale in locales:
        where = f"text/{locale}.json"
        try:
            doc = load_json(root / where)
        except (OSError, ValueError) as error:
            findings.append(Finding("missing-text", where, f"could not read the caption table: {error}"))
            continue
        strings = doc.get("strings") if isinstance(doc, dict) else None
        if not isinstance(doc, dict) or doc.get("schema") != LOCALE_SCHEMA or doc.get("locale") != locale \
                or not isinstance(strings, dict):
            findings.append(Finding("bad-text", where, f"must be a {LOCALE_SCHEMA} table for '{locale}'"))
            continue
        for key, text in strings.items():
            if not isinstance(text, str) or not text or len(text.encode("utf-8")) > MAX_CAPTION_BYTES:
                findings.append(Finding("bad-text", where,
                                        f"caption '{key}' must be 1..{MAX_CAPTION_BYTES} bytes of text"))
        tables[locale] = {key: text for key, text in strings.items() if isinstance(text, str)}
    text_dir = root / "text"
    if text_dir.is_dir():
        for path in sorted(text_dir.iterdir()):
            if path.name not in {f"{locale}.json" for locale in locales}:
                findings.append(Finding("stray-file", f"text/{path.name}", "locale is not listed in pack.json"))
    return tables


def _check_clip_files(root: Path, pack: dict[str, Any], clip: dict[str, Any],
                      voices: dict[str, dict[str, Any]], captions: dict[str, dict[str, str]],
                      decode: bool, findings: list[Finding]) -> None:
    clip_id = clip["id"]
    where = f"clip '{clip_id}'"
    audio_rel, perf_rel = clip_paths(clip_id)
    blobs: dict[str, bytes] = {}
    for rel, field in ((audio_rel, "audio_sha256"), (perf_rel, "perf_sha256")):
        try:
            blobs[rel] = (root / rel).read_bytes()
        except OSError:
            findings.append(Finding("missing-file", rel, "listed clip has no such file"))
            continue
        if isinstance(clip.get(field), str) and sha256_hex(blobs[rel]) != clip[field]:
            findings.append(Finding("hash-mismatch", rel, f"sha256 differs from {field} in pack.json"))
    frames = clip.get("frames") if _is_int(clip.get("frames")) else None
    pcm = None
    if audio_rel in blobs:
        pcm = _check_audio(blobs[audio_rel], where, clip, pack, frames, decode, findings)
    if perf_rel in blobs:
        perf = _check_performance(blobs[perf_rel], where, clip, voices, captions, frames, findings)
        if perf is not None and pcm is not None:
            findings += caption_timing_findings(perf, pcm, where)


def last_audible_ms(pcm: np.ndarray) -> float | None:
    """When the last sample at or above LAST_AUDIBLE_DB re the peak ends, in ms; None for silence."""
    magnitude = np.abs(pcm.astype(np.int32))
    peak = int(magnitude.max()) if magnitude.size else 0
    if peak == 0:
        return None
    loud = np.nonzero(magnitude >= peak * 10 ** (LAST_AUDIBLE_DB / 20))[0]
    return (int(loud[-1]) + 1) * 1000.0 / SAMPLE_RATE


def caption_timing_findings(perf: dict[str, Any], pcm: np.ndarray, where: str) -> list[Finding]:
    """The caption and word rules that need the audio: the words end when the voice does."""
    audible = last_audible_ms(pcm)
    if audible is None or not perf["words"]:
        return []
    findings = []
    word_end = perf["words"][-1]["end_ms"]
    if word_end - audible > WORD_LATE_MS:
        findings.append(Finding("word-after-voice", where,
                                f"the last word ends at {word_end} ms, {word_end - audible:.0f} ms after the voice stops "
                                f"(at most {WORD_LATE_MS})"))
    caption_end = perf["subtitle"]["end_ms"]
    if audible - caption_end > CAPTION_EARLY_MS:
        findings.append(Finding("caption-ends-early", where,
                                f"the caption ends at {caption_end} ms, {audible - caption_end:.0f} ms before the voice "
                                f"stops (at most {CAPTION_EARLY_MS})"))
    if perf["duration_ms"] - audible > DEAD_TAIL_MS:
        findings.append(Finding("dead-tail", where,
                                f"{perf['duration_ms'] - audible:.0f} ms of silence after the voice (at most {DEAD_TAIL_MS})"))
    return findings


def _check_audio(data: bytes, where: str, clip: dict[str, Any], pack: dict[str, Any],
                 frames: int | None, decode: bool, findings: list[Finding]) -> np.ndarray | None:
    """Checks the audio file; returns the decoded samples when `decode` is set and they decoded."""
    try:
        info = flac_codec.read_streaminfo(data)
    except flac_codec.FlacError as error:
        findings.append(Finding("bad-audio", where, str(error)))
        return None
    if (info.sample_rate, info.channels, info.bits) != (SAMPLE_RATE, 1, 16):
        findings.append(Finding("bad-audio", where, "audio must be mono, 16 bit, 48 kHz"))
    if frames is not None and info.samples != frames:
        findings.append(Finding("frames-mismatch", where,
                                f"FLAC header holds {info.samples} frames, pack.json says {frames}"))
    if not decode:
        return None
    try:
        pcm, _ = flac_codec.decode(data)
    except flac_codec.FlacError as error:
        findings.append(Finding("decode-failed", where, str(error)))
        return None
    measured = voice_loudness.integrated_lufs(pcm)
    if _is_number(clip.get("loudness_lufs")) and abs(measured - clip["loudness_lufs"]) > LOUDNESS_RECHECK_LU:
        findings.append(Finding("loudness-measure", where,
                                f"decoded clip measures {measured:.2f} LUFS, pack.json says {clip['loudness_lufs']:.2f}"))
    ref, tolerance = pack.get("loudness_ref_lufs"), pack.get("loudness_tolerance_lu")
    if _is_number(ref) and _is_number(tolerance) and abs(measured - ref) > tolerance:
        findings.append(Finding("loudness-off", where, f"decoded clip measures {measured:.2f} LUFS, reference {ref}"))
    if int(abs(pcm.astype("int32")).max()) >= 32767:
        findings.append(Finding("clipped", where, "a sample reaches full scale"))
    return pcm


def _check_performance(data: bytes, where: str, clip: dict[str, Any], voices: dict[str, dict[str, Any]],
                       captions: dict[str, dict[str, str]], frames: int | None,
                       findings: list[Finding]) -> dict[str, Any] | None:
    try:
        perf = voice_perf.from_bytes(data)
    except voice_perf.PerfError as error:
        findings.append(Finding("bad-performance", where, str(error)))
        return None
    if perf["words"] and perf["subtitle"]["end_ms"] < perf["words"][-1]["end_ms"]:
        findings.append(Finding("caption-before-words", where,
                                f"the caption ends at {perf['subtitle']['end_ms']} ms, before the last word "
                                f"({perf['words'][-1]['end_ms']} ms)"))
    if frames is not None and perf["duration_ms"] != (frames * 1000 + SAMPLE_RATE // 2) // SAMPLE_RATE:
        findings.append(Finding("duration-mismatch", where,
                                f"performance says {perf['duration_ms']} ms, the audio is {frames} frames"))
    for name in ("voice", "mask", "feeling"):
        if perf[name] != clip.get(name):
            findings.append(Finding("performance-mismatch", where,
                                    f"{name} is {perf[name]!r} in the performance and {clip.get(name)!r} in pack.json"))
    voice = voices.get(clip.get("voice")) if isinstance(clip.get("voice"), str) else None
    if voice is not None:
        have = [channel["name"] for channel in perf["channels"]]
        for name in voice["channels"]:
            if name not in have:
                findings.append(Finding("missing-channel", where, f"performance has no '{name}' channel"))
        for name in have:
            if name not in voice["channels"]:
                findings.append(Finding("extra-channel", where, f"performance has a '{name}' channel the voice does not declare"))
    for locale, table in captions.items():
        if perf["text_key"] not in table:
            findings.append(Finding("missing-text", where, f"caption '{perf['text_key']}' is missing in {locale}"))
    return perf


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("pack", type=Path)
    parser.add_argument("--decode", action="store_true", help="decode and measure every clip")
    parser.add_argument("--json", action="store_true", help="print findings as JSON")
    args = parser.parse_args(argv)
    findings = validate_pack_dir(args.pack, args.decode)
    if args.json:
        print(json.dumps({"valid": not findings,
                          "findings": [{"code": f.code, "where": f.where, "message": f.message}
                                       for f in findings]}, indent=1))
    else:
        for finding in findings:
            print(finding)
        print("valid" if not findings else f"{len(findings)} problems")
    return 0 if not findings else 1


if __name__ == "__main__":
    raise SystemExit(main())
