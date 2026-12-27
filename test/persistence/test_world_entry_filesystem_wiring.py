"""Static ownership guards; native filesystem qualification runs separately."""

from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/ci"))
from hang_guard import HANG_GUARD_SECONDS  # noqa: E402


PERSISTENCE = ROOT / "src/luminumbra_common/persistence"


def body(text, marker):
    masked = re.sub(
        r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'',
        lambda match: " " * len(match.group()), text, flags=re.S,
    )
    start = masked.index("{", text.index(marker))
    depth = 1
    for index in range(start + 1, len(masked)):
        depth += (masked[index] == "{") - (masked[index] == "}")
        if depth == 0:
            return text[start + 1:index]
    raise AssertionError(f"Unclosed function: {marker}")


def filesystem_path_calls(text):
    """Find direct path I/O, including aliases and iterator constructors.

    The sole approved adapter is checked separately, including its value-only
    status predicates. Default end iterators have no path and are allowed here.
    Scanning is bounded by the persistence sources' lengths.
    """
    masked = re.sub(
        r'//[^\n]*|/\*.*?\*/|R"(?P<delimiter>[^ ()\\\t\r\n]{0,16})\(.*?\)(?P=delimiter)"|'
        r'"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'',
        lambda match: " " * len(match.group()), text, flags=re.S,
    )
    aliases = {"std::filesystem"}
    declarations = re.findall(r"namespace\s+(\w+)\s*=\s*([\w\s:]+)\s*;", masked)
    for alias, target in declarations:
        if re.sub(r"\s+", "", target).removeprefix("::") in aliases:
            aliases.add(alias)
    namespace = "(?:" + "|".join(re.escape(alias).replace("::", r"\s*::\s*")
                                 for alias in sorted(aliases)) + ")"
    operations = (r"create_directories|create_directory|create_hard_link|create_symlink|"
                  r"create_directory_symlink|rename|remove|remove_all|copy|copy_file|copy_symlink|"
                  r"resize_file|permissions|last_write_time|exists|symlink_status|status|"
                  r"is_directory|is_regular_file|is_symlink|is_empty|file_size|hard_link_count|"
                  r"equivalent|directory_iterator|recursive_directory_iterator|canonical|weakly_canonical")
    sites = []
    if re.search(r"using\s+namespace\s+" + namespace + r"\s*;", masked):
        sites.append((1, "unqualified filesystem namespace import"))
    for match in re.finditer(namespace + r"\s*::\s*(" + operations + r")\b", masked):
        # Iterator declarations have a variable name between the type and '('.
        arguments = re.match(r"\s*(?:\w+\s*)?[({]\s*([^;]*)", masked[match.end():])
        if not arguments:
            if match[1] not in {"directory_iterator", "recursive_directory_iterator"}:
                sites.append((text.count("\n", 0, match.start()) + 1, match[1]))
            continue
        argument = arguments[1]
        if argument.startswith((")", "}")) and match[1] in {
                "directory_iterator", "recursive_directory_iterator"}:
            continue  # Default end iterator, with no path.
        sites.append((text.count("\n", 0, match.start()) + 1, match[1]))
    return sites


