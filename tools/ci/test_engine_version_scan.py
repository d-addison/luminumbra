"""Keep the early --version scan's value-option table in step with both launch parsers.

PrintEngineVersionIfRequested (EngineVersion.h.in) runs before any parser and skips the
argument after every option listed in kEarlyScanValueOptions, so `luminumbra_server_app
--seed --version` starts with the seed text `--version` instead of printing the version. An
option that takes a value but is missing from the table would bring the bug back for that
option. The extractors below read each parser's own source, and the tests fail when a
value-taking option is unknown to the scan, when the table keeps a name no source mentions,
or when a parser starts reading values in a way the extractors cannot see.
"""

from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[2]
HEADER = "src/luminumbra_common/core/EngineVersion.h.in"
SERVER = "src/luminumbra_server/main_server.cpp"
SCENARIO = "src/luminumbra_client/core/RuntimeScenarioConfig.cpp"
BENCHMARK_REPORT = "src/luminumbra_client/app/RenderBenchmarkReport.h"
OPTION = r'"(--[a-z0-9][a-z0-9-]*)"'
SOURCE_SUFFIXES = (".cpp", ".h")

# Value readers that name their flag as a literal argument: every one consumes argv[i + 1].
VALUE_READER = re.compile(r"GetCommandLine\w*Option\(\s*\w+,\s*\w+,\s*" + OPTION)
# The same readers with a flag held in a variable; each such call site is reviewed by hand.
INDIRECT_VALUE_READER = re.compile(r"GetCommandLine\w*Option\(\s*\w+,\s*\w+,\s*(?![\s\"])")
# Parsers that loop over argv themselves. Each name is a value option whose parser does not
# go through the readers above; the anchor is the source that must keep naming it.
SELF_PARSED = {
    "--horizon-radius": SCENARIO,
    "--collision-radius": SCENARIO,
    "--render-benchmark-stream-radius": SCENARIO,
    "--render-benchmark-frames": "src/luminumbra_client/app/RenderMeasurement.h",
    "--runtime-root": SCENARIO,
    "--save-root": SCENARIO,
    "--capture-feature-profile": SCENARIO,
    "--capture-probe": "src/luminumbra_client/rendering/DiagnosticCapture.cpp",
}
# GetCommandLine*Option with a flag held in a variable: the forwarding wrappers and the
# parity-redispatch refusal loop, whose flags are literals already read elsewhere. The Float and
# Float3 wrappers' call sites pass --cam-pos/--cam-yaw/--cam-pitch/--timelapse-daystep/
# --timelapse-tod, all in kEarlyScanValueOptions.
KNOWN_INDIRECT_READER_CALLS = 5


def read(relative):
    return (ROOT / relative).read_text(encoding="utf-8")


def source_files():
    for path in sorted((ROOT / "src").rglob("*")):
        if path.suffix in SOURCE_SUFFIXES and path.is_file():
            yield path


def table_options(header_text):
    block = header_text[header_text.index("kEarlyScanValueOptions"):]
    block = block[block.index("({"):block.index("});")]
    return re.findall(OPTION, block)


def reader_options(text):
    """Flags read through GetCommandLine{,Int,UInt64}Option with a literal flag name."""
    return set(VALUE_READER.findall(text))


def server_value_options(text):
    """Flags of ParseOptions branches that call next_value(i)."""
    body = text[text.index("ServerCliOptions ParseOptions("):]
    body = body[:body.index("\n}\n")]
    branches = re.split(r"(?=\} else if \(std::strcmp\(arg, \")", body)
    found = set()
    for branch in branches:
        head = re.match(r'\} else if \(std::strcmp\(arg, ' + OPTION + r"\) == 0\) \{", branch)
        if head:
            # The branch ends where the next `} else` begins, which the split already cut.
            if "next_value(" in branch:
                found.add(head.group(1))
    return found


def array_options(text, anchor):
    """Quoted flags of the brace list that follows `anchor`."""
    block = text[text.index(anchor):]
    block = block[block.index("{"):block.index("};")]
    return set(re.findall(OPTION, block))


