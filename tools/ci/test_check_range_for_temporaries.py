#!/usr/bin/env python3
"""Tests for the range-for temporary lint (#1826)."""

import contextlib
import importlib.util
import io
from pathlib import Path
import re
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("check_range_for_temporaries",
                                              ROOT / "tools/ci/check_range_for_temporaries.py")
MODULE = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(MODULE)


def lines_of(source):
    return [finding.line for finding in MODULE.scan_text(source)]


def body(header):
    return f"void f() {{\n    {header} {{\n        use(check);\n    }}\n}}\n"


class FlaggedTests(unittest.TestCase):
    def test_reference_preserving_conditionals_and_commas_are_flagged(self):
        for expression in (
            "flag ? std::move(named) : std::move(Json::parse(t))",
            "flag ? std::move(Json::parse(t)) : std::move(named)",
            "(side_effect(), std::move(Json::parse(t)))",
            "(flag ? std::move(named) : (side_effect(), std::move(Json::parse(t))))",
            "flag ? std::move(named) : other ? std::move(named) : std::move(Json::parse(t))",
            "flag ? ::std::forward<Json>(named) : ::std::forward<Json>(Json::parse(t))",
            "flag ? std::forward<decltype(named)>(named) : std::forward<decltype(named)>(Json::parse(t))",
            "(first(), second(), std::move(Json::parse(t)))",
        ):
            with self.subTest(expression=expression):
                self.assertEqual(lines_of(body(f"for (auto&& x : {expression})")), [2])
        for expression in (
            "(std::move(Json::parse(t)), named)",
            "flag ? std::move(Json::parse(t)) : static_cast<const Json&>(named)",
            "flag ? static_cast<Json&&>(Json::parse(t)) : std::move(named)",
            "(side_effect(), Json::parse(t))",
            "flag ? named : other ? named : std::move(Json::parse(t))",
            "flag ? std::move(named) :",
            "(side_effect(),)",
            "std::forward<Json&>>((Json::parse(t)))",
        ):
            with self.subTest(quiet=expression):
                self.assertEqual(lines_of(body(f"for (auto&& x : {expression})")), [])

    def test_reinterpret_reference_casts_do_not_extend_xvalue_lifetimes(self):
        for operand in ("static_cast<Json&&>(Json::parse(t))", "std::move(Json::parse(t))"):
            with self.subTest(operand=operand):
                self.assertEqual(lines_of(body(
                    f"for (auto&& x : reinterpret_cast<const Json&&>({operand}))")), [2])

    def test_whitespace_splices_leave_msvc_active_loops_visible(self):
        for trailing in (" ", "\t", "\f", "\v"):
            for newline in ("\n", "\r\n"):
                with self.subTest(trailing=trailing, newline=newline):
                    self.assertEqual(lines_of(
                        f'// example \\{trailing}{newline}'
                        f'for (auto&& x : Json::parse(t).at("x")) {{}}{newline}'), [2])

    def test_the_1817_pre_fix_lines_are_flagged(self):
        for header in (
            'for (const auto& check : Json::parse(report.json).at("checks")) {',
            'for (const auto& check : Json::parse(x.evaluate().json).at("checks")) {',
        ):
            with self.subTest(header=header):
                self.assertEqual(lines_of(f"void f() {{\n    {header}\n        use(check);\n    }}\n}}\n"), [2])

    def test_member_access_forms_on_a_parse_temporary_are_flagged(self):
        for expression in (
            'Json::parse(text).at("checks")',
            'nlohmann::json::parse(text)["checks"]',
            "Json::parse(text)[0]",
            "Json::parse(text).items()",
            "Json::parse(text).get<std::vector<int>>()",
            'Json::parse(text).at("a").at("b")',
            'Json::parse(text) . at("a")',
            "Parser::Parse(text)->entries",
            "parse(text).values",
            "config.parse_report(text).entries",
            "ParseReport(text).entries",
            "Json::parse(\n        text)\n        .at(\"checks\")",
        ):
            with self.subTest(expression=expression):
                self.assertEqual(len(MODULE.scan_text(body(f"for (const auto& check : {expression})"))), 1)

    def test_grouping_parentheses_around_the_temporary_do_not_hide_it(self):
        for expression in ('(Json::parse(text)).at("a")', '(Json::parse(text).at("a"))',
                           '((Json::parse(text))).at("a")'):
            with self.subTest(expression=expression):
                self.assertEqual(len(MODULE.scan_text(body(f"for (auto& check : {expression})"))), 1)

    def test_reference_preserving_wrappers_do_not_hide_member_access(self):
        for expression in (
            'std::move(Json::parse(text).at("checks"))',
            'std::as_const(Json::parse(text)["a"])',
            'std::forward<Json&>(Json::parse(text).at("a"))',
            'std::ref(Json::parse(text).at("a"))',
            'std::cref(Json::parse(text).at("a"))',
            '::std::move(Json::parse(text).at("a"))',
            'static_cast<const Json&>(Json::parse(text).at("a"))',
            'static_cast<Json&&>(Json::parse(text).at("a"))',
            'const_cast<Json&>(Json::parse(text).at("a"))',
            'const_cast<Json&&>(Json::parse(text).at("a"))',
            'std::move(std::as_const(Json::parse(text).at("a")))',
            'std::move(Json::parse(text)).at("a")',
            'std::move(Json::parse(text))["a"]',
            'std::move(Parser::Parse(text))->entries',
            'std::move(std::as_const((Json::parse(text)))).at("a")',
            'std::move((Json::parse(text))).at("a")',
            'std::move((Json::parse(text).at("a")))',
            'std::forward<std::vector<Json>&>(Json::parse(text)).at("a")',
            'static_cast<const std::vector<Json>&>(Json::parse(text)).at("a")',
            'const_cast < Json & > (Json::parse(text)).at("a")',
            'reinterpret_cast<Json&>(Json::parse(text).at("a"))',
            'reinterpret_cast<Json&&>(Json::parse(text)).at("a")',
        ):
            with self.subTest(expression=expression):
                self.assertEqual(lines_of(body(f"for (auto& check : {expression})")), [2])

    def test_a_reference_wrapper_around_a_bare_parse_result_is_flagged(self):
        # std::move and friends return a reference, so the range-for binds that
        # reference and the parse temporary dies at the end of the initializer.
        for expression in (
            "std::move(Json::parse(text))",
            "::std::move(Json::parse(text))",
            "move(Json::parse(text))",
            "std::forward<Json>(Json::parse(text))",
            "std::forward<Json&&>(Json::parse(text))",
            "std::forward < Json && > (Json::parse(text))",
            "std::as_const(Json::parse(text))",
            "std::move((Json::parse(text)))",
            "(std::move(Json::parse(text)))",
            "std::move(std::as_const(Json::parse(text)))",
            "std::move(std::move(Json::parse(text)))",
            "std::move(Parser::Parse(text))",
            "std::move(config.parse_report(text))",
            "std::move(Json::parse(\n        text))",
            "std::move ( Json::parse ( text ) )  ",
            "static_cast<Json&&>(std::move(Json::parse(text)))",
            "std::move(static_cast<const Json&>(Json::parse(text)))",
            "((:: std :: move(Json::parse(text))))",
            "std::move(flag ? named : std::move(Json::parse(text)))",
        ):
            with self.subTest(expression=expression):
                self.assertEqual(lines_of(body(f"for (auto& check : {expression})")), [2])

    def test_a_wrapped_bare_parse_result_reports_the_parse_callee(self):
        findings = MODULE.scan_text(body("for (auto& check : std::move(Json::parse(text)))"))
        self.assertEqual([(finding.line, finding.callee) for finding in findings], [(2, "parse")])

    def test_the_wrapped_bare_result_is_flagged_in_a_range_for_init_statement(self):
        self.assertEqual(lines_of(body("for (auto init = 0; auto& check : std::move(Json::parse(text)))")), [2])

    def test_wrapper_names_allow_only_standard_or_no_namespace_and_whitespace(self):
        for namespace in ("", "std::", "::std::", ":: std :: "):
            for wrapper in ("move", "as_const", "forward < Json & >", "ref", "cref"):
                with self.subTest(namespace=namespace, wrapper=wrapper):
                    expression = f'{namespace}{wrapper} (Json::parse(text).at("a"))'
                    self.assertEqual(lines_of(body(f"for (auto& check : {expression})")), [2])

    def test_a_real_loop_after_a_spliced_crlf_comment_keeps_its_line(self):
        source = (
            "void f() {\r\n"
            "    // example: \\\r\n"
            '    for (auto& check : Json::parse(text).at("a")) {}\r\n'
            '    for (auto& check : Json::parse(text).at("a")) {}\r\n'
            "}\r\n"
        )
        self.assertEqual(lines_of(source), [4])

    def test_the_range_for_init_statement_form_is_flagged(self):
        source = body('for (int i = 0; const auto& check : Json::parse(text).at("checks"))')
        self.assertEqual(lines_of(source), [2])

    def test_structured_bindings_and_template_declarations_are_flagged(self):
        for declaration in ("auto& [key, value]", "const std::pair<int, int>& entry",
                            "const std::map<int, int>& entry"):
            with self.subTest(declaration=declaration):
                source = body(f'for ({declaration} : Json::parse(text).at("table"))')
                self.assertEqual(lines_of(source), [2])

    def test_a_multi_line_header_reports_the_line_of_the_call(self):
        source = (
            "void f() {\n"
            "    for (const auto& check :\n"
            "         Json::parse(\n"
            "             text)\n"
            '             .at("checks")) {\n'
            "        use(check);\n"
            "    }\n"
            "}\n"
        )
        self.assertEqual(lines_of(source), [3])

    def test_each_loop_in_a_file_is_reported_with_its_own_line(self):
        source = (
            "void f() {\n"
            '    for (auto& a : Json::parse(x).at("a")) { use(a); }\n'
            "    for (auto& b : named) { use(b); }\n"
            '    for (auto& c : Json::parse(y)["c"]) { use(c); }\n'
            "}\n"
        )
        self.assertEqual(lines_of(source), [2, 4])

    def test_the_second_temporary_in_one_range_expression_is_reported(self):
        source = body('for (auto& check : Json::parse(a).at("x").size() ? Json::parse(b).at("y") : empty)')
        self.assertEqual(len(MODULE.scan_text(source)), 2)