class WorldEntryFilesystemWiring(unittest.TestCase):
    def setUp(self):
        self.journal = (PERSISTENCE / "CreatedWorldArtifacts.h").read_text(encoding="utf-8")

    def test_native_path_identity_assertions_use_the_shared_handle_helper(self):
        for path in ("test/common/FilesystemPath_test.cpp",
                     "test/persistence/created_world_artifacts_test.cpp"):
            with self.subTest(path=path):
                source = (ROOT / path).read_text(encoding="utf-8")
                self.assertIsNone(re.search(r"\b(?:fs|std::filesystem)::equivalent\s*\(", source))
                self.assertIn('support/NativeFileIdentity.h"', source)
                self.assertIn("SameFileIdentity(", source)

    def test_verified_directory_readers_share_child_writes_but_keep_names_bound(self):
        source = (ROOT / "src/luminumbra_common/core/FilesystemPath.cpp").read_text(encoding="utf-8")
        reader = body(source, "explicit State(const std::filesystem::path& path, Kind kind")
        windows = reader.split("#else", 1)[0]
        self.assertIn("kind == Kind::Directory ? FILE_SHARE_WRITE : 0u", windows)
        self.assertNotIn("FILE_SHARE_DELETE", windows)
        native = (ROOT / "test/persistence/created_world_artifacts_test.cpp").read_text(encoding="utf-8")
        regression = body(native, "TEST_F(CreatedWorldCleanup, VerifiedDirectoryReaderAllowsChildPublication)")
        self.assertLess(regression.index("VerifiedFileInput parent("),
                        regression.index("artifacts.publish_file("))

    def test_shared_identity_helper_pins_both_objects_and_checks_metadata(self):
        source = (ROOT / "test/support/NativeFileIdentity.h").read_text(encoding="utf-8")
        helper = body(source, "inline bool SameFileIdentity(")
        self.assertIn("::CreateFileW(path.c_str()", helper)
        self.assertNotIn("NativeFilePath(", helper)
        self.assertIn("FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE", helper)
        self.assertIn("FILE_FLAG_BACKUP_SEMANTICS", helper)
        self.assertIn("file.get() == INVALID_HANDLE_VALUE", helper)
        self.assertIn("!::GetFileInformationByHandle(file.get(), &info)", helper)
        self.assertIn("info.nFileIndexHigh == 0 && info.nFileIndexLow == 0", helper)
        self.assertIn("::fstat(file.get(), &info) != 0", helper)
        self.assertIn("const auto first = inspect(left)", helper)
        self.assertIn("const auto second = inspect(right)", helper)
        self.assertIn("return std::pair(std::move(file), info)", helper)
        for field in ("dwVolumeSerialNumber", "nFileIndexHigh", "nFileIndexLow", "st_dev", "st_ino"):
            self.assertIn(f"first.second.{field} == second.second.{field}", helper)

    def test_long_path_fixture_uses_bounded_native_directory_operations(self):
        source = (ROOT / "test/common/FilesystemPath_test.cpp").read_text(encoding="utf-8")
        fixture = body(source, "TEST(FilesystemPath, NativeReadersAndCanonicalizationAcceptLongPaths)")
        self.assertNotIn("InputFileRoot root", fixture)
        self.assertNotIn("create_directories(", fixture)
        self.assertIn("create_directory(paths::NativeFilePath(", fixture)
        cleanup = body(source, "struct LongInputFileTree")
        self.assertNotIn("remove_all(", cleanup)
        self.assertIn("std::array<fs::path, 4>", cleanup)

    def test_persistence_path_io_uses_native_path_adapter(self):
        violations = []
        for path in sorted(PERSISTENCE.rglob("*")):
            if path.suffix not in {".h", ".hh", ".hpp", ".hxx", ".inl", ".ipp",
                                   ".c", ".cc", ".cpp", ".cxx"} or path.name == "PublicationFilesystem.h":
                continue
            violations.extend(f"{path.relative_to(ROOT)}:{line}: {operation}"
                              for line, operation in filesystem_path_calls(
                                  path.read_text(encoding="utf-8")))
        self.assertEqual(violations, [], "Plain persistence path I/O:\n" + "\n".join(violations))

    def test_save_root_callers_use_native_path_adapter(self):
        session = (ROOT / "src/luminumbra_common/world/GameSession.cpp").read_text(encoding="utf-8")
        for function in ("AdoptCreatedWorld", "ReconcileWorldStateMetadataTo", "SaveWorldMetadataTo"):
            with self.subTest(function=function):
                self.assertEqual(filesystem_path_calls(
                    "namespace fs = std::filesystem;\n" + body(session, "GameSession::" + function + "(")), [])
        runtime = (ROOT / "src/luminumbra_client/core/RuntimeScenarioConfig.cpp").read_text(
            encoding="utf-8")
        self.assertEqual(filesystem_path_calls(body(runtime, "ParseRuntimePathOptions(")), [])

    def test_path_detector_covers_mutations_queries_aliases_and_constructors(self):
        for namespace in ("std::filesystem", "fs", "renamed"):
            declaration = f"namespace {namespace} = std::filesystem;\n" if "::" not in namespace else ""
            for operation in ("create_directories", "create_directory", "rename", "remove", "exists",
                              "symlink_status", "directory_iterator", "create_hard_link"):
                with self.subTest(namespace=namespace, operation=operation):
                    self.assertTrue(filesystem_path_calls(
                        declaration + f"{namespace}::{operation}(publication, error);"))
            self.assertTrue(filesystem_path_calls(
                declaration + f"{namespace}::directory_iterator it(publication, error);"))
            self.assertTrue(filesystem_path_calls(
                declaration + f"{namespace}::directory_iterator it{{publication}};"))
            self.assertTrue(filesystem_path_calls(declaration + f"using {namespace}::remove;"))
        self.assertTrue(filesystem_path_calls("using namespace std::filesystem; remove(path);"))
        self.assertTrue(filesystem_path_calls(
            "namespace fs = std::filesystem; namespace chained = fs; chained::remove(path);"))
        self.assertTrue(filesystem_path_calls(
            "namespace fs = ::std::filesystem; fs::create_directories(path);"))
        self.assertEqual(filesystem_path_calls('''
            // std::filesystem::remove(path);
            const char* literal = R"tag(std::filesystem::exists(path))tag";
            PublicationFilesystem::exists(status);
            PublicationFilesystem::is_directory(leaf);
            fs::directory_iterator end;
            PublicationFilesystem::remove(path, error);
        '''), [])

    def test_approved_adapter_converts_before_io_and_preserves_conversion_errors(self):
        adapter = (PERSISTENCE / "PublicationFilesystem.h").read_text(encoding="utf-8")
        expected = {}
        for operation, failure in (
                ("create_directories", "false"), ("create_directory", "false"),
                ("remove", "false"),
                ("exists", "false"), ("is_directory", "false"),
                ("is_symlink", "false"), ("symlink_status", "std::filesystem::file_status{}"),
                ("hard_link_count", "static_cast<std::uintmax_t>(-1)")):
            callee = "directory_iterator" if operation == "DirectoryEntries" else operation
            expected[operation, True, False] = (
                "const auto native = Filesystem::NativeFilePath(path, error); "
                f"if (error) return {failure}; return std::filesystem::{callee}(native, error);")
            expected[operation, False, False] = (
                f"return std::filesystem::{callee}(Filesystem::NativeFilePath(path));")
        for operation in ("exists", "is_directory", "is_symlink", "is_regular_file"):
            # Explicit exceptions: file_status overloads inspect values, never paths.
            expected[operation, False, True] = f"return std::filesystem::{operation}(status);"
        for operation, failure in (("equivalent", "false"), ("create_hard_link", "")):
            expected[operation, True, False] = (
                "const auto native_source = Filesystem::NativeFilePath(source, error); "
                f"if (error) return {failure}; "
                "const auto native_destination = Filesystem::NativeFilePath(destination, error); "
                f"if (error) return {failure}; "
                f"return std::filesystem::{operation}(native_source, native_destination, error);")
        expected["EntryPath", False, False] = "return directory / entry.path().filename();"
        actual = {}
        outside_functions = adapter
        for declaration in re.finditer(r"inline\s+[\w:]+\s+(\w+)\s*\(([^{}]*?)\)\s*\{", adapter):
            key = declaration[1], "error_code" in declaration[2], "file_status" in declaration[2]
            function = body(adapter, declaration[0])
            if declaration[1] not in {"DirectoryEntries", "BoundDirectoryPath", "RemoveTree", "remove_all", "is_empty"}:
                self.assertNotIn(key, actual)
                actual[key] = function
            start = declaration.start()
            end = declaration.end() + len(function) + 1
            outside_functions = (outside_functions[:start] + " " * (end - start) +
                                 outside_functions[end:])
        compact = lambda value: re.sub(r"\s+", "", value)
        self.assertEqual({key: compact(value) for key, value in actual.items()},
                         {key: compact(value) for key, value in expected.items()})
        iterator = body(adapter, "class DirectoryIterator")
        # The iterator class is checked separately; mask it at its original offsets.
        class_start = adapter.index("class DirectoryIterator")
        class_end = adapter.index("{", class_start) + len(iterator) + 2
        outside_functions = (outside_functions[:class_start] + " " * (class_end - class_start) +
                             outside_functions[class_end:])
        entry_start = adapter.index("class DirectoryEntry")
        entry = body(adapter, "class DirectoryEntry")
        self.assertIn("m_path(directory / data.cFileName)", adapter)
        self.assertIn("std::filesystem::is_regular_file(m_path, error)", entry)
        self.assertIn("std::filesystem::file_size(m_path, error)", entry)
        entry_end = adapter.index("{", entry_start) + len(entry) + 2
        outside_functions = (outside_functions[:entry_start] + " " * (entry_end - entry_start) +
                             outside_functions[entry_end:])
        self.assertEqual(filesystem_path_calls(outside_functions), [])

    def test_directory_backends_bypass_crt_and_bound_every_read(self):
        adapter = (PERSISTENCE / "PublicationFilesystem.h").read_text(encoding="utf-8")
        self.assertIn("struct State", adapter, "publication scans must use the bounded native backend")
        state = body(adapter, "struct State")
        windows, posix = state.split("#else", 1)
        self.assertNotIn("std::filesystem::directory_iterator", windows)
        for token in ("Filesystem::NativeFilePath(native / L\"*\", error)",
                      "::FindFirstFileW(pattern.c_str(), &data)",
                      "::FindNextFileW(search, &data)", "::FindClose(search)",
                      "ERROR_FILE_NOT_FOUND", "ERROR_NO_MORE_FILES", "INVALID_FILE_ATTRIBUTES",
                      'name == L"." || name == L".."', "Detail::DirectoryStep::Ignored"):
            self.assertIn(token, windows)
        for backend in (windows, posix):
            self.assertIn("remaining = kDirectoryScanLimit", backend)
            self.assertIn("Detail::ScanDirectory(remaining,", backend)
            self.assertIn("Detail::DirectoryStep::Failed", backend)
            self.assertIn("Detail::DirectoryStep::End", backend)
            self.assertIn("step == Detail::DirectoryStep::Exhausted", backend)
            self.assertIn("std::make_error_code(std::errc::value_too_large)", backend)
        scan = (PERSISTENCE / "PublicationDirectoryScan.h").read_text(encoding="utf-8")
        loop = body(scan, "constexpr DirectoryStep ScanDirectory(")
        self.assertLess(loop.index("--remaining;"), loop.index("read();"))
        self.assertIn("while (remaining != 0)", loop)
        self.assertIn("if (step != DirectoryStep::Ignored)", loop)
        self.assertIn("return DirectoryStep::Exhausted;", loop)
        listing = body(adapter, "inline DirectoryIterator DirectoryEntries(")
        self.assertLess(listing.index("if (error)"), listing.index("DirectoryIterator(native, error)"))
        empty = body(adapter, "inline bool is_empty(const std::filesystem::path& path,")
        self.assertLess(empty.index("Filesystem::NativeFilePath(path, error)"), empty.index("if (error)"))
        self.assertIn("DirectoryEntries(native, error)", empty)
        self.assertIn("!error && entries == DirectoryIterator{}", empty)
        for operation, signature, call in (
                ("listing", "inline DirectoryIterator DirectoryEntries(const std::filesystem::path& path)",
                 "DirectoryEntries(path, error)"),
                ("emptiness", "inline bool is_empty(const std::filesystem::path& path)",
                 "PublicationFilesystem::is_empty(path, error)"),
                ("cleanup", "inline std::uintmax_t remove_all(const std::filesystem::path& path)",
                 "PublicationFilesystem::remove_all(path, error)")):
            with self.subTest(operation=operation):
                throwing = body(adapter, signature)
                self.assertIn(call, throwing)
                self.assertIn("if (error)", throwing)
                self.assertIn("throw std::filesystem::filesystem_error", throwing)
        native_source = (ROOT / "src/luminumbra_common/core/FilesystemPath.cpp").read_text(encoding="utf-8")
        native = body(native_source, "std::filesystem::path NativeFilePath(const std::filesystem::path& path,")
        self.assertIn("#if defined(_WIN32) && !defined(__CYGWIN__)", native)
        self.assertIn("if (!native_prefix)", native)
        self.assertNotIn("_MSC_VER", native)
        self.assertNotIn("__MINGW", native)

    def test_recursive_cleanup_is_bound_and_stops_on_the_first_error(self):
        adapter = (PERSISTENCE / "PublicationFilesystem.h").read_text(encoding="utf-8")
        self.assertIn("inline std::uintmax_t RemoveTree(", adapter,
                      "Windows recursive cleanup must bypass the CRT directory stream")
        removal = body(adapter, "inline std::uintmax_t RemoveTree(")
        for token in ("depth == 128 || remaining == 0", "--remaining;",
                      "FILE_FLAG_OPEN_REPARSE_POINT", "::GetFileInformationByHandle(bound.file,",
                      "FILE_ATTRIBUTE_REPARSE_POINT) == 0", "ScanDirectory(remaining,",
                      "::SetFileInformationByHandle(", "FileDispositionInfo",
                      "return error ? DirectoryStep::Failed : DirectoryStep::Ignored;",
                      "if (error)\n            return removed;"):
            self.assertIn(token, removal)
        binding = removal.split("BY_HANDLE_FILE_INFORMATION information", 1)[0]
        self.assertNotIn("FILE_SHARE_DELETE", binding)
        self.assertNotIn("FILE_SHARE_WRITE", binding)
        self.assertNotIn("FILE_LIST_DIRECTORY", binding)
        for token in ("FILE_SHARE_DELETE", "FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES",
                      "::GetFileInformationByHandle(listing.file, &listed)",
                      "information.nFileIndexHigh == 0 && information.nFileIndexLow == 0",
                      "listed.dwVolumeSerialNumber != information.dwVolumeSerialNumber",
                      "listed.nFileIndexHigh != information.nFileIndexHigh",
                      "listed.nFileIndexLow != information.nFileIndexLow",
                      "FileFullDirectoryInfo", "buffer.fill(std::byte{})",
                      "alignas(FILE_FULL_DIR_INFO)", "std::array<std::byte, 1024>",
                      "record->FileNameLength", "record->NextEntryOffset",
                      "WindowsDirectoryRecordFits(available,", "available < header",
                      "32767 - separator - name.size()"):
            self.assertIn(token, removal)
        self.assertIn("BoundDirectoryPath(bound.file, error)", removal)
        self.assertIn("RemoveTree(directory / name,", removal)
        final_name = body(adapter, "inline std::filesystem::path BoundDirectoryPath(")
        for token in ("std::wstring name(32768,", "::GetFinalPathNameByHandleW(",
                      "FILE_NAME_NORMALIZED", "length == 0 || length >= name.size()"):
            self.assertIn(token, final_name)
        self.assertLess(removal.index("WindowsDirectoryRecordFits("),
                        removal.index("std::wstring_view name("))
        self.assertNotIn("std::filesystem::remove_all", removal)
        wrapper = body(adapter, "inline std::uintmax_t remove_all(const std::filesystem::path& path,")
        windows = wrapper.split("#else", 1)[0]
        self.assertIn("Filesystem::NativeFilePath(path, error)", windows)
        self.assertLess(windows.index("if (error)"), windows.index("Detail::RemoveTree("))
        self.assertIn("Detail::RemoveTree(native, 0, remaining, error)", windows)
        self.assertIn("error ? static_cast<std::uintmax_t>(-1) : removed", windows)
        self.assertIn("return std::filesystem::remove_all(native, error);", wrapper.split("#else", 1)[1])
        fixture = (ROOT / "test/persistence/world_save_service_test.cpp").read_text(encoding="utf-8")
        for distance in re.findall(r"std::distance\([^;]*", fixture):
            self.assertNotRegex(distance, r"(?:publication|PublicationFilesystem)::DirectoryIterator",
                                "standard iterators require standard end sentinels")
        cleanup = body(fixture, "~TempSaveDir()")
        self.assertIn("PublicationFilesystem::remove_all(m_path, remove_error)", cleanup)
        self.assertNotIn("std::filesystem::remove_all", cleanup)

    def test_scan_faults_and_budget_are_checked_by_compile_time_execution(self):
        # Compile static assertions against the production algorithm. No linked
        # executable is produced or run, and no platform filesystem is mocked.
        compiler = shutil.which("c++") or shutil.which("g++") or shutil.which("clang++") or shutil.which("cl")
        self.assertIsNotNone(compiler, "a C++20 compiler is required for the scan contract")
        source = r'''#include "PublicationDirectoryScan.h"
#include <limits>
using namespace Luminumbra::Persistence::PublicationFilesystem::Detail;
constexpr bool terminal(DirectoryStep result) {
    std::size_t remaining = 4;
    unsigned calls = 0;
    const auto actual = ScanDirectory(remaining, [&] { ++calls; return result; });
    return actual == result && calls == 1 && remaining == 3;
}
constexpr bool ignored_forever() {
    std::size_t remaining = 4;
    unsigned calls = 0;
    const auto actual = ScanDirectory(remaining, [&] { ++calls; return DirectoryStep::Ignored; });
    return actual == DirectoryStep::Exhausted && calls == 4 && remaining == 0;
}
constexpr bool zero_budget() {
    std::size_t remaining = 0;
    unsigned calls = 0;
    const auto actual = ScanDirectory(remaining, [&] { ++calls; return DirectoryStep::Entry; });
    return actual == DirectoryStep::Exhausted && calls == 0;
}
constexpr bool partial_then_failure() {
    std::size_t remaining = 4;
    unsigned calls = 0;
    const auto read = [&] { return ++calls == 1 ? DirectoryStep::Entry : DirectoryStep::Failed; };
    return ScanDirectory(remaining, read) == DirectoryStep::Entry &&
           ScanDirectory(remaining, read) == DirectoryStep::Failed && calls == 2 && remaining == 2;
}
static_assert(terminal(DirectoryStep::Failed));
static_assert(terminal(DirectoryStep::End));
static_assert(terminal(DirectoryStep::Entry));
static_assert(ignored_forever());
static_assert(zero_budget());
static_assert(partial_then_failure());
static_assert(WindowsDirectoryRecordFits(1024, 68, 2, 0, 8));
static_assert(WindowsDirectoryRecordFits(1024, 68, 2, 72, 8));
static_assert(WindowsDirectoryRecordFits(1024, 68, 956, 0, 8));
static_assert(!WindowsDirectoryRecordFits(0, 68, 2, 0, 8));
static_assert(!WindowsDirectoryRecordFits(67, 68, 2, 0, 8));
static_assert(!WindowsDirectoryRecordFits(1024, 68, 0, 0, 8));
static_assert(!WindowsDirectoryRecordFits(1024, 68, 3, 0, 8));
static_assert(!WindowsDirectoryRecordFits(1024, 68, 958, 0, 8));
static_assert(!WindowsDirectoryRecordFits(1024, 68, 2, 71, 8));
static_assert(!WindowsDirectoryRecordFits(1024, 68, 8, 72, 8));
static_assert(!WindowsDirectoryRecordFits(1024, 68, 2, 1024, 8));
static_assert(!WindowsDirectoryRecordFits(1024, 68, 2, 64, 8));
static_assert(!WindowsDirectoryRecordFits(1024, 68, 2, 0, 0));
static_assert(!WindowsDirectoryRecordFits(1024, 0, 2, 0, 8));
constexpr auto maximum = std::numeric_limits<std::size_t>::max();
static_assert(!WindowsDirectoryRecordFits(1024, 68, maximum - 1, 0, 8));
static_assert(!WindowsDirectoryRecordFits(1024, 68, 2, maximum, 8));
'''
        with tempfile.TemporaryDirectory(prefix="publication-scan-") as directory:
            unit = Path(directory) / "scan.cpp"
            unit.write_text(source, encoding="utf-8")
            if Path(compiler).stem.lower() == "cl":
                command = [compiler, "/nologo", "/std:c++20", "/Zs", "/W4", "/WX",
                           "/I" + str(PERSISTENCE), str(unit)]
            else:
                command = [compiler, "-std=c++20", "-fsyntax-only", "-Wall", "-Wextra", "-Wshadow",
                           "-Wmissing-field-initializers", "-Werror", "-I", str(PERSISTENCE), str(unit)]
            result = subprocess.run(command, capture_output=True, text=True,
                                    timeout=HANG_GUARD_SECONDS, check=False)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_conflicting_legacy_water_uses_validated_surface_before_copy_budget(self):
        service = (ROOT / "src/luminumbra_common/persistence/WorldSaveService.cpp").read_text(
            encoding="utf-8")
        migrate = body(service, "void MigrateLegacyWaterColumns(")
        self.assertNotIn("conflicting legacy water records", migrate)
        self.assertLess(migrate.index("!HasValidWaterColumnState(*source)"),
                        migrate.index("columns.emplace("))
        selection = body(migrate, "if (HasPersistedWater(*destination))")
        self.assertLess(selection.index("!HasValidWaterColumnState(*destination)"),
                        selection.index("source = destination;"))
        self.assertIn("if (!EqualLegacyWater(*destination, *source))", selection)
        self.assertLess(migrate.index("source = destination;"),
                        migrate.index("const auto copy_bytes = source->estimated_heap_bytes();"))
        native = (ROOT / "test/common/RegionalWater_test.cpp").read_text(encoding="utf-8")
        for name in ("ConflictingLayersKeepSurfaceBytesAcrossFormatsAndRetention",
                     "EnabledFrameWaterSaveReopensWithProductionRegionalProfile"):
            case = body(native, f"TEST(RegionalWaterMigration, {name})")
            self.assertIn("EXPECT_EQ(saved.bytes(), bytes);", case)
            self.assertIn("owner->same_water_state(*surface)", case)

    def test_legacy_water_equality_covers_every_water_field_the_migration_copies(self):
        service = (ROOT / "src/luminumbra_common/persistence/WorldSaveService.cpp").read_text(
            encoding="utf-8")
        header = (ROOT / "src/luminumbra_common/world/Chunk.h").read_text(encoding="utf-8")
        equal = body(service, "bool EqualLegacyWater(")
        migrate = body(service, "void MigrateLegacyWaterColumns(")
        compared = set(re.findall(r"lhs\.(\w+)", equal))
        self.assertEqual(compared, set(re.findall(r"rhs\.(\w+)", equal)))
        # Equal records keep the first representative and the migration copies it over the
        # destination, so a copied field missing from the comparison is dropped silently.
        copied = set(re.findall(r"destination\.(\w+)\s*(?:=|\.store\()", migrate))
        render_counters = {"water_mesh_dirty_ticks"}
        self.assertIn("water_rest_level", copied)
        self.assertEqual(copied - compared, render_counters)
        # A new water simulation member must be compared, or named here as derived.
        start = header.index("// --- Water Simulation Data ---")
        section = re.sub(r"//[^\n]*", "", header[start:header.index("static ChunkID calculate_id")])
        declared = set()
        for statement in section.split(";"):
            statement = re.sub(r"\{[^}]*\}", "", statement).strip()
            if statement:
                declared.add(statement.split()[-1])
        derived = {"water_src_mm", "water_mesh_generated"} | render_counters
        self.assertLessEqual(derived, declared)
        self.assertEqual(declared - derived, compared)

    def test_retention_uses_an_explicit_volume_and_releases_the_named_creation_handle(self):
        retention = body(self.journal, "static ScopedFile duplicate_file(")
        self.assertIn("::OpenFileById(volume.get(),", retention)
        self.assertNotRegex(retention, r"::(?:ReOpenFile|DuplicateHandle)\(")
        self.assertIn("VOLUME_NAME_GUID | FILE_NAME_NORMALIZED", retention)
        self.assertRegex(retention, r"const ScopedFile volume\(\s*::CreateFileW\(Filesystem::NativeFilePath\(volume_path\).c_str\(\),")
        self.assertIn("volume_path.resize(separator)", retention)
        self.assertIn("volume.get() == INVALID_HANDLE_VALUE", retention)
        self.assertIn("length == 0 || length >= volume_name.size()", retention)
        self.assertIn("separator == std::wstring::npos", retention)
        self.assertIn("Unknown world artifact retention identity.", retention)
        self.assertIn("ExtendedFileIdType", retention)
        creation = body(self.journal, "void create_owned_directory(")
        windows = creation.split("#else", 1)[0]
        self.assertRegex(windows, r"recorded\.retained\s*=\s*duplicate_file\(")

    def test_publication_binds_source_identity_before_exclusive_link_creation(self):
        publication = body(self.journal, "void publish_windows(")
        binding = publication.index("ScopedFile bound(")
        link = publication.index("Detail::WindowsPublishWithoutReplacement(")
        identity = publication.index("identity_from(bound.get())")
        self.assertLess(binding, identity)
        self.assertLess(identity, link)
        self.assertNotIn("FILE_SHARE_DELETE", publication[binding:identity])
        self.assertRegex(publication[link:], r"bound\.release\(\),\s*source\.path,\s*destination")
        caller = body(self.journal, "void publish_file(")
        self.assertLess(caller.index("publish_windows("), caller.index("target.identity ="))

    def test_windows_bound_publication_flushes_before_success(self):
        publication = body(self.journal, "void publish_windows(")
        link = publication.index("Detail::WindowsPublishWithoutReplacement(")
        flush = publication.index("Detail::FlushSavedFile(published.get())")
        self.assertIn("GENERIC_WRITE | FILE_READ_ATTRIBUTES | DELETE", publication[:link])
        self.assertIn("GENERIC_WRITE | FILE_READ_ATTRIBUTES | DELETE", publication[link:flush])
        self.assertLess(link, publication.index("target.identity = source.identity;"))
        self.assertLess(publication.index("target.identity = source.identity;"), flush)
        self.assertRegex(publication[flush:], r"throw std::system_error")
        service = (PERSISTENCE / "WorldSaveService.cpp").read_text(encoding="utf-8")
        protected = body(service, "bool PublishProtectedMember(")
        self.assertIn("source.publish_bound(destination, source_stage, &failure)", protected)
        transaction = (PERSISTENCE / "SaveTransaction.cpp").read_text(encoding="utf-8")
        commit = body(transaction, "bool SaveTransaction::commit(")
        self.assertLess(commit.index("if (!published)"), commit.index("m_state = State::Committed"))
        self.assertLess(commit.index("m_state = State::Committed"),
                        commit.index("recover_pending_journal(m_save_dir, errors)"))

    def test_publication_checks_source_retirement_and_retains_verified_cleanup_ownership(self):
        publication = body(self.journal, "inline HANDLE WindowsPublishWithoutReplacement(")
        link = publication.index("::CreateHardLinkW(")
        retire = publication.index("original.get(), FileDispositionInfo")
        self.assertLess(link, retire)
        self.assertLess(retire, publication.index("original.reset();"))
        self.assertLess(publication.index("WindowsVacantPublicationNameError(original_name)"),
                        publication.index("return linked.release();"))
        self.assertIn("retirement_error != ERROR_SUCCESS", publication)
        journal = body(self.journal, "void publish_windows(")
        recovery = journal[journal.index("catch (const Detail::WindowsPublicationRecoveryError&") :]
        self.assertIn("if (error.verified_link())", recovery)
        self.assertIn("target.identity = source.identity", recovery)
        self.assertIn("throw;", recovery)

    def test_every_windows_exclusive_publication_uses_atomic_link_creation_and_exact_counts(self):
        publication = body(self.journal, "inline HANDLE WindowsPublishWithoutReplacement(")
        vacant = publication.index("WindowsVacantPublicationNameError(bound_destination)")
        before = publication.index("WindowsPublicationLinkCount(original.get()) != 1")
        link = publication.index("::CreateHardLinkW(")
        two = publication.index("WindowsPublicationLinkCount(original.get()) != 2")
        verified = publication.index("verified_link = true")
        retire = publication.index("original.get(), FileDispositionInfo")
        one = publication.index("WindowsPublicationLinkCount(linked.get()) != 1")
        self.assertLess(vacant, link)
        self.assertLess(before, link)
        self.assertLess(link, two)
        self.assertLess(two, verified)
        self.assertLess(verified, retire)
        self.assertLess(retire, one)
        self.assertLess(one, publication.index("return linked.release();"))
        self.assertIn("vacancy != ERROR_SUCCESS", publication[vacant:link])
        self.assertIn("supported same-volume hard links", publication[link:two])
        self.assertNotRegex(publication, r"::(?:MoveFileExW|ReplaceFileW)\(|FileRenameInfo")
        self.assertIn("retained_info.nFileIndexLow != published_info.nFileIndexLow", publication)
        check = body(self.journal, "inline DWORD WindowsVacantPublicationNameError(")
        for token in ("::CreateFileW(Filesystem::NativeFilePath(destination).c_str()", "FILE_READ_ATTRIBUTES",
                      "FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE",
                      "FILE_FLAG_OPEN_REPARSE_POINT", "occupant != INVALID_HANDLE_VALUE",
                      "return ERROR_ALREADY_EXISTS", "error == ERROR_FILE_NOT_FOUND"):
            self.assertIn(token, check)
        count = body(self.journal, "inline DWORD WindowsPublicationLinkCount(")
        self.assertIn("FileStandardInfo", count)
        self.assertIn("info.NumberOfLinks == 0", count)
        recovery = body(self.journal, "inline void WindowsRestorePublicationSource(")
        self.assertIn("link->ReplaceIfExists = FALSE", recovery)
        self.assertIn('"NtSetInformationFile"', recovery)
        self.assertNotRegex(recovery, r"::(?:DeleteFileW|MoveFileExW)\(")
        writer = (PERSISTENCE / "WorldSaveService.cpp").read_text(encoding="utf-8")
        self.assertEqual(writer.count("Detail::WindowsPublishWithoutReplacement("), 2)
        promotion = body(writer, "bool promote_seed(")
        self.assertEqual(writer.count("::MoveFileExW("), 2)
        self.assertIn("::MoveFileExW(Filesystem::NativeFilePath(m_path).c_str(),"
                      "Filesystem::NativeFilePath(destination).c_str(),"
                      "Detail::SavedMoveFlags(MOVEFILE_WRITE_THROUGH))",
                      re.sub(r"\s+", "", promotion))
        self.assertNotIn("MOVEFILE_REPLACE_EXISTING", promotion)
        replacing = body(writer, "bool ReplaceRegionFileAtomically(").split("#else", 1)[0]
        removing = body(writer, "bool WorldSaveService::durable_remove(")
        self.assertIn("MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH", replacing)
        # Only the explicit non-durable test seam may drop write-through.
        self.assertIn("Detail::SavedMoveFlags(flags)", replacing)
        self.assertNotIn("::ReplaceFileW(", replacing)
        self.assertIn("retained_payload->retain_publication_identity()", replacing)
        self.assertIn("StagingFile retained(path, StagingFile::Mode::Inspect)", removing)
        self.assertIn("SaveTransaction::check_publication_target(path, errors)", removing)
        self.assertIn("retained.remove(1, stage)", removing)
        self.assertIn("SaveTransaction::publication_stages(path, unused_stage, retired_stage)", removing)
        bound_removal = body(self.journal, "void remove_owned(").split("#else", 1)[0]
        self.assertLess(bound_removal.index("identity_from(owned.get())"),
                        bound_removal.index("Detail::WindowsDisposeLink(owned.get())"))
        disposal = body(self.journal, "inline bool WindowsDisposeLink(")
        self.assertIn("FILE_INFO_BY_HANDLE_CLASS>(21)", disposal)
        self.assertIn("0x1 | 0x2", disposal)
        self.assertLess(disposal.index("FILE_INFO_BY_HANDLE_CLASS>(21)"),
                        disposal.index("FileDispositionInfo,"))
        self.assertNotIn("MOVEFILE_REPLACE_EXISTING", removing)
        self.assertNotIn("::MoveFileExW(", writer.replace(promotion, "").replace(replacing, "").replace(removing, ""))
        for marker in ("bool ReplaceRegionFileAtomically(", "bool Publish("):
            publishing = body(writer, marker).split("#else", 1)[0]
            linking = publishing.index("Detail::WindowsPublishWithoutReplacement(")
            flush = publishing.index("Detail::FlushSavedFile(", linking)
            self.assertLess(linking, flush)
            binding = publishing.index("::CreateFileW(")
            self.assertNotIn("FILE_SHARE_DELETE", publishing[binding:linking])

    def test_windows_link_collisions_cover_preexisting_and_late_aliases(self):
        native = (ROOT / "test/persistence/created_world_artifacts_test.cpp").read_text(
            encoding="utf-8")
        opening = body(native[native.rindex("HANDLE WINAPI Open("):], "HANDLE WINAPI Open(")
        binding = opening.index("(access & DELETE) != 0")
        collision = opening.index("active->boundary == Boundary::PublicationLinkedOccupant",
                                  binding)
        self.assertLess(collision, opening.index("BeforePublish(path, active->target)", binding))
        self.assertLess(collision, opening.index("::CreateFileW(path, access, share,"))
        hook = body(native, "bool BeforePublish(")
        self.assertIn("std::filesystem::create_hard_link(source, destination)", hook)
        self.assertIn("EXPECT_TRUE(Luminumbra::TestSupport::SameFileIdentity(source, destination))", hook)
        regression = body(native, "TEST_F(CreatedWorldCleanup, "
                          "RefusedPublicationNeverClaimsARacingHardLinkToTheSource)")
        self.assertLess(regression.index("Luminumbra::TestSupport::SameFileIdentity(temp, destination)"),
                        regression.index("artifacts.rollback()"))
        late = body(native, "TEST_F(CreatedWorldCleanup, "
                    "LinkCreationAfterTheVacancyCheckIsNeverOverwrittenOrClaimed)")
        for token in ("ERROR_ALREADY_EXISTS", "EXPECT_FALSE(Race().publication_completed)",
                      "Luminumbra::TestSupport::SameFileIdentity(temp, destination)",
                      'EXPECT_EQ(Read(temp), "owned bytes\\n")', "artifacts.rollback()"):
            self.assertIn(token, late)
        self.assertIn("#define CreateHardLinkW NativeRace::Link", native)
        link = body(native[native.rindex("BOOL WINAPI Link("):], "BOOL WINAPI Link(")
        self.assertLess(link.index("BeforePublish("), link.index("::CreateHardLinkW("))

    def test_native_link_names_come_from_bound_parents_and_have_checked_lengths(self):
        publication = body(self.journal, "void publish_windows(")
        self.assertIn("handle_path(parent.get()) / target.path.filename()", publication)
        self.assertLess(publication.index("destination.make_preferred()"),
                        publication.index("Detail::WindowsPublishWithoutReplacement("))
        linking = body(self.journal, "inline HANDLE WindowsPublishWithoutReplacement(")
        self.assertLess(linking.index("bound_destination.native().size() > 32767"),
                        linking.index("::CreateHardLinkW("))
        self.assertIn("original_name = WindowsPublicationPath(original.get())", linking)
        parent = body(self.journal, "ScopedFile bind_publication_parent(")
        self.assertIn("identity_from(parent.get()) != find_artifact(path).identity", parent)
        self.assertNotIn("FILE_SHARE_DELETE", parent)
        for artifact in ("source", "target"):
            self.assertIn(f"bind_publication_parent({artifact}.path.parent_path())", publication)

    def test_native_link_recovery_record_has_bounded_counted_storage(self):
        recovery = body(self.journal, "inline void WindowsRestorePublicationSource(")
        compact = re.sub(r"\s+", " ", recovery)
        self.assertIn("offsetof(LinkInformation, FileName) + name_bytes", compact)
        self.assertIn("link->FileNameLength = static_cast<ULONG>(name_bytes);", compact)
        self.assertLess(recovery.index("win32_name.size() > 32767"),
                        recovery.index("std::vector<std::byte> storage"))
        self.assertIn("std::memcpy(link->FileName, name.data(), name_bytes)", recovery)
        # CreateHardLinkW consumes the paths' own null-terminated wide strings;
        # publication no longer constructs a variable-sized rename record.
        linking = body(self.journal, "inline HANDLE WindowsPublishWithoutReplacement(")
        self.assertIn("::CreateHardLinkW(Filesystem::NativeFilePath(bound_destination).c_str(),"
                      "Filesystem::NativeFilePath(original_name).c_str(),nullptr)",
                      re.sub(r"\s+", "", linking))
        self.assertNotIn("FILE_RENAME_INFO", linking)

    def test_publication_requires_the_exact_destination_and_rolls_back_through_its_handle(self):
        publication = body(self.journal, "inline HANDLE WindowsPublishWithoutReplacement(")
        self.assertIn("WindowsPublicationPath(linked.get()) != bound_destination", publication)
        self.assertIn("ERROR_INVALID_DATA", publication)
        recovery = publication[publication.index("catch (const std::exception& error)"):]
        self.assertIn("WindowsRestorePublicationSource(linked.get(), original_name)", recovery)
        self.assertIn("linked.get(), FileDispositionInfo", recovery)
        self.assertNotRegex(recovery, r"::(?:DeleteFileW|MoveFileExW)\(")
        native = (ROOT / "test/persistence/created_world_artifacts_test.cpp").read_text(
            encoding="utf-8")
        self.assertIn("RefusedPublicationInspectionRestoresSourceAndRetiresOnlyTheCreatedLink", native)
        for fault in ("PublicationFinalNameMismatch", "PublicationSourceInspectionFailure",
                      "PublicationDestinationIdentityUnknown", "PublicationSourceUnlinkDenied"):
            self.assertIn(fault, native)
        self.assertIn("PublicationPreservesExactLeafNamesAcrossHardLinkPathLengths", native)
        self.assertIn("InterruptedLinkedPublicationRetainsBothNamesUntilRollbackCanRetry", native)

    def test_posix_publication_verifies_the_quarantined_entry_before_descriptor_relative_move(self):
        self.assertIn("publish_posix(source, target);", body(self.journal, "void publish_file("))
        publication = re.sub(r"\s+", " ", body(self.journal, "void publish_posix("))
        self.assertLess(publication.index("const Quarantine quarantine("),
                        publication.index("::fstatat("))
        self.assertLess(publication.index("moved != source.identity"),
                        re.sub(r"\s+", " ", publication).index(
                            'quarantine.directory(), quarantine.entry(), target_parent.get()'))
        self.assertIn('source_parent.get(), source_name.c_str(), quarantine.directory(), quarantine.entry()',
                      re.sub(r"\s+", " ", publication))
        self.assertIn('quarantine.entry(), source_parent.get(), source_name.c_str()',
                      re.sub(r"\s+", " ", publication))
        self.assertNotIn("AT_FDCWD", publication)

    def test_indexed_moves_bind_recorded_quarantine_slots_before_publication(self):
        transaction = (PERSISTENCE / "SaveTransaction.cpp").read_text(encoding="utf-8")
        quarantine = body(self.journal, "explicit Quarantine(")
        self.assertIn("stage->directory_identity !=", quarantine)
        self.assertIn("identity_from(m_container.get())", quarantine)
        self.assertIn("O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC", quarantine)
        prepare = body(transaction, "bool SaveTransaction::prepare_publication(")
        record = body(transaction, "bool SaveTransaction::record_publication(")
        self.assertLess(record.index("input.identity(entry->incoming_identity)"),
                        record.index("transaction->m_changed_entries.push_back("))
        self.assertLess(prepare.index("record_publication(destination, incoming, errors)"),
                        prepare.index("transaction->write_journal(errors)"))
        batch = body(transaction, "bool SaveTransaction::prepare_publications(")
        self.assertLess(batch.index("record_publication(publication.destination"),
                        batch.index("transaction->write_journal(errors)"))
        stages = body(transaction, "bool SaveTransaction::publication_stages(")
        self.assertIn('"incoming", destination', stages)
        self.assertIn('"retired", destination', stages)
        self.assertIn('journal / "undo/cleanup.txn.json"', transaction)
        native = (ROOT / "test/persistence/SaveTransaction_test.cpp").read_text(encoding="utf-8")
        for regression in ("EveryJournaledPublicationMoveRecoversThePreviousCommit",
                           "RecoveryRefusesUnknownAndSubstitutedPublicationSlots"):
            self.assertIn(regression, native)

    def test_group_publication_records_every_incoming_before_installing_members(self):
        writer = (PERSISTENCE / "WorldSaveService.cpp").read_text(encoding="utf-8")
        publish = body(writer, "bool MemberPublicationBatch::publish(")
        self.assertLess(publish.index("SaveTransaction::prepare_publications("),
                        publish.index("ReplaceMember("))
        self.assertLess(publish.index("ReplaceMember("),
                        publish.index("directories.flush(errors)"))
        world = body(writer, "bool WorldSaveService::PreparedWorldWrite::publish(")
        self.assertLess(world.index("WriteRegionFile("), world.index("publications.publish(errors)"))
        self.assertLess(world.index("publications.publish(errors)"), world.index("scope.commit(errors)"))

    def test_group_reclaims_staging_before_incoming_temps_accumulate(self):
        writer = (PERSISTENCE / "WorldSaveService.cpp").read_text(encoding="utf-8")
        world = body(writer, "bool WorldSaveService::PreparedWorldWrite::publish(")
        self.assertLess(world.rindex("ReclaimAbandonedStaging("),
                        world.index("MemberPublicationBatch publications(scope.engaged());"))
        self.assertIn("WriteRegionFile(path, records, errors, !scope.engaged())", world)
        region = body(writer, "bool WriteRegionFile(")
        reclamation = body(region, "if (reclaim_staging)")
        self.assertIn("ReclaimAbandonedStaging(staging, true)", reclamation)
        self.assertIn("ReclaimAbandonedStaging(staging)", reclamation)

    def test_journal_and_durable_writer_never_convert_native_paths_through_the_code_page(self):
        writer = (PERSISTENCE / "WorldSaveService.cpp").read_text(encoding="utf-8")
        session = (ROOT / "src/luminumbra_common/world/GameSession.cpp").read_text(encoding="utf-8")
        for source in (self.journal, writer, session):
            self.assertNotRegex(source, r"\.(?:string|generic_string)\(")
            self.assertIn("Filesystem::GenericUtf8PathString(", source)
        self.assertIn('const fs::path worldPath = options.save_root / "worlds/saves" / worldId;',
                      session)
        reclaim = body(writer, "std::size_t ReclaimAbandonedStaging(")
        self.assertIn("destination.filename().native()", reclaim)
        self.assertIn("StagingNameHasPrefix(entry_path.filename(), prefix)", reclaim)

    def test_journal_metadata_keeps_calendar_normalization_and_serialized_writers(self):
        writer = (PERSISTENCE / "WorldSaveService.cpp").read_text(encoding="utf-8")
        metadata = body(writer, "bool WorldSaveService::save_metadata(")
        self.assertIn("const SaveGuard guard;", metadata)
        self.assertIn("Persistence::WorldClockAuthority::WriteMetadata(clock, metadata);", metadata)
        self.assertIn('metadata["renderCalendar"] = world::WorldClock(0, *calendar).calendar_metadata();',
                      metadata)
        self.assertRegex(metadata, r"WriteDurableRegionTemp\(destination, output_bytes, temp, errors, artifacts\)")
        self.assertLess(metadata.index("read_clock_metadata("),
                        metadata.index("artifacts->reserve_file(destination)"))
        paired = body(writer, "bool WorldSaveService::save_metadata_and_active_regions(")
        self.assertIn("const SaveGuard guard;", paired)
        for call in ("save_metadata(bytes, save_dir, errors, artifacts)",
                     "save_active_regions(ledger, clock, save_dir, errors, artifacts)"):
            self.assertEqual(paired.count(call), 2)

    def test_snapshot_refusals_keep_the_live_world_or_change_revision_when_it_is_torn_down(self):
        session = (ROOT / "src/luminumbra_common/world/GameSession.cpp").read_text(encoding="utf-8")
        preparation = body(session, "GameSession::PrepareWorldLoad(")
        self.assertIn("ReadPreparedWorldState(worldPath, state_options, loaded, prepared->error, true, stop)",
                      preparation)
        self.assertNotIn("ResetWorldSystems();", preparation)
        self.assertLess(preparation.index("ReadPreparedWorldState("),
                        preparation.index("prepared->ready = true;"))
        for method in ("LoadWorld", "LoadWorldFrom"):
            with self.subTest(method=method):
                loading = body(session, f"bool GameSession::{method}(")
                self.assertIn("return AdoptWorldLoad(PrepareWorldLoad(", loading)
                self.assertNotIn("ResetWorldSystems();", loading)
        with self.subTest(method="AdoptWorldLoad"):
            loading = body(session, "bool GameSession::AdoptWorldLoad(")
            self.assertEqual(loading.count("AdoptPreparedWorld(prepared)"), 2)
            self.assertNotIn("ResetWorldSystems();", loading)
        with self.subTest(method="LoadWorldStateFrom"):
            loading = body(session, "bool GameSession::LoadWorldStateFrom(")
            match = re.search(r"if \(!ReadWorldStateFrom\([^;]*,\s*state\)\) \{", loading)
            self.assertIsNotNone(match)
            refusal = loading[match.end():].split("return false;", 1)[0]
            refusal = body(refusal, "if (!state.input_refused")
            self.assertIn("++m_worldRevision;", refusal)
            self.assertLess(refusal.index("++m_worldRevision;"),
                            refusal.index("m_worldSystem->clear_world("))
            self.assertIn("m_worldUsable = false;", refusal)

    def test_async_persistence_keeps_refusal_latches_and_checks_optional_in_adoption(self):
        machine = (ROOT / "src/luminumbra_client/world/WorldEntry.h").read_text(encoding="utf-8")
        advancing = body(machine, "void advance(")
        self.assertLess(advancing.index("!m_request.has_value()"),
                        advancing.index("run(m_stage, *m_request)"))
        source = (ROOT / "src/luminumbra_client/main_client.cpp").read_text(encoding="utf-8")
        predicate = body(source, "const auto session_persistence_allowed =")
        self.assertIn("entry_save_allowed &&", predicate)
        self.assertIn("SessionPersistenceAllowed(", predicate)
        drain = body(source, "auto drain_entry =")
        compact = re.sub(r"\s+", " ", drain)
        self.assertIn("entry_save_allowed = entry_previous_save_allowed && "
                      "gameSession->WorldRevision() == entry_world_revision;", compact)
        self.assertLess(compact.index("jobSystem.wait(entry_cpu_job)"),
                        compact.index("entry_save_allowed = entry_previous_save_allowed"))
        requested = source.split("if (world_entry.state() == WorldEntryState::Requested) {", 1)[1]
        self.assertLess(requested.index("entry_previous_save_allowed = entry_save_allowed;"),
                        requested.index("entry_save_allowed = false;"))
        adoption = source.split("case WorldEntryStage::AdoptWaterfalls:", 1)[1].split(
            "case WorldEntryStage::PrepareChunks:", 1)[0]
        self.assertLess(adoption.index("if (!entry_geometry.has_value())"),
                        adoption.index("entry_geometry.value()"))
        self.assertRegex(adoption, r"if \(!entry_geometry.has_value\(\)\) \{[^}]*"
                         r"return WorldEntryResult::Failed;")
        for marker, phase in (("g_uiManager->SetWorldCreationCallback(", "WorldCreateCallback"),
                              ("g_uiManager->SetLoadWorldCallback(", "WorldLoadCallback")):
            callback = body(source, marker)
            self.assertIn("Attribution::Phase::" + phase, callback)
            self.assertIn("world_entry.request(", callback)

    def test_async_snapshot_verification_precedes_reader_drain_and_retains_authority(self):
        source = (ROOT / "src/luminumbra_client/main_client.cpp").read_text(encoding="utf-8")
        stages = body(source, "auto run_entry_stage =")
        validation = stages.split("case WorldEntryStage::Validate:", 1)[1].split(
            "case WorldEntryStage::DrainReaders:", 1)[0]
        self.assertLess(validation.index("if (!request.create)"),
                        validation.index("Measurement::require_workload_world_load("))
        self.assertLess(validation.index("Measurement::require_workload_world_load("),
                        validation.index("jobSystem.dispatch_batch("))
        self.assertRegex(validation, r"catch \(const std::exception& error\) \{\s*"
                         r"refuse_world_entry\(error.what\(\), false\);\s*"
                         r"return WorldEntryResult::Failed;")
        self.assertIn("save_directory = gameSession->GetWorldSaveDir()", validation)
        self.assertIn("saved_digest = benchmark_saved_world_digest", validation)
        self.assertIn("entry_worker_error.empty() && benchmark_v4 &&", validation)
        self.assertIn("!entry_request->create", validation)
        self.assertRegex(validation, r"std::make_unique<Measurement::VerifiedSaveSnapshot>\(\s*"
                         r"save_directory, saved_digest, entry_request->id, stop\)")
        self.assertLess(validation.index("jobSystem.wait(entry_cpu_job)"),
                        validation.index("if (!error.empty())"))
        self.assertIn('std::string("Could not schedule world validation.")', validation)
        opening = stages.split("case WorldEntryStage::OpenWorld:", 1)[1].split(
            "case WorldEntryStage::RestoreState:", 1)[0]
        self.assertIn("gameSession->AdoptPreparedWorld(", opening)
        for inline_io in ("LoadWorld(", "LoadWorldFrom(", "CreateWorld("):
            self.assertNotIn(inline_io, opening)
        self.assertIn("options = gameSession->CaptureWorldPreparationOptions()", validation)
        self.assertIn("stop = entry_stop.get_token()", validation)
        self.assertIn("options.save_root = entry_load_snapshot->root()", validation)
        for prepare in ("PrepareWorldLoad(", "PrepareWorldCreation("):
            self.assertGreater(validation.index(prepare), validation.index("jobSystem.dispatch_batch("))
        self.assertLess(opening.index("return WorldEntryResult::Failed;"),
                        opening.index("benchmark_loaded_snapshot = std::move(entry_load_snapshot)"))
        drain = body(source, "auto drain_entry =")
        self.assertLess(drain.index("entry_stop.request_stop()"),
                        drain.index("jobSystem.wait(entry_cpu_job)"))
        self.assertLess(drain.index("jobSystem.wait(entry_cpu_job)"),
                        drain.index("entry_prepared_world.reset()"))
        self.assertLess(drain.index("jobSystem.wait(entry_cpu_job)"),
                        drain.index("entry_load_snapshot.reset()"))
        self.assertLess(drain.index("prepare_world_entry()"),
                        drain.index("entry_load_snapshot.reset()"))

    def test_async_creation_restores_roundtrip_authority_before_tracking_capture_identity(self):
        source = (ROOT / "src/luminumbra_client/main_client.cpp").read_text(encoding="utf-8")
        stages = body(source, "auto run_entry_stage =")
        restoration = stages.split("case WorldEntryStage::RestoreState:", 1)[1].split(
            "case WorldEntryStage::PrepareWaterfalls:", 1)[0]
        self.assertIn("if (!request.create)", restoration)
        self.assertIn("scenario_config.restores_session_directory()", restoration)
        self.assertIn("? scenario_config.persistence_session_dir", restoration)
        self.assertIn(": gameSession->GetWorldSaveDir()", restoration)
        self.assertIn("options = gameSession->CaptureWorldPreparationOptions()", restoration)
        self.assertIn("stop = entry_stop.get_token()", restoration)
        self.assertLess(restoration.index("jobSystem.dispatch_batch("),
                        restoration.index("::PrepareWorldState("))
        self.assertLess(restoration.index("::PrepareWorldState("),
                        restoration.index("return WorldEntryResult::Pending;"))
        self.assertLess(restoration.index("jobSystem.wait(entry_cpu_job)"),
                        restoration.index("gameSession->AdoptPreparedWorld("))
        self.assertNotIn("gameSession->LoadWorldState", restoration)
        self.assertRegex(restoration, r"if \(!restored\) \{[^}]*return WorldEntryResult::Failed;")
        activation = stages.split("case WorldEntryStage::Activate:", 1)[1]
        self.assertRegex(activation, r"if \(benchmark_v4 && request.create\)\s*"
                         r"benchmark_created_world_id = gameSession->GetMetadata\(\).worldId;")
        self.assertNotIn("benchmark_created_world_id =", restoration)

    def test_staged_capture_entry_waits_for_activation_and_uses_configured_surface_budget(self):
        source = (ROOT / "src/luminumbra_client/main_client.cpp").read_text(encoding="utf-8")
        preparation = body(source, "auto finish_world_entry =")
        self.assertRegex(preparation, r"const bool bypass_loading_ui =\s*!staged_entry &&")
        horizon = body(source, "auto prepare_entry_horizon =")
        self.assertIn("capture_horizon ? scenario_config.horizon_radius : 12", horizon)
        self.assertIn("capture_horizon ? scenario_config.collision_radius : 4", horizon)
        for condition in ("benchmark_v4 ||", "runtime_boot_recorder.enabled() ||",
                          "scenario_config.active() && scenario_config.auto_enter_world"):
            self.assertIn(condition, horizon)
        activation = body(source, "auto activate_loaded_world =")
        self.assertIn("(!scenario_config.active() || benchmark_v4) && g_uiManager", activation)
        self.assertIn("scenario_config.active() || benchmark_v4 || runtime_boot_recorder.enabled()",
                      activation)
        stages = body(source, "auto run_entry_stage =")
        refusal = stages.split("case WorldEntryStage::PrepareHorizon:", 1)[1].split(
            "case WorldEntryStage::Activate:", 1)[0]
        self.assertRegex(refusal, r"const auto horizon = prepare_entry_horizon\(\);\s*"
                         r"if \(horizon == WorldEntryResult::Pending\)\s*return horizon;\s*"
                         r"if \(horizon == WorldEntryResult::Failed\) \{[^}]*"
                         r"return WorldEntryResult::Failed;")

    def test_unfinished_preparation_ends_before_the_world_it_works_on(self):
        source = (ROOT / "src/luminumbra_client/main_client.cpp").read_text(encoding="utf-8")
        self.assertRegex(body(source, "auto prepare_world_entry ="),
                         r"^\{?\s*entry_steps\.reset\(\);")
        drain = body(source, "auto drain_entry =")
        self.assertLess(drain.index("entry_steps.reset();"), drain.index("clear_world("))
        shutdown = source.split("// Same drain order as prepare_world_entry", 1)[1]
        self.assertLess(shutdown.index("entry_steps.reset();"), shutdown.index("clear_world("))
        # It borrows the session, so it has to go first at the end of main too.
        self.assertGreater(source.index("std::optional<Luminumbra::Core::Steps> entry_steps;"),
                           source.index("std::make_unique<Luminumbra::world::GameSession>()"))

    def test_far_cache_drains_before_saves_cleanup_and_live_preset_changes(self):
        source = (ROOT / "src/luminumbra_client/main_client.cpp").read_text(encoding="utf-8")
        callback = body(source, "WirePauseMenu(window, *g_uiManager, [&]")
        self.assertIn("together->Leave();", body(callback, "if (gameSession.visiting())"))
        pause = body(callback, "} else {")
        self.assertEqual(body(pause, "if (!session_persistence_allowed())").strip(), "return;")
        self.assertLess(pause.index("if (!session_persistence_allowed())"),
                        pause.index("prepare_world_entry();"))
        self.assertLess(pause.index("renderPipeline.wait_for_accepted_far_tile_writes();"),
                        pause.index("SaveWorld()"))
        self.assertGreater(pause.index("prepare_world_entry();"), pause.index("SaveWorld()"))
        benchmark = source.split("[&](bool main_menu) {", 1)[1].split("[&](bool reload)", 1)[0]
        self.assertLess(benchmark.index("renderPipeline.wait_for_accepted_far_tile_writes();"),
                        benchmark.index("SaveWorld()"))
        self.assertGreater(benchmark.index("prepare_world_entry();"), benchmark.index("if (saved && main_menu)"))
        boot = source.split("const bool wrote_metrics = runtime_boot_recorder.write_artifacts();", 1)[1]
        self.assertLess(boot.index("prepare_world_entry();"), boot.index("clear_world(nullptr)"))
        viewer = (ROOT / "src/luminumbra_client/debug/WorldGenViewer.cpp").read_text(encoding="utf-8")
        application = body(viewer, 'if (ImGui::Button("Apply & Regenerate"))')
        live = body(application, "if (main_world_system)")
        for change in ("set_params(m_params)", "set_seed(m_seed)", "regenerate_all_chunks(nullptr)"):
            self.assertLess(live.index("pipeline.prepare_world_swap();"),
                            live.index(f"main_world_system->{change}"))
        widget = body(source, 'widgetServices["world.generation"] =')
        self.assertIn(
            "auto* liveWorld = worldAvailable().available && !scenario_config.active() && "
            "DeveloperUiAllowed(g_app) ? gameSession->GetWorldSystem() : nullptr;",
            " ".join(widget.split()),
        )
        self.assertIn(
            'worldGenViewer->DrawContents(liveWorld,renderPipeline,'
            'developerConsole.Widgets().ParameterFilter("world.generation"));',
            re.sub(r"\s+", "", widget),
        )
        scenario = (ROOT / "src/luminumbra_client/core/ScenarioRunnerDrive.cpp").read_text(encoding="utf-8")
        saving = body(scenario, "bool ScenarioRunnerImpl::drivePersistenceRoundtrip()")
        self.assertLess(saving.index("renderPipeline.prepare_world_swap();"),
                        saving.index("RunPersistenceRoundtripSavePhase("))

    def test_far_snapshot_checks_publication_before_reading_live_vectors(self):
        source = (ROOT / "src/luminumbra_common/systems/SHIELD_WorldSystem.cpp").read_text(
            encoding="utf-8")
        capture = body(source, "SHIELD_WorldSystem::capture_far_lod_sdf_snapshot(")
        published = body(source, "bool HasPublishedFarLodSdf(")
        self.assertIn("chunk && chunk->get_state() != Luminumbra::ChunkState::Loading &&", published)
        self.assertLess(published.index("chunk->get_state()"),
                        published.index("chunk->sdf_data.size()"))
        self.assertLess(published.index("chunk->get_state()"),
                        published.index("chunk->material_data.size()"))
        self.assertLess(capture.index("if (!HasPublishedFarLodSdf(chunk.get()))"),
                        capture.index("chunk->capture_far_lod_sdf("))
        current = body(source, "bool SHIELD_WorldSystem::is_far_lod_sdf_snapshot_current(")
        self.assertIn("m_activation_index.columns()", current)
        self.assertIn("snapshot.min_chunk_coords.x + dx", current)
        self.assertIn("snapshot.min_chunk_coords.y + dz", current)
        self.assertIn("HasPublishedFarLodSdf(chunk.get())", current)
        self.assertIn("return published_sdfs == captured_resident_sdfs;", current)
        native = (ROOT / "test/rendering/far_lod_persistence_test.cpp").read_text(encoding="utf-8")
        for name in ("CapturesWaitForGenerationPublication",
                     "SnapshotFreshnessCoversNewPublicationsAndPreservesEvictedPayloads",
                     "PublicationAfterCaptureRefusesTilePersistence"):
            self.assertIn("TEST(FarLodPersistence, " + name + ")", native)

    def test_native_regressions_and_legacy_fault_discrimination_remain_registered(self):
        native = (ROOT / "test/persistence/created_world_artifacts_test.cpp").read_text(
            encoding="utf-8")
        for api in ("MoveFileExW", "CreateHardLinkW", "ReOpenFile", "DuplicateHandle", "OpenFileById",
                    "SetFileInformationByHandle"):
            self.assertIn(f"#define {api} NativeRace::", native)
        cmake = (ROOT / "test/CMakeLists.txt").read_text(encoding="utf-8")
        service_tests = (ROOT / "test/persistence/world_save_service_test.cpp").read_text(
            encoding="utf-8")
        for name in ("LongPathsRetainExclusiveStagingPublicationAndReadback",
                     "LongDirectoryPublicationRenameDiscoveryAndRollback",
                     "LongDirectoryEnumerationAndRemovalKeepNamesAndExternalLinks",
                     "PublicationPathErrorsNeverFallBackToAnotherPath"):
            self.assertIn("TEST(WorldSaveService, " + name + ")", service_tests)
        self.assertIn("    persistence/world_save_service_test.cpp\n", cmake)
        self.assertIn("    created_world_artifacts_test\n", cmake)
        self.assertIn("    world_entry_test\n", cmake)
        target = cmake.split("add_executable(created_world_artifacts_test", 1)[1].split(")", 1)[0]
        self.assertIn("../src/luminumbra_common/core/FilesystemPath.cpp", target)
        own_path = "test/persistence/test_world_entry_filesystem_wiring.py"
        self.assertIn(own_path, cmake)
        for registration in ("tools/ci/ci_paths.py", ".github/workflows/ci.yml"):
            self.assertIn(own_path, (ROOT / registration).read_text(encoding="utf-8"))


if __name__ == "__main__":
    unittest.main()
