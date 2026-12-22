#!/usr/bin/env python3
"""Static audio boundary, network protocol, and test-fixture hygiene detector."""

from __future__ import annotations

import argparse
from dataclasses import dataclass
import os
from pathlib import Path
import re
import sys


REPO_ROOT = Path(__file__).resolve().parents[2]

CPP_SUFFIXES = frozenset({
    ".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx", ".inl", ".ipp",
})
NET_SCHEMA_SUFFIXES = CPP_SUFFIXES | frozenset({".json", ".proto", ".fbs"})
AUDIO_TEST_TEXT_SUFFIXES = CPP_SUFFIXES | frozenset({
    ".py", ".ps1", ".sh", ".json", ".cmake", ".txt",
})
AUDIO_BINARY_SUFFIXES = frozenset({
    ".wav", ".mp3", ".ogg", ".flac", ".aiff", ".aif", ".opus", ".m4a",
    ".aac", ".bnk", ".fsb", ".pck",
})
SKIPPED_DIRS = frozenset({
    ".git", "__pycache__", "_deps", "build", "node_modules", "vendor",
})

# Headers that must never be included from luminumbra_common or luminumbra_server.
FORBIDDEN_AUDIO_INCLUDE_TOKENS = (
    "miniaudio",
    "luminumbra_client/audio",
    "luminumbra_client\\",
    "iaudiomanager",
    "miniaudiomanager",
    "nullaudiomanager",
    "audiomanager",
    "audiomanagerfactory",
    "soundscape",
    "mixermodel",
    "propaudio",
    "environmentalaudio",
    "audiospatialcluster",
    "audiopropagation",
    "audioacceptance",
    "fmod",
    "wwise",
    "ak/soundengine",
    "openal",
    "al/al.h",
    "al/alc.h",
    "portaudio",
    "sdl_mixer",
    "soloud",
    "xaudio2",
    "audioclient.h",
    "coreaudio",
    "alsa/asoundlib",
    "pulse/simple",
    "pipewire",
)

# CMake link targets or source paths forbidden in luminumbra_common or server builds.
FORBIDDEN_AUDIO_CMAKE_TOKENS = (
    "miniaudio",
    "luminumbra_client",
    "openal",
    "fmod",
    "wwise",
    "portaudio",
    "sdl_mixer",
    "soloud",
    "xaudio2",
    "pipewire",
    "pulse-simple",
    "asound",
    "miniaudiomanager",
    "audiomanagerfactory",
    "soundscape",
    "audiospatialcluster",
    "audiopropagationsystem",
    "environmentalaudiosystem",
    "propaudio",
)

# Word components forbidden inside code identifiers in network/replication files.
FORBIDDEN_NET_AUDIO_WORDS = frozenset({
    "audio",
    "sound",
    "soundscape",
    "pcm",
    "wav",
    "mp3",
    "ogg",
    "opus",
    "flac",
    "vorbis",
    "sfx",
    "foley",
    "reverb",
    "mixer",
    "miniaudio",
    "voice",
    "waveform",
})

# Compound sample-buffer tokens that indicate raw audio samples crossing the wire.
NET_SAMPLE_BUFFER_RE = re.compile(
    r"\b(?:samples?_(?:buf(?:fer)?|data|rate|frames?|f32|i16|s16|pcm)"
    r"|Samples?(?:Buf(?:fer)?|Data|Rate|Frames?)"
    r"|(?:pcm|audio|sound|voice)_?samples?)\b"
)

INCLUDE_RE = re.compile(r'^\s*#\s*include\s*[<"]([^">]+)[">]')
CPP_COMMENT_OR_STRING_RE = re.compile(
    r"//[^\n]*"
    r"|/\*.*?\*/"
    r'|(?:u8|[uUL])?R"(?P<delim>[^\s()\\"]{0,16})\(.*?\)(?P=delim)"'
    r'|(?:u8|[uUL])?"(?:\\.|[^"\\\n])*"'
    r"|'(?:\\.|[^'\\\n])*'",
    re.DOTALL,
)
IDENT_RE = re.compile(r"\b[A-Za-z_][A-Za-z0-9_]*\b")
WORD_SPLIT_RE = re.compile(r"[A-Z]+(?=[A-Z][a-z])|[A-Z]?[a-z]+|[A-Z]+|\d+")
CMAKE_CMD_RE = re.compile(
    r"\b(target_link_libraries|target_sources|add_executable|add_library)\s*\(([^)]*)\)",
    re.IGNORECASE | re.DOTALL,
)

