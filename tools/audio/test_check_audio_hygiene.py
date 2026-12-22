#!/usr/bin/env python3
"""Unit tests and negative controls for tools/audio/check_audio_hygiene.py."""

from __future__ import annotations

import contextlib
import io
from pathlib import Path
import sys
import tempfile
import unittest

_TOOL_DIR = Path(__file__).resolve().parent
if str(_TOOL_DIR) not in sys.path:
    sys.path.insert(0, str(_TOOL_DIR))

import check_audio_hygiene as hygiene


REPO_ROOT = Path(__file__).resolve().parents[2]


class AudioHygieneFixtureMixin:
    def _make_clean_tree(self) -> Path:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        self._write(
            root,
            "src/CMakeLists.txt",
            (
                "add_subdirectory(luminumbra_common)\n"
                "add_library(luminumbra_client STATIC client.cpp)\n"
                "target_link_libraries(luminumbra_client PUBLIC luminumbra_common miniaudio)\n"
                "add_executable(luminumbra_server_app server_main.cpp)\n"
                "target_link_libraries(luminumbra_server_app PRIVATE luminumbra_common)\n"
            ),
        )
        self._write(
            root,
            "src/luminumbra_common/CMakeLists.txt",
            (
                "add_library(luminumbra_common STATIC core.cpp)\n"
                "target_link_libraries(luminumbra_common PUBLIC glm nlohmann_json)\n"
            ),
        )
        self._write(
            root,
            "src/luminumbra_common/sources.cmake",
            "set(COMMON_SOURCES ${CMAKE_CURRENT_LIST_DIR}/core.cpp)\n",
        )
        self._write(
            root,
            "src/luminumbra_common/core.cpp",
            '#include "luminumbra_common/components/audio/AudioTypes.h"\nint core() { return 0; }\n',
        )
        self._write(
            root,
            "src/luminumbra_common/net/ReplicationProtocol.h",
            (
                "#pragma once\n"
                "#include <cstdint>\n"
                "namespace Luminumbra::Net {\n"
                "enum class ReplMessageType : std::uint8_t { Usercmd = 1, Snapshot = 2, Ack = 3 };\n"
                "inline constexpr std::size_t kBodyRemoteSamples = 32;\n"
                "struct SamplePose { int Sample() const { return 0; } };\n"
                "}\n"
            ),
        )
        self._write(
            root,
            "src/luminumbra_server/sources.cmake",
            (
                "# The server links luminumbra_common ONLY: no miniaudio.\n"
                "set(SERVER_APP_SOURCES ${CMAKE_CURRENT_LIST_DIR}/main_server.cpp)\n"
            ),
        )
        self._write(
            root,
            "src/luminumbra_server/main_server.cpp",
            (
                "// Headless server has no miniaudio or Soundscape dependency.\n"
                '#include "luminumbra_common/net/ReplicationProtocol.h"\n'
                "int main() { return 0; }\n"
            ),
        )
        self._write(
            root,
            "test/audio/synthetic_mix_test.cpp",
            (
                '#include "../support/UniqueTempPath.h"\n'
                "void TestSynthetic() {\n"
                '    const auto dir = CreateUniqueTempDirectory("synth-audio-");\n'
                '    const auto wav = dir / "tone.wav";\n'
                "}\n"
            ),
        )
        return root

    @staticmethod
    def _write(root: Path, relative: str, content: str) -> Path:
        path = root / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content, encoding="utf-8")
        return path

    @staticmethod
    def _run_cli(root: Path) -> tuple[int, str, str]:
        stdout = io.StringIO()
        stderr = io.StringIO()
        with contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
            code = hygiene.main(["--root", str(root)])
        return code, stdout.getvalue(), stderr.getvalue()


