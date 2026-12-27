#!/usr/bin/env python3
"""The speech-code guard finds the names a pack lists and nothing else.

The pack is made here, with invented ids that stand for nothing; the guard has no names of its own.
"""

from __future__ import annotations

import contextlib
import io
import json
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_speech_no_names as guard  # noqa: E402

VOICE = "qvoxa"
MASK = "qmaskb"
CHANNEL = "qchanc"
FEELING = "qfeeld"
LINE = "qlinee"
KEY = "speech.qkeyf"


def write_pack(root: Path) -> Path:
    pack = root / "pack"
    (pack / "text").mkdir(parents=True)
    voices = {"schema": "x", "voices": [{"id": VOICE, "channels": [CHANNEL], "masks": [MASK]}]}
    clips = [{"id": LINE, "line": LINE, "feeling": FEELING, "voice": VOICE, "mask": MASK}]
    (pack / "voices.json").write_text(json.dumps(voices), encoding="utf-8")
    (pack / "pack.json").write_text(json.dumps({"schema": "x", "clips": clips}), encoding="utf-8")
    (pack / "text" / "xx.json").write_text(json.dumps({"strings": {KEY: "t"}}), encoding="utf-8")
    return pack


class GuardCase(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.pack = write_pack(self.root)

    def source(self, text: str, name: str = "speech.cpp") -> Path:
        path = self.root / name
        path.write_text(text, encoding="utf-8")
        return path

    def run_guard(self, *args: str):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = guard.main(["--pack", str(self.pack), *args])
        return code, out.getvalue(), err.getvalue()


class Findings(GuardCase):
    def test_code_that_names_nothing_of_the_pack_passes(self):
        path = self.source("// A speaker is a number.\nint speaker = 0;\n")
        self.assertEqual(self.run_guard(str(path))[0], 0)

    def test_each_kind_of_name_is_found_with_its_line_and_kind(self):
        for kind, name in (("voice", VOICE), ("mask", MASK), ("channel", CHANNEL),
                           ("feeling", FEELING), ("line", LINE), ("text-key", KEY)):
            with self.subTest(kind=kind):
                path = self.source(f"int a;\nconst char* s = \"{name}\";\n")
                code, out, _ = self.run_guard("--kinds", kind, str(path))
                self.assertEqual(code, 1)
                self.assertIn(f"speech.cpp:2: a {kind} of the pack", out)

    def test_by_default_only_speaker_names_and_caption_keys_are_checked(self):
        vocabulary = self.source(f"{MASK} {CHANNEL} {FEELING} {LINE}\n")
        self.assertEqual(self.run_guard(str(vocabulary))[0], 0)
        self.assertEqual(self.run_guard("--kinds", "all", str(vocabulary))[0], 1)
        self.assertEqual(self.run_guard(str(self.source(f"{VOICE}\n")))[0], 1)
        self.assertEqual(self.run_guard(str(self.source(f"\"{KEY}\"\n")))[0], 1)
        self.assertEqual(self.run_guard("--kinds", "nonsense", str(vocabulary))[0], 2)

    def test_a_name_is_matched_whole_and_without_regard_to_case(self):
        self.assertEqual(self.run_guard(str(self.source(f"{VOICE}s and x{VOICE} and {VOICE}9\n")))[0], 0)
        self.assertEqual(self.run_guard(str(self.source(f"call {VOICE.upper()} now\n")))[0], 1)
        self.assertEqual(self.run_guard(str(self.source(f"call_{VOICE.upper()}_now\n")))[0], 1)

    def test_a_name_hidden_in_an_identifier_or_split_over_pieces_is_found(self):
        camel = VOICE.capitalize()
        for label, text in (
            ("camel", f"int k{camel}Slot = 0;\n"),
            ("lower camel", f"int {VOICE}Slot = 0;\n"),
            ("snake", f"int slot_{VOICE}_x;\n"),
            ("all caps", f"#define SLOT_{VOICE.upper()}\n"),
            ("two strings", f"const char* s = \"{VOICE[:2]}\" \"{VOICE[2:]}\";\n"),
            ("plus", f"s = \"{VOICE[:3]}\" + \"{VOICE[3:]}\";\n"),
            ("two lines", f"s = \"{VOICE[:2]}\"\n  \"{VOICE[2:]}\";\n"),
        ):
            with self.subTest(label):
                code, out, _ = self.run_guard(str(self.source(text)))
                self.assertEqual(code, 1, out)
        # The two-line split is reported where the name starts.
        self.assertIn("speech.cpp:1:", self.run_guard(str(self.source(f"s = \"{VOICE[:2]}\"\n  \"{VOICE[2:]}\";\n")))[1])

    def test_words_that_only_contain_a_name_or_sit_far_from_its_pieces_are_not_found(self):
        for label, text in (
            ("plural", f"{VOICE}s\n"),
            ("prefix", f"x{VOICE}\n"),
            ("digit", f"{VOICE}9 k{VOICE}9\n"),
            ("camel prefix", f"int k{VOICE}Slot = 0;\n"),
            ("pieces apart", f"{VOICE[:2]} then, much later, {VOICE[2:]}\n"),
            ("pieces in prose", f"{VOICE[:2]}, {VOICE[2:]}\n"),
        ):
            with self.subTest(label):
                code, out, _ = self.run_guard(str(self.source(text)))
                self.assertEqual(code, 0, out)

    def test_the_report_hides_the_name_unless_asked(self):
        path = self.source(f"{VOICE}\n")
        _, hidden, _ = self.run_guard(str(path))
        self.assertNotIn(VOICE, hidden)
        _, shown, _ = self.run_guard("--show", str(path))
        self.assertIn(VOICE, shown)


class Options(GuardCase):
    def test_an_allowed_name_and_a_short_name_are_not_reported(self):
        path = self.source(f"{VOICE} {MASK}\n")
        base = ("--kinds", "voice,mask")
        code, out, _ = self.run_guard(*base, "--allow", VOICE.upper(), str(path))
        self.assertEqual(code, 1)  # The mask is still there.
        self.assertEqual(
            self.run_guard("--kinds", "voice,mask,channel", "--allow", VOICE, "--allow", MASK, str(path))[0], 0)
        code, out, _ = self.run_guard(*base, "--min-length", str(len(MASK)), str(self.source(f"{VOICE}\n")))
        self.assertEqual(code, 0)  # The voice is too short to count, the mask is not in the file.
        self.assertIn("1 shorter", out)

    def test_without_files_it_scans_the_speech_files_of_the_repository_and_no_others(self):
        (self.root / "src/luminumbra_client/audio").mkdir(parents=True)
        (self.root / "src/luminumbra_client/other").mkdir(parents=True)
        (self.root / "src/luminumbra_client/other/Other.cpp").write_text(f"{VOICE}\n", encoding="utf-8")
        (self.root / "src/luminumbra_client/audio/SpeechClean.cpp").write_text("int a;\n", encoding="utf-8")
        self.assertEqual(self.run_guard("--root", str(self.root))[0], 0)
        (self.root / "src/luminumbra_client/audio/SpeechX.cpp").write_text(f"{VOICE}\n", encoding="utf-8")
        code, out, _ = self.run_guard("--root", str(self.root))
        self.assertEqual(code, 1)
        self.assertIn("SpeechX.cpp:1", out)
        self.assertNotIn("Other.cpp", out)

    def test_a_guard_that_looked_at_nothing_is_an_error_not_a_pass(self):
        path = self.source("int a;\n")
        # No file: a wrong --root, or the speech files were renamed.
        code, _, err = self.run_guard("--root", str(self.root / "nowhere"))
        self.assertEqual(code, 2)
        self.assertIn("no file to scan", err)
        # Files without any text.
        self.assertEqual(self.run_guard(str(self.source("", "empty.cpp")))[0], 2)
        # Every name too short or allowed: nothing to look for.
        code, _, err = self.run_guard("--min-length", "50", str(path))
        self.assertEqual(code, 2)
        self.assertIn("nothing to look for", err)
        self.assertEqual(self.run_guard("--allow", VOICE, "--allow", KEY, str(path))[0], 2)
        # A kind the pack has no name of.
        for kind in ("voice", "text-key"):
            with self.subTest(kind=kind):
                (self.pack / "voices.json").write_text(json.dumps({"voices": []}), encoding="utf-8")
                (self.pack / "text" / "xx.json").write_text(json.dumps({"strings": {}}), encoding="utf-8")
                code, _, err = self.run_guard("--kinds", kind, str(path))
                self.assertEqual(code, 2)
                self.assertIn("lists no " + kind, err)

    def test_a_pack_that_cannot_be_read_is_an_error_not_a_pass(self):
        (self.pack / "voices.json").write_text("{not json", encoding="utf-8")
        code, _, err = self.run_guard(str(self.source("x\n")))
        self.assertEqual(code, 2)
        self.assertIn("cannot read", err)


if __name__ == "__main__":
    unittest.main()