PRIVATE_AUDIO_PATH_RES = (
    ("unix home path", re.compile(r"(?<![A-Za-z0-9_.-])/home/[^\s\"'<>|]+")),
    ("macos home path", re.compile(r"(?<![A-Za-z0-9_.-])/Users/[^\s\"'<>|]+")),
    (
        "windows user path",
        re.compile(r"(?<![A-Za-z0-9_])[A-Za-z]:(?:\\\\|\\|/)Users(?:\\\\|\\|/)[^\s\"'<>|]+", re.IGNORECASE),
    ),
    ("local file uri", re.compile(r"\bfile:///[^\s\"'<>|]+", re.IGNORECASE)),
    ("wsl drive path", re.compile(r"(?<![A-Za-z0-9_.-])/mnt/[a-z]/[^\s\"'<>|]+")),
    ("macos volume path", re.compile(r"(?<![A-Za-z0-9_.-])/Volumes/[^\s\"'<>|]+")),
)
LEGACY_RES_AUDIO_RE = re.compile(r"(?<![A-Za-z0-9_])res(?:/|\\\\|\\)audio(?:/|\\\\|\\)", re.IGNORECASE)
HARDWIRED_ASSETS_AUDIO_RE = re.compile(
    r"assets(?:/|\\\\|\\)audio(?:/|\\\\|\\)[^\s\"'<>|`]*\."
    r"(?:wav|mp3|ogg|flac|aiff|aif|opus|m4a|aac|bnk|fsb|pck)\b",
    re.IGNORECASE,
)
REPO_ROOT_JOIN_RE = re.compile(
    r"\b(?:LUMINUMBRA_SOURCE_ROOT|REPO_ROOT|kRoot|source_root)\b"
)
SYNTHETIC_FIXTURE_MARKER_RE = re.compile(
    r"\b(?:TemporaryDirectory|ScopedTempFile|CreateUniqueTempDirectory|"
    r"SyntheticBankFixture|mkdtemp)\b"
)
SHA256_PIN_RE = re.compile(r"sha256[^0-9a-fA-F]{0,16}[0-9a-fA-F]{64}", re.IGNORECASE)

SELF_EXCLUDED_PATHS = frozenset({
    "tools/audio/check_audio_hygiene.py",
    "tools/audio/test_check_audio_hygiene.py",
})


@dataclass(frozen=True)
class Violation:
    rule: str
    path: str
    line: int
    message: str

    def format(self) -> str:
        return f"[{self.rule}] {self.path}:{self.line}: {self.message}"


def _strip_cpp_comments(text: str) -> str:
    """Replace C/C++ comments with spaces while preserving line numbers and strings."""

    def _replace(match: re.Match[str]) -> str:
        token = match.group(0)
        if token.startswith("//") or token.startswith("/*"):
            return re.sub(r"[^\n]", " ", token)
        return token

    return CPP_COMMENT_OR_STRING_RE.sub(_replace, text)


def _strip_cmake_comments(text: str) -> str:
    """Strip '#' comments from CMake text outside quoted strings, preserving lines."""
    cleaned_lines: list[str] = []
    for line in text.splitlines():
        in_quote = False
        escaped = False
        out: list[str] = []
        for ch in line:
            if escaped:
                out.append(ch)
                escaped = False
                continue
            if ch == "\\" and in_quote:
                out.append(ch)
                escaped = True
                continue
            if ch == '"':
                in_quote = not in_quote
                out.append(ch)
                continue
            if ch == "#" and not in_quote:
                break
            out.append(ch)
        cleaned_lines.append("".join(out))
    return "\n".join(cleaned_lines)


def _walk_files(base: Path) -> list[Path]:
    if not base.is_dir():
        return []
    found: list[Path] = []
    for dirpath, dirnames, filenames in os.walk(base):
        dirnames[:] = sorted(d for d in dirnames if d not in SKIPPED_DIRS)
        for name in sorted(filenames):
            found.append(Path(dirpath) / name)
    return found


def _rel_posix(path: Path, root: Path) -> str:
    return path.relative_to(root).as_posix()


def _line_number(text: str, offset: int) -> int:
    return text.count("\n", 0, offset) + 1


def _split_words(identifier: str) -> list[str]:
    return [word.lower() for word in WORD_SPLIT_RE.findall(identifier)]


def _check_cmake_tokens(text: str, rel_path: str, base_line: int = 1) -> list[Violation]:
    violations: list[Violation] = []
    for offset, line in enumerate(text.splitlines(), start=base_line):
        for raw_token in re.split(r"[\s()\";]+", line):
            if not raw_token:
                continue
            lowered = raw_token.lower().replace("\\", "/")
            for forbidden in FORBIDDEN_AUDIO_CMAKE_TOKENS:
                if forbidden in lowered:
                    violations.append(
                        Violation(
                            rule="common-server-audio-link",
                            path=rel_path,
                            line=offset,
                            message=(
                                f"forbidden audio library/source reference '{raw_token}' "
                                "in common/server build manifest"
                            ),
                        )
                    )
                    break
    return violations