class QuietTests(unittest.TestCase):
    def test_iterating_the_temporary_directly_is_quiet(self):
        # The pattern in test/common/GraphicsPresets_test.cpp.
        source = (
            "void f() {\n"
            '    for (const auto& value : nlohmann::json::parse(R"([null,true,0,"custom","ULTRA",{}])")) {\n'
            "        use(value);\n"
            "    }\n"
            "}\n"
        )
        self.assertEqual(lines_of(source), [])
        self.assertEqual(lines_of(body("for (const auto& check : Json::parse(text))")), [])

    def test_named_locals_are_quiet(self):
        source = (
            "void f() {\n"
            "    const auto report = Json::parse(text);\n"
            '    for (const auto& check : report.at("checks")) { use(check); }\n'
            '    for (const auto& check : Json::parse(text).at("a")) { use(check); }\n'
            "}\n"
        )
        self.assertEqual(lines_of(source), [4])
        self.assertEqual(lines_of(body('for (const auto& check : report.at("checks"))')), [])
        self.assertEqual(lines_of(body("for (const auto& check : parsed.items())")), [])

    def test_names_that_only_resemble_parse_are_quiet(self):
        for expression in ("parser.entries", "parsed(text).entries", "reparse(text).entries",
                           "Json::deparse(text).entries", "make_parse_table().entries"):
            with self.subTest(expression=expression):
                self.assertEqual(lines_of(body(f"for (const auto& check : {expression})")), [])

    def test_a_temporary_consumed_by_another_call_or_list_is_quiet(self):
        for expression in ('first(Json::parse(text).at("a"))',
                           'Json(std::move(Json::parse(t).at("a")))',
                           'std::move(Json(Json::parse(t).at("a")))',
                           'static_cast<Json>(Json::parse(t).at("a"))',
                           'const_cast<Json*>(Json::parse(t).at("a"))',
                           'std::string(Json::parse(t).at("a"))',
                           'std::make_unique<Json>(Json::parse(t).at("a"))',
                           '{Json::parse(text).at("a"), Json::parse(text).at("b")}',
                           'table[Json::parse(text).at("k")]',
                           'std::move({Json::parse(text).at("a")})',
                           'std::move(table[Json::parse(text).at("k")])'):
            with self.subTest(expression=expression):
                self.assertEqual(lines_of(body(f"for (const auto& check : {expression})")), [])

    def test_other_qualifications_and_member_calls_are_quiet(self):
        for callee in ("foo::move", "foo::std::move", "foo :: std :: move", "x.move", "x->move",
                       "x . move", "x -> move", "x.std::move", "x->std::move", "remove",
                       "foo::forward<Json&>", "x.forward<Json&>", "x->forward<Json&>",
                       "x.template forward<Json&>", "x->template move<Json>",
                       "foo::template forward<Json&>",
                       "foo<Json>::std::move", "foo::ref", "x.cref", "forward",
                       "std::static_cast<Json&>", "std::const_cast<Json&>",
                       "foo::static_cast<Json&>", "static_cast<Json>", "static_cast<Json*>"):
            with self.subTest(callee=callee):
                expression = f'{callee}(Json::parse(text).at("a"))'
                self.assertEqual(lines_of(body(f"for (auto& check : {expression})")), [])

    def test_wrapping_a_bare_parse_result_in_a_non_reference_wrapper_is_quiet(self):
        # std::ref and std::cref yield a reference_wrapper value, and the casts
        # to non-reference types yield a prvalue: both stay lifetime-extended.
        for callee in ("std::ref", "std::cref", "static_cast<Json>", "static_cast<const Json>",
                       "static_cast<Json*>", "const_cast<Json*>", "reinterpret_cast<Json*>",
                       "reinterpret_cast<Json>", "Json", "std::vector<Json>", "consume",
                       "foo::move", "x.move", "x->move", "foo::std::move", "std::static_cast<Json&>",
                       "foo::forward<Json&>", "forward"):
            with self.subTest(callee=callee):
                expression = f"{callee}(Json::parse(t))"
                self.assertEqual(lines_of(body(f"for (auto& check : {expression})")), [])

    def test_reference_casts_of_a_bare_parse_result_stay_quiet(self):
        # Only static_cast and const_cast preserve lifetime extension.
        for expression in (
            "static_cast<Json&>(Json::parse(text))",
            "static_cast<Json&&>(Json::parse(text))",
            "static_cast<const Json&>(Json::parse(text))",
            "static_cast<const volatile Json&>(Json::parse(text))",
            "static_cast<const std::vector<Json>&>(Json::parse(text))",
            "const_cast<Json&>(Json::parse(text))",
            "const_cast<Json&&>(Json::parse(text))",
            "reinterpret_cast<Json&>(Json::parse(text))",
            "reinterpret_cast<Json&&>(Json::parse(text))",
            "const_cast<Json&&>(static_cast<const Json&&>(Json::parse(text)))",
            "((static_cast<const Json&>((Json::parse(text)))))",
        ):
            with self.subTest(expression=expression):
                expected = [2] if expression.startswith("reinterpret_cast") else []
                self.assertEqual(lines_of(body(f"for (auto&& check : {expression})")), expected)

    def test_wrapping_a_bare_parse_result_is_quiet_when_it_is_not_the_whole_range(self):
        # named is a Json lvalue, so either conditional branch order yields an owning prvalue.
        for expression in ("flag ? std::move(Json::parse(t)) : named",
                           "flag ? named : std::move(Json::parse(t))",
                           "(flag ? std::move(Json::parse(t)) : named)",
                           "((flag ? named : std::move(Json::parse(t))))",
                           "flag ? named : (std::move(Json::parse(t)))",
                           "flag ? named : ::std::forward<Json>(Json::parse(t))",
                           "flag ? named : std::move((Json::parse(t)))",
                           "get_flag() ? named : std::move(Json::parse(t))",
                           "std::move(Json::parse(t), other)",
                           "std::move(helper(Json::parse(t)))",
                           "std::move({Json::parse(t)})",
                           "std::move(table[Json::parse(t)])"):
            with self.subTest(expression=expression):
                self.assertEqual(lines_of(body(f"for (auto& check : {expression})")), [])

    def test_a_grouped_bare_parse_result_stays_quiet(self):
        for expression in ("(Json::parse(t))", "((Json::parse(t)))", "Json::parse(t)"):
            with self.subTest(expression=expression):
                self.assertEqual(lines_of(body(f"for (auto& check : {expression})")), [])

    def test_a_parse_call_outside_the_range_expression_is_quiet(self):
        for header in ('for (const auto& check : checks_of(report)) { use(Json::parse(text).at("a")); }',
                       'for (int i = 0; i < Json::parse(text).at("n").get<int>(); ++i) { use(i); }',
                       'for (auto token = Json::parse(text).at("a"); token; token = next(token)) {}',
                       'for (auto& check : checks) { auto n = Json::parse(text).size(); use(n); }',
                       'for (;;) { use(Json::parse(text).at("a")); }'):
            with self.subTest(header=header):
                self.assertEqual(lines_of(f"void f() {{\n    {header}\n}}\n"), [])

    def test_a_ternary_before_the_range_colon_does_not_confuse_the_split(self):
        source = body('for (const auto& check : flag ? first : second)')
        self.assertEqual(lines_of(source), [])

    def test_comments_are_ignored(self):
        source = (
            "void f() {\n"
            '    // for (const auto& check : Json::parse(text).at("checks")) {\n'
            '    /* for (const auto& check : Json::parse(text).at("checks")) { */\n'
            "    for (const auto& check : named /* Json::parse(text).at(1) */) { use(check); }\n"
            "    for (const auto& check :\n"
            '         // Json::parse(text).at("checks")\n'
            "         named) { use(check); }\n"
            "}\n"
        )
        self.assertEqual(lines_of(source), [])

    def test_spliced_line_comments_are_ignored(self):
        for splice in ("\\\n", "\\\r\n", "\\\\\n", "\\\\\r\n", "\\\\ \n", "\\\\\t\r\n"):
            with self.subTest(splice=splice):
                source = (
                    "void f() {\n"
                    f"    // example: {splice}"
                    '    for (auto& check : Json::parse(text).at("a")) {}\n'
                    "    for (auto& check : named) {}\n"
                    "}\n"
                )
                ending = splice.removesuffix("\n").removesuffix("\r")
                self.assertEqual(lines_of(source), [3] if ending[-1].isspace() else [])

    def test_an_unspliced_backslash_does_not_extend_a_line_comment(self):
        source = (
            "void f() {\n"
            "    // example: \\x\n"
            '    for (auto& check : Json::parse(text).at("a")) {}\n'
            "}\n"
        )
        self.assertEqual(lines_of(source), [3])

    def test_nonportable_splices_with_trailing_whitespace_leave_the_loop_visible(self):
        # MSVC does not splice when horizontal whitespace follows the backslash.
        for trailing in (" ", "   ", "\t", " \t ", "\f", "\v"):
            for newline in ("\n", "\r\n"):
                with self.subTest(trailing=trailing, newline=newline):
                    source = (
                        f"void f() {{{newline}"
                        f"    // comment \\{trailing}{newline}"
                        f'    for (auto& check : Json::parse(text).at("a")) {{}}{newline}'
                        f"}}{newline}"
                    )
                    self.assertEqual(lines_of(source), [3])

    def test_consecutive_standard_and_whitespace_splices_keep_real_line_numbers(self):
        source = (
            "void f() {\n"
            "    // true splice \\\n"
            '    for (auto& check : Json::parse(text).at("hidden")) {}\\ \n'
            "    // blank splice \\ \n"
            '    for (auto& check : Json::parse(text).at("hidden_too")) {}\n'
            '    for (auto& check : Json::parse(text).at("seen")) {}\n'
            "}\n"
        )
        self.assertEqual(lines_of(source), [5, 6])

    def test_whitespace_followed_by_a_nonblank_does_not_splice_a_comment(self):
        for ending in ("\\ x", "\\\tx", "\\ \tx", "\\ ", "\\\t"):
            with self.subTest(ending=ending):
                source = f'// Json::parse(t) {ending}'
                self.assertEqual(lines_of(source), [])  # Includes an incomplete final line.
                if ending.endswith("x"):
                    source += '\nfor (auto& check : Json::parse(t).at("a")) {}\n'
                    self.assertEqual(lines_of(source), [2])

    def test_string_character_and_raw_string_literals_are_ignored(self):
        source = (
            "void f() {\n"
            '    const char* a = "for (auto& c : Json::parse(t).at(1)) {}";\n'
            '    const char* b = R"x(for (auto& c : Json::parse(t).at(1)) {})x";\n'
            "    const char c = '\"'; const int big = 1'000'000;\n"
            '    for (const auto& check : lookup("Json::parse(t).at(1)")) { use(check); }\n'
            '    for (const auto& check : lookup(R"(Json::parse(t).at(1))")) { use(check); }\n'
            "}\n"
        )
        self.assertEqual(lines_of(source), [])

    def test_literals_before_a_real_hit_do_not_shift_it(self):
        source = (
            "void f() {\n"
            '    const char* a = R"(line one\nline two "quoted" \' tick)";\n'
            "    const int big = 1'000'000;\n"
            '    for (auto& c : Json::parse(t).at("a")) { use(c); }\n'
            "}\n"
        )
        self.assertEqual(lines_of(source), [5])

    def test_the_exempt_marker_on_the_header_or_the_line_above_suppresses(self):
        marker = MODULE.EXEMPT
        above = (f"void f() {{\n    // {marker}: the value is copied\n"
                 '    for (auto& c : Json::parse(t).at("a")) { use(c); }\n}\n')
        beside = f'void f() {{\n    for (auto& c : Json::parse(t).at("a")) {{ use(c); }}  // {marker}\n}}\n'
        spread = (f"void f() {{\n    for (auto& c :  // {marker}\n"
                  '         Json::parse(t).at("a")) { use(c); }\n}\n')
        for source in (above, beside, spread):
            with self.subTest(source=source):
                self.assertEqual(lines_of(source), [])
        self.assertEqual(lines_of(f'// {marker}\n\nvoid f() {{\n    for (auto& c : Json::parse(t).at("a")) {{}}\n}}\n'),
                         [4])

    def test_unbalanced_input_does_not_raise(self):
        for source in ("for (auto& c : Json::parse(t).at(", "for (", 'for (auto& c : "unterminated', "}}}) for (:",
                       "for (auto& c : std::move(Json::parse(t))",
                       "for (auto& c : (flag ? named : std::move(Json::parse(t)))"):
            with self.subTest(source=source):
                self.assertEqual(lines_of(source), [])

    def test_unbalanced_wrapper_templates_are_quiet(self):
        for callee in ("std::forward<Json&>>", "static_cast<Json&>>", "std::forward>"):
            with self.subTest(callee=callee):
                expression = f'{callee}(Json::parse(text).at("a"))'
                self.assertEqual(lines_of(body(f"for (auto& check : {expression})")), [])


