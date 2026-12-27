#!/usr/bin/env python3
"""Export performed voice lines to a voice pack folder: FLAC audio, .perf files and the manifests.

    voice_export.py SOURCE_DIR OUT_DIR --pack-id ID [--locale en-US] [--revision 1] [--clamp]

SOURCE_DIR holds, per line, `<id>.wav` (mono, 16 bit, 48 kHz, already at the target
loudness) and `<id>.json` (schema `performed_line.v1`, written by the renderer). Audio is
not changed. Every clip is encoded to FLAC, decoded again and compared sample for sample,
measured with the engine's loudness meter, and its performance data is written to the
binary format and read back. The tool exits 1 when any clip breaks a pack rule.

Source ids may contain capitals; a pack id is the lower-cased source id, and two sources
that differ only by case are refused.

Times in the source that lie past the end of the audio are refused unless --clamp is
given. With --clamp an event or caption end is cut to the clip end, an event that starts
after the clip end is dropped, a channel key after the end is replaced by a key at the
end holding the interpolated value, and contour samples past the end are cut. The counts
are written to the report so a source that needs this can be fixed at its origin.
"""

from __future__ import annotations

import argparse
import json
import sys
import wave
from pathlib import Path
from typing import Any, Sequence

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
import flac_codec  # noqa: E402
import voice_loudness  # noqa: E402
import voice_pack  # noqa: E402
import voice_perf  # noqa: E402

SOURCE_SCHEMA = "performed_line.v1"
DEFAULT_REF_LUFS = -24.0
DEFAULT_TOLERANCE_LU = 0.3
DEFAULT_PEAK_CEILING_DBFS = -2.0
DEFAULT_MAX_CLIP_MS = 12000
DEFAULT_RESIDENT_LIMIT_BYTES = 24 * 1024 * 1024


class ExportError(ValueError):
    """A source file cannot become a clip."""


class Stats:
    """What the import changed, so the report can say it."""

    def __init__(self) -> None:
        self.clamped: dict[str, int] = {}
        self.max_rounding_error = 0.0  # in output units (ms, centi-units, permille), worst case

    def clamp(self, what: str) -> None:
        self.clamped[what] = self.clamped.get(what, 0) + 1

    def round(self, value: float, scale: float) -> int:
        scaled = value * scale
        result = int(round(scaled))
        self.max_rounding_error = max(self.max_rounding_error, abs(scaled - result))
        return result


def read_wav(path: Path) -> np.ndarray:
    with wave.open(str(path), mode="rb") as handle:
        if (handle.getnchannels(), handle.getsampwidth(), handle.getframerate()) != (1, 2, voice_pack.SAMPLE_RATE):
            raise ExportError(f"{path.name}: audio must be mono, 16 bit, 48 kHz")
        frames = handle.getnframes()
        raw = handle.readframes(frames)
    pcm = np.frombuffer(raw, dtype="<i2")
    if pcm.size != frames or frames == 0:
        raise ExportError(f"{path.name}: empty or truncated audio")
    return pcm.copy()


def _text(document: dict[str, Any], key: str) -> Any:
    if key not in document:
        raise ExportError(f"source has no '{key}'")
    return document[key]


def _span(start: float, end: float, duration: int, what: str, clamp: bool, stats: Stats) -> tuple[int, int] | None:
    first, last = stats.round(start, 1000), stats.round(end, 1000)
    if clamp and last > duration:
        stats.clamp(f"{what} end")
        last = duration
        if first > last:
            stats.clamp(f"{what} dropped")
            return None
    return first, last


def _channel_keys(points: list[list[float]], duration: int, clamp: bool, stats: Stats) -> list[list[int]]:
    keys = [[stats.round(time_s, 1000), stats.round(value, 1000)] for time_s, value in points]
    if not clamp or not keys or keys[-1][0] <= duration:
        return keys
    stats.clamp("channel key")
    kept = [key for key in keys if key[0] <= duration]
    after = keys[len(kept)]
    if kept and kept[-1][0] < duration:
        before = kept[-1]
        fraction = (duration - before[0]) / (after[0] - before[0])
        kept.append([duration, int(round(before[1] + fraction * (after[1] - before[1])))])
    elif not kept:
        kept.append([duration, after[1]])
    return kept


