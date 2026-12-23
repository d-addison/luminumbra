#include "../support/NativeFileIdentity.h"
#include "../support/UniqueTempPath.h"
#include "luminumbra_client/app/RuntimeRoot.h"
#include "luminumbra_common/core/CaptureContentPaths.h"
#include "luminumbra_common/core/FilesystemPath.h"
#include "luminumbra_common/core/FilesystemPathDiagnostics.h"
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <ios>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

#if defined(_WIN32) && !defined(__CYGWIN__)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <process.h>
#include <windows.h>
#include <winioctl.h>
#else
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;
namespace paths = Luminumbra::Filesystem;

namespace {
struct InputFileRoot {
    fs::path path = Luminumbra::TestSupport::CreateUniqueTempDirectory("input-file-");
    ~InputFileRoot() {
        std::error_code error;
        fs::remove_all(path, error);
    }
};

struct LongInputFileTree {
    fs::path path = Luminumbra::TestSupport::CreateUniqueTempDirectory("long-input-file-");
    std::array<fs::path, 4> directories{};
    fs::path file;
    ~LongInputFileTree() {
        std::error_code error;
        if (!file.empty())
            fs::remove(file, error);
        // Exactly four fixture directories, removed deepest first. Avoid CRT
        // recursive traversal of names beyond MAX_PATH, including on failure.
        for (auto directory = directories.rbegin(); directory != directories.rend(); ++directory) {
            if (!directory->empty())
                fs::remove(*directory, error);
        }
        fs::remove(path, error);
    }
};

void CreateDirectoryAlias(const fs::path& alias, const fs::path& target) {
#if defined(_WIN32) && !defined(__CYGWIN__)
    // Junction creation works without symbolic-link privilege or enabled 8.3 names.
    const auto resolved = paths::CanonicalPath(target).native();
    const auto substitute =
        resolved.starts_with(LR"(\\)") ? L"\\??\\UNC\\" + resolved.substr(2) : L"\\??\\" + resolved;
    ASSERT_TRUE(fs::create_directory(alias));
    const HANDLE handle = CreateFileW(alias.c_str(),
                                      GENERIC_WRITE,
                                      0,
                                      nullptr,
                                      OPEN_EXISTING,
                                      FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS,
                                      nullptr);
    ASSERT_NE(handle, INVALID_HANDLE_VALUE);
    struct JunctionData {
        DWORD tag;
        WORD data_length;
        WORD reserved;
        WORD substitute_offset;
        WORD substitute_length;
        WORD print_offset;
        WORD print_length;
        std::array<wchar_t, 2048> names;
    } data{};
    // Fixed junction fixture buffer, including both name terminators.
    if (substitute.size() > data.names.size() - 2) {
        CloseHandle(handle);
        FAIL() << "directory alias fixture exceeds name buffer";
    }
    std::copy(substitute.begin(), substitute.end(), data.names.begin());
    data.tag = IO_REPARSE_TAG_MOUNT_POINT;
    data.substitute_length = static_cast<WORD>(substitute.size() * sizeof(wchar_t));
    data.print_offset = static_cast<WORD>(data.substitute_length + sizeof(wchar_t));
    data.data_length = static_cast<WORD>(8 + data.print_offset + sizeof(wchar_t));
    DWORD returned = 0;
    const BOOL result = DeviceIoControl(handle,
                                        FSCTL_SET_REPARSE_POINT,
                                        &data,
                                        static_cast<DWORD>(8 + data.data_length),
                                        nullptr,
                                        0,
                                        &returned,
                                        nullptr);
    const DWORD failure = GetLastError();
    CloseHandle(handle);
    ASSERT_NE(result, 0) << failure;
#else
    fs::create_directory_symlink(target, alias);
#endif
}
} // namespace