def check_common_server_audio_boundary(root: Path) -> list[Violation]:
    """Prove luminumbra_common and luminumbra_server neither include nor link audio."""
    violations: list[Violation] = []

    for sub in ("src/luminumbra_common", "src/luminumbra_server"):
        sub_dir = root / sub
        for path in _walk_files(sub_dir):
            rel = _rel_posix(path, root)
            suffix = path.suffix.lower()
            if suffix in CPP_SUFFIXES:
                text = path.read_text(encoding="utf-8", errors="replace")
                code = _strip_cpp_comments(text)
                for lineno, line in enumerate(code.splitlines(), start=1):
                    match = INCLUDE_RE.match(line)
                    if not match:
                        continue
                    target = match.group(1)
                    lowered = target.lower().replace("\\", "/")
                    for token in FORBIDDEN_AUDIO_INCLUDE_TOKENS:
                        if token in lowered:
                            violations.append(
                                Violation(
                                    rule="common-server-audio-include",
                                    path=rel,
                                    line=lineno,
                                    message=(
                                        f"forbidden audio header include '{target}' "
                                        f"under {sub}"
                                    ),
                                )
                            )
                            break
            elif path.name == "CMakeLists.txt" or suffix == ".cmake":
                text = path.read_text(encoding="utf-8", errors="replace")
                cleaned = _strip_cmake_comments(text)
                violations.extend(_check_cmake_tokens(cleaned, rel))

    src_cmake = root / "src" / "CMakeLists.txt"
    if src_cmake.is_file():
        rel = _rel_posix(src_cmake, root)
        cleaned = _strip_cmake_comments(src_cmake.read_text(encoding="utf-8", errors="replace"))
        for match in CMAKE_CMD_RE.finditer(cleaned):
            args_text = match.group(2)
            tokens = [tok for tok in re.split(r"[\s\";]+", args_text) if tok]
            if not tokens:
                continue
            target_name = tokens[0]
            if target_name not in {"luminumbra_common", "luminumbra_server_app"}:
                continue
            start_line = _line_number(cleaned, match.start(2))
            violations.extend(_check_cmake_tokens(args_text, rel, base_line=start_line))

    return violations


def check_network_protocol_audio_hygiene(root: Path) -> list[Violation]:
    """Prove no audio sample buffers or audio-only message types cross the wire."""
    violations: list[Violation] = []
    net_dir = root / "src" / "luminumbra_common" / "net"
    for path in _walk_files(net_dir):
        if path.suffix.lower() not in NET_SCHEMA_SUFFIXES:
            continue
        rel = _rel_posix(path, root)
        raw = path.read_text(encoding="utf-8", errors="replace")
        code = _strip_cpp_comments(raw) if path.suffix.lower() in CPP_SUFFIXES else raw

        for lineno, line in enumerate(code.splitlines(), start=1):
            inc = INCLUDE_RE.match(line)
            if inc:
                target = inc.group(1)
                lowered = target.lower().replace("\\", "/")
                if "audio" in lowered or "miniaudio" in lowered or "sound" in lowered:
                    violations.append(
                        Violation(
                            rule="net-audio-protocol",
                            path=rel,
                            line=lineno,
                            message=(
                                f"network protocol file includes audio header '{target}'"
                            ),
                        )
                    )
                continue

            matched_on_line = False
            for ident_match in IDENT_RE.finditer(line):
                ident = ident_match.group(0)
                words = set(_split_words(ident))
                forbidden = sorted(words & FORBIDDEN_NET_AUDIO_WORDS)
                if forbidden:
                    violations.append(
                        Violation(
                            rule="net-audio-protocol",
                            path=rel,
                            line=lineno,
                            message=(
                                f"audio-specific identifier '{ident}' is forbidden in "
                                "network/replication protocol (render audio locally from "
                                "replicated simulation events)"
                            ),
                        )
                    )
                    matched_on_line = True
                    break
            if matched_on_line:
                continue

            sample_match = NET_SAMPLE_BUFFER_RE.search(line)
            if sample_match:
                violations.append(
                    Violation(
                        rule="net-audio-protocol",
                        path=rel,
                        line=lineno,
                        message=(
                            f"audio sample buffer identifier '{sample_match.group(0)}' "
                            "is forbidden in network/replication protocol"
                        ),
                    )
                )

    return violations


