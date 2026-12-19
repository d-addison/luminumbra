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
# Known product sites whose attribute-only handles are meant to pin paths. #2133 gave
# every remaining pin data access, so none are left; keep this empty.
ATTRIBUTE_ONLY_PIN_EXCEPTIONS: dict[str, int] = {}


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


def _native_code(text):
    """Blank comments/literals without changing offsets or line numbers."""
    return TOKENS.sub(lambda match: match[0] if re.fullmatch(r"[A-Za-z_]\w*", match[0])
                      else re.sub(r"[^\n]", " ", match[0]), text)


def _balanced_end(code, start, opening="(", closing=")"):
    depth = 0
    for offset in range(start, len(code)):
        if code[offset] == opening:
            depth += 1
        elif code[offset] == closing:
            depth -= 1
            if depth == 0:
                return offset
    return len(code)


def _native_calls(code, name):
    """Read balanced call arguments, including parent_path() and ternaries."""
    for match in re.finditer(rf"\b{re.escape(name)}\s*\(", code):
        start = match.end() - 1
        end = _balanced_end(code, start)
        if end == len(code):
            continue
        arguments = []
        argument_start = start + 1
        depth = 0
        for offset in range(argument_start, end):
            char = code[offset]
            if char in "([{":
                depth += 1
            elif char in ")]}":
                depth -= 1
            elif char == "," and depth == 0:
                arguments.append(code[argument_start:offset].strip())
                argument_start = offset + 1
        arguments.append(code[argument_start:end].strip())
        yield match.start(), arguments


def _local_zero_names(code, end):
    # Track straight-line zero initializers/assignments in lexical scopes. A
    # later assignment or shadowing declaration invalidates the earlier value.
    scopes = [{}]
    statements = re.compile(r"[{}]|\b(?P<name>[A-Za-z_]\w*)\s*=\s*(?P<value>[^;{}]+);")
    for match in statements.finditer(code, 0, end):
        if match[0] == "{":
            scopes.append({})
        elif match[0] == "}":
            if len(scopes) > 1:
                scopes.pop()
        else:
            scopes[-1][match["name"]] = bool(re.fullmatch(r"0[uUlL]*", match["value"].strip()))
    visible = {}
    for scope in scopes:
        visible.update(scope)
    return {name for name, zero in visible.items() if zero}


def computed_attribute_only_pins(text):
    """Find zero-based access masks, including local directory-open lambdas.

    This deliberately small source detector recognizes OR masks and zero
    locals/arguments; it does not attempt general C++ constant evaluation.
    """
    if "CreateFileW" not in text:
        return []
    code = _native_code(text)
    metadata = {"FILE_READ_ATTRIBUTES", "FILE_WRITE_ATTRIBUTES", "FILE_READ_EA",
                "SYNCHRONIZE", "READ_CONTROL"}

    def attribute_only(expression, zeros):
        parts = re.split(r"[\s|()]+", expression.strip())
        return bool(parts) and all(not part or part in metadata or part in zeros or
                                   re.fullmatch(r"0[uUlL]*", part) for part in parts)

    def denies_delete(arguments):
        return len(arguments) == 7 and all(
            not part or part in {"FILE_SHARE_READ", "FILE_SHARE_WRITE"} or
            re.fullmatch(r"0[uUlL]*", part)
            for part in re.split(r"[\s|()]+", arguments[2].strip()))

    offenders = set()
    for offset, arguments in _native_calls(code, "CreateFileW"):
        zeros = _local_zero_names(code, offset)
        if denies_delete(arguments) and zeros and attribute_only(arguments[1], zeros):
            offenders.add(text.count("\n", 0, offset) + 1)

    # A local lambda parameter can be zero at its caller even though the access
    # expression inside CreateFileW contains only the parameter's identifier.
    lambdas = re.compile(r"\bauto\s+(\w+)\s*=\s*\[[^]]*\]\s*\(([^)]*)\)\s*\{")
    for wrapper in lambdas.finditer(code):
        body_start = wrapper.end() - 1
        body_end = _balanced_end(code, body_start, "{", "}")
        parameters = []
        for part in wrapper[2].split(","):
            if part.strip():
                names = re.findall(r"[A-Za-z_]\w*", part)
                parameters.append(names[-1] if names else "")
        for call_offset, values in _native_calls(code[body_end + 1:], wrapper[1]):
            zeros = _local_zero_names(code, body_end + 1 + call_offset)
            zero_parameters = {parameter for parameter, value in zip(parameters, values)
                               if value in zeros or re.fullmatch(r"0[uUlL]*", value)}
            for offset, arguments in _native_calls(code[body_start:body_end], "CreateFileW"):
                if (denies_delete(arguments) and zero_parameters and
                        attribute_only(arguments[1], zero_parameters)):
                    offenders.add(text.count("\n", 0, body_start + offset) + 1)
    return sorted(offenders)