TEST(FilesystemPath, NativeFilePathsPreserveLocationsAndBoundInvalidWindowsNames) {
    const InputFileRoot root;
    const auto file = root.path / "file";
    std::ofstream(file, std::ios::binary) << "content";
    for (const fs::path& input : {file, root.path / "." / "file", fs::path(".")}) {
        auto error = std::make_error_code(std::errc::permission_denied);
        const auto native = paths::NativeFilePath(input, error);
        ASSERT_FALSE(error);
        EXPECT_TRUE(Luminumbra::TestSupport::SameFileIdentity(native, input));
        EXPECT_EQ(paths::NativeFilePath(native), native);
        error = std::make_error_code(std::errc::permission_denied);
        EXPECT_EQ(paths::NativeFilePath(native, error), native);
        EXPECT_FALSE(error);
    }
#if defined(_WIN32) && !defined(__CYGWIN__)
    for (const fs::path& input : {fs::path{},
                                  fs::path(std::wstring(32768, L'x')),
                                  fs::path(L"C:\\" + std::wstring(32761, L'x')),
                                  fs::path(LR"(\\server\share\)" + std::wstring(32750, L'x')),
                                  fs::path(std::wstring(L"file\0suffix", 11))}) {
        std::error_code error;
        EXPECT_TRUE(paths::NativeFilePath(input, error).empty());
        EXPECT_TRUE(error);
        EXPECT_THROW(paths::NativeFilePath(input), fs::filesystem_error);
    }
    for (const auto* input : {LR"(C:\missing\file)",
                              LR"(\\server\share\missing)",
                              LR"(\\?\C:\missing\file)",
                              LR"(\\.\C:\missing\file)"}) {
        const auto native = paths::NativeFilePath(input).native();
        EXPECT_TRUE(native.starts_with(LR"(\\?\)") || native.starts_with(LR"(\\.\)"));
        EXPECT_EQ(paths::NativeFilePath(native).native(), native);
    }
#endif
}

TEST(FilesystemPath, NativeReadersAndCanonicalizationAcceptLongPaths) {
    LongInputFileTree tree;
    auto directory = paths::CanonicalPath(tree.path) / "literal~directory";
    tree.directories[0] = paths::NativeFilePath(directory);
    ASSERT_TRUE(fs::create_directory(paths::NativeFilePath(directory)));
    for (unsigned component = 0; component < 3; ++component) {
        directory /= std::string(96, static_cast<char>('a' + component));
        tree.directories[component + 1] = paths::NativeFilePath(directory);
        ASSERT_TRUE(fs::create_directory(paths::NativeFilePath(directory)));
    }
    const auto file = directory / "file";
    tree.file = paths::NativeFilePath(file);
    {
        std::ofstream output(paths::NativeFilePath(file), std::ios::binary);
        output << "content";
        output.close();
        ASSERT_TRUE(output.good());
    }
    paths::ReplacementSafeInputFile input;
    ASSERT_TRUE(input.open(file));
    char bytes[7]{};
    ASSERT_TRUE(input.read(bytes, sizeof(bytes)));
    EXPECT_EQ(std::string(bytes, sizeof(bytes)), "content");
    const paths::VerifiedFileInput verified(file);
    EXPECT_TRUE(paths::PathSpellingEqual(verified.resolved_path(), paths::CanonicalPath(file)));
    std::error_code error;
    const auto expanded = paths::LongNamePath(file, error);
    EXPECT_FALSE(error);
    EXPECT_TRUE(paths::PathSpellingEqual(expanded, paths::CanonicalPath(file)));
    EXPECT_TRUE(Luminumbra::TestSupport::SameFileIdentity(paths::NativeFilePath(expanded),
                                                          paths::NativeFilePath(file)));
}

