"""A refusal handler in tools/static_preview must not call a throwing filesystem function.

The capture tool reports a refusal on stderr and returns status 1. A `catch`
handler that then calls a throwing `std::filesystem` function, such as
`fs::is_directory(output)` on an output directory that became inaccessible, lets a
`filesystem_error` escape the handler: `std::terminate` runs and the refusal status
is lost (#1206). Inside a handler, a filesystem call must use its `std::error_code`
overload, or sit in a nested `try` block whose handler is `catch (...)`.

The check is lexical. It scans every `catch` body in tools/static_preview/*.cpp
with comments and string, character and raw-string literals blanked, and refuses:

* a call qualified with `std::filesystem::`, `filesystem::` or a namespace alias of
  it, to a function that has an error_code overload, whose last argument is not a
  `std::error_code` object declared in the same file; a predicate whose only argument
  is a `file_status` variable or itself a checked `status` call is accepted, while
  the status initializer or inner call still carries the overload check;
* an unguarded call to a local helper that throws (`Write`, `WriteJson`, `Read`,
  `SafePath`, `Require`).

It follows calls from catch bodies into functions defined in the scanned files,
transitively, using lexical, name-based matching. Registered refusal-path functions
are always scanned. It does not follow functions defined elsewhere or calls through
pointers, and cannot resolve overload ambiguity. Renderer-independent filesystem
tests exercise the failure-report helper separately from the capture binary.
"""

import re
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCANNED = "tools/static_preview/*.cpp"
THROWING = (
    "absolute canonical copy copy_file copy_symlink create_directories create_directory "
    "create_directory_symlink create_hard_link create_symlink current_path equivalent exists "
    "file_size hard_link_count is_block_file is_character_file is_directory is_empty is_fifo "
    "is_other is_regular_file is_socket is_symlink last_write_time permissions proximate "
    "read_symlink relative remove remove_all rename resize_file space status symlink_status "
    "temp_directory_path weakly_canonical"
).split()
PREDICATES = frozenset(
    "exists is_block_file is_character_file is_directory is_fifo is_other is_regular_file "
    "is_socket is_symlink".split()
)
HELPERS = ("Write", "WriteJson", "Read", "SafePath", "Require")
REFUSAL_PATH_FUNCTIONS = ("CanWriteFailureReport",)

LEXEMES = re.compile(
    r"(?P<comment>//(?:\\\r?\n|[^\n\\]|\\)*|/\*.*?(?:\*/|\Z))"
    r'|(?P<raw>(?<![\w$])(?:u8|u|U|L)?R"(?P<delim>[^\s()\\"]{0,16})\(.*?\)(?P=delim)")'
    r"|(?P<number>(?<![\w$])\d(?:[\w.]|'(?=\w)|(?<=[eEpP])[+-])*)"
    r'|(?P<string>"(?:\\.|[^"\\\n])*")'
    r"|(?P<char>'(?:\\.|[^'\\\n])*')",
    re.DOTALL,
)


def blank(source):
    """Replace comments and literals with spaces, keeping every newline and offset."""

    def erase(match):
        text = match.group(0)
        if match.lastgroup == "number":
            return text
        return "".join(ch if ch == "\n" else " " for ch in text)

    return LEXEMES.sub(erase, source)


def matching(code, open_at, opening, closing):
    """Index of the bracket closing the one at open_at, or -1."""
    depth = 0
    for index in range(open_at, len(code)):
        if code[index] == opening:
            depth += 1
        elif code[index] == closing:
            depth -= 1
            if depth == 0:
                return index
    return -1


def line_of(code, index):
    return code.count("\n", 0, index) + 1


def catch_bodies(code):
    for match in re.finditer(r"(?<![\w$])catch\s*\(", code):
        close = matching(code, match.end() - 1, "(", ")")
        if close < 0:
            continue
        brace = re.compile(r"\s*\{").match(code, close + 1)
        if not brace:
            continue
        start = brace.end() - 1
        end = matching(code, start, "{", "}")
        if end > start:
            yield start, end


