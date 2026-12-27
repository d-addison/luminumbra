#!/usr/bin/env python3
"""Performance data of one voice clip: the checked model and its binary file (.perf).

The model (`luminumbra.voice_performance.v1`) holds integers only, so a file written
from it reads back to the same model. The byte layout is in docs/audio-voice-packs.md
and is read in C++ by src/luminumbra_client/audio/VoicePerformance.cpp; both readers
refuse a file that breaks a limit below before they allocate for it.

    voice_perf.py pack   MODEL.json OUT.perf
    voice_perf.py unpack IN.perf    OUT.json
"""

from __future__ import annotations

import argparse
import json
import re
import struct
import sys
from pathlib import Path
from typing import Any, Sequence

SCHEMA = "luminumbra.voice_performance.v1"
MAGIC = b"LVPF"
VERSION = 1
HEADER = struct.Struct("<4sHHIhHBBHHHHIIHHHHHHH")
HEADER_SIZE = 48
NONE_INDEX = 0xFFFF

# Limits shared by the writer, both readers and the validator.
MAX_FILE_BYTES = 262144
# What a parsed file and the object around it can hold in the client (worst legal file ~0.5 MiB).
MAX_RESIDENT_BYTES = 1 << 20
MAX_DURATION_MS = 60000
MAX_STRINGS = 64
MAX_STRING_BYTES = 64
MAX_CHANNELS = 16
MAX_KEYS_PER_CHANNEL = 2048
MAX_EVENTS = 1024
MAX_WORDS = 512
MAX_CONTOUR_SAMPLES = 4096
MAX_PERMILLE = 1000

IDENTIFIER = re.compile(r"[A-Za-z][A-Za-z0-9_.-]{0,63}")
TEXT_KEY = re.compile(r"[a-z][a-z0-9_]*(?:\.[a-z0-9_]+)*")

_TOP_KEYS = {"schema", "duration_ms", "gain_cdb", "level_pct", "distance_dm", "voice", "mask",
             "feeling", "text_key", "subtitle", "channels", "events", "words", "contour"}
_CONTOUR_KEYS = {"hop_ms", "pitch_cst", "loudness_cdb"}


class PerfError(ValueError):
    """The model or the file breaks a rule; the message names the field."""


def _is_int(value: Any) -> bool:
    return isinstance(value, int) and not isinstance(value, bool)


def _in_range(value: Any, low: int, high: int) -> bool:
    return _is_int(value) and low <= value <= high


def _exact_keys(owner: Any, keys: set[str], where: str, problems: list[str]) -> bool:
    if not isinstance(owner, dict):
        problems.append(f"{where}: must be an object")
        return False
    for missing in sorted(keys - owner.keys()):
        problems.append(f"{where}: missing field '{missing}'")
    for extra in sorted(owner.keys() - keys):
        problems.append(f"{where}: unknown field '{extra}'")
    return keys <= owner.keys() and owner.keys() <= keys


def _check_span(start: Any, end: Any, duration: int, where: str, problems: list[str]) -> None:
    if not _in_range(start, 0, MAX_DURATION_MS) or not _in_range(end, 0, MAX_DURATION_MS):
        problems.append(f"{where}: start and end must be integer milliseconds")
        return
    if start > end:
        problems.append(f"{where}: ends before it starts")
    if end > duration:
        problems.append(f"{where}: time {end} ms is past the clip end ({duration} ms)")