class AudioHygieneContractTests(AudioHygieneFixtureMixin, unittest.TestCase):
    def test_real_repository_passes_all_audio_hygiene_checks(self) -> None:
        violations = hygiene.scan_repository(REPO_ROOT)
        self.assertEqual(
            violations,
            [],
            "\n".join(v.format() for v in violations),
        )
        code, stdout, stderr = self._run_cli(REPO_ROOT)
        self.assertEqual(code, 0, stderr)
        self.assertIn("OK", stdout)

    def test_clean_fixture_passes_and_allows_legitimate_boundaries(self) -> None:
        root = self._make_clean_tree()
        code, _, stderr = self._run_cli(root)
        self.assertEqual(code, 0, stderr)

    def test_negative_control_audio_header_in_common_fails_then_passes(self) -> None:
        root = self._make_clean_tree()
        target = self._write(
            root,
            "src/luminumbra_common/world/Leak.cpp",
            '#include <miniaudio.h>\n#include "luminumbra_client/audio/Soundscape.h"\n',
        )
        code, _, stderr = self._run_cli(root)
        self.assertNotEqual(code, 0)
        self.assertIn("common-server-audio-include", stderr)
        self.assertIn("miniaudio.h", stderr)
        self.assertIn("Soundscape.h", stderr)

        target.unlink()
        code_after, _, stderr_after = self._run_cli(root)
        self.assertEqual(code_after, 0, stderr_after)

    def test_negative_control_audio_header_in_server_fails_then_passes(self) -> None:
        root = self._make_clean_tree()
        target = self._write(
            root,
            "src/luminumbra_server/modes/AudioLeak.cpp",
            '#include "audio/AudioManagerFactory.h"\n',
        )
        code, _, stderr = self._run_cli(root)
        self.assertNotEqual(code, 0)
        self.assertIn("common-server-audio-include", stderr)
        self.assertIn("AudioManagerFactory.h", stderr)

        target.unlink()
        code_after, _, stderr_after = self._run_cli(root)
        self.assertEqual(code_after, 0, stderr_after)

    def test_negative_control_audio_link_in_common_or_server_cmake_fails_then_passes(self) -> None:
        root = self._make_clean_tree()
        server_cmake = root / "src/CMakeLists.txt"
        original_src_cmake = server_cmake.read_text(encoding="utf-8")
        server_cmake.write_text(
            original_src_cmake + "target_link_libraries(luminumbra_server_app PRIVATE miniaudio)\n",
            encoding="utf-8",
        )
        code, _, stderr = self._run_cli(root)
        self.assertNotEqual(code, 0)
        self.assertIn("common-server-audio-link", stderr)
        self.assertIn("miniaudio", stderr)

        server_cmake.write_text(original_src_cmake, encoding="utf-8")
        common_cmake = root / "src/luminumbra_common/CMakeLists.txt"
        original_common_cmake = common_cmake.read_text(encoding="utf-8")
        common_cmake.write_text(
            original_common_cmake + "target_link_libraries(luminumbra_common PUBLIC miniaudio)\n",
            encoding="utf-8",
        )
        code_common, _, stderr_common = self._run_cli(root)
        self.assertNotEqual(code_common, 0)
        self.assertIn("common-server-audio-link", stderr_common)

        common_cmake.write_text(original_common_cmake, encoding="utf-8")
        server_sources = root / "src/luminumbra_server/sources.cmake"
        original_server_sources = server_sources.read_text(encoding="utf-8")
        server_sources.write_text(
            original_server_sources
            + "list(APPEND SERVER_APP_SOURCES ../luminumbra_client/audio/Soundscape.cpp)\n",
            encoding="utf-8",
        )
        code_src, _, stderr_src = self._run_cli(root)
        self.assertNotEqual(code_src, 0)
        self.assertIn("common-server-audio-link", stderr_src)

        server_sources.write_text(original_server_sources, encoding="utf-8")
        code_after, _, stderr_after = self._run_cli(root)
        self.assertEqual(code_after, 0, stderr_after)

    def test_negative_control_audio_only_net_message_fails_then_passes(self) -> None:
        root = self._make_clean_tree()
        proto = root / "src/luminumbra_common/net/ReplicationProtocol.h"
        original = proto.read_text(encoding="utf-8")
        proto.write_text(
            original
            + "\nstruct AudioCueMsg { std::uint32_t sound_id = 0; };\n",
            encoding="utf-8",
        )
        code, _, stderr = self._run_cli(root)
        self.assertNotEqual(code, 0)
        self.assertIn("net-audio-protocol", stderr)
        self.assertIn("AudioCueMsg", stderr)

        proto.write_text(original, encoding="utf-8")
        code_after, _, stderr_after = self._run_cli(root)
        self.assertEqual(code_after, 0, stderr_after)

    def test_negative_control_pcm_sample_buffer_in_net_protocol_fails_then_passes(self) -> None:
        root = self._make_clean_tree()
        leak = self._write(
            root,
            "src/luminumbra_common/net/ReplicationDelta.h",
            (
                "#pragma once\n"
                "#include <cstdint>\n"
                "#include <vector>\n"
                "namespace Luminumbra::Net {\n"
                "struct StreamDelta {\n"
                "    std::vector<float> sample_buffer;\n"
                "    std::vector<std::int16_t> pcm_frames;\n"
                "};\n"
                "}\n"
            ),
        )
        code, _, stderr = self._run_cli(root)
        self.assertNotEqual(code, 0)
        self.assertIn("net-audio-protocol", stderr)
        self.assertIn("sample_buffer", stderr)
        self.assertIn("pcm_frames", stderr)

        leak.unlink()
        code_after, _, stderr_after = self._run_cli(root)
        self.assertEqual(code_after, 0, stderr_after)

    def test_negative_control_private_user_audio_path_in_test_fails_then_passes(self) -> None:
        root = self._make_clean_tree()
        unix_prefix = "/ho" + "me/fixture_user/"
        unix_leak = self._write(
            root,
            "test/audio/leaked_unix_path_test.cpp",
            f'const char* kClip = "{unix_prefix}sounds/rain.wav";\n',
        )
        code, _, stderr = self._run_cli(root)
        self.assertNotEqual(code, 0)
        self.assertIn("test-private-audio-path", stderr)
        unix_leak.unlink()

        win_leak = self._write(
            root,
            "test/audio/leaked_win_path_test.cpp",
            'const char* kBank = "C:\\\\Users\\\\fixture_user\\\\audio\\\\main.bank.json";\n',
        )
        code_win, _, stderr_win = self._run_cli(root)
        self.assertNotEqual(code_win, 0)
        self.assertIn("test-private-audio-path", stderr_win)
        win_leak.unlink()

        code_after, _, stderr_after = self._run_cli(root)
        self.assertEqual(code_after, 0, stderr_after)

    def test_negative_control_legacy_res_audio_and_hardwired_assets_fail_then_pass(self) -> None:
        root = self._make_clean_tree()
        res_leak = self._write(
            root,
            "test/audio/leaked_res_audio_test.cpp",
            'const char* kLegacy = "res/audio/click.wav";\n',
        )
        code, _, stderr = self._run_cli(root)
        self.assertNotEqual(code, 0)
        self.assertIn("test-legacy-res-audio-path", stderr)
        res_leak.unlink()

        fixture_ok = self._write(
            root,
            "test/audio/fixture_path_ok_test.cpp",
            'const char* kFixture = "test/fixtures/audio/ref.json";\n',
        )
        code_ok, _, stderr_ok = self._run_cli(root)
        self.assertEqual(code_ok, 0, stderr_ok)
        fixture_ok.unlink()

        hardwired_leak = self._write(
            root,
            "test/audio/leaked_asset_binary_ref_test.cpp",
            'const char* kRaw = "assets/audio/sfx/explosion.wav";\n',
        )
        code_raw, _, stderr_raw = self._run_cli(root)
        self.assertNotEqual(code_raw, 0)
        self.assertIn("test-hardwired-audio-asset", stderr_raw)

        # Pinning with an explicit sha256 digest satisfies the contract.
        hardwired_leak.write_text(
            (
                'const char* kRaw = "assets/audio/sfx/explosion.wav";\n'
                'const char* kPin = "sha256:'
                + ("a" * 64)
                + '";\n'
            ),
            encoding="utf-8",
        )
        code_pinned, _, stderr_pinned = self._run_cli(root)
        self.assertEqual(code_pinned, 0, stderr_pinned)
        hardwired_leak.unlink()

        # Checked-in binary audio blob under test/audio/ is always refused.
        raw_blob = root / "test/audio/raw_clip.wav"
        raw_blob.write_bytes(b"RIFF\x00\x00\x00\x00WAVE")
        code_blob, _, stderr_blob = self._run_cli(root)
        self.assertNotEqual(code_blob, 0)
        self.assertIn("test-hardwired-audio-asset", stderr_blob)
        raw_blob.unlink()

        code_after, _, stderr_after = self._run_cli(root)
        self.assertEqual(code_after, 0, stderr_after)

    def test_cli_reports_missing_root_with_exit_code_2(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            missing = Path(tmp) / "does-not-exist"
            code, _, stderr = self._run_cli(missing)
        self.assertEqual(code, 2)
        self.assertIn("does not exist", stderr)


if __name__ == "__main__":
    unittest.main()