def guarded_spans(code):
    """Bodies of `try` blocks that are followed by a `catch (...)` handler."""
    handler = re.compile(r"\s*catch\s*\(\s*\.\.\.\s*\)")
    for match in re.finditer(r"(?<![\w$])try\s*\{", code):
        start = match.end() - 1
        end = matching(code, start, "{", "}")
        if end > start and handler.match(code, end + 1):
            yield start, end


def split_arguments(text):
    pieces, depth, current = [], 0, []
    for ch in text:
        if ch in "([{":
            depth += 1
        elif ch in ")]}":
            depth -= 1
        if ch == "," and depth == 0:
            pieces.append("".join(current))
            current = []
        else:
            current.append(ch)
    pieces.append("".join(current))
    return [piece.strip() for piece in pieces if piece.strip()]


def filesystem_qualifiers(code):
    names = {"std::filesystem", "filesystem", "fs"}
    for alias in re.finditer(r"namespace\s+(\w+)\s*=\s*(?:::)?std::filesystem\s*;", code):
        names.add(alias.group(1))
    return names


def function_bodies(code, names=None):
    """Yield (name, start, end) for definitions, excluding calls and declarations."""
    keywords = {"if", "for", "while", "switch", "catch", "sizeof", "alignof", "noexcept"}
    suffix = re.compile(r"\s*(?:(?:const|noexcept)\b\s*(?:\([^{};]*\)\s*)?)*\{")
    for match in re.finditer(r"(?<![\w$])([A-Za-z_]\w*)\s*\(", code):
        name = match.group(1)
        if name in keywords or (names is not None and name not in names):
            continue
        close = matching(code, match.end() - 1, "(", ")")
        if close < 0:
            continue
        brace = suffix.match(code, close + 1)
        if brace:
            start = brace.end() - 1
            end = matching(code, start, "{", "}")
            if end > start:
                yield name, start, end


def scan_spans(code, spans):
    """Apply the same overload/helper/guard checks to catch or function bodies."""
    codes = set(re.findall(r"(?:std::)?error_code\s+(\w+)", code))
    qualifier = "|".join(re.escape(name) for name in sorted(filesystem_qualifiers(code), reverse=True))
    call = re.compile(
        r"(?<![\w$:.>])(?P<qual>(?:%s)\s*::\s*)(?P<name>%s)\s*\(" % (qualifier, "|".join(THROWING))
    )
    status_call = re.compile(r"(?:%s)\s*::\s*(?:symlink_)?status\s*\(" % qualifier)
    statuses = set(re.findall(r"(?:%s)\s*::\s*file_status\s+(\w+)" % qualifier, code))
    for declaration in re.finditer(r"\bconst\s+auto\s+(\w+)\s*=\s*", code):
        if status_call.match(code, declaration.end()):
            statuses.add(declaration.group(1))
    helper = re.compile(r"(?<![\w$:.>])(?P<name>%s)\s*\(" % "|".join(HELPERS))
    guards = list(guarded_spans(code))
    findings = []
    for start, end in spans:
        body = code[start:end]
        for match in list(call.finditer(body)) + list(helper.finditer(body)):
            at = start + match.start()
            if any(low < at < high for low, high in guards):
                continue
            open_at = start + match.end() - 1
            close = matching(code, open_at, "(", ")")
            arguments = split_arguments(code[open_at + 1 : close])
            name = match.group("name")
            if "qual" in match.groupdict() and match.group("qual"):
                if arguments and arguments[-1] in codes:
                    continue
                if name in PREDICATES and len(arguments) == 1 and (
                    arguments[0] in statuses or status_call.match(arguments[0])
                ):
                    continue
            findings.append((line_of(code, at), " ".join(code[at : close + 1].split())))
    return sorted(set(findings))


def scan_text(source):
    """Return (line, text) for each throwing call in an unguarded catch body."""
    code = blank(source)
    return scan_spans(code, catch_bodies(code))


def scan_function_bodies(source, names):
    """Apply catch-body checks to the whole body of each named definition."""
    code = blank(source)
    return scan_spans(code, ((start, end) for _, start, end in function_bodies(code, names)))