TEST(FilesystemPath, NativeIdentityDistinguishesObjectsAndRefusesMissingInputs) {
    const InputFileRoot root;
    const auto file = root.path / "file";
    const auto other = root.path / "other";
    const auto link = root.path / "link";
    ASSERT_TRUE(static_cast<bool>(std::ofstream(file) << "identical bytes"));
    ASSERT_TRUE(static_cast<bool>(std::ofstream(other) << "identical bytes"));
    fs::create_hard_link(file, link);
    const paths::VerifiedFileInput held(file);
    EXPECT_TRUE(Luminumbra::TestSupport::SameFileIdentity(paths::NativeFilePath(file), link));
    EXPECT_TRUE(Luminumbra::TestSupport::SameFileIdentity(root.path / "." / "file", file));
    EXPECT_TRUE(Luminumbra::TestSupport::SameFileIdentity(root.path, root.path / "."));
    EXPECT_FALSE(Luminumbra::TestSupport::SameFileIdentity(file, other));
    EXPECT_FALSE(Luminumbra::TestSupport::SameFileIdentity(file, root.path));
    EXPECT_THROW(Luminumbra::TestSupport::SameFileIdentity(file, root.path / "missing"),
                 std::system_error);
    EXPECT_THROW(Luminumbra::TestSupport::SameFileIdentity(root.path / "missing", file),
                 std::system_error);
    EXPECT_THROW(
        Luminumbra::TestSupport::SameFileIdentity(root.path / "missing", root.path / "missing"),
        std::system_error);
    EXPECT_THROW(Luminumbra::TestSupport::SameFileIdentity(file, fs::path{}), std::system_error);
    const auto invalid = root.path / std::string("file\0suffix", 11);
    EXPECT_THROW(Luminumbra::TestSupport::SameFileIdentity(file, invalid), std::system_error);
    EXPECT_THROW(Luminumbra::TestSupport::SameFileIdentity(invalid, file), std::system_error);
}

TEST(FilesystemPath, CanonicalPathRequiresExistingComponentsAndReportsFilesystemErrors) {
    const InputFileRoot root;
    const auto file = root.path / "file";
    std::ofstream(file, std::ios::binary) << "content";
    for (const fs::path& input : {fs::path{},
                                  root.path / "missing",
                                  root.path / "missing/child",
                                  file / "child",
                                  root.path / std::string(32768, 'x')}) {
        SCOPED_TRACE(input);
        std::error_code error;
        EXPECT_TRUE(paths::CanonicalPath(input, error).empty());
        EXPECT_TRUE(error);
        EXPECT_THROW(paths::CanonicalPath(input), fs::filesystem_error);
    }
    for (const fs::path& input : {fs::path("."), root.path, file}) {
        auto error = std::make_error_code(std::errc::permission_denied);
        const auto resolved = paths::CanonicalPath(input, error);
        EXPECT_FALSE(error);
        EXPECT_TRUE(paths::IsAbsolutePath(resolved));
        EXPECT_TRUE(Luminumbra::TestSupport::SameFileIdentity(resolved, fs::canonical(input)));
        EXPECT_EQ(paths::CanonicalPath(input), resolved);
    }
}

TEST(FilesystemPath, CanonicalPathResolvesDirectoryAliasesAndRefusesTheirMissingSuffixes) {
    const InputFileRoot root;
    const auto target = root.path / "long directory name";
    // LONGDI~1 may already name the target on volumes with 8.3 generation.
    const auto alias = root.path / "directory-alias";
    ASSERT_TRUE(fs::create_directory(target));
    ASSERT_NO_FATAL_FAILURE(CreateDirectoryAlias(alias, target));
    std::ofstream(target / "file", std::ios::binary) << "content";
    for (const auto* suffix : {"", "file"}) {
        auto error = std::make_error_code(std::errc::permission_denied);
        const auto resolved = paths::CanonicalPath(alias / suffix, error);
        ASSERT_FALSE(error);
        EXPECT_TRUE(paths::PathSpellingEqual(resolved, paths::CanonicalPath(target / suffix)));
    }
    for (const auto* suffix : {"missing", "missing/child", "file/child"}) {
        std::error_code error;
        EXPECT_TRUE(paths::CanonicalPath(alias / suffix, error).empty());
        EXPECT_TRUE(error);
        EXPECT_THROW(paths::CanonicalPath(alias / suffix), fs::filesystem_error);
    }
    ASSERT_EQ(fs::remove_all(target), 2u);
    std::error_code error;
    EXPECT_TRUE(paths::CanonicalPath(alias, error).empty());
    EXPECT_TRUE(error);
    EXPECT_THROW(paths::CanonicalPath(alias), fs::filesystem_error);
    EXPECT_TRUE(fs::remove(alias));
}

