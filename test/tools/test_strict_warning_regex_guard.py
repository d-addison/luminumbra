"""Keep std::regex out of translation units built with the strict warning policy.

GCC 13 reports a false maybe-uninitialized inside libstdc++'s std::regex compiler
at -O1 under ASan. The strict first-party helper makes warnings fatal, so a new
strict translation unit that compiles std::regex fails only in the Debug ASan
build (#1947). One source is documented and demoted in test/CMakeLists.txt; this
guard pins that set so a second one cannot appear unnoticed. Use a plain
character scan instead of a regex in strict-policy sources.
"""

from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[2]

# The only strict-policy sources allowed to compile std::regex, each with the
# scoped Debug ASan demotion documented in test/CMakeLists.txt.
ALLOWED_REGEX_SOURCES = frozenset({"test/rendering/diagnostic_bundle_test.cpp"})

# Directories whose CMake files declare strict-policy targets.
CMAKE_FILES = ("CMakeLists.txt", "src/CMakeLists.txt", "test/CMakeLists.txt", "tools/CMakeLists.txt")
COMMON_SOURCES_FILE = "src/luminumbra_common/sources.cmake"
SOURCE_SUFFIXES = (".cpp", ".cc", ".cxx", ".h", ".hpp", ".inl")

COMMENTS = re.compile(r"(?m)#[^\n]*")
COMMAND = re.compile(r"\b([A-Za-z_][A-Za-z0-9_]*)\s*\(([^()]*(?:\([^()]*\)[^()]*)*)\)")
ITEMS = re.compile(r"\bIN\s+ITEMS\b")

# Comments, string/char literals (including raw strings), then regex facilities.
CXX_TOKENS = re.compile(
    r'//[^\n]*|/\*.*?\*/|R"(?P<delim>[^(\s"\\]*)\(.*?\)(?P=delim)"'
    r'|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\''
    r'|(?P<include>#\s*include\s*<regex>)|(?P<use>\bstd::(?:regex\w*|sregex\w*|cregex\w*|wregex\w*'
    r'|smatch|cmatch|match_results|sub_match|regex_\w+))',
    re.DOTALL,
)


def regex_uses(text):
    """Yield (line, text) for each std::regex facility or <regex> include in code."""
    for match in CXX_TOKENS.finditer(text):
        if match["include"] or match["use"]:
            yield text.count("\n", 0, match.start()) + 1, match[0]


def cmake_commands(text):
    """Yield (lowercase command, argument tokens) from CMake text."""
    text = COMMENTS.sub("", text)
    for match in COMMAND.finditer(text):
        yield match[1].lower(), match[2].split()


def strict_targets_and_sources(cmake_text, base):
    """Return ({strict target names}, {target: [repo-relative source paths]}) for one CMake file."""
    strict, sources = set(), {}
    for command, args in cmake_commands(cmake_text):
        if command == "luminumbra_configure_first_party_target" and args:
            strict.add(args[0])
        elif command in ("add_executable", "add_library") and args:
            files = [a for a in args[1:] if a.endswith(SOURCE_SUFFIXES) and "${" not in a]
            sources.setdefault(args[0], []).extend((Path(base) / f).as_posix() for f in files)
    return strict, sources


def foreach_strict_targets(cmake_text):
    """Targets listed in a foreach(... IN ITEMS ...) that applies the strict helper."""
    result = set()
    for match in re.finditer(r"foreach\s*\(\s*(\w+)\s+IN\s+ITEMS(.*?)\)\s*"
                             r"luminumbra_configure_first_party_target\s*\(\s*\$\{\1\}\s*\)",
                             COMMENTS.sub("", cmake_text), re.S):
        result.update(match[2].split())
    return result


def normalise(path):
    parts = []
    for part in Path(path).parts:
        if part == "..":
            if parts:
                parts.pop()
        elif part != ".":
            parts.append(part)
    return "/".join(parts)