def validate_performance(model: Any) -> list[str]:
    """Every rule the file format and the player rely on; empty means the model is sound."""
    problems: list[str] = []
    if not _exact_keys(model, _TOP_KEYS, "performance", problems):
        return problems
    if model["schema"] != SCHEMA:
        problems.append(f"performance: schema must be '{SCHEMA}'")
    duration = model["duration_ms"]
    if not _in_range(duration, 1, MAX_DURATION_MS):
        problems.append(f"duration_ms: must be 1..{MAX_DURATION_MS}")
        return problems
    if not _in_range(model["gain_cdb"], -32768, 32767):
        problems.append("gain_cdb: must fit a signed 16 bit value")
    if not _in_range(model["level_pct"], 0, 100):
        problems.append("level_pct: must be 0..100")
    if not _in_range(model["distance_dm"], 0, 65535):
        problems.append("distance_dm: must be 0..65535")
    for name in ("voice", "feeling"):
        if not isinstance(model[name], str) or not IDENTIFIER.fullmatch(model[name]):
            problems.append(f"{name}: must be an identifier")
    if model["mask"] is not None and (not isinstance(model["mask"], str) or not IDENTIFIER.fullmatch(model["mask"])):
        problems.append("mask: must be an identifier or null")
    if not isinstance(model["text_key"], str) or not TEXT_KEY.fullmatch(model["text_key"]) \
            or len(model["text_key"]) > MAX_STRING_BYTES:
        problems.append("text_key: must be a lower-case locale key")

    subtitle = model["subtitle"]
    if _exact_keys(subtitle, {"start_ms", "end_ms"}, "subtitle", problems):
        _check_span(subtitle["start_ms"], subtitle["end_ms"], duration, "subtitle", problems)

    channels = model["channels"]
    if not isinstance(channels, list) or len(channels) > MAX_CHANNELS:
        problems.append(f"channels: must be a list of at most {MAX_CHANNELS}")
    else:
        seen: set[str] = set()
        for number, channel in enumerate(channels):
            where = f"channels[{number}]"
            if not _exact_keys(channel, {"name", "keys"}, where, problems):
                continue
            name = channel["name"]
            if not isinstance(name, str) or not IDENTIFIER.fullmatch(name):
                problems.append(f"{where}: name must be an identifier")
            elif name in seen:
                problems.append(f"{where}: duplicate channel '{name}'")
            else:
                seen.add(name)
            _check_keys(channel["keys"], duration, where, problems)

    _check_list(model["events"], MAX_EVENTS, "events", problems,
                lambda item, where: _check_event(item, duration, where, problems))
    _check_list(model["words"], MAX_WORDS, "words", problems,
                lambda item, where: _check_word(item, duration, where, problems))
    for field in ("events", "words"):
        if isinstance(model[field], list):
            _check_ordered(model[field], field, problems)

    if model["contour"] is not None:
        _check_contour(model["contour"], duration, problems)

    if not problems:
        if len(_string_table(model)) > MAX_STRINGS:
            problems.append(f"too many distinct strings (limit {MAX_STRINGS})")
    return problems


def _check_list(items: Any, limit: int, where: str, problems: list[str], check: Any) -> None:
    if not isinstance(items, list) or len(items) > limit:
        problems.append(f"{where}: must be a list of at most {limit}")
        return
    for number, item in enumerate(items):
        check(item, f"{where}[{number}]")


def _check_keys(keys: Any, duration: int, where: str, problems: list[str]) -> None:
    if not isinstance(keys, list) or not 1 <= len(keys) <= MAX_KEYS_PER_CHANNEL:
        problems.append(f"{where}: needs 1..{MAX_KEYS_PER_CHANNEL} keys")
        return
    previous = -1
    for number, key in enumerate(keys):
        if not isinstance(key, list) or len(key) != 2 or not _in_range(key[0], 0, MAX_DURATION_MS) \
                or not _in_range(key[1], 0, MAX_PERMILLE):
            problems.append(f"{where}.keys[{number}]: must be [time ms, value 0..{MAX_PERMILLE}]")
            return
        if key[0] > duration:
            problems.append(f"{where}.keys[{number}]: time {key[0]} ms is past the clip end ({duration} ms)")
        if key[0] <= previous:
            problems.append(f"{where}.keys[{number}]: times must increase")
        previous = key[0]


def _check_event(item: Any, duration: int, where: str, problems: list[str]) -> None:
    if not _exact_keys(item, {"start_ms", "end_ms", "source", "style"}, where, problems):
        return
    _check_span(item["start_ms"], item["end_ms"], duration, where, problems)
    if not isinstance(item["source"], str) or not IDENTIFIER.fullmatch(item["source"]):
        problems.append(f"{where}: source must be an identifier")
    if item["style"] is not None and (not isinstance(item["style"], str) or not IDENTIFIER.fullmatch(item["style"])):
        problems.append(f"{where}: style must be an identifier or null")


def _check_word(item: Any, duration: int, where: str, problems: list[str]) -> None:
    if not _exact_keys(item, {"index", "beat", "start_ms", "end_ms"}, where, problems):
        return
    if not _in_range(item["index"], 0, 65535) or not _in_range(item["beat"], 0, 65535):
        problems.append(f"{where}: index and beat must be 0..65535")
    _check_span(item["start_ms"], item["end_ms"], duration, where, problems)