TEST(FilesystemPath, InputFileRetainsOpenedImageAcrossReplacementAndMove) {
    const InputFileRoot root;
    const auto original = root.path / "image";
    const auto replacement = root.path / "replacement";
    std::ofstream(original, std::ios::binary) << "old";
    std::ofstream(replacement, std::ios::binary) << "newer";
    std::optional<paths::ReplacementSafeInputFile> input(std::in_place);
    ASSERT_TRUE(input->open(original));
    std::error_code error;
    EXPECT_EQ(input->size(error), 3u);
    EXPECT_FALSE(error);
    ASSERT_TRUE(fs::remove(original));
    fs::rename(replacement, original);
    std::optional<paths::ReplacementSafeInputFile> moved(std::in_place, std::move(*input));
    // Destroying the moved-from reader must leave the transferred image open.
    input.reset();
    char bytes[3]{};
    ASSERT_TRUE(moved->read(bytes, sizeof(bytes)));
    EXPECT_EQ(std::string(bytes, sizeof(bytes)), "old");
    EXPECT_FALSE(moved->read(bytes, 1));
    EXPECT_FALSE(moved->seek(std::numeric_limits<std::uint64_t>::max()));
    ASSERT_TRUE(moved->seek(0));
    ASSERT_TRUE(moved->read(bytes, sizeof(bytes)));
    EXPECT_EQ(std::string(bytes, sizeof(bytes)), "old");
    paths::ReplacementSafeInputFile assigned;
    ASSERT_TRUE(assigned.open(original));
    assigned = std::move(*moved);
    moved.reset();
    EXPECT_EQ(assigned.size(error), 3u);
    EXPECT_FALSE(error);
    ASSERT_TRUE(assigned.seek(0));
    ASSERT_TRUE(assigned.read(bytes, sizeof(bytes)));
    EXPECT_EQ(std::string(bytes, sizeof(bytes)), "old");
    ASSERT_TRUE(assigned.open(original));
    EXPECT_EQ(assigned.size(error), 5u);
    EXPECT_FALSE(error);
    EXPECT_FALSE(assigned.open(root.path / "missing"));
    EXPECT_FALSE(assigned.is_open());
    EXPECT_EQ(assigned.size(error), 0u);
    EXPECT_EQ(error, std::make_error_code(std::errc::bad_file_descriptor));
    EXPECT_FALSE(assigned.read(bytes, sizeof(bytes)));
    EXPECT_FALSE(assigned.seek(0));
}

TEST(FilesystemPath, InputFileRefusesDirectoriesDevicesAndSpecialFiles) {
    const InputFileRoot root;
    paths::ReplacementSafeInputFile input;
    EXPECT_FALSE(input.open(root.path));
    EXPECT_FALSE(input.is_open());
#if defined(_WIN32) && !defined(__CYGWIN__)
    EXPECT_FALSE(input.open(L"NUL"));
#else
    EXPECT_FALSE(input.open("/dev/null"));
    const auto fifo = root.path / "fifo";
    ASSERT_EQ(mkfifo(fifo.c_str(), 0600), 0);
    // There is deliberately no writer: a blocking open would hang this test.
    EXPECT_FALSE(input.open(fifo));
#endif
    EXPECT_FALSE(input.is_open());
}

#if !defined(_WIN32) || defined(__CYGWIN__)
TEST(FilesystemPath, VerifiedLeafIsReadFromTheRetainedDirectoryAfterReplacement) {
    const InputFileRoot root;
    const auto directory = root.path / "directory";
    const auto moved = root.path / "moved";
    ASSERT_TRUE(fs::create_directory(directory));
    std::ofstream(directory / "payload", std::ios::binary) << "old";
    const paths::VerifiedFileInput retained(directory, paths::VerifiedFileInput::Kind::Directory);
    fs::rename(directory, moved);
    ASSERT_TRUE(fs::create_directory(directory));
    std::ofstream(directory / "payload", std::ios::binary) << "foreign";
    // The pathname now names a different directory object; the handle still names the original.
    EXPECT_NE(
        paths::VerifiedFileInput(directory, paths::VerifiedFileInput::Kind::Directory).identity(),
        retained.identity());
    EXPECT_EQ(paths::VerifiedFileInput(moved, paths::VerifiedFileInput::Kind::Directory).identity(),
              retained.identity());
    paths::VerifiedFileInput leaf(retained, "payload");
    EXPECT_EQ(leaf.size(), 3u);
    EXPECT_EQ(leaf.resolved_path().filename(), fs::path("payload"));
    std::array<char, 65536> buffer{};
    ASSERT_EQ(leaf.read(buffer), 3u);
    EXPECT_EQ(std::string(buffer.data(), 3), "old");
}