def called_functions(code, spans):
    """Collect unguarded calls, including project namespace qualifiers, excluding members/std."""
    call = re.compile(
        r"(?<![\w$:.>])(?P<qual>(?:::)?(?:[A-Za-z_]\w*\s*::\s*)*)"
        r"(?P<name>[A-Za-z_]\w*)\s*\("
    )
    guards = list(guarded_spans(code))
    names = set()
    for start, end in spans:
        for match in call.finditer(code, start, end):
            qualifier = re.sub(r"\s+", "", match.group("qual")).lstrip(":")
            name = match.group("name")
            if name in HELPERS or qualifier.startswith("std::"):
                continue
            if not any(low < match.start() < high for low, high in guards):
                names.add(name)
    return names


def refusal_path_functions(sources, registered=REFUSAL_PATH_FUNCTIONS):
    """Return reachable/registered definition names; visit each name at most once."""
    definitions = {}
    pending = set(registered)
    for source in sources.values():
        code = blank(source)
        pending.update(called_functions(code, catch_bodies(code)))
        for name, start, end in function_bodies(code):
            definitions.setdefault(name, []).append((code, start, end))
    visited = set()
    while pending:
        name = pending.pop()
        if name in visited or name not in definitions:
            continue
        visited.add(name)
        for code, start, end in definitions[name]:
            pending.update(called_functions(code, [(start, end)]) - visited)
    return visited


def scan_sources(sources, registered=REFUSAL_PATH_FUNCTIONS):
    """Scan an in-memory tree, reporting missing registry entries as findings too."""
    names = refusal_path_functions(sources, registered)
    findings = [
        ("<registry>", 1, "registered refusal-path function %s has no definition" % name)
        for name in sorted(set(registered) - names)
    ]
    for path, source in sources.items():
        for line, text in set(scan_text(source) + scan_function_bodies(source, names)):
            findings.append((path, line, text))
    return sorted(findings)


def scan_tree(root):
    """Return (relative file, line, text) findings for the refusal paths in root."""
    root = Path(root)
    return scan_sources(
        {path.relative_to(root).as_posix(): path.read_text(encoding="utf-8") for path in scanned_files(root)}
    )


def handler_count(source):
    return sum(1 for _ in catch_bodies(blank(source)))


def scanned_files(root=ROOT):
    return sorted(Path(root).glob(SCANNED))


