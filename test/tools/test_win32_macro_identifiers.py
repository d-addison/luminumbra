"""Reject C++ identifiers that the Win32 headers redefine as macros.

<windows.h> (via <windef.h>/<rpc.h>/<objbase.h>) defines `far`, `near`,
`interface`, `small`, `pascal`, `cdecl` and `hyper` as macros. Any src/
translation unit that includes it after a header using one of those names as
an identifier fails to compile on MSVC and MSYS2 only. Devel builds Windows
only on PR trains, so the break otherwise surfaces late (#1059, #1078).
"""

from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[2]
SOURCE_SUFFIXES = (".h", ".hpp", ".cpp", ".inl", ".cc")
BANNED = frozenset(("far", "near", "interface", "small", "pascal", "cdecl", "hyper"))

# Comments, string/char literals (including raw strings) and identifiers.
TOKENS = re.compile(
    r'//[^\n]*|/\*.*?\*/|R"(?P<delim>[^(\s"\\]*)\(.*?\)(?P=delim)"'
    r'|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'|\b[A-Za-z_]\w*\b',
    re.DOTALL,
)


# Access rights that carry no read, write or delete data access. Windows does not
# register the share mode of a handle opened only with these, so such a handle
# never denies another opener anything.
ATTRIBUTE_ONLY_ACCESS = frozenset(("0", "FILE_READ_ATTRIBUTES", "FILE_WRITE_ATTRIBUTES",
                                   "FILE_READ_EA", "READ_CONTROL", "SYNCHRONIZE"))
# Known product sites whose attribute-only handles are meant to pin paths (#2133).
ATTRIBUTE_ONLY_PIN_EXCEPTIONS = {
    "src/luminumbra_common/mods/NativePluginLoader.cpp": 1,
    "src/luminumbra_common/persistence/CreatedWorldArtifacts.h": 3,
}


def call_arguments(text, start):
    """Return the top-level arguments of the call whose '(' ends just before start."""
    depth, current, arguments = 0, [], []
    for char in text[start:]:
        if char in "([{":
            depth += 1
        elif char in ")]}":
            if depth == 0:
                arguments.append("".join(current).strip())
                return arguments
            depth -= 1
        elif char == "," and depth == 0:
            arguments.append("".join(current).strip())
            current = []
            continue
        current.append(char)
    return arguments


def attribute_only_share_denials(text):
    """Yield the line of each CreateFileW whose share mode denies but cannot bind."""
    for match in re.finditer(r"\bCreateFileW\s*\(", text):
        arguments = call_arguments(text, match.end())
        if len(arguments) < 3:
            continue
        # Access computed from a variable is unknown here and is not judged.
        access = set(re.findall(r"\b\w+\b", arguments[1]))
        denies = not ("FILE_SHARE_WRITE" in arguments[2] and "FILE_SHARE_DELETE" in arguments[2])
        if denies and access <= ATTRIBUTE_ONLY_ACCESS:
            yield text.count("\n", 0, match.start()) + 1


def banned_identifiers(text):
    """Yield (line, word) for each banned identifier outside comments and literals."""
    for match in TOKENS.finditer(text):
        word = match[0]
        if word in BANNED:
            yield text.count("\n", 0, match.start()) + 1, word