TEST(FilesystemPath, VerifiedLeafRefusesLinksSpecialNamesAndNonDirectoryParents) {
    const InputFileRoot root;
    ASSERT_TRUE(fs::create_directory(root.path / "nested"));
    std::ofstream(root.path / "regular", std::ios::binary) << "bytes";
    fs::create_symlink(root.path / "regular", root.path / "link");
    const paths::VerifiedFileInput directory(root.path, paths::VerifiedFileInput::Kind::Directory);
    EXPECT_NO_THROW(paths::VerifiedFileInput(directory, "regular"));
    for (const char* name : {"link", "nested", "missing", "", ".", "..", "nested/regular"}) {
        SCOPED_TRACE(name);
        EXPECT_ANY_THROW(paths::VerifiedFileInput(directory, name));
    }
    EXPECT_ANY_THROW(paths::VerifiedFileInput(directory, root.path / "regular"));
    const paths::VerifiedFileInput file(root.path / "regular");
    EXPECT_ANY_THROW(paths::VerifiedFileInput(file, "regular"));
}
#endif

TEST(FilesystemPath, OrdinaryLongNamesDoNotProbeForExpansion) {
#if defined(_WIN32) && !defined(__CYGWIN__)
    const fs::path root(LR"(C:\content with long names)");
#else
    const fs::path root("/content with long names");
#endif
    // These spellings need no existing files, short-name support or link privilege.
    for (const auto* suffix : {"data/asset.json",
                               "DATA/ASSET.JSON",
                               "data/missing/asset.json",
                               "data/<invalid>",
                               "data/file.json/child"}) {
        auto input = root / suffix;
        input.make_preferred();
        ASSERT_EQ(input.native().find(fs::path::value_type('~')), fs::path::string_type::npos);
        auto error = std::make_error_code(std::errc::permission_denied);
        const auto before = paths::LongNameExpansionCount();
        EXPECT_EQ(paths::LongNamePath(input, error).native(), input.native());
        EXPECT_FALSE(error);
        EXPECT_EQ(paths::LongNameExpansionCount(), before);
    }
#if defined(_WIN32) && !defined(__CYGWIN__)
    for (const fs::path& input : {fs::path(LR"(\\?\C:\content with long names\data\missing)"),
                                  fs::path(LR"(\\?\UNC\server\share\data\missing)")}) {
        const auto expected = input.native().starts_with(LR"(\\?\UNC\)")
                                  ? fs::path(LR"(\\server\share\data\missing)")
                                  : root / "data/missing";
        std::error_code error;
        const auto before = paths::LongNameExpansionCount();
        EXPECT_TRUE(paths::PathSpellingEqual(paths::LongNamePath(input, error), expected));
        EXPECT_FALSE(error);
        EXPECT_EQ(paths::LongNameExpansionCount(), before);
    }
#endif
}

TEST(FilesystemPath, LongNameExpansionPreservesEmptyAndOverlongPathErrors) {
    for (const fs::path& input :
         {fs::path{}, fs::path(std::string(32768, 'x')), fs::path(std::string(32767, 'x') + '~')}) {
        auto error = std::make_error_code(std::errc::permission_denied);
        const auto before = paths::LongNameExpansionCount();
        const auto expanded = paths::LongNamePath(input, error);
#if defined(_WIN32) && !defined(__CYGWIN__)
        EXPECT_TRUE(expanded.empty());
        EXPECT_EQ(error,
                  input.empty() ? std::errc::no_such_file_or_directory
                                : std::errc::filename_too_long);
#else
        EXPECT_EQ(expanded.native(), input.native());
        EXPECT_FALSE(error);
#endif
        EXPECT_EQ(paths::LongNameExpansionCount(), before);
    }
}