class EarlyScanOptionTable(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.table = table_options(read(HEADER))
        cls.known = set(cls.table)

    def test_table_is_sorted_unique_and_leaves_version_flags_alone(self):
        self.assertEqual(self.table, sorted(set(self.table)))
        self.assertTrue(self.table)
        self.assertFalse({"--version", "--version-json"} & self.known)

    def test_array_size_is_deduced_from_the_entries(self):
        # A hand-written count let two flag additions merge cleanly into a short array.
        header = read(HEADER)
        self.assertIn("kEarlyScanValueOptions = std::to_array<std::string_view>({", header)
        self.assertIsNone(re.search(r"std::array<std::string_view, \d+> kEarlyScanValueOptions", header))

    def test_every_client_value_reader_flag_is_in_the_table(self):
        readers = set()
        for path in source_files():
            readers |= reader_options(path.read_text(encoding="utf-8", errors="replace"))
        self.assertGreater(len(readers), 50)
        self.assertEqual(sorted(readers - self.known), [])

    def test_every_server_value_option_is_in_the_table(self):
        options = server_value_options(read(SERVER))
        self.assertIn("--seed", options)
        self.assertIn("--root", options)
        self.assertEqual(sorted(options - self.known), [])

    def test_self_parsed_client_options_are_in_the_table_and_still_parsed(self):
        for option, anchor in SELF_PARSED.items():
            with self.subTest(option=option):
                self.assertIn(option, self.known)
                self.assertIn(f'"{option}"', read(anchor))

    def test_benchmark_report_value_options_are_in_the_table(self):
        options = array_options(read(BENCHMARK_REPORT), "const std::vector<std::string> options =")
        self.assertIn("--render-benchmark-frames", options)
        self.assertEqual(sorted(options - self.known), [])

    def test_temporal_plan_options_are_in_the_table(self):
        options = array_options(read(SCENARIO), "constexpr std::array<std::string_view, 13> flags")
        self.assertEqual(len(options), 13)
        self.assertEqual(sorted(options - self.known), [])

    def test_no_new_variable_flag_readers(self):
        count = sum(len(INDIRECT_VALUE_READER.findall(path.read_text(encoding="utf-8", errors="replace")))
                    for path in source_files())
        self.assertEqual(count, KNOWN_INDIRECT_READER_CALLS,
                         "a GetCommandLine*Option call takes its flag from a variable: add that "
                         "flag to kEarlyScanValueOptions and to SELF_PARSED or the extractors")

    def test_table_names_only_options_some_parser_mentions(self):
        sources = "".join(path.read_text(encoding="utf-8", errors="replace")
                          for path in source_files())
        for option in self.table:
            with self.subTest(option=option):
                self.assertIn(f'"{option}"', sources)


class ExtractorsFindWhatTheyShould(unittest.TestCase):
    """Prove the extractors see a new option, so the checks above go red on drift."""

    def test_reader_extractor_sees_new_flags_in_every_reader_spelling(self):
        text = ('a = GetCommandLineOption(argc, argv, "--new-text", "");\n'
                'b = GetCommandLineIntOption(\n    argc, argv, "--new-int", 3);\n'
                'c = GetCommandLineUInt64Option(argc, argv, "--new-wide", 3);\n'
                'd = HasCommandLineFlag(argc, argv, "--a-flag");\n')
        self.assertEqual(reader_options(text), {"--new-text", "--new-int", "--new-wide"})

    def test_server_extractor_separates_value_options_from_flags(self):
        text = ("ServerCliOptions ParseOptions(int argc, char* argv[]) {\n"
                "    for (;;) {\n"
                '        if (std::strcmp(arg, "--flag") == 0) {\n            options.flag = true;\n'
                '        } else if (std::strcmp(arg, "--valued") == 0) {\n'
                "            if (const char* v = next_value(i))\n                options.v = v;\n"
                '        } else if (std::strcmp(arg, "--other-flag") == 0) {\n'
                "            options.other = true;\n"
                "        } else {\n        }\n    }\n}\n")
        self.assertEqual(server_value_options(text), {"--valued"})

    def test_variable_flag_reader_is_counted(self):
        self.assertEqual(len(INDIRECT_VALUE_READER.findall(
            'GetCommandLineOption(argc, argv, flag, {});')), 1)
        self.assertEqual(len(INDIRECT_VALUE_READER.findall(
            'GetCommandLineOption(argc, argv, "--x", {});')), 0)


if __name__ == "__main__":
    unittest.main()