def _is_audio_test_file(rel_posix: str) -> bool:
    if rel_posix in SELF_EXCLUDED_PATHS:
        return False
    lowered = rel_posix.lower()
    if lowered.startswith("test/audio/"):
        return True
    name = Path(rel_posix).name.lower()
    is_audio_named = any(tok in lowered for tok in ("audio", "soundscape", "mixer"))
    if not is_audio_named:
        return False
    if lowered.startswith("test/"):
        return True
    if lowered.startswith("tools/") and (
        name.startswith("test_")
        or name.endswith("_test.py")
        or name.startswith("check_audio")
    ):
        return True
    return False


def check_audio_test_path_hygiene(root: Path) -> list[Violation]:
    """Prove test/ and tools/ audio tests do not leak private or hardwired audio paths."""
    violations: list[Violation] = []

    # 1. No checked-in raw audio binary blobs anywhere under test/ or tools/audio/.
    for base in (root / "test", root / "tools" / "audio"):
        for path in _walk_files(base):
            if path.suffix.lower() in AUDIO_BINARY_SUFFIXES:
                violations.append(
                    Violation(
                        rule="test-hardwired-audio-asset",
                        path=_rel_posix(path, root),
                        line=1,
                        message=(
                            "checked-in raw audio binary is forbidden in tests; "
                            "generate synthetic audio fixtures or use sha256-pinned specs"
                        ),
                    )
                )

    # 2. Scan audio test source files for private/local or hardwired audio paths.
    for base in (root / "test", root / "tools"):
        for path in _walk_files(base):
            rel = _rel_posix(path, root)
            if not _is_audio_test_file(rel):
                continue
            if path.suffix.lower() not in AUDIO_TEST_TEXT_SUFFIXES:
                continue

            text = path.read_text(encoding="utf-8", errors="replace")
            has_synthetic_fixture = bool(SYNTHETIC_FIXTURE_MARKER_RE.search(text))
            has_sha256_pin = bool(SHA256_PIN_RE.search(text))

            for lineno, line in enumerate(text.splitlines(), start=1):
                for label, pattern in PRIVATE_AUDIO_PATH_RES:
                    found = pattern.search(line)
                    if found:
                        violations.append(
                            Violation(
                                rule="test-private-audio-path",
                                path=rel,
                                line=lineno,
                                message=(
                                    f"private/local-user path ({label}) leaked into "
                                    f"audio test: '{found.group(0)}'"
                                ),
                            )
                        )

                legacy = LEGACY_RES_AUDIO_RE.search(line)
                if legacy:
                    violations.append(
                        Violation(
                            rule="test-legacy-res-audio-path",
                            path=rel,
                            line=lineno,
                            message=(
                                "legacy 'res/audio/' path leaked into audio test: "
                                f"'{legacy.group(0)}'"
                            ),
                        )
                    )

                hardwired = HARDWIRED_ASSETS_AUDIO_RE.search(line)
                if hardwired:
                    joins_repo_root = bool(REPO_ROOT_JOIN_RE.search(line))
                    if joins_repo_root or not (has_synthetic_fixture or has_sha256_pin):
                        violations.append(
                            Violation(
                                rule="test-hardwired-audio-asset",
                                path=rel,
                                line=lineno,
                                message=(
                                    "hardwired 'assets/audio/' raw audio binary path "
                                    f"'{hardwired.group(0)}' without synthetic temp "
                                    "fixture or sha256 pin"
                                ),
                            )
                        )

    return violations


def scan_repository(root: Path) -> list[Violation]:
    """Run all audio hygiene detectors against `root`."""
    resolved = root.resolve()
    violations: list[Violation] = []
    violations.extend(check_common_server_audio_boundary(resolved))
    violations.extend(check_network_protocol_audio_hygiene(resolved))
    violations.extend(check_audio_test_path_hygiene(resolved))
    violations.sort(key=lambda item: (item.rule, item.path, item.line, item.message))
    return violations


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Verify audio boundary, network protocol, and test-fixture hygiene."
    )
    parser.add_argument(
        "--root",
        type=Path,
        default=REPO_ROOT,
        help="Repository root directory to scan (defaults to this repository).",
    )
    args = parser.parse_args(argv)
    root = args.root.resolve()
    if not root.is_dir():
        print(f"audio hygiene: root directory does not exist: {root}", file=sys.stderr)
        return 2

    violations = scan_repository(root)
    if violations:
        print(
            f"Audio hygiene check FAILED with {len(violations)} violation(s):",
            file=sys.stderr,
        )
        for violation in violations:
            print(f"  {violation.format()}", file=sys.stderr)
        return 1

    print("Audio hygiene check OK (0 violations)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