TEST(FilesystemPath, TildeNamesStillExpandAndRetainMissingSuffixes) {
    const Luminumbra::TestSupport::ScopedTempFile temp("long-name-", ".tmp");
    const auto directory = temp.Path().parent_path();
    const auto tilde = directory / "literal~name";
    ASSERT_TRUE(fs::create_directory(tilde));
    std::error_code error;
    const auto expanded_directory = paths::LongNamePath(directory, error);
    ASSERT_FALSE(error);
    for (const fs::path& input : {tilde, tilde / "missing/asset.json"}) {
        const auto expected = expanded_directory / input.lexically_relative(directory);
        const auto before = paths::LongNameExpansionCount();
        EXPECT_TRUE(paths::PathSpellingEqual(paths::LongNamePath(input, error), expected));
        EXPECT_FALSE(error);
#if defined(_WIN32) && !defined(__CYGWIN__)
        EXPECT_GT(paths::LongNameExpansionCount(), before);
#else
        EXPECT_EQ(paths::LongNameExpansionCount(), before);
#endif
    }
}

TEST(FilesystemPath, OrdinaryPathsKeepStandardNormalizationAndClassification) {
    for (const fs::path& input : {fs::path("."),
                                  fs::path("res/shaders/../shaders/g_buffer.vert"),
                                  fs::path("../data/common/./biomes.json")}) {
        EXPECT_FALSE(paths::IsWindowsUncPath(input));
        EXPECT_EQ(paths::IsAbsolutePath(input), input.is_absolute());
        EXPECT_EQ(paths::AbsolutePath(input).native(), fs::absolute(input).native());
        EXPECT_EQ(paths::LexicallyNormalPath(input).native(), input.lexically_normal().native());
        EXPECT_EQ(paths::GenericPathString(input), input.generic_string());
    }
    std::error_code expected_error, actual_error;
    const auto expected = fs::absolute(fs::path{}, expected_error);
    const auto actual = paths::AbsolutePath(fs::path{}, actual_error);
    EXPECT_EQ(actual.native(), expected.native());
    EXPECT_EQ(actual_error, expected_error);
}

TEST(FilesystemPath, NormalizedSourcePathsReadActualShadersAndBiomes) {
    const fs::path root(LUMINUMBRA_SOURCE_ROOT);
    for (const char* relative :
         {"res/shaders/../shaders/g_buffer.vert", "data/common/./biomes.json"}) {
        const fs::path normalized =
            paths::LexicallyNormalPath(paths::AbsolutePath(root / relative));
        ASSERT_TRUE(paths::IsAbsolutePath(normalized));
        std::ifstream input(normalized, std::ios::binary);
        ASSERT_TRUE(input.is_open()) << paths::GenericPathString(normalized);
        EXPECT_NE(input.peek(), std::ifstream::traits_type::eof());
    }
}

TEST(FilesystemPath, RuntimeRootStringKeepsOrdinaryPlatformSpelling) {
#if defined(_WIN32) && !defined(__CYGWIN__)
    const fs::path root("C:/assets/runtime");
#else
    const fs::path root("/assets/runtime");
#endif
    std::string expected = root.generic_string();
    if (expected.empty() || expected.back() != '/') {
        expected.push_back('/');
    }
    EXPECT_EQ(Luminumbra::Client::App::RuntimeRootString(root), expected);
}

