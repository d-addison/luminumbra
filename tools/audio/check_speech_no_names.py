#!/usr/bin/env python3
"""Check that speech code and its tests know no voice, mask, line or text key of any pack.

The engine plays whatever language a voice pack carries; the code must not know one. A name
that a pack lists (a voice id, a mask, a feeling, a performance channel, a line id, a text
key) must therefore never be written in speech code, in its tests or in its docs: it comes
from the pack at run time. This guard reads those names out of the pack it is given
(pack.json, voices.json, text/*.json) and scans the speech files for them. No name is
written here, so the guard can live in a public repository.

    check_speech_no_names.py --pack PACK_DIR [--root REPO] [--kinds KINDS] [--allow NAME ...] [FILE ...]

Without FILE it scans the speech code, tests, tools and docs of the repository at --root
(DEFAULT_PATTERNS). A name matches when it stands alone: not touching a letter or digit on
either side, case ignored, so `Name`, `name_x` and `"name"` match and `Names` does not.

--kinds picks what is checked: "voice,text-key" by default (the names of speakers, and the
whole keys of captions), or any comma list of voice, mask, channel, feeling, line, text-key, or
"all". The vocabulary kinds are opt-in because a pack may use ordinary words for them, and an
ordinary word cannot be told from the same word in code ("field" as a mask, "record" as a line
id); on the real pack they flag hundreds of lines of plain code. `--allow NAME` lifts a word for
a run; names shorter than --min-length (default 3) are skipped and counted, since two letters
match everywhere. What this cannot see: a name that no pack lists, and a word of the language
that is not an id.

The report says where and in which kind of name, and hides the name itself (first letter and
length) unless --show is given, so a public CI log does not carry the names of a private pack.

Exit status: 0 clean, 1 a name was found, 2 the pack or a file could not be read.
"""
from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path

DEFAULT_PATTERNS = (
    "src/luminumbra_client/audio/Speech*",
    "src/luminumbra_client/audio/VoicePerformance.*",
    "src/luminumbra_client/audio/VoicePackStore.*",
    "test/audio/speech_*",
    "test/audio/voice_*",
    "test/audio/VoicePackTestSupport.h",
    "tools/audio/voice_*.py",
    "tools/audio/test_voice_*.py",
    "tools/audio/flac_codec.py",
    "docs/audio-voice-packs.md",
)
MAX_FILE_BYTES = 4 * 1024 * 1024
KINDS = ("voice", "mask", "channel", "feeling", "line", "text-key")
DEFAULT_KINDS = ("voice", "text-key")


class ReadError(Exception):
    pass


def _load(path: Path) -> object:
    try:
        return json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError) as error:
        raise ReadError(f"cannot read {path}: {error}") from error


def pack_names(pack: Path) -> dict[str, set[str]]:
    """The names a pack lists, by kind."""
    names: dict[str, set[str]] = {kind: set() for kind in KINDS}
    voices = _load(pack / "voices.json")
    manifest = _load(pack / "pack.json")
    if not isinstance(voices, dict) or not isinstance(manifest, dict):
        raise ReadError("voices.json and pack.json must be objects")
    for voice in voices.get("voices", []):
        if isinstance(voice, dict):
            names["voice"].add(str(voice.get("id", "")))
            names["mask"].update(str(item) for item in voice.get("masks", []))
            names["channel"].update(str(item) for item in voice.get("channels", []))
    for clip in manifest.get("clips", []):
        if isinstance(clip, dict):
            names["line"].update(str(clip.get(key, "")) for key in ("id", "line"))
            names["feeling"].add(str(clip.get("feeling", "")))
    text_dir = pack / "text"
    if text_dir.is_dir():
        for path in sorted(text_dir.glob("*.json")):
            document = _load(path)
            if isinstance(document, dict) and isinstance(document.get("strings"), dict):
                names["text-key"].update(str(key) for key in document["strings"])
    for kind in KINDS:
        names[kind].discard("")
    return names


def _compile(names: dict[str, set[str]], kinds: tuple[str, ...], allow: set[str], min_length: int):
    """One pattern per name: (kind, name, regex). Returns them and how many were skipped."""
    allowed = {item.lower() for item in allow}
    seen: set[str] = set()
    patterns = []
    skipped = 0
    for kind in kinds:
        for name in sorted(names[kind]):
            key = name.lower()
            if key in seen or key in allowed:
                continue
            seen.add(key)
            if len(name) < min_length:
                skipped += 1
                continue
            patterns.append(
                (kind, name, re.compile(r"(?<![A-Za-z0-9])" + re.escape(name) + r"(?![A-Za-z0-9])", re.IGNORECASE))
            )
    return patterns, skipped


def scan_text(text: str, patterns) -> list[tuple[int, str, str]]:
    """(line number, kind, name) for every name found in `text`."""
    found = []
    for number, line in enumerate(text.splitlines(), start=1):
        for kind, name, pattern in patterns:
            if pattern.search(line):
                found.append((number, kind, name))
    return found


def default_files(root: Path) -> list[Path]:
    files: set[Path] = set()
    for pattern in DEFAULT_PATTERNS:
        files.update(path for path in root.glob(pattern) if path.is_file())
    return sorted(files)


def _masked(name: str) -> str:
    return f"{name[0]}{'*' * (len(name) - 1)}"


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--pack", required=True, type=Path, help="a voice pack folder")
    parser.add_argument("--root", type=Path, default=Path.cwd(), help="the repository (default: here)")
    parser.add_argument("--kinds", default=",".join(DEFAULT_KINDS), help="what to check (see above)")
    parser.add_argument("--allow", action="append", default=[], metavar="NAME", help="a name to leave out")
    parser.add_argument("--min-length", type=int, default=3, help="shortest name checked (default 3)")
    parser.add_argument("--show", action="store_true", help="print the names found, not just where")
    parser.add_argument("files", nargs="*", type=Path, help="files to scan instead of the defaults")
    args = parser.parse_args(argv)

    try:
        names = pack_names(args.pack)
    except ReadError as error:
        print(f"error: {error}", file=sys.stderr)
        return 2
    kinds = KINDS if args.kinds == "all" else tuple(part for part in args.kinds.split(",") if part)
    unknown = [kind for kind in kinds if kind not in KINDS]
    if unknown or not kinds:
        print(f"error: --kinds takes {', '.join(KINDS)} or all", file=sys.stderr)
        return 2
    patterns, skipped = _compile(names, kinds, set(args.allow), args.min_length)
    files = args.files if args.files else default_files(args.root)
    problems = 0
    for path in files:
        try:
            if path.stat().st_size > MAX_FILE_BYTES:
                raise ReadError(f"{path} is larger than {MAX_FILE_BYTES} bytes")
            text = path.read_text(encoding="utf-8", errors="replace")
        except (OSError, ReadError) as error:
            print(f"error: {error}", file=sys.stderr)
            return 2
        for number, kind, name in scan_text(text, patterns):
            problems += 1
            shown = name if args.show else _masked(name)
            print(f"{path}:{number}: a {kind} of the pack is written in speech code: {shown}")
    print(
        f"checked {len(files)} files against {len(patterns)} names "
        f"({skipped} shorter than {args.min_length} skipped): {problems} found"
    )
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