def _check_ordered(items: list[Any], where: str, problems: list[str]) -> None:
    previous = -1
    for number, item in enumerate(items):
        if isinstance(item, dict) and _is_int(item.get("start_ms")):
            if item["start_ms"] < previous:
                problems.append(f"{where}[{number}]: must be ordered by start time")
            previous = item["start_ms"]


def _check_contour(contour: Any, duration: int, problems: list[str]) -> None:
    if not _exact_keys(contour, _CONTOUR_KEYS, "contour", problems):
        return
    hop = contour["hop_ms"]
    if not _in_range(hop, 1, 1000):
        problems.append("contour: hop_ms must be 1..1000")
        return
    series = []
    for name in ("pitch_cst", "loudness_cdb"):
        values = contour[name]
        if not isinstance(values, list) or not 1 <= len(values) <= MAX_CONTOUR_SAMPLES \
                or not all(_in_range(value, -32768, 32767) for value in values):
            problems.append(f"contour: {name} must be 1..{MAX_CONTOUR_SAMPLES} signed 16 bit values")
            return
        series.append(values)
    if len(series[0]) != len(series[1]):
        problems.append("contour: pitch_cst and loudness_cdb must have the same length")
    elif (len(series[0]) - 1) * hop > duration:
        problems.append(f"contour: last sample at {(len(series[0]) - 1) * hop} ms is past the clip end ({duration} ms)")


def _string_table(model: dict[str, Any]) -> list[str]:
    """Distinct strings in first-use order: voice, mask, feeling, text key, channels, event sources and styles."""
    table: list[str] = []

    def use(value: str | None) -> None:
        if value is not None and value not in table:
            table.append(value)

    use(model["voice"])
    use(model["mask"])
    use(model["feeling"])
    use(model["text_key"])
    for channel in model["channels"]:
        use(channel["name"])
    for event in model["events"]:
        use(event["source"])
        use(event["style"])
    return table


def to_bytes(model: dict[str, Any]) -> bytes:
    """Writes the model to the binary layout; refuses a model that breaks a rule."""
    problems = validate_performance(model)
    if problems:
        raise PerfError("; ".join(problems))
    table = _string_table(model)
    index = {text: number for number, text in enumerate(table)}

    def ref(value: str | None) -> int:
        return NONE_INDEX if value is None else index[value]

    contour = model["contour"]
    samples = 0 if contour is None else len(contour["pitch_cst"])
    out = bytearray(HEADER.pack(
        MAGIC, VERSION, 0, model["duration_ms"], model["gain_cdb"], model["distance_dm"],
        model["level_pct"], 0, ref(model["voice"]), ref(model["mask"]), ref(model["feeling"]),
        ref(model["text_key"]), model["subtitle"]["start_ms"], model["subtitle"]["end_ms"],
        0 if contour is None else contour["hop_ms"], len(table), len(model["channels"]),
        len(model["events"]), len(model["words"]), samples, 0))
    assert len(out) == HEADER_SIZE
    for text in table:
        encoded = text.encode("ascii")
        out += bytes([len(encoded)]) + encoded
    for channel in model["channels"]:
        out += struct.pack("<HH", index[channel["name"]], len(channel["keys"]))
        for time_ms, value in channel["keys"]:
            out += struct.pack("<IH", time_ms, value)
    for event in model["events"]:
        out += struct.pack("<IIHH", event["start_ms"], event["end_ms"], index[event["source"]],
                           ref(event["style"]))
    for word in model["words"]:
        out += struct.pack("<HHII", word["index"], word["beat"], word["start_ms"], word["end_ms"])
    if contour is not None:
        out += struct.pack(f"<{samples}h", *contour["pitch_cst"])
        out += struct.pack(f"<{samples}h", *contour["loudness_cdb"])
    if len(out) > MAX_FILE_BYTES:
        raise PerfError(f"file would be {len(out)} bytes (limit {MAX_FILE_BYTES})")
    return bytes(out)


class _Cursor:
    def __init__(self, data: bytes) -> None:
        self.data = data
        self.position = 0

    def take(self, size: int, what: str) -> bytes:
        if size < 0 or self.position + size > len(self.data):
            raise PerfError(f"file ends inside {what}")
        chunk = self.data[self.position:self.position + size]
        self.position += size
        return chunk

    def unpack(self, layout: struct.Struct | str, what: str) -> tuple[Any, ...]:
        layout = layout if isinstance(layout, struct.Struct) else struct.Struct(layout)
        return layout.unpack(self.take(layout.size, what))