#if defined(__linux__) || (defined(_WIN32) && !defined(__CYGWIN__))
TEST(FilesystemPath, BareExecutableNameFindsRuntimeAssetsOutsideWorkingDirectory) {
    const auto executable = paths::ExecutablePath(nullptr);
    ASSERT_TRUE(paths::IsAbsolutePath(executable));
    const fs::path child_name = "runtime-root-child.exe";
    if (executable.filename() == child_name) {
        EXPECT_EQ(Luminumbra::Client::App::ResolveRuntimeRoot("luminumbra_client_app"),
                  paths::CanonicalPath(executable.parent_path().parent_path()));
        return;
    }
    const InputFileRoot fixture;
    const auto package = fixture.path / "package";
    for (const char* sentinel : {"res/shaders/g_buffer.vert",
                                 "data/common/albedo_calibration_reference.json",
                                 "worlds/atlas/presets/default.json"}) {
        const auto path = package / sentinel;
        fs::create_directories(path.parent_path());
        std::ofstream output(path);
        output << "fixture\n";
        output.close();
        ASSERT_TRUE(output);
    }
    fs::create_directories(package / "bin");
    const auto child = package / "bin" / child_name;
    ASSERT_TRUE(fs::copy_file(executable, child));
    const auto unrelated = fixture.path / "working";
    fs::create_directories(unrelated);
    const auto original = fs::current_path();
    struct RestoreWorkingDirectory {
        fs::path path;
        ~RestoreWorkingDirectory() {
            std::error_code error;
            fs::current_path(path, error);
        }
    } restore{original};
    fs::current_path(unrelated);
    // A separate process makes the OS executable location point into bin/.
    // argv[0] deliberately has no directory; no symbolic-link privilege is needed.
#if defined(_WIN32) && !defined(__CYGWIN__)
    const wchar_t* arguments[] = {L"luminumbra_client_app",
                                  L"--gtest_filter=FilesystemPath."
                                  L"BareExecutableNameFindsRuntimeAssetsOutsideWorkingDirectory",
                                  nullptr};
    EXPECT_EQ(_wspawnv(_P_WAIT, child.c_str(), arguments), 0);
#else
    const auto process = fork();
    ASSERT_NE(process, -1);
    if (process == 0) {
        execl(child.c_str(),
              "luminumbra_client_app",
              "--gtest_filter=FilesystemPath."
              "BareExecutableNameFindsRuntimeAssetsOutsideWorkingDirectory",
              static_cast<char*>(nullptr));
        std::_Exit(127);
    }
    int status = 0;
    ASSERT_EQ(waitpid(process, &status, 0), process);
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), 0);
#endif
}
#endif

TEST(FilesystemPath, ExplicitRuntimeRootBypassesDiscoveryAndRefusesIncompleteLayouts) {
    const Luminumbra::TestSupport::ScopedTempFile temp("runtime-root-", ".tmp");
    const fs::path directory = temp.Path().parent_path();
    const auto resolve = [&](const fs::path& root) {
        return Luminumbra::Client::App::ResolveRuntimeRoot("client", root);
    };
    EXPECT_THROW(resolve("relative"), std::invalid_argument);
    EXPECT_THROW(resolve(directory / "missing"), std::invalid_argument);
    EXPECT_THROW(resolve(directory), std::invalid_argument);
    for (const char* sentinel : {"res/shaders/g_buffer.vert",
                                 "data/common/albedo_calibration_reference.json",
                                 "worlds/atlas/presets/default.json"}) {
        const auto path = directory / sentinel;
        fs::create_directories(path.parent_path());
        std::ofstream(path) << "fixture";
    }
    EXPECT_EQ(resolve(directory), directory);
    for (const char* sentinel : {"res/shaders/g_buffer.vert",
                                 "data/common/albedo_calibration_reference.json",
                                 "worlds/atlas/presets/default.json"}) {
        const auto path = directory / sentinel;
        fs::remove(path);
        EXPECT_THROW(resolve(directory), std::invalid_argument);
        fs::create_directory(path);
        EXPECT_THROW(resolve(directory), std::invalid_argument);
        fs::remove(path);
        std::ofstream(path) << "fixture";
    }
    EXPECT_THROW(resolve(directory / "res/shaders/g_buffer.vert"), std::invalid_argument);
}