def strict_sources(root):
    """Map each repo-relative strict-policy source to the targets that compile it."""
    result = {}
    for cmake in CMAKE_FILES:
        text = (root / cmake).read_text(encoding="utf-8")
        base = Path(cmake).parent
        strict, targets = strict_targets_and_sources(text, base)
        strict |= foreach_strict_targets(text)
        for target in strict:
            for source in targets.get(target, []):
                result.setdefault(normalise(source), set()).add(target)
    sources_text = (root / COMMON_SOURCES_FILE).read_text(encoding="utf-8")
    prefix = Path(COMMON_SOURCES_FILE).parent.as_posix()
    for listed in re.findall(r"\$\{CMAKE_CURRENT_LIST_DIR\}/(\S+\.(?:cpp|cc|cxx))", COMMENTS.sub("", sources_text)):
        result.setdefault(f"{prefix}/{listed}", set()).add("luminumbra_common")
    return result


def strict_regex_sources(root):
    found = {}
    for source, targets in sorted(strict_sources(root).items()):
        path = root / source
        if path.is_file():
            hits = list(regex_uses(path.read_text(encoding="utf-8", errors="replace")))
            if hits:
                found[source] = (sorted(targets), hits)
    return found


class StrictWarningRegexGuard(unittest.TestCase):
    def test_scanner_ignores_comments_and_literals(self):
        sample = (
            "// std::regex in a comment\n"
            '/* #include <regex> */ const char* s = "std::regex";\n'
            'auto r = R"x(std::regex_search)x";\n'
        )
        self.assertEqual(list(regex_uses(sample)), [])

    def test_scanner_reports_includes_and_uses(self):
        sample = "#include <regex>\nconst std::regex a(\"x\");\nbool b = std::regex_search(s, m, a);\n"
        self.assertEqual([line for line, _ in regex_uses(sample)], [1, 2, 3])

    def test_cmake_parser_resolves_strict_targets_and_sources(self):
        text = (
            "add_executable(strict_one\n    a/one_test.cpp\n    ../tools/helper.cpp\n    ${GENERATED})\n"
            "add_executable(loose_one b/two_test.cpp)\n"
            "# luminumbra_configure_first_party_target(commented)\n"
            "luminumbra_configure_first_party_target(strict_one)\n"
        )
        strict, sources = strict_targets_and_sources(text, "test")
        self.assertEqual(strict, {"strict_one"})
        self.assertEqual([normalise(s) for s in sources["strict_one"]], ["test/a/one_test.cpp", "tools/helper.cpp"])
        self.assertEqual([normalise(s) for s in sources["loose_one"]], ["test/b/two_test.cpp"])

    def test_foreach_helper_list_is_strict(self):
        text = "foreach(T IN ITEMS\n  alpha\n  beta\n)\n  luminumbra_configure_first_party_target(${T})\nendforeach()\n"
        self.assertEqual(foreach_strict_targets(text), {"alpha", "beta"})

    def test_scanner_is_not_vacuous(self):
        sources = strict_sources(ROOT)
        self.assertIn("test/rendering/diagnostic_bundle_test.cpp", sources)
        self.assertIn("test/common/WorldAnomalySweep_test.cpp", sources)
        self.assertIn("src/luminumbra_common/world/WorldAnomalySweep.cpp", sources)
        self.assertGreater(len(sources), 100)

    def test_only_the_documented_suppressed_source_compiles_std_regex(self):
        found = strict_regex_sources(ROOT)
        detail = "\n".join(
            f"  {source} (targets {', '.join(targets)}): first use line {hits[0][0]}"
            for source, (targets, hits) in sorted(found.items())
        )
        self.assertEqual(
            set(found),
            set(ALLOWED_REGEX_SOURCES),
            "std::regex in a strict-warning source breaks the Debug ASan build (GCC 13 libstdc++ "
            "maybe-uninitialized). Replace it with a plain character scan.\n" + detail,
        )
        self.assertEqual(len(found), 1)

    def test_allowed_source_keeps_its_scoped_demotion(self):
        tests_cmake = (ROOT / "test/CMakeLists.txt").read_text(encoding="utf-8")
        for source in ALLOWED_REGEX_SOURCES:
            relative = source.removeprefix("test/")
            self.assertIn(f"set_source_files_properties({relative} PROPERTIES", tests_cmake)
        self.assertEqual(tests_cmake.count("-Wno-error=maybe-uninitialized"), len(ALLOWED_REGEX_SOURCES))


if __name__ == "__main__":
    unittest.main()