class CommandLineTests(unittest.TestCase):
    def run_main(self, *argv):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            status = MODULE.main(list(argv))
        return status, out.getvalue(), err.getvalue()

    def make_tree(self, files):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        root = Path(directory.name)
        for name, text in files.items():
            path = root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text, encoding="utf-8")
        return root

    def test_a_clean_tree_exits_zero(self):
        root = self.make_tree({"src/a.cpp": body("for (const auto& check : named)"),
                               "test/b.cpp": body("for (const auto& check : Json::parse(text))")})
        status, out, err = self.run_main("--root", str(root), "src", "test")
        self.assertEqual((status, err), (0, ""))
        self.assertIn("2 files scanned, 0 findings", out)

    def test_a_finding_exits_one_and_names_the_file_and_line(self):
        root = self.make_tree({"src/a.cpp": body("for (const auto& check : named)"),
                               "test/b.cpp": body('for (const auto& check : Json::parse(text).at("checks"))')})
        status, out, err = self.run_main("--root", str(root))
        self.assertEqual(status, 1)
        self.assertRegex(err, r"(?m)^test/b\.cpp:2: range-for binds a reference into the temporary "
                              r"returned by parse\(\)")
        self.assertNotIn("src/a.cpp", err)

    def test_explicit_paths_limit_the_scan(self):
        root = self.make_tree({"src/a.cpp": body('for (const auto& check : Json::parse(t).at("a"))'),
                               "test/b.cpp": body("for (const auto& check : named)")})
        self.assertEqual(self.run_main("--root", str(root), "test")[0], 0)
        self.assertEqual(self.run_main("--root", str(root), "src/a.cpp")[0], 1)

    def test_a_missing_path_exits_two(self):
        root = self.make_tree({"src/a.cpp": ""})
        status, _, err = self.run_main("--root", str(root), "nope")
        self.assertEqual(status, 2)
        self.assertIn("nope", err)

    def test_non_source_and_vendored_files_are_skipped(self):
        bad = body('for (const auto& check : Json::parse(t).at("a"))')
        root = self.make_tree({"src/notes.md": bad, "src/vendor/x.cpp": bad, "src/build/y.cpp": bad,
                               "src/ok.hpp": body("for (auto& c : named)")})
        status, out, _ = self.run_main("--root", str(root), "src")
        self.assertEqual(status, 0)
        self.assertIn("1 files scanned", out)