def import_performance(source: dict[str, Any], frames: int, text_key: str, clamp: bool,
                       stats: Stats) -> dict[str, Any]:
    """Maps one renderer line to the model of voice_perf. Quantises seconds to ms, level to percent."""
    if source.get("schema") != SOURCE_SCHEMA:
        raise ExportError(f"source schema is not '{SOURCE_SCHEMA}'")
    duration = (frames * 1000 + voice_pack.SAMPLE_RATE // 2) // voice_pack.SAMPLE_RATE
    subtitle = _text(source, "subtitle")
    caption = _span(subtitle["start_s"], subtitle["end_s"], duration, "caption", clamp, stats)
    if caption is None:
        raise ExportError("caption starts after the clip ends")
    events = []
    for event in _text(source, "events"):
        span = _span(event["start_s"], event["end_s"], duration, "event", clamp, stats)
        if span is not None:
            events.append({"start_ms": span[0], "end_ms": span[1], "source": event["source"],
                           "style": event["style"]})
    words = []
    for word in _text(source, "words"):
        span = _span(word["start_s"], word["end_s"], duration, "word", clamp, stats)
        if span is not None:
            words.append({"index": word["index"], "beat": word["beat"], "start_ms": span[0], "end_ms": span[1]})
    contour = None
    source_contour = source.get("contour")
    if source_contour:
        hop = source_contour["hop_ms"]
        if hop != int(hop) or hop < 1:
            raise ExportError("contour hop must be whole milliseconds")
        hop = int(hop)
        keep = len(source_contour["pitch_st"])
        if clamp:
            keep = min(keep, duration // hop + 1)
            if keep < len(source_contour["pitch_st"]):
                stats.clamp("contour")
        contour = {"hop_ms": hop,
                   "pitch_cst": [stats.round(v, 100) for v in source_contour["pitch_st"][:keep]],
                   "loudness_cdb": [stats.round(v, 100) for v in source_contour["loudness_db"][:keep]]}
    return {
        "schema": voice_perf.SCHEMA,
        "duration_ms": duration,
        "gain_cdb": stats.round(_text(source, "gain_db"), 100),
        "level_pct": stats.round(_text(source, "level"), 100),
        "distance_dm": stats.round(_text(source, "distance"), 10),
        "voice": _text(source, "voice"),
        "mask": source.get("mask"),
        "feeling": _text(source, "feeling"),
        "text_key": text_key,
        "subtitle": {"start_ms": caption[0], "end_ms": caption[1]},
        "channels": [{"name": name, "keys": _channel_keys(points, duration, clamp, stats)}
                     for name, points in _text(source, "mouth").items()],
        "events": events,
        "words": words,
        "contour": contour,
    }


def _write_json(path: Path, document: Any) -> None:
    path.write_text(json.dumps(document, indent=1, ensure_ascii=False) + "\n", encoding="utf-8")


def export_pack(source_dir: Path, out_dir: Path, pack_id: str, locale: str = "en-US", revision: int = 1,
                clamp: bool = False, ref_lufs: float = DEFAULT_REF_LUFS,
                tolerance_lu: float = DEFAULT_TOLERANCE_LU,
                peak_ceiling_dbfs: float = DEFAULT_PEAK_CEILING_DBFS,
                resident_limit_bytes: int = DEFAULT_RESIDENT_LIMIT_BYTES) -> dict[str, Any]:
    """Writes the pack and returns the report. The caller reads report['problems'].

    A run that stops with an error removes the files it wrote, so no half pack is left behind.
    """
    written: list[Path] = []
    try:
        return _export(source_dir, out_dir, pack_id, locale, revision, clamp, ref_lufs, tolerance_lu,
                       peak_ceiling_dbfs, resident_limit_bytes, written)
    except BaseException:
        for path in reversed(written):
            try:
                path.rmdir() if path.is_dir() else path.unlink(missing_ok=True)
            except OSError:
                pass
        raise


def _export(source_dir: Path, out_dir: Path, pack_id: str, locale: str, revision: int, clamp: bool,
            ref_lufs: float, tolerance_lu: float, peak_ceiling_dbfs: float, resident_limit_bytes: int,
            written: list[Path]) -> dict[str, Any]:
    """The export; every file or folder it makes is added to `written` first."""
    sources = sorted(source_dir.glob("*.json"))
    if not sources:
        raise ExportError(f"no source lines in {source_dir}")
    if out_dir.exists() and any(out_dir.iterdir()):
        raise ExportError(f"{out_dir} is not empty")
    if not out_dir.exists():
        written.append(out_dir)
    for folder in (out_dir / "lines", out_dir / "text"):
        if not folder.exists():
            written.append(folder)
            folder.mkdir(parents=True)
    stats = Stats()
    clips: list[dict[str, Any]] = []
    captions: dict[str, str] = {}
    voices: dict[str, dict[str, list[str]]] = {}
    rejected: list[dict[str, str]] = []
    timing: list[voice_pack.Finding] = []
    taken: dict[str, str] = {}
    totals = {"wav_bytes": 0, "flac_bytes": 0, "perf_bytes": 0, "seconds": 0.0}
    errors: list[float] = []
    for path in sources:
        source_id = path.stem
        clip_id = source_id.lower()  # pack ids are lower case; files stay unambiguous on any file system
        try:
            source = voice_pack.load_json(path)
            if not isinstance(source, dict):
                raise ExportError("source is not a JSON object")
            if source.get("id") != source_id:
                raise ExportError("source id does not match its file name")
            if not voice_pack.valid_clip_id(clip_id):
                raise ExportError("not a usable clip id (lower-case letters, digits and _, not a Windows device name)")
            if clip_id in taken:
                raise ExportError(f"id collides with '{taken[clip_id]}' once lower-cased")
            pcm = read_wav(path.with_suffix(".wav"))
            model = import_performance(source, int(pcm.size), f"speech.{clip_id}", clamp, stats)
            perf = voice_perf.to_bytes(model)
            if voice_perf.from_bytes(perf) != model:
                raise ExportError("performance did not read back identically")
            kind, caption_text = source["kind"], source["subtitle"]["text"]
            if not isinstance(kind, str) or not isinstance(caption_text, str):
                raise ExportError("kind and caption text must be strings")
            flac = flac_codec.encode(pcm)
            decoded, rate = flac_codec.decode(flac)
            if rate != voice_pack.SAMPLE_RATE or not np.array_equal(decoded, pcm):
                raise ExportError("FLAC did not decode to the same samples")
        except (ExportError, voice_perf.PerfError, flac_codec.FlacError, KeyError, TypeError, AttributeError,
                IndexError, OSError, EOFError, ValueError, wave.Error) as error:
            # A source of an odd shape (a null list, a number for a time, a missing key) is a rejected
            # line, not a crash that loses the run.
            reason = f"source has no {error}" if isinstance(error, KeyError) else \
                f"{type(error).__name__}: {error}" if isinstance(error, (TypeError, AttributeError, IndexError)) else str(error)
            rejected.append({"id": source_id, "reason": reason})
            continue
        timing += voice_pack.caption_timing_findings(model, decoded, f"clip '{clip_id}'")
        loudness = voice_loudness.integrated_lufs(decoded)
        peak = voice_loudness.sample_peak_dbfs(decoded)
        errors.append(loudness - ref_lufs)
        taken[clip_id] = source_id
        audio_path, perf_path = voice_pack.clip_paths(clip_id)
        written += [out_dir / audio_path, out_dir / perf_path]
        (out_dir / audio_path).write_bytes(flac)
        (out_dir / perf_path).write_bytes(perf)
        totals["wav_bytes"] += int(pcm.nbytes) + 44
        totals["flac_bytes"] += len(flac)
        totals["perf_bytes"] += len(perf)
        totals["seconds"] += pcm.size / voice_pack.SAMPLE_RATE
        voice = voices.setdefault(model["voice"], {"channels": [], "masks": []})
        for channel in model["channels"]:
            if channel["name"] not in voice["channels"]:
                voice["channels"].append(channel["name"])
        if model["mask"] is not None and model["mask"] not in voice["masks"]:
            voice["masks"].append(model["mask"])
        captions[model["text_key"]] = caption_text
        clips.append({
            "id": clip_id, "line": clip_id, "take": 0, "kind": kind, "voice": model["voice"],
            "mask": model["mask"], "feeling": model["feeling"], "frames": int(pcm.size),
            "audio_sha256": voice_pack.sha256_hex(flac), "perf_sha256": voice_pack.sha256_hex(perf),
            "loudness_lufs": round(loudness, 3), "peak_dbfs": round(peak, 3)})
    if clips:  # Nothing exported means no manifests: an empty pack must not look like a pack.
        written += [out_dir / "voices.json", out_dir / "text" / f"{locale}.json", out_dir / "pack.json"]
        _write_json(out_dir / "voices.json", {
            "schema": voice_pack.VOICES_SCHEMA,
            "voices": [{"id": name, "channels": voices[name]["channels"], "masks": sorted(voices[name]["masks"])}
                       for name in sorted(voices)]})
        _write_json(out_dir / "text" / f"{locale}.json", {
            "schema": voice_pack.LOCALE_SCHEMA, "locale": locale, "display_name": locale, "direction": "ltr",
            "fallback": None, "strings": dict(sorted(captions.items()))})
        _write_json(out_dir / "pack.json", {
            "schema": voice_pack.PACK_SCHEMA, "pack_id": pack_id, "revision": revision,
            "sample_rate": voice_pack.SAMPLE_RATE, "loudness_meter": voice_pack.LOUDNESS_METER,
            "loudness_ref_lufs": ref_lufs, "loudness_tolerance_lu": tolerance_lu,
            "peak_ceiling_dbfs": peak_ceiling_dbfs, "max_clip_ms": DEFAULT_MAX_CLIP_MS,
            "resident_limit_bytes": resident_limit_bytes, "locales": [locale], "clips": clips})
    else:  # The folders this run made are empty.
        for path in reversed(written):
            path.rmdir()
        written.clear()
    problems = [f"rejected {item['id']}: {item['reason']}" for item in rejected]
    problems += [str(finding) for finding in timing]
    if clips:
        problems += [str(finding) for finding in voice_pack.validate_pack_dir(out_dir)]
    absolute = [abs(value) for value in errors]
    return {
        "source_lines": len(sources), "clips_written": len(clips), "rejected": rejected,
        "seconds": round(totals["seconds"], 3), "wav_bytes": totals["wav_bytes"],
        "flac_bytes": totals["flac_bytes"], "perf_bytes": totals["perf_bytes"],
        "flac_over_wav": round(totals["flac_bytes"] / totals["wav_bytes"], 4) if totals["wav_bytes"] else None,
        "loudness_error_lu": {"max_abs": round(max(absolute), 4) if absolute else None,
                              "mean": round(float(np.mean(errors)), 4) if errors else None},
        "clamped": dict(sorted(stats.clamped.items())),
        "max_rounding_error_units": stats.max_rounding_error,
        "problems": problems,
    }


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("source", type=Path)
    parser.add_argument("out", type=Path)
    parser.add_argument("--pack-id", required=True)
    parser.add_argument("--locale", default="en-US")
    parser.add_argument("--revision", type=int, default=1)
    parser.add_argument("--clamp", action="store_true", help="cut times past the clip end (see above)")
    parser.add_argument("--report", type=Path, help="write the report as JSON")
    args = parser.parse_args(argv)
    try:
        report = export_pack(args.source, args.out, args.pack_id, args.locale, args.revision, args.clamp)
    except (ExportError, OSError) as error:
        print(f"voice_export: {error}", file=sys.stderr)
        return 1
    if args.report:
        _write_json(args.report, report)
    summary = {key: value for key, value in report.items() if key not in ("problems", "rejected")}
    print(json.dumps(summary, indent=1))
    for problem in report["problems"][:40]:
        print(problem, file=sys.stderr)
    if len(report["problems"]) > 40:
        print(f"... and {len(report['problems']) - 40} more", file=sys.stderr)
    return 1 if report["problems"] else 0


if __name__ == "__main__":
    raise SystemExit(main())