#if defined(_WIN32) && !defined(__CYGWIN__)
TEST(FilesystemPath, UncDataRootNormalizationKeepsDependencyPathsOnTheShare) {
    for (const fs::path& input : {fs::path(LR"(//server/share/data with spaces/./nested/..)"),
                                  fs::path(LR"(\\server\share\data with spaces\.\nested\..)"),
                                  fs::path(LR"(//server/share\data with spaces/nested\..)")}) {
        const auto root = paths::LexicallyNormalPath(paths::AbsolutePath(input));
        EXPECT_EQ(root.native(), fs::path(LR"(\\server\share\data with spaces)").native());
        const auto dependency = root / "common" / "biomes.json";
        EXPECT_TRUE(paths::IsWindowsUncPath(dependency));
        EXPECT_EQ(paths::GenericUtf8PathString(dependency),
                  "//server/share/data with spaces/common/biomes.json");
    }
}

TEST(FilesystemPath, UncNormalizationPreservesServerShareAcrossSlashForms) {
    const fs::path expected(LR"(\\server\share\folder with spaces\shader.vert)");
    for (const fs::path& input :
         {fs::path(LR"(//server/share/folder with spaces/./nested/../shader.vert)"),
          fs::path(LR"(\\server\share\folder with spaces\.\nested\..\shader.vert)"),
          fs::path(LR"(//server/share\folder with spaces/nested\../shader.vert)")}) {
        ASSERT_TRUE(paths::IsWindowsUncPath(input));
        ASSERT_TRUE(paths::IsAbsolutePath(input));
        const auto normalized = paths::LexicallyNormalPath(paths::AbsolutePath(input));
        EXPECT_EQ(normalized.native(), expected.native());
        EXPECT_TRUE(paths::IsAbsolutePath(normalized));
        EXPECT_EQ(paths::GenericPathString(normalized),
                  "//server/share/folder with spaces/shader.vert");
        EXPECT_EQ(paths::LexicallyNormalPath(normalized.parent_path() / "sibling.vert").native(),
                  fs::path(LR"(\\server\share\folder with spaces\sibling.vert)").native());
    }
}

TEST(FilesystemPath, UncDotDotCannotConsumeTheShareRoot) {
    const auto path =
        paths::LexicallyNormalPath(fs::path(LR"(\\server\share\folder\..\..\shader.vert)"));
    EXPECT_EQ(path.native(), fs::path(LR"(\\server\share\shader.vert)").native());
    EXPECT_TRUE(paths::IsAbsolutePath(path));
    auto ancestor = paths::LexicallyNormalPath(fs::path(LR"(\\server\share\folder\child)"));
    for (int i = 0; i < 8; ++i) {
        ancestor = paths::LexicallyNormalPath(ancestor / "..");
    }
    std::string root = paths::GenericPathString(ancestor);
    if (root.back() == '/') {
        root.pop_back();
    }
    EXPECT_EQ(root, "//server/share");
    EXPECT_EQ(paths::LexicallyNormalPath(ancestor / "..").native(), ancestor.native());
}

TEST(FilesystemPath, UncNormalizationKeepsUnicodeAndRuntimeRootPrefix) {
    const fs::path root(L"\\\\server\\share\\caf\u00e9\\.\\folder\\..");
    const auto normalized = paths::LexicallyNormalPath(root);
    EXPECT_EQ(normalized.native(), fs::path(L"\\\\server\\share\\caf\u00e9").native());
    EXPECT_EQ(Luminumbra::Client::App::RuntimeRootString(fs::path(LR"(\\server\share\assets)")),
              "//server/share/assets/");
}

TEST(FilesystemPath, WindowsRootRelativeAndDriveRelativePathsAreNotUncOrAbsolute) {
    for (const fs::path& input : {fs::path(LR"(\server\share)"),
                                  fs::path(L"C:relative"),
                                  fs::path(L"//"),
                                  fs::path(L"relative\\file")}) {
        EXPECT_FALSE(paths::IsWindowsUncPath(input));
        EXPECT_FALSE(paths::IsAbsolutePath(input));
    }
    EXPECT_TRUE(paths::IsAbsolutePath(fs::path(LR"(C:\assets\shader.vert)")));
}
#endif
