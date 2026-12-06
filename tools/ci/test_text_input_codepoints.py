"""Keyboard text must reach RmlUi as a full code point (#556).

``Rml::Context::ProcessTextInput`` is overloaded for ``Rml::Character`` (a char32_t enum
class), ``char`` and ``const Rml::String&``. An ``unsigned int`` code point, which is what
GLFW's character callback delivers, converts implicitly only to ``char``, so every code
point above U+007F silently lost its upper bytes (U+00E9 was dropped, U+0436 typed '6').

The check refuses any ``ProcessTextInput(...)`` call under src, include and test whose
argument is not visibly one of:

* ``static_cast<Rml::Character>(...)``, ``Rml::Character{...}`` or ``Rml::Character(...)``;
* a string literal, or ``Rml::String`` / ``std::string`` built from one;
* a character literal (an ASCII ``char``).

It is lexical: comments are ignored, string and character literals are skipped when
matching parentheses, and the argument is judged by its leading tokens only.
"""

import importlib.util
import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCAN_ROOTS = ("src", "include", "test")
SOURCE_SUFFIXES = {".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx", ".inl", ".ipp", ".tpp"}
SKIP_PARTS = {".git", "__pycache__", "build", "third_party", "_deps", "vendor"}

CALL = re.compile(r"(?<![\w$])ProcessTextInput\s*\(")
SAFE_ARGUMENT = re.compile(
    r"""^(?:
        static_cast\s*<\s*(?:::)?(?:Rml\s*::\s*)?Character\s*>\s*\(.*\)
      | (?:::)?(?:Rml\s*::\s*)?Character\s*[({].*[)}]
      | (?:u8|u|U|L)?"(?:[^"\\]|\\.)*"
      | (?:::)?(?:Rml\s*::\s*String|std\s*::\s*string)\s*[({]\s*(?:u8|u|U|L)?".*[)}]
      | (?:u8|u|U|L)?'(?:[^'\\]|\\.)+'
    )$""",
    re.VERBOSE | re.DOTALL,
)


def blank_comments(text):
    """Return (text, masked): comments blanked; masked also blanks literal contents.

    Both keep the original length and newlines, so offsets agree. The masked copy is used
    to find calls and match parentheses; the other is used to judge an argument.
    """
    out, masked = [], []
    i, n = 0, len(text)
    while i < n:
        two = text[i:i + 2]
        if two == "//" or two == "/*":
            if two == "//":
                end = text.find("\n", i)
                end = n if end < 0 else end
            else:
                end = text.find("*/", i + 2)
                end = n if end < 0 else end + 2
            blank = "".join(c if c == "\n" else " " for c in text[i:end])
            out.append(blank)
            masked.append(blank)
            i = end
        elif text[i] in "\"'":
            quote, j = text[i], i + 1
            while j < n and text[j] != quote and text[j] != "\n":
                j += 2 if text[j] == "\\" else 1
            literal = text[i:j + 1]
            out.append(literal)
            masked.append(quote + "_" * (len(literal) - 2) + quote if len(literal) > 1 else literal)
            i = j + 1
        else:
            out.append(text[i])
            masked.append(text[i])
            i += 1
    return "".join(out), "".join(masked)


def call_end(masked, start):
    """Return the offset of the parenthesis that closes the call opened just before start."""
    depth = 1
    for i in range(start, len(masked)):
        if masked[i] in "([{":
            depth += 1
        elif masked[i] in ")]}":
            depth -= 1
            if depth == 0:
                return i
    return len(masked)


def violations(source):
    """Return (line, argument) for every ProcessTextInput call with an unproven argument."""
    text, masked = blank_comments(source)
    found = []
    for match in CALL.finditer(masked):
        argument = " ".join(text[match.end():call_end(masked, match.end())].split())
        if not SAFE_ARGUMENT.match(argument):
            found.append((text.count("\n", 0, match.start()) + 1, argument))
    return found


def scan(root):
    findings, scanned = [], 0
    for name in SCAN_ROOTS:
        base = root / name
        for path in sorted(base.rglob("*")) if base.exists() else ():
            if (path.suffix not in SOURCE_SUFFIXES or not path.is_file()
                    or SKIP_PARTS & set(path.relative_to(root).parts)):
                continue
            scanned += 1
            text = path.read_text(encoding="utf-8", errors="replace")
            findings.extend((path.relative_to(root).as_posix(), line, argument)
                            for line, argument in violations(text))
    return findings, scanned


class FlaggedTests(unittest.TestCase):
    def test_the_pre_fix_call_is_flagged(self):
        source = ("void Rml_UIManager::CharCallback(GLFWwindow*, unsigned int codepoint) {\n"
                  "    if (s_active_manager && s_active_manager->m_context) {\n"
                  "        s_active_manager->m_context->ProcessTextInput(codepoint);\n"
                  "    }\n}\n")
        self.assertEqual(violations(source), [(3, "codepoint")])

    def test_integer_typed_arguments_are_flagged(self):
        for argument in ("codepoint", "static_cast<int>(cp)", "static_cast<char>(cp)", "0xe9",
                         "text[0]", "(Rml::Character)cp", "cp, extra", "Rml::Character"):
            with self.subTest(argument=argument):
                self.assertEqual(violations(f"ctx.ProcessTextInput({argument});"),
                                 [(1, argument)])

    def test_a_multiline_argument_is_judged_whole(self):
        self.assertEqual(violations("ctx->ProcessTextInput(\n    codepoint);"), [(1, "codepoint")])

    def test_a_nested_call_does_not_hide_the_argument(self):
        self.assertEqual(violations("ctx.ProcessTextInput(narrow(cp));"), [(1, "narrow(cp)")])


class AcceptedTests(unittest.TestCase):
    def test_full_code_point_and_string_forms_are_accepted(self):
        for argument in ("static_cast<Rml::Character>(codepoint)",
                         "static_cast< Rml :: Character >( cp )",
                         "static_cast<Character>(cp)",
                         "Rml::Character{cp}", "Rml::Character(cp)",
                         '"\\xc3\\xa9"', 'u8"e"', 'Rml::String("abc)")', 'std::string{"x"}',
                         "'a'", "'\\n'"):
            with self.subTest(argument=argument):
                self.assertEqual(violations(f"ctx.ProcessTextInput({argument});"), [])

    def test_comments_and_literals_do_not_create_calls(self):
        source = ('// ctx.ProcessTextInput(codepoint);\n'
                  '/* ctx.ProcessTextInput(codepoint); */\n'
                  'const char* text = "ProcessTextInput(codepoint)";\n'
                  'ctx.ProcessTextInput(static_cast<Rml::Character>(cp)); // ProcessTextInput(cp)\n'
                  'MyProcessTextInput(cp);\n')
        self.assertEqual(violations(source), [])

    def test_a_paren_inside_a_string_does_not_end_the_argument(self):
        self.assertEqual(violations('ctx.ProcessTextInput(Rml::String(")("));'), [])


class LiveRepositoryTests(unittest.TestCase):
    def test_no_call_passes_an_integer_code_point(self):
        findings, scanned = scan(ROOT)
        self.assertEqual(findings, [])
        self.assertGreater(scanned, 500)

    def test_the_check_is_registered_with_the_python_test_runner(self):
        spec = importlib.util.spec_from_file_location("ci_paths_for_text_input", ROOT / "tools/ci/ci_paths.py")
        paths = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(paths)
        name = "tools/ci/test_text_input_codepoints.py"
        self.assertEqual(paths.PYTHON_TESTS.count(name), 1)
        self.assertIn((name,), paths.python_test_commands(ROOT))


if __name__ == "__main__":
    unittest.main()