def unbraced_if_assertions(text):
    """Yield the line of each else-less `if` whose unbraced body is a gtest assertion.

    gtest's EXPECT_/ASSERT_ macros expand to an if/else, so GCC reports
    -Wdangling-else (an error under the first-party policy). Windows-only test
    code is compiled by GCC only on MSYS2 UCRT64, so Linux CI never sees it.
    """
    code = _native_code(text)
    for match in re.finditer(r"\bif\s*(?:constexpr\s*)?\(", code):
        if re.search(r"\belse\s*$", code[:match.start()]):
            continue  # `else if` bodies are covered by the outer chain
        close = _balanced_end(code, match.end() - 1)
        body = re.match(r"\s*((?:EXPECT|ASSERT)_[A-Z0-9_]+)\s*\(", code[close + 1:])
        if body is None:
            continue
        statement_end = _balanced_end(code, close + 1 + body.end() - 1)
        rest = code[statement_end + 1:]
        if not re.match(r"\s*;\s*else\b", rest):
            yield text.count("\n", 0, match.start()) + 1


class Win32MacroIdentifiers(unittest.TestCase):
    def test_computed_attribute_only_pin_scanner(self):
        call = ("CreateFileW(path.parent_path().c_str(), access | FILE_READ_ATTRIBUTES, "
                "FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, "
                "FILE_FLAG_BACKUP_SEMANTICS, nullptr);")
        for declaration in ("DWORD access = 0;", "const auto access = 0U;"):
            with self.subTest(declaration=declaration):
                self.assertEqual(computed_attribute_only_pins(
                    "void f() {\n" + declaration + "\n" + call + "\n}"), [3])
        wrapper = ("void f() {\nauto open_directory = [](const Path& path, DWORD access) {\n"
                   "return " + call + "\n};\nopen_directory(source.parent_path(), 0);\n}")
        self.assertEqual(computed_attribute_only_pins(wrapper), [3])
        for permitted in (
                "",
                call[:-2],
                "void f() { auto variadic = [](...) {}; " + call.replace(
                    "access |", "FILE_LIST_DIRECTORY |") + "}",
                wrapper.replace("parent_path(), 0", "parent_path(), FILE_LIST_DIRECTORY"),
                "void f() { DWORD access = 0; access = FILE_LIST_DIRECTORY; " + call + "}",
                "void f() { DWORD access = 0; { DWORD access = FILE_READ_DATA; " + call + "}}",
                "void f() { DWORD access = 0; } void g(DWORD access) {" + call + "}",
                "// " + call + "\nconst char* literal = R\"x(" + wrapper + ")x\";",
                "void f() { DWORD access = 0; " + call.replace(
                    "access |", "FILE_LIST_DIRECTORY | access |") + "}",
                "void f() { DWORD access = 0; " + call.replace(
                    "FILE_SHARE_WRITE", "FILE_SHARE_WRITE | FILE_SHARE_DELETE") + "}"):
            with self.subTest(permitted=permitted):
                self.assertEqual(computed_attribute_only_pins(permitted), [])

    def test_share_mode_denials_with_computed_zero_access_request_data_access(self):
        offenders = []
        for path in sorted((ROOT / "src").rglob("*")):
            if path.suffix in SOURCE_SUFFIXES and path.is_file():
                source = path.read_text(encoding="utf-8", errors="replace")
                offenders.extend(f"{path.relative_to(ROOT).as_posix()}:{line}"
                                 for line in computed_attribute_only_pins(source))
        self.assertEqual(offenders, [], "Zero-based directory pins need FILE_LIST_DIRECTORY; "
                         "attribute access does not register share-mode denials")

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

    def test_unbraced_if_assertion_scanner(self):
        flagged = ("if (h != nullptr)\n    EXPECT_TRUE(::CloseHandle(h));\nnext();\n"
                   "if (a) ASSERT_EQ(f(x, y), 1);\n")
        self.assertEqual(list(unbraced_if_assertions(flagged)), [1, 4])
        quiet = ("if (h) {\n    EXPECT_TRUE(b);\n}\n"
                 "if (reverse)\n    EXPECT_EQ(a, b);\nelse\n    EXPECT_EQ(b, a);\n"
                 "// if (x) EXPECT_TRUE(y);\nconst char* s = \"if (x) EXPECT_TRUE(y);\";\n"
                 "if (x) y = EXPECT_PURE(z);\n")
        self.assertEqual(list(unbraced_if_assertions(quiet)), [])

    def test_gtest_assertions_under_if_are_braced(self):
        offenders = []
        for path in sorted((ROOT / "test").rglob("*")):
            if path.suffix in SOURCE_SUFFIXES and path.is_file():
                source = path.read_text(encoding="utf-8", errors="replace")
                offenders.extend(f"{path.relative_to(ROOT).as_posix()}:{line}"
                                 for line in unbraced_if_assertions(source))
        self.assertEqual(offenders, [], "brace the if body: gtest assertions expand to if/else "
                         "and GCC rejects the dangling else (MSYS2 UCRT64 compiles Windows-only code)")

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

    def test_windows_including_tests_use_no_win32_macro_identifiers(self):
        # Any test that directly or transitively includes <windows.h> fails on
        # MSVC and MSYS2 if it uses Win32 macro names such as `far` or `small`.
        include_pattern = re.compile(r'#\s*include\s*[<"]([^>"]+)[>"]')
        windows_pattern = re.compile(r'#\s*include\s*<windows\.h>', re.IGNORECASE)
        sources: dict[str, str] = {}
        by_suffix: dict[str, list[str]] = {}
        for directory in ("src", "include", "test"):
            for path in sorted((ROOT / directory).rglob("*")):
                if path.suffix not in SOURCE_SUFFIXES or not path.is_file():
                    continue
                rel = path.relative_to(ROOT).as_posix()
                sources[rel] = path.read_text(encoding="utf-8", errors="replace")
                parts = rel.split("/")
                for index in range(len(parts)):
                    by_suffix.setdefault("/".join(parts[index:]), []).append(rel)
        windows_users = {rel for rel, text in sources.items() if windows_pattern.search(text)}
        changed = True
        while changed:
            changed = False
            for rel, text in sources.items():
                if rel in windows_users:
                    continue
                for include in include_pattern.findall(text):
                    normalized = include.replace("../", "").lstrip("./")
                    if any(candidate in windows_users for candidate in by_suffix.get(normalized, ())):
                        windows_users.add(rel)
                        changed = True
                        break
        offenders = []
        for rel in sorted(windows_users):
            if not rel.startswith("test/"):
                continue
            offenders.extend(f"{rel}:{line}: {word}" for line, word in banned_identifiers(sources[rel]))
        self.assertEqual(offenders, [], "tests that transitively include <windows.h> cannot use "
                         "Win32 macro identifiers; rename them")


if __name__ == "__main__":
    unittest.main()
