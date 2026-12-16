import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_duplicate_types as dup  # noqa: E402


def clashes(files):
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        for rel, text in files.items():
            path = root / "src" / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text, encoding="utf-8")
        return dup.find_duplicates(root, ["src"])


class DuplicateTypes(unittest.TestCase):
    def test_same_name_different_bodies_is_reported(self):
        found = clashes(
            {
                "a.h": "namespace n { struct R { int x; }; }",
                "b.h": "namespace n { struct R { std::string s; int y; }; }",
            }
        )
        self.assertEqual(list(found), ["n::R"])

    def test_identical_bodies_are_fine(self):
        self.assertEqual(
            clashes({"a.h": "namespace n { struct R { int x; }; }", "b.h": "namespace n { struct  R {\n int x; }; }"}), {}
        )

    def test_other_namespace_is_a_different_type(self):
        self.assertEqual(
            clashes({"a.h": "namespace n { struct R { int x; }; }", "b.h": "namespace m { struct R { char c; }; }"}), {}
        )

    def test_forward_declaration_is_not_a_definition(self):
        self.assertEqual(
            clashes({"a.h": "namespace n { struct R; }", "b.h": "namespace n { struct R { int x; }; }"}), {}
        )

    def test_anonymous_namespace_is_skipped(self):
        self.assertEqual(
            clashes(
                {
                    "a.h": "namespace { struct R { int x; }; }",
                    "b.h": "namespace { struct R { char c; }; }",
                }
            ),
            {},
        )

    def test_conditional_branches_are_skipped(self):
        self.assertEqual(
            clashes(
                {
                    "a.h": "#ifndef G\n#define G\n#if defined(_WIN32)\nstruct R { int x; };\n#endif\n#endif\n",
                    "b.h": "#ifndef H\n#define H\n#if !defined(_WIN32)\nstruct R { char c; };\n#endif\n#endif\n",
                }
            ),
            {},
        )

    def test_include_guard_does_not_hide_definitions(self):
        found = clashes(
            {
                "a.h": "#ifndef G\n#define G\nstruct R { int x; };\n#endif\n",
                "b.h": "#pragma once\nstruct R { char c; };\n",
            }
        )
        self.assertEqual(list(found), ["R"])

    def test_nested_types_are_qualified_by_their_class(self):
        self.assertEqual(
            clashes({"a.h": "struct A { struct R { int x; }; };", "b.h": "struct B { struct R { char c; }; };"}), {}
        )
        found = clashes({"a.h": "struct A { struct R { int x; }; };", "b.h": "struct A { struct R { char c; }; };"})
        self.assertIn("A::R", found)

    def test_enum_class_with_base_and_comments_and_strings(self):
        found = clashes(
            {
                "a.h": 'enum class E : unsigned char { A, B }; // struct Z {\nconst char* s = "struct Q { int x; }";',
                "b.h": "enum class E : unsigned char { A, B, C };",
            }
        )
        self.assertEqual(list(found), ["E"])

    def test_template_parameter_is_not_a_type(self):
        files = {
            "a.h": "template<class T>\nstruct Box { T v; };\ntemplate<class T> inline T f(T x) { return x; }",
            "b.h": "template<class T>\nstruct Wrap { T w; };\ntemplate<class T> inline int g(T x) { return 1; }",
        }
        self.assertEqual(clashes(files), {})
        found = clashes({"a.h": "template<class T> struct Box { T v; };", "b.h": "template<class T> struct Box { T w; };"})
        self.assertEqual(list(found), ["Box"])

    def test_function_bodies_are_not_scanned(self):
        self.assertEqual(
            clashes(
                {
                    "a.h": "inline void f() { struct L { int x; }; }",
                    "b.h": "inline void g() { struct L { char c; }; }",
                }
            ),
            {},
        )

    def test_specialisations_for_different_types_do_not_clash(self):
        self.assertEqual({}, clashes({
            "a.h": "namespace std { template<> struct hash<A> { int a; }; }",
            "b.h": "namespace std { template<> struct hash<B> { int b; }; }",
        }))
        self.assertEqual(["std::hash<A>"], list(clashes({
            "a.h": "namespace std { template<> struct hash<A> { int a; }; }",
            "b.h": "namespace std { template<> struct hash< A > { int b; }; }",
        })))

    def test_export_macro_is_not_the_type_name(self):
        self.assertEqual({}, clashes({
            "a.h": "class SOME_API One final : public Base { int a; };",
            "b.h": "class SOME_API Two : public Base { int b; };",
        }))

    def test_out_of_class_definition_keeps_its_owner(self):
        self.assertEqual({}, clashes({
            "a.h": "struct One::State { int a; };",
            "b.h": "struct Two::State { int b; };",
        }))

    def test_first_party_headers_have_no_duplicates(self):
        root = Path(__file__).resolve().parents[2]
        self.assertEqual({}, dup.find_duplicates(root, ["src"]))


if __name__ == "__main__":
    unittest.main()