class ScannerTests(unittest.TestCase):
    def wrap(self, handler):
        return "int run() {\n    try {\n        go();\n    } catch (const std::exception& e) {\n%s\n    }\n}\n" % handler

    def test_the_1206_handler_is_refused(self):
        source = self.wrap(
            '        if (owns && fs::is_directory(output) && !fs::exists(output / "failure.json")) {\n'
            "            report();\n        }"
        )
        self.assertEqual([line for line, _ in scan_text(source)], [5, 5])

    def test_each_throwing_filesystem_function_is_refused(self):
        for name in ("exists", "is_directory", "status", "remove", "remove_all", "file_size"):
            with self.subTest(name=name):
                found = scan_text(self.wrap("        std::filesystem::%s(path);" % name))
                self.assertEqual(len(found), 1)

    def test_namespace_alias_is_followed(self):
        source = "namespace stdfs = std::filesystem;\n" + self.wrap("        stdfs::exists(path);")
        self.assertEqual(len(scan_text(source)), 1)

    def test_unguarded_throwing_helper_is_refused(self):
        self.assertEqual(len(scan_text(self.wrap("        WriteJson(path, value);"))), 1)

    def test_error_code_overloads_are_accepted(self):
        source = self.wrap(
            "        std::error_code ec;\n"
            "        if (fs::is_directory(fs::status(output, ec)) && !ec) {}\n"
            "        const bool there = fs::exists(output / name, ec);\n"
            "        fs::remove(output / name, ec);\n"
        )
        self.assertEqual(scan_text(source), [])

    def test_wrong_error_code_name_is_refused(self):
        source = self.wrap("        fs::exists(output, other);")
        self.assertEqual(len(scan_text(source)), 1)

    def test_nested_try_with_catch_all_is_accepted(self):
        source = self.wrap(
            "        try {\n            WriteJson(path, value);\n            fs::remove(path);\n"
            "        } catch (...) {\n            // best effort\n        }"
        )
        self.assertEqual(scan_text(source), [])

    def test_nested_try_with_narrow_handler_is_refused(self):
        source = self.wrap(
            "        try {\n            fs::remove(path);\n        } catch (const std::logic_error&) {\n        }"
        )
        self.assertEqual(len(scan_text(source)), 1)

    def test_throwing_call_outside_a_handler_is_not_a_finding(self):
        source = "void f() {\n    if (fs::exists(path)) {}\n    try { WriteJson(p, v); } catch (...) {}\n}\n"
        self.assertEqual(scan_text(source), [])

    def test_comments_and_strings_are_ignored(self):
        source = self.wrap(
            '        // fs::exists(path) is only mentioned here\n        log("fs::remove(path)");\n'
            '        /* fs::is_directory(path) */ const char* raw = R"x(fs::status(p))x";\n'
        )
        self.assertEqual(scan_text(source), [])

    def test_member_calls_are_not_filesystem_calls(self):
        self.assertEqual(scan_text(self.wrap("        index.exists(path);\n        obj.Write(path);")), [])

    def test_registered_function_with_throwing_path_predicate_is_refused(self):
        source = (
            'bool CanWriteFailureReport() { const auto report_path = output / "failure.json"; '
            "return fs::exists(report_path); }"
        )
        found = scan_sources({"helper.cpp": source})
        self.assertEqual(len(found), 1)
        self.assertIn("fs::exists(report_path)", found[0][2])

    def test_registered_function_with_checked_status_is_accepted(self):
        for declaration in (
            "const auto report = fs::status(path, error);",
            "const auto report = fs::symlink_status(path, error);",
            "fs::file_status report = fs::status(path, error);",
            "std::filesystem::file_status report;",
        ):
            with self.subTest(declaration=declaration):
                source = (
                    "bool CanWriteFailureReport() { std::error_code error; "
                    "if (!fs::is_directory(fs::status(output, error)) || error) return false; "
                    + declaration
                    + " return !fs::exists(report); }"
                )
                self.assertEqual(scan_sources({"helper.cpp": source}), [])

    def test_file_status_predicate_does_not_hide_throwing_initializer(self):
        source = "void checked() { const auto report = fs::status(path); fs::exists(report); }"
        self.assertEqual(scan_function_bodies(source, {"checked"}), [(1, "fs::status(path)")])

    def test_catch_call_discovers_a_function_in_another_file(self):
        sources = {
            "main.cpp": self.wrap("        Luminumbra::Viewport::Inspect(output);"),
            "helper.cpp": "bool Inspect(const fs::path& p) { return fs::exists(p); }",
        }
        self.assertEqual(refusal_path_functions(sources, ()), {"Inspect"})
        self.assertEqual(scan_sources(sources, ()), [("helper.cpp", 1, "fs::exists(p)")])

    def test_discovery_is_transitive_and_cycles_are_bounded(self):
        source = (
            self.wrap("        First();")
            + "void First() { Second(); }\n"
            + "void Second() { First(); fs::remove(path); }\n"
        )
        sources = {"calls.cpp": source}
        self.assertEqual(refusal_path_functions(sources, ()), {"First", "Second"})
        self.assertEqual([text for _, _, text in scan_sources(sources, ())], ["fs::remove(path)"])

    def test_function_outside_refusal_path_is_not_scanned(self):
        sources = {"unrelated.cpp": "void Other() { fs::exists(report_path); }"}
        self.assertEqual(scan_sources(sources, ()), [])

    def test_guarded_calls_in_function_bodies_are_accepted(self):
        source = (
            "void CanWriteFailureReport() { "
            "try { fs::exists(path); WriteJson(path, value); } catch (...) {} }"
        )
        self.assertEqual(scan_sources({"helper.cpp": source}), [])

    def test_unguarded_helpers_and_narrow_guards_in_functions_are_refused(self):
        source = (
            "void checked() { WriteJson(path, value); "
            "try { fs::remove(path); } catch (const std::exception&) {} }"
        )
        self.assertEqual(len(scan_function_bodies(source, {"checked"})), 2)

    def test_guarded_std_and_member_calls_do_not_discover_functions(self):
        source = self.wrap(
            "        try { Guarded(); } catch (...) {}\n"
            "        std::Standard(); object.Member(); pointer->Member();"
        ) + "void Guarded() { fs::exists(p); } void Standard() {} void Member() {}"
        self.assertEqual(refusal_path_functions({"calls.cpp": source}, ()), set())

    def test_missing_registered_definition_is_a_finding(self):
        self.assertEqual(
            scan_sources({"declaration.cpp": "bool CanWriteFailureReport(const fs::path&);"}),
            [("<registry>", 1, "registered refusal-path function CanWriteFailureReport has no definition")],
        )

    def test_definitions_accept_qualifiers_but_not_calls_or_declarations(self):
        for suffix in ("", "const", "noexcept", "const noexcept", "noexcept(true)"):
            with self.subTest(suffix=suffix):
                source = (
                    "bool checked();\n"
                    "void caller() { checked(); if (checked()) { fs::exists(unrelated); } }\n"
                    "bool checked() %s { fs::exists(path); }\n" % suffix
                )
                self.assertEqual(scan_function_bodies(source, {"checked"}), [(3, "fs::exists(path)")])

    def test_comments_literals_and_incomplete_definitions_do_not_satisfy_registry(self):
        for source in (
            "// bool CanWriteFailureReport() { return fs::exists(path); }",
            'const char* example = "bool CanWriteFailureReport() {}";',
            "bool CanWriteFailureReport(",
            "bool CanWriteFailureReport() { fs::exists(path);",
        ):
            with self.subTest(source=source):
                findings = scan_sources({"helper.cpp": source})
                self.assertEqual(len(findings), 1)
                self.assertIn("has no definition", findings[0][2])


