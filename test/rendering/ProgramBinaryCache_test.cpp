#include "../support/UniqueTempPath.h"
#include "luminumbra_client/rendering/ProgramBinaryCache.h"
#include "luminumbra_common/core/FilesystemPath.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace Luminumbra::Rendering::ProgramBinaryCache::Detail {
using RenameOperation = BOOL(WINAPI*)(HANDLE, FILE_INFO_BY_HANDLE_CLASS, LPVOID, DWORD);
RenameOperation& CacheRenameOperation();
} // namespace Luminumbra::Rendering::ProgramBinaryCache::Detail
#else
#include <sys/stat.h>
#endif

namespace {
namespace Cache = Luminumbra::Rendering::ProgramBinaryCache;
namespace fs = std::filesystem;

const Cache::DriverIdentity kDriver{
    .vendor = "vendor", .renderer = "renderer", .version = "version", .binary_formats = {7, 9}};
const std::array<std::uint8_t, 4> kPayload{1, 2, 3, 4};

class ProgramBinaryCacheFiles : public testing::Test {
protected:
    void SetUp() override {
        directory = Luminumbra::TestSupport::CreateUniqueTempDirectory("pbc_");
    }
    void TearDown() override {
        std::error_code error;
        fs::remove_all(directory, error);
        EXPECT_FALSE(error);
    }
    fs::path directory;
};

TEST(ProgramBinaryCache, Sha256KnownVectors) {
    EXPECT_EQ(Cache::KeyToHex(Cache::Sha256(std::string_view{})),
              "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    EXPECT_EQ(Cache::KeyToHex(Cache::Sha256("abc")),
              "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    EXPECT_EQ(
        Cache::KeyToHex(Cache::Sha256("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq")),
        "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    EXPECT_EQ(Cache::KeyToHex(Cache::Sha256(std::string(1000000, 'a'))),
              "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
}

TEST(ProgramBinaryCache, KeyCoversEveryInputAndCanonicalizesFormats) {
    const std::vector<std::string> varyings{"first", "second"};
    const auto key = Cache::DeriveKey("vertex", "fragment", varyings, kDriver);
    EXPECT_EQ(key, Cache::DeriveKey("vertex", "fragment", varyings, kDriver));
    EXPECT_NE(key, Cache::DeriveKey("vertex!", "fragment", varyings, kDriver));
    EXPECT_NE(key, Cache::DeriveKey("vertex", "fragment!", varyings, kDriver));
    EXPECT_NE(key, Cache::DeriveKey("vertex", "fragment", {}, kDriver));
    auto changed_varyings = varyings;
    changed_varyings[0] += '!';
    EXPECT_NE(key, Cache::DeriveKey("vertex", "fragment", changed_varyings, kDriver));
    std::reverse(changed_varyings.begin(), changed_varyings.end());
    EXPECT_NE(key, Cache::DeriveKey("vertex", "fragment", changed_varyings, kDriver));
    changed_varyings = {"second", "first"};
    EXPECT_NE(key, Cache::DeriveKey("vertex", "fragment", changed_varyings, kDriver));
    for (auto member : {&Cache::DriverIdentity::vendor,
                        &Cache::DriverIdentity::renderer,
                        &Cache::DriverIdentity::version}) {
        auto driver = kDriver;
        driver.*member += '!';
        EXPECT_NE(key, Cache::DeriveKey("vertex", "fragment", varyings, driver));
    }
    auto driver = kDriver;
    driver.binary_formats.push_back(11);
    EXPECT_NE(key, Cache::DeriveKey("vertex", "fragment", varyings, driver));
    driver.binary_formats = {9, 7};
    EXPECT_EQ(key, Cache::DeriveKey("vertex", "fragment", varyings, driver));
    EXPECT_NE(Cache::DeriveKey("ab", "c", {}, kDriver), Cache::DeriveKey("a", "bc", {}, kDriver));
    EXPECT_NE(Cache::DeriveKey("v", "f", std::vector<std::string>{"ab", "c"}, kDriver),
              Cache::DeriveKey("v", "f", std::vector<std::string>{"a", "bc"}, kDriver));
    EXPECT_EQ(Cache::KeyToHex(key).size(), 64u);
    EXPECT_EQ(Cache::KeyToHex(key).find_first_not_of("0123456789abcdef"), std::string::npos);
}

TEST(ProgramBinaryCache, StageDomainSeparatesGraphicsAndComputeKeys) {
    constexpr std::string_view src = "layout(local_size_x = 1) in; void main() {}";
    const auto compute = Cache::DeriveKey(Cache::StageDomain::Compute, src, {}, {}, kDriver);
    const auto graphics = Cache::DeriveKey("luminumbra:stage=compute\n", src, {}, kDriver);
    EXPECT_NE(graphics, compute);
    EXPECT_EQ(graphics,
              Cache::DeriveKey(
                  Cache::StageDomain::Graphics, "luminumbra:stage=compute\n", src, {}, kDriver));
    EXPECT_NE(Cache::DeriveKey(
                  Cache::StageDomain::Graphics, "luminumbra:stage=compute\n", src, {}, kDriver),
              Cache::DeriveKey(
                  Cache::StageDomain::Compute, "luminumbra:stage=compute\n", src, {}, kDriver));
    EXPECT_EQ(compute, Cache::DeriveKey(Cache::StageDomain::Compute, src, {}, {}, kDriver));
    EXPECT_NE(compute,
              Cache::DeriveKey(Cache::StageDomain::Compute, "void main() {}", {}, {}, kDriver));
    EXPECT_NE(compute, Cache::DeriveKey(Cache::StageDomain::Compute, {}, {}, {}, kDriver));
    EXPECT_NE(compute, Cache::DeriveKey(src, src, {}, kDriver));
    EXPECT_NE(compute, Cache::DeriveKey(src, {}, {}, kDriver));
    EXPECT_NE(compute, Cache::DeriveKey({}, src, {}, kDriver));
}

TEST(ProgramBinaryCache, RoundTripAndEveryTruncatedPrefix) {
    const auto key = Cache::Sha256("key");
    const auto bytes = Cache::EncodeEntry(key, 7, kPayload);
    ASSERT_EQ(bytes.size(), Cache::kEntryHeaderBytes + kPayload.size());
    Cache::DecodedEntry decoded{};
    ASSERT_EQ(Cache::DecodeEntry(bytes, key, kDriver.binary_formats, decoded),
              Cache::DecodeStatus::Ok);
    EXPECT_EQ(decoded.binary_format, 7u);
    EXPECT_TRUE(std::equal(decoded.payload.begin(), decoded.payload.end(), kPayload.begin()));
    EXPECT_EQ(decoded.payload.data(), bytes.data() + Cache::kEntryHeaderBytes);
    // Refusals preserve an already decoded view and never inspect a missing byte.
    const auto* original_payload = decoded.payload.data();
    for (std::size_t length = 0; length < bytes.size(); ++length) {
        SCOPED_TRACE(length);
        EXPECT_NE(Cache::DecodeEntry(
                      std::span(bytes).first(length), key, kDriver.binary_formats, decoded),
                  Cache::DecodeStatus::Ok);
        EXPECT_EQ(decoded.payload.data(), original_payload);
    }
    EXPECT_EQ(bytes[4], 1);
    EXPECT_EQ(bytes[40], 7);
    EXPECT_EQ(bytes[44], kPayload.size());
}

TEST(ProgramBinaryCache, WireIntegersAreLittleEndianAndMaximumLengthIsNotOversized) {
    const auto key = Cache::Sha256("key");
    const std::vector<std::uint8_t> payload(260, 42);
    const auto bytes = Cache::EncodeEntry(key, 0x12345678, payload);
    EXPECT_EQ(std::vector<std::uint8_t>(bytes.begin() + 4, bytes.begin() + 8),
              (std::vector<std::uint8_t>{1, 0, 0, 0}));
    EXPECT_EQ(std::vector<std::uint8_t>(bytes.begin() + 40, bytes.begin() + 44),
              (std::vector<std::uint8_t>{0x78, 0x56, 0x34, 0x12}));
    EXPECT_EQ(std::vector<std::uint8_t>(bytes.begin() + 44, bytes.begin() + 52),
              (std::vector<std::uint8_t>{4, 1, 0, 0, 0, 0, 0, 0}));
    Cache::DecodedEntry decoded{};
    const std::array<std::uint32_t, 1> formats{0x12345678};
    EXPECT_EQ(Cache::DecodeEntry(bytes, key, formats, decoded), Cache::DecodeStatus::Ok);
    // A header claiming the exact limit is structurally permitted, then fails
    // the remaining-byte check without allocating the claimed payload.
    auto header = bytes;
    header.resize(Cache::kEntryHeaderBytes);
    for (unsigned index = 0; index < 8; ++index) {
        header[44 + index] = static_cast<std::uint8_t>(Cache::kMaxEntryPayloadBytes >> (index * 8));
    }
    EXPECT_EQ(Cache::DecodeEntry(header, key, formats, decoded),
              Cache::DecodeStatus::LengthMismatch);
}

TEST(ProgramBinaryCache, RejectsCorruptAndIncompatibleEntries) {
    const auto key = Cache::Sha256("key");
    const auto original = Cache::EncodeEntry(key, 7, kPayload);
    Cache::DecodedEntry decoded{};
    const auto check = [&](std::size_t offset, Cache::DecodeStatus expected) {
        auto bytes = original;
        bytes[offset] ^= 0xff;
        EXPECT_EQ(Cache::DecodeEntry(bytes, key, kDriver.binary_formats, decoded), expected);
    };
    check(0, Cache::DecodeStatus::BadMagic);
    check(4, Cache::DecodeStatus::BadVersion);
    check(8, Cache::DecodeStatus::KeyMismatch);
    check(40, Cache::DecodeStatus::UnsupportedFormat);
    check(52, Cache::DecodeStatus::ChecksumMismatch);
    check(Cache::kEntryHeaderBytes, Cache::DecodeStatus::ChecksumMismatch);
    check(44, Cache::DecodeStatus::LengthMismatch);
    EXPECT_EQ(Cache::DecodeEntry(original, Cache::Sha256("other"), kDriver.binary_formats, decoded),
              Cache::DecodeStatus::KeyMismatch);
    EXPECT_EQ(Cache::DecodeEntry(original, key, {}, decoded),
              Cache::DecodeStatus::UnsupportedFormat);
    auto bytes = original;
    bytes.push_back(0);
    EXPECT_EQ(Cache::DecodeEntry(bytes, key, kDriver.binary_formats, decoded),
              Cache::DecodeStatus::LengthMismatch);
    bytes = original;
    std::fill(bytes.begin() + 44, bytes.begin() + 52, 0);
    EXPECT_EQ(Cache::DecodeEntry(bytes, key, kDriver.binary_formats, decoded),
              Cache::DecodeStatus::EmptyPayload);
    std::fill(bytes.begin() + 44, bytes.begin() + 52, 0xff);
    EXPECT_EQ(Cache::DecodeEntry(bytes, key, kDriver.binary_formats, decoded),
              Cache::DecodeStatus::TooLarge);
    const auto excessive = Cache::kMaxEntryPayloadBytes + 1;
    for (unsigned index = 0; index < 8; ++index) {
        bytes[44 + index] = static_cast<std::uint8_t>(excessive >> (index * 8));
    }
    EXPECT_EQ(Cache::DecodeEntry(bytes, key, kDriver.binary_formats, decoded),
              Cache::DecodeStatus::TooLarge);
    EXPECT_TRUE(Cache::EncodeEntry(key, 7, {}).empty());
    const std::vector<std::uint8_t> oversized(static_cast<std::size_t>(excessive));
    EXPECT_TRUE(Cache::EncodeEntry(key, 7, oversized).empty());
}

TEST(ProgramBinaryCache, DirectoryPrecedenceEmptyValuesAndSwitch) {
    Cache::EnvironmentPaths paths{.override_dir = "override",
                                  .local_app_data = "local",
                                  .xdg_cache_home = "xdg",
                                  .home = "home"};
    EXPECT_EQ(Cache::ResolveCacheDirectory(paths), fs::path("override"));
    paths.override_dir = "";
    EXPECT_EQ(Cache::ResolveCacheDirectory(paths), fs::path("local/Luminumbra/cache/shaders"));
    paths.local_app_data = "";
    EXPECT_EQ(Cache::ResolveCacheDirectory(paths), fs::path("xdg/luminumbra/shaders"));
    paths.xdg_cache_home = "";
    EXPECT_EQ(Cache::ResolveCacheDirectory(paths), fs::path("home/.cache/luminumbra/shaders"));
    paths.home = "";
    EXPECT_FALSE(Cache::ResolveCacheDirectory(paths));
    EXPECT_FALSE(Cache::ResolveCacheDirectory({}));
    paths.override_dir = "cach\xc3\xa9";
    EXPECT_EQ(Cache::ResolveCacheDirectory(paths), fs::path(u8"cach\u00e9"));
    EXPECT_TRUE(Cache::CacheEnabled(std::nullopt));
    EXPECT_TRUE(Cache::CacheEnabled(""));
    for (const char* value : {"0",
                              "off",
                              "OFF",
                              "false",
                              "FaLsE",
                              "no",
                              "NO",
                              "disable",
                              "DiSaBlE",
                              "disabled",
                              "DISABLED"}) {
        EXPECT_FALSE(Cache::CacheEnabled(value)) << value;
    }
    for (const char* value : {"1", "on", "true", "yes", "unknown", "00", "0x", " false "}) {
        EXPECT_TRUE(Cache::CacheEnabled(value)) << value;
    }
}

#if defined(_WIN32)
struct RenameProbeState {
    DWORD extended_error = ERROR_INVALID_PARAMETER;
    bool fail_legacy = false;
    unsigned extended_calls = 0;
    unsigned legacy_calls = 0;
    HANDLE retained_handle = INVALID_HANDLE_VALUE;
};

RenameProbeState& RenameProbe() {
    static RenameProbeState state;
    return state;
}

BOOL WINAPI ProbeRename(HANDLE handle, FILE_INFO_BY_HANDLE_CLASS kind, LPVOID data, DWORD size) {
    auto& state = RenameProbe();
    if (kind == static_cast<FILE_INFO_BY_HANDLE_CLASS>(22)) {
        ++state.extended_calls;
        state.retained_handle = handle;
        SetLastError(state.extended_error);
        return FALSE;
    }
    ++state.legacy_calls;
    EXPECT_EQ(kind, FileRenameInfo);
    EXPECT_EQ(handle, state.retained_handle);
    const auto* information = static_cast<const FILE_RENAME_INFO*>(data);
    EXPECT_TRUE(information->ReplaceIfExists);
    if (state.fail_legacy) {
        SetLastError(ERROR_ACCESS_DENIED);
        return FALSE;
    }
    return SetFileInformationByHandle(handle, kind, data, size);
}

TEST_F(ProgramBinaryCacheFiles, UnsupportedExtendedRenameRetriesSameHandleAndReplacesExisting) {
    const auto key = Cache::Sha256("legacy rename");
    for (const auto error : {ERROR_INVALID_PARAMETER,
                             ERROR_NOT_SUPPORTED,
                             ERROR_INVALID_FUNCTION,
                             ERROR_ACCESS_DENIED}) {
        for (const bool existing : {false, true}) {
            for (const bool fail_legacy : {false, true}) {
                // Cover first publication and replacement with the same retained handle.
                const auto old_bytes = Cache::EncodeEntry(key, 7, kPayload);
                Cache::RemoveEntryFile(Cache::EntryPath(directory, key));
                if (existing) {
                    ASSERT_TRUE(Cache::WriteEntryAtomically(directory, key, old_bytes));
                }
                auto& state = RenameProbe();
                state = {.extended_error = static_cast<DWORD>(error),
                         .fail_legacy = fail_legacy,
                         .extended_calls = 0,
                         .legacy_calls = 0,
                         .retained_handle = INVALID_HANDLE_VALUE};
                struct RestoreRename {
                    Cache::Detail::RenameOperation previous = Cache::Detail::CacheRenameOperation();
                    ~RestoreRename() {
                        Cache::Detail::CacheRenameOperation() = previous;
                    }
                };
                const auto new_bytes = Cache::EncodeEntry(key, 9, kPayload);
                const bool fallback = error != ERROR_ACCESS_DENIED;
                bool published = false;
                {
                    const RestoreRename restore;
                    Cache::Detail::CacheRenameOperation() = &ProbeRename;
                    published = Cache::WriteEntryAtomically(directory, key, new_bytes);
                }
                EXPECT_EQ(published, fallback && !fail_legacy);
                EXPECT_EQ(state.extended_calls, 1U);
                EXPECT_EQ(state.legacy_calls, fallback ? 1U : 0U);
                std::vector<std::uint8_t> actual;
                ASSERT_EQ(Cache::ReadEntryFile(Cache::EntryPath(directory, key), actual),
                          published || existing ? Cache::ReadStatus::Ok
                                                : Cache::ReadStatus::Missing);
                if (published || existing) {
                    EXPECT_EQ(actual, published ? new_bytes : old_bytes);
                }
                EXPECT_EQ(
                    std::distance(fs::directory_iterator(directory), fs::directory_iterator()),
                    published || existing ? 1 : 0);
            }
        }
    }
}

TEST_F(ProgramBinaryCacheFiles, SharingViolationRetriesExtendedRenameOnSameHandle) {
    const auto key = Cache::Sha256("sharing retry");
    const auto old_bytes = Cache::EncodeEntry(key, 7, kPayload);
    const auto new_bytes = Cache::EncodeEntry(key, 9, kPayload);
    ASSERT_TRUE(Cache::WriteEntryAtomically(directory, key, old_bytes));
    struct RetryProbeState {
        unsigned calls = 0;
        unsigned transient_failures = 2;
        HANDLE retained_handle = INVALID_HANDLE_VALUE;
    };
    static RetryProbeState probe_state;
    probe_state = {};
    struct RestoreRename {
        Cache::Detail::RenameOperation previous = Cache::Detail::CacheRenameOperation();
        ~RestoreRename() {
            Cache::Detail::CacheRenameOperation() = previous;
        }
    };
    const auto probe =
        +[](HANDLE handle, FILE_INFO_BY_HANDLE_CLASS kind, LPVOID data, DWORD size) -> BOOL {
        EXPECT_EQ(kind, static_cast<FILE_INFO_BY_HANDLE_CLASS>(22));
        if (probe_state.retained_handle == INVALID_HANDLE_VALUE) {
            probe_state.retained_handle = handle;
        } else {
            EXPECT_EQ(handle, probe_state.retained_handle);
        }
        ++probe_state.calls;
        if (probe_state.calls <= probe_state.transient_failures) {
            SetLastError(ERROR_SHARING_VIOLATION);
            return FALSE;
        }
        return SetFileInformationByHandle(handle, kind, data, size);
    };
    bool published = false;
    {
        const RestoreRename restore;
        Cache::Detail::CacheRenameOperation() = probe;
        published = Cache::WriteEntryAtomically(directory, key, new_bytes);
    }
    EXPECT_TRUE(published);
    EXPECT_EQ(probe_state.calls, 3U);
    std::vector<std::uint8_t> actual;
    ASSERT_EQ(Cache::ReadEntryFile(Cache::EntryPath(directory, key), actual),
              Cache::ReadStatus::Ok);
    EXPECT_EQ(actual, new_bytes);
}

TEST_F(ProgramBinaryCacheFiles, SustainedSharingViolationSurvivesBackoffRetries) {
    const auto key = Cache::Sha256("sustained sharing retry");
    const auto old_bytes = Cache::EncodeEntry(key, 7, kPayload);
    const auto new_bytes = Cache::EncodeEntry(key, 9, kPayload);
    ASSERT_TRUE(Cache::WriteEntryAtomically(directory, key, old_bytes));
    struct RetryProbeState {
        unsigned calls = 0;
        unsigned transient_failures = 20;
        HANDLE retained_handle = INVALID_HANDLE_VALUE;
    };
    static RetryProbeState probe_state;
    probe_state = {};
    struct RestoreRename {
        Cache::Detail::RenameOperation previous = Cache::Detail::CacheRenameOperation();
        ~RestoreRename() {
            Cache::Detail::CacheRenameOperation() = previous;
        }
    };
    const auto probe =
        +[](HANDLE handle, FILE_INFO_BY_HANDLE_CLASS kind, LPVOID data, DWORD size) -> BOOL {
        EXPECT_EQ(kind, static_cast<FILE_INFO_BY_HANDLE_CLASS>(22));
        if (probe_state.retained_handle == INVALID_HANDLE_VALUE) {
            probe_state.retained_handle = handle;
        } else {
            EXPECT_EQ(handle, probe_state.retained_handle);
        }
        ++probe_state.calls;
        if (probe_state.calls <= probe_state.transient_failures) {
            SetLastError(ERROR_SHARING_VIOLATION);
            return FALSE;
        }
        return SetFileInformationByHandle(handle, kind, data, size);
    };
    bool published = false;
    {
        const RestoreRename restore;
        Cache::Detail::CacheRenameOperation() = probe;
        published = Cache::WriteEntryAtomically(directory, key, new_bytes);
    }
    EXPECT_TRUE(published);
    EXPECT_EQ(probe_state.calls, 21U);
    std::vector<std::uint8_t> actual;
    ASSERT_EQ(Cache::ReadEntryFile(Cache::EntryPath(directory, key), actual),
              Cache::ReadStatus::Ok);
    EXPECT_EQ(actual, new_bytes);
}
#endif

TEST_F(ProgramBinaryCacheFiles, AtomicWriteCreatesOverwritesAndLeavesNoTemporaryFiles) {
    const auto key = Cache::Sha256("key");
    // Win32 publication also accepts UTF-8 input with generic separators.
    const auto nested =
        Luminumbra::Filesystem::PathFromUtf8(Luminumbra::Filesystem::GenericUtf8PathString(
            directory / "nested" / fs::path(u8"shad\u00e9rs")));
    const auto path = Cache::EntryPath(nested, key);
    EXPECT_EQ(path.filename(), Cache::KeyToHex(key) + ".lpb");
    for (const std::uint32_t format : {7u, 9u}) {
        const auto bytes = Cache::EncodeEntry(key, format, kPayload);
        ASSERT_TRUE(Cache::WriteEntryAtomically(nested, key, bytes));
        std::vector<std::uint8_t> actual;
        ASSERT_EQ(Cache::ReadEntryFile(path, actual), Cache::ReadStatus::Ok);
        EXPECT_EQ(actual, bytes);
        Cache::DecodedEntry decoded{};
        ASSERT_EQ(Cache::DecodeEntry(actual, key, kDriver.binary_formats, decoded),
                  Cache::DecodeStatus::Ok);
        EXPECT_EQ(decoded.binary_format, format);
    }
    std::size_t files = 0;
    for (const auto& item : fs::directory_iterator(nested)) {
        EXPECT_EQ(item.path().extension(), ".lpb");
        ++files;
    }
    EXPECT_EQ(files, 1u);
    Cache::RemoveEntryFile(path);
    EXPECT_FALSE(fs::exists(path));
    Cache::RemoveEntryFile(path);
}

TEST_F(ProgramBinaryCacheFiles, FileFailuresAndSizeCapPreserveOutput) {
    const auto key = Cache::Sha256("key");
    const auto bytes = Cache::EncodeEntry(key, 7, kPayload);
    std::vector<std::uint8_t> output{42};
    EXPECT_EQ(Cache::ReadEntryFile(directory / "missing", output), Cache::ReadStatus::Missing);
    EXPECT_EQ(output, std::vector<std::uint8_t>{42});
    EXPECT_EQ(Cache::ReadEntryFile(directory, output), Cache::ReadStatus::IoError);
    const auto occupied = directory / "occupied";
    {
        std::ofstream file(occupied);
        file << "keep";
    }
    EXPECT_FALSE(Cache::WriteEntryAtomically(occupied, key, bytes));
    EXPECT_EQ(fs::file_size(occupied), 4u);
    const auto path = Cache::EntryPath(directory, key);
    EXPECT_FALSE(Cache::WriteEntryAtomically(directory, key, {}));
    EXPECT_FALSE(fs::exists(path));
    fs::create_directory(path);
    EXPECT_FALSE(Cache::WriteEntryAtomically(directory, key, bytes));
    EXPECT_TRUE(fs::is_directory(path));
    fs::remove(path);
    { std::ofstream file(path, std::ios::binary); }
    EXPECT_EQ(Cache::ReadEntryFile(path, output), Cache::ReadStatus::Ok);
    EXPECT_TRUE(output.empty());
    fs::resize_file(path, Cache::kEntryHeaderBytes + Cache::kMaxEntryPayloadBytes + 1);
    output = {42};
    EXPECT_EQ(Cache::ReadEntryFile(path, output), Cache::ReadStatus::TooLarge);
    EXPECT_EQ(output, std::vector<std::uint8_t>{42});
    for (const auto& item : fs::directory_iterator(directory)) {
        EXPECT_NE(item.path().extension(), ".tmp");
    }
}

#if !defined(_WIN32)
TEST_F(ProgramBinaryCacheFiles, RefusesSpecialFilesAndTreatsDanglingLinksAsExistingEntries) {
    const auto path = directory / "pipe.lpb";
    ASSERT_EQ(mkfifo(path.c_str(), 0600), 0);
    std::vector<std::uint8_t> output{42};
    EXPECT_EQ(Cache::ReadEntryFile(path, output), Cache::ReadStatus::IoError);
    EXPECT_EQ(output, std::vector<std::uint8_t>{42});
    EXPECT_EQ(Cache::PruneToBudget(directory, 0), 0u);
    EXPECT_TRUE(fs::exists(path));
    const auto dangling = directory / "dangling.lpb";
    fs::create_symlink(directory / "absent-target", dangling);
    EXPECT_EQ(Cache::ReadEntryFile(dangling, output), Cache::ReadStatus::IoError);
    EXPECT_EQ(output, std::vector<std::uint8_t>{42});
    EXPECT_EQ(Cache::PruneToBudget(directory, 0), 0u);
    EXPECT_TRUE(fs::is_symlink(dangling));
}
#endif

TEST_F(ProgramBinaryCacheFiles, ReplacementsPreserveEveryHeldReaderImage) {
    const auto key = Cache::Sha256("held reader");
    const auto path = Cache::EntryPath(directory, key);
    const auto original = Cache::EncodeEntry(key, 7, kPayload);
    ASSERT_TRUE(Cache::WriteEntryAtomically(directory, key, original));
    Luminumbra::Filesystem::ReplacementSafeInputFile first;
    ASSERT_TRUE(first.open(path));
    // Replace twice with both generations still open. A reader always consumes
    // its own complete image, while new opens see the most recent publication.
    const std::vector<std::uint8_t> payload(2048, 42);
    const auto replacement = Cache::EncodeEntry(key, 9, payload);
    ASSERT_TRUE(Cache::WriteEntryAtomically(directory, key, replacement));
    Luminumbra::Filesystem::ReplacementSafeInputFile second;
    ASSERT_TRUE(second.open(path));
    ASSERT_TRUE(Cache::WriteEntryAtomically(directory, key, original));
    std::error_code error;
    EXPECT_EQ(first.size(error), original.size());
    ASSERT_FALSE(error);
    std::vector<std::uint8_t> bytes(original.size());
    ASSERT_TRUE(first.read(reinterpret_cast<char*>(bytes.data()), bytes.size()));
    EXPECT_EQ(bytes, original);
    EXPECT_EQ(second.size(error), replacement.size());
    ASSERT_FALSE(error);
    bytes.resize(replacement.size());
    ASSERT_TRUE(second.read(reinterpret_cast<char*>(bytes.data()), bytes.size()));
    EXPECT_EQ(bytes, replacement);
    ASSERT_EQ(Cache::ReadEntryFile(path, bytes), Cache::ReadStatus::Ok);
    EXPECT_EQ(bytes, original);
    for (const auto& item : fs::directory_iterator(directory)) {
        EXPECT_EQ(item.path().extension(), ".lpb");
    }
}

TEST_F(ProgramBinaryCacheFiles, ConcurrentWritersPublishOnlyCompleteImages) {
    const auto key = Cache::Sha256("key");
    const auto path = Cache::EntryPath(directory, key);
    std::atomic<unsigned> failures{0};
    std::vector<std::jthread> writers;
    for (unsigned writer = 0; writer < 4; ++writer) {
        writers.emplace_back([&, writer] {
            const std::vector<std::uint8_t> payload(1024, static_cast<std::uint8_t>(writer));
            const auto bytes = Cache::EncodeEntry(key, 7, payload);
            for (unsigned attempt = 0; attempt < 30; ++attempt) {
                if (!Cache::WriteEntryAtomically(directory, key, bytes)) {
                    failures.fetch_add(1);
                }
            }
        });
    }
    for (unsigned attempt = 0; attempt < 200; ++attempt) {
        std::vector<std::uint8_t> bytes;
        const auto status = Cache::ReadEntryFile(path, bytes);
        if (status == Cache::ReadStatus::Missing) {
            continue;
        }
        ASSERT_EQ(status, Cache::ReadStatus::Ok);
        Cache::DecodedEntry decoded{};
        ASSERT_EQ(Cache::DecodeEntry(bytes, key, kDriver.binary_formats, decoded),
                  Cache::DecodeStatus::Ok);
        ASSERT_EQ(decoded.payload.size(), 1024u);
        EXPECT_TRUE(std::all_of(decoded.payload.begin(), decoded.payload.end(), [&](auto value) {
            return value == decoded.payload.front();
        }));
    }
    writers.clear();
    EXPECT_EQ(failures.load(), 0u);
    std::vector<std::uint8_t> bytes;
    ASSERT_EQ(Cache::ReadEntryFile(path, bytes), Cache::ReadStatus::Ok);
    Cache::DecodedEntry decoded{};
    EXPECT_EQ(Cache::DecodeEntry(bytes, key, kDriver.binary_formats, decoded),
              Cache::DecodeStatus::Ok);
    for (const auto& item : fs::directory_iterator(directory)) {
        EXPECT_NE(item.path().extension(), ".tmp");
    }
}

TEST_F(ProgramBinaryCacheFiles, BudgetEvictsOldestAndCleansOnlyStaleTemporaryFiles) {
    const auto now = fs::file_time_type::clock::now();
    std::array<fs::path, 3> entries;
    std::uint64_t entry_size = 0;
    for (std::size_t index = 0; index < entries.size(); ++index) {
        const auto key = Cache::Sha256(std::to_string(index));
        const auto bytes = Cache::EncodeEntry(key, 7, kPayload);
        ASSERT_TRUE(Cache::WriteEntryAtomically(directory, key, bytes));
        entries[index] = Cache::EntryPath(directory, key);
        std::vector<std::uint8_t> published;
        ASSERT_EQ(Cache::ReadEntryFile(entries[index], published), Cache::ReadStatus::Ok);
        ASSERT_EQ(published, bytes);
        fs::last_write_time(entries[index],
                            now - std::chrono::minutes(30 - static_cast<int>(index)));
        entry_size = bytes.size();
    }
    for (const char* name : {"ignored.txt", "stale.tmp", "fresh.tmp"}) {
        std::ofstream file(directory / name);
        file << "keep";
    }
    fs::create_directory(directory / "directory.lpb");
    fs::last_write_time(directory / "stale.tmp", now - std::chrono::hours(2));
    EXPECT_EQ(Cache::PruneToBudget(directory, entry_size * 2), 2u);
    EXPECT_FALSE(fs::exists(entries[0]));
    EXPECT_TRUE(fs::exists(entries[1]));
    EXPECT_TRUE(fs::exists(entries[2]));
    EXPECT_TRUE(fs::exists(directory / "ignored.txt"));
    EXPECT_FALSE(fs::exists(directory / "stale.tmp"));
    EXPECT_TRUE(fs::exists(directory / "fresh.tmp"));
    EXPECT_TRUE(fs::is_directory(directory / "directory.lpb"));
    EXPECT_EQ(Cache::PruneToBudget(directory, entry_size), 1u);
    EXPECT_FALSE(fs::exists(entries[1]));
    EXPECT_TRUE(fs::exists(entries[2]));
    EXPECT_EQ(Cache::PruneToBudget(directory, 0), 1u);
    EXPECT_EQ(Cache::PruneToBudget(directory, 0), 0u);
    EXPECT_EQ(Cache::PruneToBudget(directory / "absent", 0), 0u);
    EXPECT_EQ(Cache::PruneToBudget(directory / "ignored.txt", 0), 0u);
}

TEST_F(ProgramBinaryCacheFiles, BudgetEnforcerKeepsEveryStoreWithinBudgetOldestFirst) {
    // Equal-sized entries make the budget exactly ten entries wide.
    const std::vector<std::uint8_t> payload(1000, 0x5a);
    const auto entry_size = Cache::EncodeEntry(Cache::Sha256("size"), 7, payload).size();
    Cache::BudgetEnforcer enforcer(entry_size * 10);
    const auto now = fs::file_time_type::clock::now();
    const auto count_files = [this] {
        std::size_t files = 0;
        for (const auto& item : fs::directory_iterator(directory)) {
            files += item.path().extension() == ".lpb" ? 1u : 0u;
        }
        return files;
    };
    constexpr int kStores = 60;
    std::array<fs::path, kStores> entries;
    std::size_t removed_total = 0, most_files = 0;
    for (int index = 0; index < kStores; ++index) {
        const auto key = Cache::Sha256("entry-" + std::to_string(index));
        const auto bytes = Cache::EncodeEntry(key, 7, payload);
        ASSERT_EQ(bytes.size(), entry_size);
        ASSERT_TRUE(Cache::WriteEntryAtomically(directory, key, bytes));
        entries[static_cast<std::size_t>(index)] = Cache::EntryPath(directory, key);
        std::vector<std::uint8_t> published;
        ASSERT_EQ(Cache::ReadEntryFile(entries[static_cast<std::size_t>(index)], published),
                  Cache::ReadStatus::Ok);
        ASSERT_EQ(published, bytes);
        // A strictly increasing age makes "oldest" independent of timestamp resolution.
        fs::last_write_time(entries[static_cast<std::size_t>(index)],
                            now - std::chrono::hours(1) + std::chrono::seconds(index));
        removed_total += enforcer.NoteStore(directory, bytes.size());
        const auto files = count_files();
        EXPECT_LE(files, 10u) << "store " << index;
        most_files = std::max(most_files, files);
        EXPECT_TRUE(fs::exists(entries[static_cast<std::size_t>(index)])) << "store " << index;
    }
    // Later stores were pruned, not only the first one, and pruning is throttled: the
    // directory is allowed to refill toward the budget instead of rescanning each time.
    EXPECT_EQ(removed_total, static_cast<std::size_t>(kStores) - count_files());
    EXPECT_GT(removed_total, 40u);
    EXPECT_GE(most_files, 9u);
    // Survivors are exactly the newest entries; every evicted entry is older than all of them.
    std::size_t first_survivor = 0;
    while (first_survivor < entries.size() && !fs::exists(entries[first_survivor])) {
        ++first_survivor;
    }
    ASSERT_LT(first_survivor, entries.size());
    for (std::size_t index = first_survivor; index < entries.size(); ++index) {
        EXPECT_TRUE(fs::exists(entries[index])) << "entry " << index;
    }
    EXPECT_GE(entries.size() - first_survivor, 8u);
}

TEST_F(ProgramBinaryCacheFiles, BudgetEnforcerScansExistingContentOnFirstStoreAndOnNewDirectory) {
    const std::vector<std::uint8_t> payload(1000, 0x33);
    const auto entry_size = Cache::EncodeEntry(Cache::Sha256("size"), 7, payload).size();
    const auto now = fs::file_time_type::clock::now();
    const auto seed = [&](const fs::path& dir, int count, const char* tag) {
        std::vector<fs::path> paths;
        fs::create_directories(dir);
        for (int index = 0; index < count; ++index) {
            const auto key = Cache::Sha256(std::string(tag) + std::to_string(index));
            EXPECT_TRUE(Cache::WriteEntryAtomically(dir, key, Cache::EncodeEntry(key, 7, payload)));
            paths.push_back(Cache::EntryPath(dir, key));
            fs::last_write_time(paths.back(),
                                now - std::chrono::hours(1) + std::chrono::seconds(index));
        }
        return paths;
    };
    Cache::BudgetEnforcer enforcer(entry_size * 4);
    // A previous session left twelve entries behind; the first store must trim them.
    const auto first = seed(directory / "first", 12, "a");
    EXPECT_GT(enforcer.NoteStore(directory / "first", entry_size), 0u);
    EXPECT_FALSE(fs::exists(first.front()));
    EXPECT_TRUE(fs::exists(first.back()));
    // The tracked size belongs to one directory: switching directories rescans.
    const auto second = seed(directory / "second", 12, "b");
    EXPECT_GT(enforcer.NoteStore(directory / "second", entry_size), 0u);
    EXPECT_FALSE(fs::exists(second.front()));
    EXPECT_TRUE(fs::exists(second.back()));
}

TEST_F(ProgramBinaryCacheFiles, PruneDirectoryReportsRemainingBytesAndCompletion) {
    const std::vector<std::uint8_t> payload(500, 0x21);
    const auto entry_size = Cache::EncodeEntry(Cache::Sha256("size"), 7, payload).size();
    for (int index = 0; index < 5; ++index) {
        const auto key = Cache::Sha256("report-" + std::to_string(index));
        ASSERT_TRUE(
            Cache::WriteEntryAtomically(directory, key, Cache::EncodeEntry(key, 7, payload)));
    }
    // Under the trigger nothing is removed, and the measured size is reported.
    const auto idle = Cache::PruneDirectory(directory, entry_size * 5, entry_size * 2);
    EXPECT_TRUE(idle.complete);
    EXPECT_EQ(idle.removed, 0u);
    EXPECT_EQ(idle.remaining_bytes, entry_size * 5);
    // Over the trigger it prunes to the target, not just back under the trigger.
    const auto pruned = Cache::PruneDirectory(directory, entry_size * 4, entry_size * 2);
    EXPECT_TRUE(pruned.complete);
    EXPECT_EQ(pruned.removed, 3u);
    EXPECT_EQ(pruned.remaining_bytes, entry_size * 2);
    // A directory that cannot be read is reported as incomplete, never as empty and done.
    const auto occupied = directory / "not-a-directory";
    { std::ofstream file(occupied, std::ios::binary); }
    EXPECT_FALSE(Cache::PruneDirectory(occupied, 0, 0).complete);
    EXPECT_FALSE(Cache::PruneDirectory(directory / "absent", 0, 0).complete);
}

TEST_F(ProgramBinaryCacheFiles, BudgetEnforcerKeepsSizeUnknownAfterFailedPruneAndRetriesBounded) {
    const std::uint64_t budget = 1000;
    int calls = 0;
    bool fail = true;
    const std::uint64_t reported_remaining = 400;
    Cache::BudgetEnforcer enforcer(
        budget, [&](const fs::path&, std::uint64_t trigger, std::uint64_t target) {
            ++calls;
            EXPECT_EQ(trigger, budget);
            EXPECT_EQ(target, budget - budget / 8);
            Cache::PruneReport report;
            report.complete = !fail;
            // An incomplete scan reports a bogus low-water figure that must not be trusted.
            report.remaining_bytes = fail ? target : reported_remaining;
            report.removed = 1;
            return report;
        });
    // The first store scans and fails. Retries back off 1, 2, 4, ... stores apart, so a
    // persistent failure does not scan every store.
    EXPECT_EQ(enforcer.NoteStore(directory, 1), 1u);
    EXPECT_EQ(calls, 1);
    std::vector<int> scan_stores;
    for (int store = 1; store <= 70; ++store) {
        const int before = calls;
        enforcer.NoteStore(directory, 1);
        if (calls != before) {
            scan_stores.push_back(store);
        }
    }
    EXPECT_EQ(scan_stores, (std::vector<int>{1, 3, 7, 15, 31, 63}));
    // Once a scan succeeds, the measured size is trusted and the retry backoff resets.
    fail = false;
    const int failed_calls = calls;
    for (int store = 0; store < 40 && calls == failed_calls; ++store) {
        enforcer.NoteStore(directory, 1);
    }
    const int after_recovery = calls;
    EXPECT_EQ(after_recovery, failed_calls + 1);
    // Known size 400 plus small stores stays under the budget: no scan until the rescan
    // interval, which is well below the number of stores that would reach the budget.
    for (std::size_t store = 1; store < Cache::BudgetEnforcer::kRescanIntervalStores; ++store) {
        EXPECT_EQ(enforcer.NoteStore(directory, 1), 0u);
    }
    EXPECT_EQ(calls, after_recovery);
}

TEST_F(ProgramBinaryCacheFiles, BudgetEnforcerRetriesNextStoreWhenFirstScanFailsOnRealDirectory) {
    const std::vector<std::uint8_t> payload(1000, 0x44);
    const auto entry_size = Cache::EncodeEntry(Cache::Sha256("size"), 7, payload).size();
    const auto now = fs::file_time_type::clock::now();
    // A path that is a file cannot be scanned; this fails identically on every platform.
    const auto blocked = directory / "blocked";
    { std::ofstream file(blocked, std::ios::binary); }
    Cache::BudgetEnforcer enforcer(entry_size * 4);
    EXPECT_EQ(enforcer.NoteStore(blocked, entry_size), 0u);
    // The path becomes a real, oversized cache. The size was never recorded as low-water,
    // so the very next store scans and trims it.
    fs::remove(blocked);
    fs::create_directories(blocked);
    std::vector<fs::path> paths;
    for (int index = 0; index < 12; ++index) {
        const auto key = Cache::Sha256("late-" + std::to_string(index));
        ASSERT_TRUE(Cache::WriteEntryAtomically(blocked, key, Cache::EncodeEntry(key, 7, payload)));
        paths.push_back(Cache::EntryPath(blocked, key));
        fs::last_write_time(paths.back(),
                            now - std::chrono::hours(1) + std::chrono::seconds(index));
    }
    EXPECT_GT(enforcer.NoteStore(blocked, entry_size), 0u);
    EXPECT_FALSE(fs::exists(paths.front()));
    EXPECT_TRUE(fs::exists(paths.back()));
}

TEST_F(ProgramBinaryCacheFiles, BudgetEnforcerRescansSharedDirectoryAtBoundedCadence) {
    // Another process fills the directory without this enforcer seeing those stores.
    const std::vector<std::uint8_t> payload(1000, 0x66);
    const auto entry_size = Cache::EncodeEntry(Cache::Sha256("size"), 7, payload).size();
    const auto now = fs::file_time_type::clock::now();
    Cache::BudgetEnforcer enforcer(entry_size * 100);
    const auto write = [&](const std::string& tag, int index) {
        const auto key = Cache::Sha256(tag + std::to_string(index));
        EXPECT_TRUE(
            Cache::WriteEntryAtomically(directory, key, Cache::EncodeEntry(key, 7, payload)));
        fs::last_write_time(Cache::EntryPath(directory, key),
                            now - std::chrono::hours(1) + std::chrono::seconds(index));
    };
    const auto count_files = [this] {
        std::size_t files = 0;
        for (const auto& item : fs::directory_iterator(directory)) {
            files += item.path().extension() == ".lpb" ? 1u : 0u;
        }
        return files;
    };
    write("mine-", 0);
    EXPECT_EQ(enforcer.NoteStore(directory, entry_size), 0u);
    // A peer adds much more than the whole budget. Its stores are invisible to this
    // enforcer's own byte count, which stays well below the budget.
    for (int index = 0; index < 150; ++index) {
        write("peer-", index);
    }
    ASSERT_GT(count_files(), 100u);
    std::size_t removed_total = 0;
    for (std::size_t store = 1; store <= Cache::BudgetEnforcer::kRescanIntervalStores; ++store) {
        write("mine-", static_cast<int>(store));
        removed_total += enforcer.NoteStore(directory, entry_size);
    }
    // The periodic rescan noticed the shared directory was over budget and trimmed it.
    EXPECT_GT(removed_total, 0u);
    EXPECT_LE(count_files(), 100u);
}

TEST(ProgramBinaryCache, CountersRecordAndReset) {
    Cache::ResetCountersForTest();
    Cache::RecordHit();
    Cache::RecordMiss();
    Cache::RecordMiss();
    Cache::RecordReject();
    Cache::RecordStore();
    const auto snapshot = Cache::Counters();
    EXPECT_EQ(snapshot.hits, 1u);
    EXPECT_EQ(snapshot.misses, 2u);
    EXPECT_EQ(snapshot.rejects, 1u);
    EXPECT_EQ(snapshot.stores, 1u);
    Cache::ResetCountersForTest();
    const auto reset = Cache::Counters();
    EXPECT_EQ(reset.hits, 0u);
    EXPECT_EQ(reset.misses, 0u);
    EXPECT_EQ(reset.rejects, 0u);
    EXPECT_EQ(reset.stores, 0u);
}
class ProgramBinaryCacheDiagnostics : public testing::Test {
protected:
    void SetUp() override {
        Cache::ResetCountersForTest();
    }
    void TearDown() override {
        Cache::ResetCountersForTest();
    }
};

TEST_F(ProgramBinaryCacheDiagnostics, ClassificationAndPrecedence) {
    using Reason = Cache::UnavailableReason;
    EXPECT_EQ(Cache::ClassifyUnavailable(false, false, false, 0, false),
              Reason::MissingEntryPoints);
    EXPECT_EQ(Cache::ClassifyUnavailable(true, false, false, 0, false), Reason::SwitchOff);
    EXPECT_EQ(Cache::ClassifyUnavailable(true, true, false, 0, false), Reason::NoGlStrings);
    for (const int count : {-1, 0, 65}) {
        EXPECT_EQ(Cache::ClassifyUnavailable(true, true, true, count, false),
                  Reason::FormatCountOutOfRange);
        EXPECT_EQ(Cache::ClassifyUnavailable(true, true, true, count, true),
                  Reason::FormatCountOutOfRange);
    }
    for (const int count : {1, 64}) {
        EXPECT_EQ(Cache::ClassifyUnavailable(true, true, true, count, false),
                  Reason::NoCacheDirectory);
        EXPECT_EQ(Cache::ClassifyUnavailable(true, true, true, count, true), std::nullopt);
    }
}

TEST_F(ProgramBinaryCacheDiagnostics, TokensAreStable) {
    using Reason = Cache::UnavailableReason;
    EXPECT_EQ(Cache::ReasonToken(Reason::MissingEntryPoints), "missing_entry_points");
    EXPECT_EQ(Cache::ReasonToken(Reason::SwitchOff), "switch_off");
    EXPECT_EQ(Cache::ReasonToken(Reason::NoGlStrings), "no_gl_strings");
    EXPECT_EQ(Cache::ReasonToken(Reason::FormatCountOutOfRange), "format_count_out_of_range");
    EXPECT_EQ(Cache::ReasonToken(Reason::NoCacheDirectory), "no_cache_directory");
    EXPECT_EQ(Cache::ReasonToken(Reason::Exception), "exception");
    using Skip = Cache::StoreSkipReason;
    EXPECT_EQ(Cache::ReasonToken(Skip::ZeroLength), "zero_length");
    EXPECT_EQ(Cache::ReasonToken(Skip::TooLarge), "too_large");
    EXPECT_EQ(Cache::ReasonToken(Skip::ShortWrite), "short_write");
    EXPECT_EQ(Cache::ReasonToken(Skip::UnlistedFormat), "unlisted_format");
    EXPECT_EQ(Cache::ReasonToken(Skip::WriteFailed), "write_failed");
    EXPECT_EQ(Cache::ReasonToken(Skip::Exception), "exception");
}

TEST_F(ProgramBinaryCacheDiagnostics, SnapshotsAndResetIncludeSkipsAndAvailability) {
    Cache::RecordHit();
    Cache::RecordMiss();
    Cache::RecordReject();
    Cache::RecordStore();
    // Six reasons, each with a distinct count to detect index/order mistakes.
    for (std::size_t index = 0; index < Cache::kStoreSkipReasonCount; ++index) {
        for (std::size_t repeat = 0; repeat <= index; ++repeat) {
            Cache::RecordStoreSkip(static_cast<Cache::StoreSkipReason>(index));
        }
    }
    const auto snapshot = Cache::Counters();
    EXPECT_EQ(snapshot.hits, 1u);
    EXPECT_EQ(snapshot.misses, 1u);
    EXPECT_EQ(snapshot.rejects, 1u);
    EXPECT_EQ(snapshot.stores, 1u);
    EXPECT_EQ(snapshot.store_skips, (std::array<std::uint64_t, 6>{1, 2, 3, 4, 5, 6}));
    EXPECT_TRUE(Cache::NoteSessionUnavailable(Cache::UnavailableReason::Exception, 7));
    Cache::ResetCountersForTest();
    const auto reset = Cache::Counters();
    EXPECT_EQ(reset.hits, 0u);
    EXPECT_EQ(reset.misses, 0u);
    EXPECT_EQ(reset.rejects, 0u);
    EXPECT_EQ(reset.stores, 0u);
    EXPECT_EQ(reset.store_skips, (std::array<std::uint64_t, 6>{}));
    const auto session = Cache::SessionAvailability();
    EXPECT_EQ(session.state, Cache::AvailabilityState::Unprobed);
    EXPECT_FALSE(session.reason);
    EXPECT_EQ(session.format_count, 0);
    EXPECT_TRUE(Cache::NoteSessionUnavailable(Cache::UnavailableReason::SwitchOff, 0));
}

TEST_F(ProgramBinaryCacheDiagnostics, FirstReasonIsRetainedUntilAnyProbeSucceeds) {
    using Reason = Cache::UnavailableReason;
    EXPECT_TRUE(Cache::NoteSessionUnavailable(Reason::FormatCountOutOfRange, -1));
    EXPECT_FALSE(Cache::NoteSessionUnavailable(Reason::Exception, 0));
    auto session = Cache::SessionAvailability();
    EXPECT_EQ(session.state, Cache::AvailabilityState::Disabled);
    EXPECT_EQ(session.reason, Reason::FormatCountOutOfRange);
    EXPECT_EQ(session.format_count, 0);
    Cache::NoteSessionAvailable(2);
    session = Cache::SessionAvailability();
    EXPECT_EQ(session.state, Cache::AvailabilityState::Enabled);
    EXPECT_FALSE(session.reason);
    EXPECT_EQ(session.format_count, 2);
    EXPECT_FALSE(Cache::NoteSessionUnavailable(Reason::NoCacheDirectory, 3));
    session = Cache::SessionAvailability();
    EXPECT_EQ(session.state, Cache::AvailabilityState::Enabled);
    EXPECT_FALSE(session.reason);
    EXPECT_EQ(session.format_count, 3);
    Cache::ResetCountersForTest();
    Cache::NoteSessionAvailable(64);
    EXPECT_FALSE(Cache::NoteSessionUnavailable(Reason::SwitchOff, 64));
    EXPECT_EQ(Cache::SessionAvailability().state, Cache::AvailabilityState::Enabled);
}

TEST_F(ProgramBinaryCacheDiagnostics, ConcurrentUnavailableWarnsOnceAndSkipsAreAtomic) {
    std::atomic<unsigned> warnings{0};
    // Eight workers each perform 100 bounded diagnostic updates.
    std::array<std::thread, 8> workers;
    for (auto& worker : workers) {
        worker = std::thread([&warnings] {
            for (int iteration = 0; iteration < 100; ++iteration) {
                if (Cache::NoteSessionUnavailable(Cache::UnavailableReason::SwitchOff, 0)) {
                    warnings.fetch_add(1, std::memory_order_relaxed);
                }
                Cache::RecordStoreSkip(Cache::StoreSkipReason::WriteFailed);
            }
        });
    }
    for (auto& worker : workers) {
        worker.join();
    }
    EXPECT_EQ(warnings.load(), 1u);
    EXPECT_EQ(Cache::Counters().store_skips[4], 800u);
}

TEST_F(ProgramBinaryCacheDiagnostics, SummaryGrammarMatchesEvidenceChecker) {
    // These complete literals are also in test_check_shader_cache_evidence.py.
    // Keeping both sides pinned prevents the writer and checker grammar drifting.
    const Cache::CounterSnapshot counters{
        .hits = 1, .misses = 2, .rejects = 3, .stores = 4, .store_skips = {5, 6, 7, 8, 9, 10}};
    EXPECT_EQ(Cache::FormatSummaryLine(counters,
                                       {.state = Cache::AvailabilityState::Enabled,
                                        .reason = std::nullopt,
                                        .format_count = 2}),
              "[shader-cache] summary state=enabled reason=none formats=2 hits=1 misses=2 "
              "rejects=3 stores=4 skip_zero_length=5 skip_too_large=6 skip_short_write=7 "
              "skip_unlisted_format=8 skip_write_failed=9 skip_exception=10");
    EXPECT_EQ(Cache::FormatSummaryLine({},
                                       {.state = Cache::AvailabilityState::Disabled,
                                        .reason = Cache::UnavailableReason::FormatCountOutOfRange,
                                        .format_count = 0}),
              "[shader-cache] summary state=disabled reason=format_count_out_of_range formats=0 "
              "hits=0 misses=0 rejects=0 stores=0 skip_zero_length=0 skip_too_large=0 "
              "skip_short_write=0 skip_unlisted_format=0 skip_write_failed=0 skip_exception=0");
    EXPECT_EQ(Cache::FormatSummaryLine({}, {}),
              "[shader-cache] summary state=unprobed reason=none formats=0 hits=0 misses=0 "
              "rejects=0 stores=0 skip_zero_length=0 skip_too_large=0 skip_short_write=0 "
              "skip_unlisted_format=0 skip_write_failed=0 skip_exception=0");
    Cache::NoteSessionUnavailable(Cache::UnavailableReason::FormatCountOutOfRange, -1);
    EXPECT_EQ(Cache::SessionAvailability().format_count, -1);
    EXPECT_EQ(Cache::FormatSummaryLine({}, Cache::SessionAvailability()),
              "[shader-cache] summary state=disabled reason=format_count_out_of_range formats=0 "
              "hits=0 misses=0 rejects=0 stores=0 skip_zero_length=0 skip_too_large=0 "
              "skip_short_write=0 skip_unlisted_format=0 skip_write_failed=0 skip_exception=0");
}

TEST_F(ProgramBinaryCacheDiagnostics, SummaryJsonMatchesGrammarAndLogFields) {
    const Cache::CounterSnapshot counters{
        .hits = 1, .misses = 2, .rejects = 3, .stores = 4, .store_skips = {5, 6, 7, 8, 9, 10}};
    const Cache::SessionAvailabilitySnapshot enabled{
        .state = Cache::AvailabilityState::Enabled, .reason = std::nullopt, .format_count = 2};
    const Cache::SessionAvailabilitySnapshot disabled{
        .state = Cache::AvailabilityState::Disabled,
        .reason = Cache::UnavailableReason::FormatCountOutOfRange,
        .format_count = 0};
    const std::string enabled_json =
        "{\"state\":\"enabled\",\"reason\":\"none\",\"formats\":2,\"hits\":1,\"misses\":2,"
        "\"rejects\":3,\"stores\":4,\"skip_zero_length\":5,\"skip_too_large\":6,"
        "\"skip_short_write\":7,\"skip_unlisted_format\":8,\"skip_write_failed\":9,"
        "\"skip_exception\":10}";
    const std::string disabled_json =
        "{\"state\":\"disabled\",\"reason\":\"format_count_out_of_range\",\"formats\":0,"
        "\"hits\":0,\"misses\":0,\"rejects\":0,\"stores\":0,\"skip_zero_length\":0,"
        "\"skip_too_large\":0,\"skip_short_write\":0,\"skip_unlisted_format\":0,"
        "\"skip_write_failed\":0,\"skip_exception\":0}";
    const std::string unprobed_json =
        "{\"state\":\"unprobed\",\"reason\":\"none\",\"formats\":0,\"hits\":0,\"misses\":0,"
        "\"rejects\":0,\"stores\":0,\"skip_zero_length\":0,\"skip_too_large\":0,"
        "\"skip_short_write\":0,\"skip_unlisted_format\":0,\"skip_write_failed\":0,"
        "\"skip_exception\":0}";
    EXPECT_EQ(Cache::FormatSummaryJson(counters, enabled), enabled_json);
    EXPECT_EQ(Cache::FormatSummaryJson({}, disabled), disabled_json);
    EXPECT_EQ(Cache::FormatSummaryJson({}, {}), unprobed_json);
    auto negative = disabled;
    negative.format_count = -1;
    EXPECT_EQ(Cache::FormatSummaryJson({}, negative), disabled_json);

    // Every JSON field is checked against the corresponding key=value log token.
    for (const auto& availability :
         {enabled, disabled, Cache::SessionAvailabilitySnapshot{}, negative}) {
        const auto json = nlohmann::json::parse(Cache::FormatSummaryJson(counters, availability));
        std::istringstream tokens(Cache::FormatSummaryLine(counters, availability));
        std::string token;
        tokens >> token >> token; // Skip the log prefix and summary marker.
        std::size_t fields = 0;
        while (tokens >> token) {
            const auto separator = token.find('=');
            ASSERT_NE(separator, std::string::npos);
            const auto name = token.substr(0, separator);
            const auto value = token.substr(separator + 1);
            ASSERT_TRUE(json.contains(name));
            if (json.at(name).is_string()) {
                EXPECT_EQ(json.at(name).get<std::string>(), value);
            } else {
                EXPECT_TRUE(json.at(name).is_number_unsigned());
                EXPECT_EQ(json.at(name).dump(), value);
            }
            ++fields;
        }
        EXPECT_EQ(fields, json.size());
    }
}

} // namespace