def from_bytes(data: bytes) -> dict[str, Any]:
    """Reads a .perf file. Every count is checked against its limit and the bytes left before use."""
    if len(data) > MAX_FILE_BYTES:
        raise PerfError(f"file is {len(data)} bytes (limit {MAX_FILE_BYTES})")
    cursor = _Cursor(data)
    (magic, version, flags, duration, gain, distance, level, reserved_a, voice, mask, feeling,
     text_key, sub_start, sub_end, hop, n_strings, n_channels, n_events, n_words, n_samples,
     reserved_b) = cursor.unpack(HEADER, "the header")
    if magic != MAGIC:
        raise PerfError("not a performance file (bad magic)")
    if version != VERSION:
        raise PerfError(f"unsupported version {version}")
    if flags or reserved_a or reserved_b:
        raise PerfError("reserved header fields must be zero")
    for count, limit, what in ((n_strings, MAX_STRINGS, "strings"), (n_channels, MAX_CHANNELS, "channels"),
                               (n_events, MAX_EVENTS, "events"), (n_words, MAX_WORDS, "words"),
                               (n_samples, MAX_CONTOUR_SAMPLES, "contour samples")):
        if count > limit:
            raise PerfError(f"{what}: count {count} is over the limit {limit}")
    table: list[str] = []
    for _ in range(n_strings):
        (length,) = cursor.unpack("<B", "a string")
        if not 1 <= length <= MAX_STRING_BYTES:
            raise PerfError("string length out of range")
        try:
            table.append(cursor.take(length, "a string").decode("ascii"))
        except UnicodeDecodeError as error:
            raise PerfError("string is not ASCII") from error
    if len(set(table)) != len(table):
        raise PerfError("duplicate string in the string table")
    used: set[int] = set()

    def text(number: int, optional: bool = False) -> str | None:
        if number == NONE_INDEX and optional:
            return None
        if number >= len(table):
            raise PerfError(f"string index {number} is outside the table")
        used.add(number)
        return table[number]

    channels = []
    for _ in range(n_channels):
        name, key_count = cursor.unpack("<HH", "a channel")
        if key_count > MAX_KEYS_PER_CHANNEL:
            raise PerfError("channel has too many keys")
        raw = cursor.take(key_count * 6, "channel keys")
        keys = [list(item) for item in struct.iter_unpack("<IH", raw)]
        channels.append({"name": text(name), "keys": keys})
    events = []
    for start, end, source, style in struct.iter_unpack("<IIHH", cursor.take(n_events * 12, "events")):
        events.append({"start_ms": start, "end_ms": end, "source": text(source),
                       "style": text(style, optional=True)})
    words = [{"index": index, "beat": beat, "start_ms": start, "end_ms": end}
             for index, beat, start, end in struct.iter_unpack("<HHII", cursor.take(n_words * 12, "words"))]
    contour = None
    if n_samples:
        pitch = list(struct.unpack(f"<{n_samples}h", cursor.take(n_samples * 2, "the contour")))
        loudness = list(struct.unpack(f"<{n_samples}h", cursor.take(n_samples * 2, "the contour")))
        contour = {"hop_ms": hop, "pitch_cst": pitch, "loudness_cdb": loudness}
    elif hop:
        raise PerfError("contour hop is set but there are no contour samples")
    if cursor.position != len(data):
        raise PerfError(f"{len(data) - cursor.position} unread bytes after the last section")
    model = {
        "schema": SCHEMA, "duration_ms": duration, "gain_cdb": gain, "level_pct": level,
        "distance_dm": distance, "voice": text(voice), "mask": text(mask, optional=True),
        "feeling": text(feeling), "text_key": text(text_key),
        "subtitle": {"start_ms": sub_start, "end_ms": sub_end},
        "channels": channels, "events": events, "words": words, "contour": contour,
    }
    if used != set(range(len(table))):
        raise PerfError("the string table holds a string nothing refers to")
    problems = validate_performance(model)
    if problems:
        raise PerfError("; ".join(problems))
    return model


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("action", choices=("pack", "unpack"))
    parser.add_argument("source", type=Path)
    parser.add_argument("target", type=Path)
    args = parser.parse_args(argv)
    try:
        if args.action == "pack":
            args.target.write_bytes(to_bytes(json.loads(args.source.read_text(encoding="utf-8"))))
        else:
            text = json.dumps(from_bytes(args.source.read_bytes()), indent=1, sort_keys=True)
            args.target.write_text(text + "\n", encoding="utf-8")
    except (OSError, ValueError) as error:
        print(f"voice_perf: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