class Win32MacroIdentifiers(unittest.TestCase):
    def test_unreadable_manifest_fixture_uses_a_mandatory_lock(self):
        source = (ROOT / "test/tools/Lumpack_test.cpp").read_text(encoding="utf-8")
        body = source.split("TEST(LumpackTest, WindowsUnreadableManifestRefusesWhileOwningHandleRemainsOpen)", 1)[1]
        body = " ".join(body.split("#else", 1)[0].split())
        # Backup-intent readers can bypass share denial with a privileged
        # token. A byte-range lock must instead deny reads by other handles.
        self.assertIn("LockFileEx(", body)
        self.assertIn("LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY", body)
        self.assertIn("ReadFile(", body)
        self.assertIn("FILE_SHARE_READ", body)
        self.assertIn("std::unique_ptr<void, decltype(&CloseHandle)> owner(handle, &CloseHandle)", body)
        self.assertIn('ExpectRefusal(Invoke({"validate", tree.root}), "manifest_read")', body)
        self.assertLess(body.index("LockFileEx("), body.index("ReadFile("))
        self.assertLess(body.index("ReadFile("), body.index("ExpectRefusal("))
        self.assertLess(body.index("ExpectRefusal("), body.index("owner.reset()"))
        self.assertIn('EXPECT_EQ(Invoke({"validate", tree.root}).status, 0)', body)

    def test_privileged_posix_manifest_fixture_still_asserts_read_refusal(self):
        source = (ROOT / "test/tools/Lumpack_test.cpp").read_text(encoding="utf-8")
        body = source.split("TEST(LumpackTest, UnreadableManifestRefusesWhenOperatingSystemEnforcesPermissions)", 1)[1]
        body = " ".join(body.split("#endif", 1)[0].split())
        self.assertIn("if (readable) {", body)
        self.assertIn("ASSERT_TRUE(fs::create_directory(manifest))", body)
        self.assertIn('ExpectRefusal(Invoke({"validate", tree.root}), "manifest_read")', body)
        self.assertLess(body.index("probe.close()"), body.index("fs::remove(manifest)"))

    def test_diagnostic_json_strings_are_extracted_before_comparing_views(self):
        source = (ROOT / "test/rendering/diagnostic_capture_test.cpp").read_text(encoding="utf-8")
        source = " ".join(source.split())
        # These two submission members are string_view, unlike literal or
        # std::string operands. MSVC's rewritten equality candidates conflict
        # with JSON's implicit conversion unless the JSON string is extracted.
        for collection, field, member in (("meshes", "path", "mesh_path"),
                                           ("draws", "shader_variant", "shader_variant")):
            with self.subTest(member=member):
                self.assertIn(f'EXPECT_EQ(doc.at("{collection}")[0].at("{field}").get<std::string>(), '
                              f'Submission().{member});', source)

    def test_scanner_ignores_comments_and_literals(self):
        sample = (
            "// far and near in a comment\n"
            "/* interface */ const char* s = \"small far\";\n"
            "auto r = R\"x(near)x\"; char c = 'f';\n"
            "int far_state = 0; bool nearly = far_frame_settled(x);\n"
        )
        self.assertEqual(list(banned_identifiers(sample)), [])

    def test_scanner_reports_declarations_and_members(self):
        sample = "const auto far = f();\nint x = s.near;\nstruct interface {};\n"
        self.assertEqual(list(banned_identifiers(sample)),
                         [(1, "far"), (2, "near"), (3, "interface")])

    def test_share_scanner_flags_only_attribute_only_denials(self):
        sample = (
            "CreateFileW(p, FILE_READ_ATTRIBUTES, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);\n"
            "CreateFileW(p, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);\n"
            "CreateFileW(p, FILE_READ_ATTRIBUTES,\n"
            "            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, 0, 0, nullptr);\n"
            "CreateFileW(f(p, q), SYNCHRONIZE | READ_CONTROL, 0, nullptr, OPEN_EXISTING, 0, nullptr);\n"
            "CreateFileW(p, access | FILE_READ_ATTRIBUTES, FILE_SHARE_READ, nullptr, 0, 0, nullptr);\n"
        )
        self.assertEqual(list(attribute_only_share_denials(sample)), [1, 5])

    def test_share_mode_denials_request_data_access(self):
        # Windows ignores the share mode of an attribute-only handle, so a fixture
        # or pin that opens one to deny deletion, writes or renames denies nothing.
        offenders, counts = [], {}
        for directory in ("src", "test"):
            for path in sorted((ROOT / directory).rglob("*")):
                if path.suffix not in SOURCE_SUFFIXES or not path.is_file():
                    continue
                name = path.relative_to(ROOT).as_posix()
                for line in attribute_only_share_denials(path.read_text(encoding="utf-8", errors="replace")):
                    counts[name] = counts.get(name, 0) + 1
                    if counts[name] > ATTRIBUTE_ONLY_PIN_EXCEPTIONS.get(name, 0):
                        offenders.append(f"{name}:{line}")
        self.assertEqual(offenders, [], "request read, write or delete data access so the "
                         "share mode binds")
        self.assertEqual({name: counts.get(name, 0) for name in ATTRIBUTE_ONLY_PIN_EXCEPTIONS},
                         ATTRIBUTE_ONLY_PIN_EXCEPTIONS, "a known exception was fixed; remove it")

    def test_src_uses_no_win32_macro_identifiers(self):
        offenders = []
        for path in sorted((ROOT / "src").rglob("*")):
            if path.suffix not in SOURCE_SUFFIXES or not path.is_file():
                continue
            text = path.read_text(encoding="utf-8", errors="replace")
            offenders.extend(f"{path.relative_to(ROOT).as_posix()}:{line}: {word}"
                             for line, word in banned_identifiers(text))
        self.assertEqual(offenders, [], "Win32 headers define these names as macros; "
                         "rename the identifiers")


if __name__ == "__main__":
    unittest.main()