class RegistrationTests(unittest.TestCase):
    def test_the_docstring_names_the_transparent_wrappers(self):
        for wrapper in ("move", "as_const", "forward", "ref", "cref", "static_cast", "const_cast",
                        "reinterpret_cast"):
            with self.subTest(wrapper=wrapper):
                self.assertRegex(MODULE.__doc__, rf"\b{wrapper}\b")

    def test_the_check_runs_in_the_python_lane_and_ctest(self):
        spec = importlib.util.spec_from_file_location("range_for_ci_paths", ROOT / "tools/ci/ci_paths.py")
        gate = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(gate)
        self.assertEqual(gate.PYTHON_TESTS.count("tools/ci/test_check_range_for_temporaries.py"), 1)
        self.assertIn("tools/ci/check_range_for_temporaries.py", gate.PYTHON_MODULES)
        self.assertIn(("tools/ci/test_check_range_for_temporaries.py",), gate.python_test_commands(ROOT))
        # Native-only changes (C++ tests) skip the Python lane, so CTest must run it too.
        cmake = re.sub(r"\s+", " ", (ROOT / "test/CMakeLists.txt").read_text(encoding="utf-8"))
        self.assertIn('add_test(NAME RangeForTemporaryContract COMMAND "${Python3_EXECUTABLE}" -I -B '
                      "${CMAKE_SOURCE_DIR}/tools/ci/test_check_range_for_temporaries.py)", cmake)


class LiveRepositoryTests(unittest.TestCase):
    def test_the_tree_has_no_range_for_over_a_member_of_a_temporary(self):
        findings, scanned = MODULE.scan(ROOT)
        self.assertEqual(findings, [])
        self.assertGreater(scanned, 500)

    def test_the_known_safe_pattern_is_still_present_and_quiet(self):
        text = (ROOT / "test/common/GraphicsPresets_test.cpp").read_text(encoding="utf-8")
        self.assertRegex(text, r"for \(const auto& value : nlohmann::json::parse\(")
        self.assertEqual(MODULE.scan_text(text), [])


if __name__ == "__main__":
    unittest.main()