class ProductionSourceTests(unittest.TestCase):
    def test_the_scan_sees_the_refusal_handlers(self):
        files = scanned_files()
        self.assertEqual(
            {path.name for path in files},
            {"FailureReport.cpp", "ViewportProtocol.cpp", "ViewportServe.cpp", "main.cpp"},
        )
        handlers = {path.name: handler_count(path.read_text(encoding="utf-8")) for path in files}
        self.assertGreaterEqual(handlers["main.cpp"], 2)
        self.assertGreaterEqual(handlers["ViewportServe.cpp"], 2)

    def test_no_refusal_handler_calls_a_throwing_filesystem_function(self):
        self.assertEqual(scan_tree(ROOT), [], "Use the std::error_code overload or a nested try with catch (...)")

    def test_failure_report_is_called_and_discovered_from_a_catch(self):
        sources = {path.name: path.read_text(encoding="utf-8") for path in scanned_files()}
        code = blank(sources["main.cpp"])
        self.assertIn("CanWriteFailureReport", called_functions(code, catch_bodies(code)))
        self.assertIn("CanWriteFailureReport", refusal_path_functions(sources, ()))

    def test_every_registered_function_has_a_definition(self):
        definitions = {
            name
            for path in scanned_files()
            for name, _, _ in function_bodies(blank(path.read_text(encoding="utf-8")))
        }
        self.assertTrue(set(REFUSAL_PATH_FUNCTIONS).issubset(definitions))

    def test_registered_with_the_python_lane(self):
        text = (ROOT / "tools/ci/ci_paths.py").read_text(encoding="utf-8")
        self.assertEqual(text.count('"tools/static_preview/test_refusal_filesystem_calls.py"'), 1)


if __name__ == "__main__":
    if len(sys.argv) > 1 and sys.argv[1] == "--scan":
        if len(sys.argv) != 3:
            sys.exit("usage: test_refusal_filesystem_calls.py --scan ROOT")
        results = scan_tree(sys.argv[2])
        for path, line, text in results:
            print("%s:%d: %s" % (path, line, text))
        sys.exit(1 if results else 0)
    unittest.main()
