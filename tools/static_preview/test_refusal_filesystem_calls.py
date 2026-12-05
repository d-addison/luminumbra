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
  is itself a checked `status` call is accepted, the inner call carries the check;
* an unguarded call to a local helper that throws (`Write`, `WriteJson`, `Read`,
  `SafePath`, `Require`).

It does not follow calls into other functions, so a throwing function reached
through a helper is not seen. A real-process probe is not possible without a GL
context: the capture binary links the renderer module and can only enter the
refusal path after it created its own output directory.
"""

import re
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


def scan_text(source):
    """Return (line, text) for each throwing call in a catch body outside a guarded try."""
    code = blank(source)
    codes = set(re.findall(r"(?:std::)?error_code\s+(\w+)", code))
    qualifier = "|".join(re.escape(name) for name in sorted(filesystem_qualifiers(code), reverse=True))
    call = re.compile(
        r"(?<![\w$:.>])(?P<qual>(?:%s)\s*::\s*)(?P<name>%s)\s*\(" % (qualifier, "|".join(THROWING))
    )
    status_call = re.compile(r"(?:%s)\s*::\s*(?:symlink_)?status\s*\(" % qualifier)
    helper = re.compile(r"(?<![\w$:.>])(?P<name>%s)\s*\(" % "|".join(HELPERS))
    guards = list(guarded_spans(code))
    findings = []
    for start, end in catch_bodies(code):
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
                if name in PREDICATES and len(arguments) == 1 and status_call.match(arguments[0]):
                    continue
            findings.append((line_of(code, at), " ".join(code[at : close + 1].split())))
    return sorted(set(findings))


def handler_count(source):
    return sum(1 for _ in catch_bodies(blank(source)))


def scanned_files():
    return sorted(ROOT.glob(SCANNED))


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


class ProductionSourceTests(unittest.TestCase):
    def test_the_scan_sees_the_refusal_handlers(self):
        files = scanned_files()
        self.assertEqual({path.name for path in files}, {"ViewportProtocol.cpp", "ViewportServe.cpp", "main.cpp"})
        handlers = {path.name: handler_count(path.read_text(encoding="utf-8")) for path in files}
        self.assertGreaterEqual(handlers["main.cpp"], 2)
        self.assertGreaterEqual(handlers["ViewportServe.cpp"], 2)

    def test_no_refusal_handler_calls_a_throwing_filesystem_function(self):
        for path in scanned_files():
            with self.subTest(path=path.name):
                found = scan_text(path.read_text(encoding="utf-8"))
                self.assertEqual(
                    found,
                    [],
                    "%s: use the std::error_code overload or a nested try with catch (...)" % path.name,
                )

    def test_registered_with_the_python_lane(self):
        text = (ROOT / "tools/ci/ci_paths.py").read_text(encoding="utf-8")
        self.assertEqual(text.count('"tools/static_preview/test_refusal_filesystem_calls.py"'), 1)


if __name__ == "__main__":
    unittest.main()
