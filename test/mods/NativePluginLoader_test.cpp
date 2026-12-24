#include "../support/UniqueTempPath.h"
#include "authoring/PrefabDigest.h"
#include "body/BodyProfile.h"
#include "body/FeatureRegistry.h"
#include "body/RigGeometry.h"
#include "mods/ModArchive.h"
#include "mods/ModSignature.h"
#include "mods/NativePluginLoader.h"

#include <gtest/gtest.h>
#include <luminumbra/abi/body_feature.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <random>
#include <string>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

#include "core/FilesystemPath.h"
#include "core/NativeFileOwner.h"

#if !defined(_WIN32)
#include <sys/stat.h>
#endif

namespace {
using Luminumbra::Mods::NativePluginLoader;
using Result = Luminumbra::Mods::NativePluginResult;

static_assert(std::is_standard_layout_v<LumHostApi> && std::is_trivial_v<LumHostApi>);
static_assert(std::is_standard_layout_v<LumPluginInfo> && std::is_trivial_v<LumPluginInfo>);
static_assert(std::is_standard_layout_v<LumSlice> && std::is_trivial_v<LumSlice>);
static_assert(std::is_standard_layout_v<LumStrView> && std::is_trivial_v<LumStrView>);

TEST(NativeAbi, PublishedEntryPointsAndX64Prefixes) {
    EXPECT_TRUE((std::is_same_v<decltype(&luminumbra_plugin_query), LumPluginQueryFn>));
    EXPECT_TRUE((std::is_same_v<decltype(&luminumbra_plugin_init), LumPluginInitFn>));
    EXPECT_TRUE((std::is_same_v<decltype(&luminumbra_plugin_shutdown), LumPluginShutdownFn>));
    if constexpr (sizeof(void*) == 8) {
        EXPECT_EQ(sizeof(LumSlice), 16u);
        EXPECT_EQ(offsetof(LumSlice, len), 8u);
        EXPECT_EQ(sizeof(LumStrView), 16u);
        EXPECT_EQ(offsetof(LumStrView, len), 8u);
        EXPECT_EQ(alignof(LumHostApi), 8u);
        EXPECT_GE(sizeof(LumHostApi), 24u);
        EXPECT_EQ(offsetof(LumHostApi, struct_size), 0u);
        EXPECT_EQ(offsetof(LumHostApi, abi_major), 4u);
        EXPECT_EQ(offsetof(LumHostApi, abi_minor), 8u);
        EXPECT_EQ(offsetof(LumHostApi, get_proc_address), 16u);
        EXPECT_EQ(alignof(LumPluginInfo), 8u);
        EXPECT_GE(sizeof(LumPluginInfo), 40u);
        EXPECT_EQ(offsetof(LumPluginInfo, struct_size), 0u);
        EXPECT_EQ(offsetof(LumPluginInfo, required_abi_major), 4u);
        EXPECT_EQ(offsetof(LumPluginInfo, min_abi_minor), 8u);
        EXPECT_EQ(offsetof(LumPluginInfo, rules_revision), 12u);
        EXPECT_EQ(offsetof(LumPluginInfo, residency), 16u);
        EXPECT_EQ(offsetof(LumPluginInfo, mod_id), 24u);
        EXPECT_EQ(offsetof(LumPluginInfo, version), 32u);
        EXPECT_GE(sizeof(LumBodyFeatureTable), 96u);
        EXPECT_EQ(offsetof(LumBodyFeatureTable, validate), 48u);
        EXPECT_EQ(offsetof(LumBodyFeatureTable, restore), 88u);
    }
}

struct Events {
    int initialized = 0;
    int stopped = 0;
};

Events& Recorded() {
    static Events events;
    return events;
}

extern "C" void LUM_CALL Initialized() {
    ++Recorded().initialized;
}

extern "C" void LUM_CALL Stopped() {
    ++Recorded().stopped;
}

extern "C" LumProc LUM_CALL Resolve(const char* name) {
    if (std::strcmp(name, "test_initialized") == 0) {
        return Initialized;
    }
    if (std::strcmp(name, "test_stopped") == 0) {
        return Stopped;
    }
    return nullptr;
}

LumHostApi Host() {
    return {sizeof(LumHostApi), LUM_ABI_MAJOR, LUM_ABI_MINOR, Resolve};
}

std::filesystem::path Plugin(const std::string& variant = "good") {
#if defined(_WIN32)
    constexpr auto suffix = ".dll";
#else
    constexpr auto suffix = ".so";
#endif
    return std::filesystem::current_path() / ("native_plugin_" + variant + suffix);
}

std::string Pin(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    const std::vector<std::uint8_t> bytes{std::istreambuf_iterator<char>(input),
                                          std::istreambuf_iterator<char>()};
    return Luminumbra::Authoring::Detail::Sha256(bytes);
}

class NativePluginLoaderTest : public testing::Test {
protected:
    void SetUp() override {
        Recorded() = {};
        ASSERT_TRUE(std::filesystem::is_regular_file(Plugin()));
    }
};

TEST_F(NativePluginLoaderTest, InitializesAndShutsDownExactlyOnce) {
    NativePluginLoader loader;
    EXPECT_FALSE(loader.active());
    loader.shutdown();
    ASSERT_EQ(loader.load(Plugin(), Pin(Plugin()), true, Host()), Result::Loaded);
    EXPECT_TRUE(loader.active());
    EXPECT_EQ(Recorded().initialized, 1);
    EXPECT_EQ(Recorded().stopped, 0);
    EXPECT_EQ(loader.load(Plugin(), Pin(Plugin()), true, Host()), Result::AlreadyLoaded);
    loader.shutdown();
    loader.shutdown();
    EXPECT_FALSE(loader.active());
    EXPECT_EQ(Recorded().stopped, 1);
    EXPECT_EQ(loader.load(Plugin(), Pin(Plugin()), true, Host()), Result::AlreadyLoaded);
}

// A signed package holding the plugin. The key is random and never leaves memory.
class SignedPluginPackageTest : public NativePluginLoaderTest {
protected:
    void SetUp() override {
        NativePluginLoaderTest::SetUp();
        std::filesystem::create_directories(package / "native");
        std::filesystem::copy_file(Plugin(), package / library);
        std::ofstream(package / "mod.json") << "{}";
        std::random_device random;
        Luminumbra::Mods::SigningKey key{};
        for (auto& byte : key) {
            byte = static_cast<std::uint8_t>(random());
        }
        trusted = {Luminumbra::Mods::PublicKeyFor(key)};
        const auto document = Luminumbra::Mods::SignPackage(package, key);
        std::ofstream(signature, std::ios::binary) << document;
    }
    void TearDown() override {
        std::error_code error;
        std::filesystem::remove_all(package, error);
    }
    Result Load(bool trust_granted = true) {
        NativePluginLoader loader;
        return loader.load_signed_package(package, library, trusted, trust_granted, Host());
    }

    const std::filesystem::path package =
        Luminumbra::TestSupport::CreateUniqueTempDirectory("signed-plugin-");
    const std::filesystem::path signature =
        package / std::filesystem::path(Luminumbra::Mods::kSignatureFileName);
    const std::string library = "native/" + Plugin().filename().string();
    std::vector<Luminumbra::Mods::SignerPublicKey> trusted;
};

TEST_F(SignedPluginPackageTest, NeedsBothATrustedSignatureAndTheUsersTrust) {
    EXPECT_EQ(Load(false), Result::Untrusted);
    EXPECT_EQ(Recorded().initialized, 0);
    EXPECT_EQ(Load(), Result::Loaded);
    EXPECT_EQ(Recorded().initialized, 1);
    trusted.clear();
    EXPECT_EQ(Load(), Result::SignatureRefused);
    EXPECT_EQ(Recorded().initialized, 1);
}

TEST_F(SignedPluginPackageTest, TamperedOrUnsignedPackageNeverRunsCode) {
    {
        // Appending a byte leaves a loadable library, so only the check can refuse it.
        std::ofstream file(package / library, std::ios::binary | std::ios::app);
        file << 'x';
    }
    EXPECT_EQ(Load(), Result::SignatureRefused);
    std::filesystem::copy_file(
        Plugin(), package / library, std::filesystem::copy_options::overwrite_existing);
    std::ofstream(package / "mod.json") << "{ }";
    EXPECT_EQ(Load(), Result::SignatureRefused);
    std::ofstream(package / "mod.json") << "{}";
    std::filesystem::remove(signature);
    EXPECT_EQ(Load(), Result::SignatureRefused);
    EXPECT_EQ(Recorded().initialized, 0);
}

TEST_F(SignedPluginPackageTest, LibraryMustBeAListedPackageFile) {
    NativePluginLoader loader;
    for (const auto* name : {"", "native", "../outside", "native/missing.so"}) {
        EXPECT_EQ(loader.load_signed_package(package, name, trusted, true, Host()),
                  Result::FileRefused);
    }
    EXPECT_EQ(Recorded().initialized, 0);
}

// The same signed package as one .lmpak file, with its own empty temporary folder.
class ArchivedPluginPackageTest : public SignedPluginPackageTest {
protected:
    void SetUp() override {
        SignedPluginPackageTest::SetUp();
        std::filesystem::create_directory(scratch);
#if defined(_WIN32)
        ASSERT_EQ(_putenv_s("TMP", scratch.string().c_str()), 0);
#else
        ASSERT_EQ(setenv("TMPDIR", scratch.c_str(), 1), 0);
#endif
        Pack();
    }
    void TearDown() override {
#if defined(_WIN32)
        _putenv_s("TMP", old_temporary.c_str());
#else
        had_temporary ? setenv("TMPDIR", old_temporary.c_str(), 1) : unsetenv("TMPDIR");
#endif
        std::error_code error;
        std::filesystem::remove_all(outside, error);
        SignedPluginPackageTest::TearDown();
    }
    void Pack() const {
        const auto packed =
            Luminumbra::Mods::ModArchive::Pack(Luminumbra::Mods::OpenPackageFolder(package));
        Luminumbra::Mods::WriteNewFile(archive, packed.bytes());
    }
    Result LoadArchive(bool trust_granted = true) {
        NativePluginLoader loader;
        const auto result =
            loader.load_signed_package(archive, library, trusted, trust_granted, Host());
        EXPECT_EQ(loader.active(), result == Result::Loaded);
        return result;
    }

    const char* const temporary_variable =
#if defined(_WIN32)
        std::getenv("TMP");
#else
        std::getenv("TMPDIR");
#endif
    const bool had_temporary = temporary_variable != nullptr;
    const std::string old_temporary = had_temporary ? temporary_variable : "";
    const std::filesystem::path outside =
        Luminumbra::TestSupport::CreateUniqueTempDirectory("archived-plugin-");
    const std::filesystem::path archive = outside / "mod.lmpak";
    const std::filesystem::path scratch = outside / "scratch";
};

TEST_F(ArchivedPluginPackageTest, NeedsBothATrustedSignatureAndTheUsersTrust) {
    EXPECT_EQ(LoadArchive(false), Result::Untrusted);
    EXPECT_EQ(Recorded().initialized, 0);
    EXPECT_EQ(LoadArchive(), Result::Loaded);
    EXPECT_EQ(Recorded().initialized, 1);
    EXPECT_EQ(Recorded().stopped, 1);
    trusted.clear();
    EXPECT_EQ(LoadArchive(), Result::SignatureRefused);
    EXPECT_EQ(Recorded().initialized, 1);
    // The library's private copy goes with its loader.
    EXPECT_TRUE(std::filesystem::is_empty(scratch));
}

TEST_F(ArchivedPluginPackageTest, TamperedUnsignedOrDamagedArchiveNeverRunsCode) {
    {
        std::ofstream file(package / library, std::ios::binary | std::ios::app);
        file << 'x';
    }
    Pack(); // A well-formed archive of a changed package.
    EXPECT_EQ(LoadArchive(), Result::SignatureRefused);
    std::filesystem::copy_file(
        Plugin(), package / library, std::filesystem::copy_options::overwrite_existing);
    std::filesystem::remove(signature);
    Pack();
    EXPECT_EQ(LoadArchive(), Result::SignatureRefused);
    std::ofstream(archive, std::ios::binary) << "not an archive";
    EXPECT_EQ(LoadArchive(), Result::SignatureRefused);
    EXPECT_EQ(Recorded().initialized, 0);
    EXPECT_TRUE(std::filesystem::is_empty(scratch));
}

TEST_F(ArchivedPluginPackageTest, LibraryMustBeAListedPackageFile) {
    NativePluginLoader loader;
    for (const auto* name : {"", "native", "../outside", "native/missing.so"}) {
        EXPECT_EQ(loader.load_signed_package(archive, name, trusted, true, Host()),
                  Result::FileRefused);
    }
    // A refusal after the copy was written removes the copy too.
    EXPECT_EQ(loader.load_signed_package(archive, "mod.json", trusted, true, Host()),
              Result::LoadFailed);
    EXPECT_EQ(loader.load_signed_package(archive, library, trusted, true, {}), Result::InvalidHost);
    EXPECT_EQ(Recorded().initialized, 0);
    EXPECT_TRUE(std::filesystem::is_empty(scratch));
}

TEST_F(NativePluginLoaderTest, DestructorShutsDownIncludingNullContext) {
    for (const auto* variant : {"good", "null_context"}) {
        Recorded() = {};
        {
            NativePluginLoader loader;
            const auto path = Plugin(variant);
            ASSERT_EQ(loader.load(path, Pin(path), true, Host()), Result::Loaded);
        }
        EXPECT_EQ(Recorded().initialized, 1);
        EXPECT_EQ(Recorded().stopped, 1);
    }
}

TEST_F(NativePluginLoaderTest, TrustPrecedesAllFileAndHostAccess) {
    NativePluginLoader loader;
    EXPECT_EQ(loader.load({}, {}, false, {}), Result::Untrusted);
    EXPECT_EQ(loader.load(Plugin(), Pin(Plugin()), false, Host()), Result::Untrusted);
    EXPECT_FALSE(loader.active());
    EXPECT_EQ(Recorded().initialized, 0);
    EXPECT_EQ(loader.load(Plugin(), Pin(Plugin()), true, Host()), Result::Loaded);
}

TEST_F(NativePluginLoaderTest, RefusesInvalidHostAndPinsBeforeLoading) {
    const auto valid = Host();
    auto bad = valid;
    NativePluginLoader loader;
    for (const auto field : {0, 1, 2, 3}) {
        bad = valid;
        if (field == 0) {
            bad.struct_size = 0;
        } else if (field == 1) {
            ++bad.abi_major;
        } else if (field == 2) {
            ++bad.abi_minor;
        } else {
            bad.get_proc_address = nullptr;
        }
        EXPECT_EQ(loader.load(Plugin(), Pin(Plugin()), true, bad), Result::InvalidHost);
    }
    for (const auto& pin : {std::string{},
                            std::string(63, '0'),
                            std::string(65, '0'),
                            std::string(64, 'G'),
                            std::string(64, 'A')}) {
        EXPECT_EQ(loader.load(Plugin(), pin, true, valid), Result::InvalidPin);
    }
    EXPECT_EQ(loader.load(Plugin(), std::string(64, '0'), true, valid), Result::HashMismatch);
    EXPECT_EQ(Recorded().initialized, 0);
    EXPECT_FALSE(loader.active());
    EXPECT_EQ(loader.load(Plugin(), Pin(Plugin()), true, valid), Result::Loaded);
}

TEST_F(NativePluginLoaderTest, RefusesAbiQueryAndSymbolFailuresBeforeInit) {
    const std::array cases = {std::pair{"bad_major", Result::IncompatibleAbi},
                              std::pair{"bad_minor", Result::IncompatibleAbi},
                              std::pair{"bad_size", Result::IncompatibleAbi},
                              std::pair{"query_failure", Result::QueryFailed},
                              std::pair{"missing_query", Result::MissingSymbol},
                              std::pair{"missing_init", Result::MissingSymbol},
                              std::pair{"missing_shutdown", Result::MissingSymbol}};
    NativePluginLoader loader;
    for (const auto& [variant, expected] : cases) {
        SCOPED_TRACE(variant);
        const auto path = Plugin(variant);
        EXPECT_EQ(loader.load(path, Pin(path), true, Host()), expected);
        EXPECT_FALSE(loader.active());
        EXPECT_EQ(Recorded().initialized, 0);
        EXPECT_EQ(Recorded().stopped, 0);
    }
    EXPECT_EQ(loader.load(Plugin(), Pin(Plugin()), true, Host()), Result::Loaded);
}

TEST_F(NativePluginLoaderTest, FailedInitCleansReturnedContextAndAllowsRetry) {
    for (const auto* variant : {"init_failure", "clean_init_failure"}) {
        Recorded() = {};
        NativePluginLoader loader;
        const auto path = Plugin(variant);
        EXPECT_EQ(loader.load(path, Pin(path), true, Host()), Result::InitFailed);
        EXPECT_FALSE(loader.active());
        EXPECT_EQ(Recorded().initialized, 1);
        const int expected_stops = std::strcmp(variant, "init_failure") == 0 ? 1 : 0;
        EXPECT_EQ(Recorded().stopped, expected_stops);
        loader.shutdown();
        EXPECT_EQ(Recorded().stopped, expected_stops);
        EXPECT_EQ(loader.load(Plugin(), Pin(Plugin()), true, Host()), Result::Loaded);
    }
}

TEST_F(NativePluginLoaderTest, RefusesMissingEmptyDirectoryAndInvalidLibrary) {
    NativePluginLoader loader;
    const auto pin = Pin(Plugin());
    EXPECT_EQ(loader.load({}, pin, true, Host()), Result::FileRefused);
    EXPECT_EQ(loader.load(Plugin("absent"), pin, true, Host()), Result::FileRefused);
    EXPECT_EQ(loader.load(std::filesystem::current_path(), pin, true, Host()), Result::FileRefused);
    const auto embedded_null = std::filesystem::path(std::string("bad\0path", 8));
    EXPECT_EQ(loader.load(embedded_null, pin, true, Host()), Result::FileRefused);
    EXPECT_EQ(loader.load(std::filesystem::path(std::string(32768, 'x')), pin, true, Host()),
              Result::FileRefused);
    const auto file = Plugin("invalid_bytes");
    struct Cleanup {
        std::filesystem::path path;
        ~Cleanup() {
            std::error_code error;
            std::filesystem::remove(path, error);
        }
    } cleanup{file};
    {
        std::ofstream output(file, std::ios::binary);
        ASSERT_TRUE(output.good());
    }
    EXPECT_EQ(loader.load(file, pin, true, Host()), Result::FileRefused);
    {
        std::ofstream output(file, std::ios::binary);
        output << "invalid native library";
        output.close();
        ASSERT_FALSE(output.fail());
    }
    EXPECT_EQ(loader.load(file, Pin(file), true, Host()), Result::LoadFailed);
    std::filesystem::resize_file(file, 64U * 1024U * 1024U + 1U);
    EXPECT_EQ(loader.load(file, pin, true, Host()), Result::FileRefused);
    EXPECT_EQ(Recorded().initialized, 0);
}

TEST_F(NativePluginLoaderTest, LoadsRelativeUnicodePathAndRetainsVerifiedImage) {
    const auto directory = Luminumbra::Filesystem::PathFromUtf8("native-plugin-\xc3\xa9");
    ASSERT_TRUE(std::filesystem::create_directory(directory));
    struct Cleanup {
        std::filesystem::path path;
        ~Cleanup() {
            std::error_code error;
            std::filesystem::remove_all(path, error);
        }
    } cleanup{directory};
    const auto file = directory / Plugin().filename();
    std::filesystem::copy_file(Plugin(), file);
    {
        NativePluginLoader loader;
        ASSERT_EQ(loader.load(file, Pin(file), true, Host()), Result::Loaded);
        std::ofstream overwrite(file, std::ios::binary | std::ios::trunc);
#if defined(_WIN32)
        EXPECT_FALSE(overwrite.is_open());
        std::error_code error;
        auto moved = directory;
        moved += "-moved";
        std::filesystem::rename(directory, moved, error);
        EXPECT_TRUE(error);
#else
        ASSERT_TRUE(overwrite.is_open());
        overwrite << "replaced after loading";
        overwrite.close();
        ASSERT_FALSE(overwrite.fail());
#endif
        loader.shutdown();
        EXPECT_EQ(Recorded().initialized, 1);
        EXPECT_EQ(Recorded().stopped, 1);
    }
    std::ofstream overwrite(file, std::ios::binary | std::ios::trunc);
    EXPECT_TRUE(overwrite.is_open());
}

#if defined(_WIN32)
TEST_F(NativePluginLoaderTest, ParentPinsDenyDeletionWhileLoadingAndChildWritesSucceed) {
    const auto directory = std::filesystem::current_path() / "native-plugin-parent-pin";
    ASSERT_TRUE(std::filesystem::create_directory(directory));
    struct Cleanup {
        std::filesystem::path path;
        ~Cleanup() {
            std::error_code error;
            std::filesystem::remove_all(path, error);
        }
    } cleanup{directory};
    const auto file = directory / Plugin().filename();
    std::filesystem::copy_file(Plugin(), file);
    {
        NativePluginLoader loader;
        ASSERT_EQ(loader.load(file, Pin(file), true, Host()), Result::Loaded);
        EXPECT_TRUE(loader.active());
        EXPECT_EQ(Recorded().initialized, 1);
        const Luminumbra::Filesystem::NativeFileOwner deletion(
            CreateFileW(directory.c_str(),
                        DELETE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                        nullptr,
                        OPEN_EXISTING,
                        FILE_FLAG_BACKUP_SEMANTICS,
                        nullptr));
        const auto deletion_error = GetLastError();
        EXPECT_EQ(deletion.get(), INVALID_HANDLE_VALUE);
        EXPECT_EQ(deletion_error, static_cast<DWORD>(ERROR_SHARING_VIOLATION));
        // Parent pins allow writes beneath the directory, including a second
        // loader's initialization, without releasing the first loader's pin.
        const auto sibling = directory / "sibling.dll";
        std::filesystem::copy_file(Plugin(), sibling);
        NativePluginLoader other;
        ASSERT_EQ(other.load(sibling, Pin(sibling), true, Host()), Result::Loaded);
        EXPECT_EQ(Recorded().initialized, 2);
        const auto child = directory / "child";
        ASSERT_TRUE(std::filesystem::create_directory(child));
        const auto moved = directory / "moved-child";
        std::filesystem::rename(child, moved);
        EXPECT_TRUE(std::filesystem::remove(moved));
    }
    const Luminumbra::Filesystem::NativeFileOwner deletion(
        CreateFileW(directory.c_str(),
                    DELETE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    nullptr,
                    OPEN_EXISTING,
                    FILE_FLAG_BACKUP_SEMANTICS,
                    nullptr));
    EXPECT_NE(deletion.get(), INVALID_HANDLE_VALUE);
}

TEST_F(NativePluginLoaderTest, RefusesAnExistingWriterAndDevicePath) {
    NativePluginLoader loader;
    const auto path = Plugin("writer");
    struct Cleanup {
        std::filesystem::path file;
        ~Cleanup() {
            std::error_code error;
            std::filesystem::remove(file, error);
        }
    } cleanup{path};
    std::filesystem::copy_file(Plugin(), path);
    const auto pin = Pin(path);
    Luminumbra::Filesystem::NativeFileOwner writer(CreateFileW(path.c_str(),
                                                               GENERIC_WRITE,
                                                               FILE_SHARE_READ | FILE_SHARE_WRITE,
                                                               nullptr,
                                                               OPEN_EXISTING,
                                                               FILE_ATTRIBUTE_NORMAL,
                                                               nullptr));
    ASSERT_NE(writer.get(), INVALID_HANDLE_VALUE);
    EXPECT_EQ(loader.load(path, pin, true, Host()), Result::FileRefused);
    EXPECT_EQ(loader.load(L"\\\\.\\NUL", pin, true, Host()), Result::FileRefused);
    EXPECT_EQ(Recorded().initialized, 0);
}

TEST_F(NativePluginLoaderTest, AcceptsWindowsHandleAliases) {
    const auto path = Plugin();
    // If 8.3 generation is disabled, GetShortPathNameW returns the long spelling.
    std::wstring spelling(32768, L'\0');
    const auto size =
        GetShortPathNameW(path.c_str(), spelling.data(), static_cast<DWORD>(spelling.size()));
    ASSERT_GT(size, 0U);
    ASSERT_LT(size, spelling.size());
    spelling.resize(size);
    NativePluginLoader loader;
    EXPECT_EQ(loader.load(std::filesystem::path(spelling), Pin(path), true, Host()),
              Result::Loaded);
}
#endif

#if !defined(_WIN32)
TEST_F(NativePluginLoaderTest, RefusesFifoWithoutBlocking) {
    const auto fifo = Plugin("fifo");
    ASSERT_EQ(mkfifo(fifo.c_str(), 0600), 0);
    NativePluginLoader loader;
    EXPECT_EQ(loader.load(fifo, Pin(Plugin()), true, Host()), Result::FileRefused);
    EXPECT_EQ(loader.load("/dev/null", Pin(Plugin()), true, Host()), Result::FileRefused);
    EXPECT_TRUE(std::filesystem::remove(fifo));
}
#endif

// --- BodyFeatureAdmission.Trust: trusted native body features ---------------

namespace body = luminumbra::body;
using Luminumbra::Mods::NativePluginPolicy;

template<typename... T>
constexpr bool kPod = ((std::is_standard_layout_v<T> && std::is_trivial_v<T>) && ...);
static_assert(kPod<LumBodyFeatureDesc,
                   LumBodyView,
                   LumBodyBuffer,
                   LumBodySpawn,
                   LumBodyTick,
                   LumBodyProposal,
                   LumBodyResolved,
                   LumBodyResult,
                   LumBodyEvent,
                   LumBodyEvents,
                   LumBodyQuery,
                   LumBodyHit,
                   LumBodyQueries,
                   LumBodyParam,
                   LumBodyDeclared,
                   LumBodyFeatureTable>);

// Mirrors the fixture's modes and report kinds.
enum BodyMode : std::int32_t {
    kBodyNormal = 1,
    kBodyShortTable = 2,
    kBodyNullCallback = 3,
    kBodyRetain = 4,
    kBodyBadApi = 5,
    kBodyDuplicate = 6,
    kBodyLargeState = 7,
    kBodyFive = 8,
    kBodyMany = 9,
    kBodyLongId = 10
};
enum BodyReport : std::int32_t {
    kReportPropose = 1,
    kReportRetainedCast = 2,
    kReportLateRegister = 3,
    kReportRegister = 4
};

struct BodyRecord {
    std::int32_t mode = 0;
    std::vector<std::pair<std::int32_t, std::int32_t>> reports;
    [[nodiscard]] std::vector<std::int32_t> of(std::int32_t kind) const {
        std::vector<std::int32_t> values;
        for (const auto& [k, value] : reports) {
            if (k == kind) {
                values.push_back(value);
            }
        }
        return values;
    }
};

BodyRecord& BodyRecorded() {
    static BodyRecord record;
    return record;
}

extern "C" std::int32_t LUM_CALL ReportedMode() {
    return BodyRecorded().mode;
}

extern "C" void LUM_CALL ReportBody(std::int32_t kind, std::int32_t value) {
    BodyRecorded().reports.emplace_back(kind, value);
}

// A session resolver: its own test procedures, then the loader's host procedures.
extern "C" LumProc LUM_CALL ResolveBody(const char* name) {
    if (std::strcmp(name, "test_body_mode") == 0) {
        return reinterpret_cast<LumProc>(&ReportedMode);
    }
    if (std::strcmp(name, "test_body_report") == 0) {
        return reinterpret_cast<LumProc>(&ReportBody);
    }
    if (const LumProc own = Resolve(name)) {
        return own;
    }
    return NativePluginLoader::host_proc(name);
}

LumHostApi BodyHost() {
    return {sizeof(LumHostApi), LUM_ABI_MAJOR, LUM_ABI_MINOR, ResolveBody};
}

constexpr NativePluginPolicy kAuthority{7, 1, {}};

std::uint32_t ReadCounter(const std::uint8_t* data) {
    return static_cast<std::uint32_t>(data[0]) | (static_cast<std::uint32_t>(data[1]) << 8U) |
           (static_cast<std::uint32_t>(data[2]) << 16U) |
           (static_cast<std::uint32_t>(data[3]) << 24U);
}

void WriteCounter(std::uint8_t* data, std::uint32_t value) {
    for (int i = 0; i < 4; ++i) {
        data[i] = static_cast<std::uint8_t>((value >> (8 * i)) & 0xFFU);
    }
}

// The built-in equivalent of the fixture's walk feature.
class BuiltInWalk final : public body::Feature {
public:
    [[nodiscard]] body::FeatureDesc describe() const override {
        body::FeatureDesc desc;
        desc.id = "walk";
        desc.module = 1;
        desc.state_schema = 1;
        desc.state_bytes = 4;
        desc.residency = body::FeatureResidency::Authority;
        desc.phase = 1;
        desc.writes = body::kWriteRoot | body::kWriteCost;
        return desc;
    }
    body::FeatureStatus validate(const body::ResolvedFeature& declared,
                                 const body::RigGeometry& /*rig*/) const override {
        return declared.module == 1 && declared.state_bytes == 4 ? body::FeatureStatus::Ok
                                                                 : body::FeatureStatus::Refused;
    }
    body::FeatureStatus initialize(const body::SpawnView& spawn,
                                   body::StateBuffer& state) const override {
        if (state.capacity < 4) {
            return body::FeatureStatus::Fault;
        }
        WriteCounter(state.data, static_cast<std::uint32_t>(spawn.seed & 0xFFU) + spawn.tick);
        state.size = 4;
        return body::FeatureStatus::Ok;
    }
    body::FeatureStatus propose(const body::TickView& tick,
                                const body::StateView& state,
                                body::QueryGate& queries,
                                body::FeatureProposal& proposal) const override {
        if (state.size != 4) {
            return body::FeatureStatus::Refused;
        }
        const std::uint32_t counter = ReadCounter(state.data);
        proposal.writes = body::kWriteRoot | body::kWriteCost;
        proposal.root_priority = 1;
        proposal.root_velocity_mm_s = {1500 + static_cast<std::int32_t>(counter) * 10,
                                       0,
                                       static_cast<std::int32_t>(tick.tick)};
        proposal.cost = 2;
        body::WorldQuery query;
        query.origin_mm[2] = static_cast<std::int32_t>(counter);
        query.direction_mm[2] = -1000;
        body::WorldHit hit;
        if (queries.Cast(query, hit) == body::FeatureStatus::Ok && hit.hit) {
            proposal.root_velocity_mm_s[1] = hit.distance_mm;
        }
        return body::FeatureStatus::Ok;
    }
    body::FeatureStatus settle(const body::ResultView& result,
                               const body::StateView& state,
                               body::StateBuffer& next,
                               body::EventBuffer& events) const override {
        if (state.size != 4 || next.capacity < 4) {
            return body::FeatureStatus::Fault;
        }
        const std::uint32_t counter = ReadCounter(state.data);
        WriteCounter(next.data, counter + (result.accepted ? 1U : 0U));
        next.size = 4;
        if (result.accepted) {
            if (events.capacity < 1) {
                return body::FeatureStatus::Fault;
            }
            events.data[0] = body::FeatureEvent{1, static_cast<std::int32_t>(counter)};
            events.count = 1;
        }
        return body::FeatureStatus::Ok;
    }
    body::FeatureStatus encode(const body::StateView& state,
                               body::StateBuffer& canonical) const override {
        if (state.size != 4 || canonical.capacity < 4) {
            return body::FeatureStatus::Fault;
        }
        std::memcpy(canonical.data, state.data, 4);
        canonical.size = 4;
        return body::FeatureStatus::Ok;
    }
    body::FeatureStatus restore(const body::StateView& canonical,
                                body::StateBuffer& scratch,
                                std::uint16_t& consumed) const override {
        if (canonical.size != 4 || scratch.capacity < 4) {
            return body::FeatureStatus::Refused;
        }
        std::memcpy(scratch.data, canonical.data, 4);
        scratch.size = 4;
        consumed = 4;
        return body::FeatureStatus::Ok;
    }
};

class FloorWorld final : public body::WorldQueries {
public:
    body::WorldHit Cast(const body::WorldQuery& query) noexcept override {
        return body::WorldHit{true, 900 + query.origin_mm[2], 3};
    }
};

body::RigGeometry TrustRig() {
    body::RigGeometry rig;
    rig.plan = body::RigPlan::Biped;
    rig.capabilities = body::kCapView | body::kCapBipedGait;
    body::RigRole root;
    root.id = "root";
    rig.roles.push_back(root);
    rig.envelope.height = 1'800'000;
    rig.envelope.radius = 300'000;
    rig.envelope.stepHeight = 400'000;
    return rig;
}

const std::string kTrustPin(64, 'a');
const std::string kTrustProfile = R"({
  "schema": "luminumbra.body_profile.v1", "id": "trusted", "revision": 1,
  "rig": {"plan": "biped", "authority": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"},
  "physical": {"mass_g": 70000},
  "features": [
    {"id": "walk", "module": 1, "api": {"major": 1, "minor": 0}, "phase": "motion",
     "state": {"schema": 1, "bytes": 4}, "writes": ["root", "cost"], "queries": 1, "events": 1}
  ]
})";

struct Session {
    bool ok = false;
    std::string failure;
    std::vector<std::uint64_t> traces;
    std::vector<std::int64_t> outcomes; // resolved channels and events, per tick
    std::vector<body::ModuleSlice> slices;
    std::vector<std::uint8_t> encoded;
};

Session RunSession(const std::shared_ptr<const body::Feature>& feature, int ticks = 6) {
    Session session;
    const body::RigGeometry rig = TrustRig();
    body::ProfileInputs inputs;
    inputs.profile = kTrustProfile;
    inputs.rig = &rig;
    inputs.rig_authority = kTrustPin;
    std::shared_ptr<const body::BodyProfile> profile;
    body::ProfileError profile_error;
    if (!body::CompileBodyProfile(inputs, profile, profile_error)) {
        session.failure = profile_error.rule;
        return session;
    }
    body::FeatureRegistry registry;
    body::GraphError error;
    if (!registry.Bind(feature, error) || !registry.Compile(profile, rig, {}, error) ||
        !registry.Initialize(body::SpawnView{5, 0x1234}, session.slices, error)) {
        session.failure = error.rule;
        return session;
    }
    FloorWorld world;
    for (int t = 0; t < ticks; ++t) {
        const auto step = registry.Step(
            body::TickView{static_cast<std::uint32_t>(10 + t), 0, 0}, session.slices, &world);
        if (!step.published) {
            session.failure = step.fault;
            return session;
        }
        session.traces.push_back(step.trace);
        const auto& r = step.resolved;
        session.outcomes.insert(session.outcomes.end(),
                                {r.root_velocity_mm_s[0],
                                 r.root_velocity_mm_s[1],
                                 r.root_velocity_mm_s[2],
                                 r.speed_cap_mm_s,
                                 r.cost,
                                 r.root_module,
                                 step.accepted,
                                 step.queries.accepted});
        for (const auto& event : step.events) {
            session.outcomes.insert(session.outcomes.end(), {event.code, event.value});
        }
    }
    std::vector<body::ModuleSlice> restored;
    if (!registry.Encode(session.slices, session.encoded, error) ||
        !registry.Restore(session.encoded, restored, error) || restored != session.slices) {
        session.failure = "restore";
        return session;
    }
    session.ok = true;
    registry.Shutdown();
    return session;
}

// Trust, pin and policy are all checked before init runs.
TEST(BodyFeatureAdmission, TrustChecksRunBeforeInit) {
    Recorded() = {};
    BodyRecorded() = {};
    const auto path = Plugin("body_feature");
    ASSERT_TRUE(std::filesystem::is_regular_file(path));
    const auto pin = Pin(path);

    BodyRecorded().mode = kBodyNormal;
    {
        NativePluginLoader loader;
        EXPECT_EQ(loader.load(path, pin, false, BodyHost(), kAuthority), Result::Untrusted);
        EXPECT_EQ(loader.load(path, Pin(Plugin()), true, BodyHost(), kAuthority),
                  Result::HashMismatch);
        EXPECT_EQ(loader.load(path, pin, true, BodyHost(), NativePluginPolicy{6, 1, {}}),
                  Result::IncompatibleRules);
        EXPECT_EQ(loader.load(path, pin, true, BodyHost(), NativePluginPolicy{7, 0, {}}),
                  Result::IncompatibleResidency);
        EXPECT_EQ(loader.load(path, pin, true, BodyHost()), Result::IncompatibleRules);
        EXPECT_EQ(Recorded().initialized, 0);
        EXPECT_TRUE(loader.body_features().empty());
    }
}

// Registration is only possible from inside init.
TEST(BodyFeatureAdmission, TrustRegistrationOnlyInsideInit) {
    const auto register_feature = reinterpret_cast<LumBodyFeatureRegisterFn>(
        NativePluginLoader::host_proc(LUM_BODY_FEATURE_REGISTER_PROC));
    ASSERT_NE(register_feature, nullptr);
    EXPECT_EQ(register_feature(nullptr), LUM_STATUS_ERROR);
    EXPECT_EQ(NativePluginLoader::host_proc("luminumbra_body_feature_register_v2"), nullptr);
    EXPECT_EQ(NativePluginLoader::host_proc(nullptr), nullptr);
}

// A refused table fails the whole load closed, after the plugin's shutdown,
// even though the fixture ignores the refusal and returns success.
TEST(BodyFeatureAdmission, TrustRefusedTableFailsTheLoad) {
    const auto path = Plugin("body_feature");
    ASSERT_TRUE(std::filesystem::is_regular_file(path));
    const auto pin = Pin(path);
    for (const auto mode : {kBodyShortTable, kBodyNullCallback, kBodyBadApi, kBodyDuplicate}) {
        Recorded() = {};
        BodyRecorded() = {};
        BodyRecorded().mode = mode;
        NativePluginLoader loader;
        EXPECT_EQ(loader.load(path, pin, true, BodyHost(), kAuthority), Result::FeatureRefused)
            << mode;
        EXPECT_FALSE(loader.active()) << mode;
        EXPECT_TRUE(loader.body_features().empty()) << mode;
        EXPECT_EQ(Recorded().initialized, 1) << mode;
        EXPECT_EQ(Recorded().stopped, 1) << mode;
        const auto registered = BodyRecorded().of(kReportRegister);
        ASSERT_FALSE(registered.empty()) << mode;
        EXPECT_EQ(registered.back(), LUM_STATUS_ERROR) << mode;
        if (mode == kBodyDuplicate) {
            EXPECT_EQ(registered, (std::vector<std::int32_t>{LUM_STATUS_OK, LUM_STATUS_ERROR}));
        }
    }
}

// A client plugin cannot register an authority feature.
TEST(BodyFeatureAdmission, TrustClientPluginCannotRegister) {
    Recorded() = {};
    BodyRecorded() = {};
    BodyRecorded().mode = kBodyNormal;
    NativePluginLoader loader;
    EXPECT_EQ(loader.load(Plugin(), Pin(Plugin()), true, BodyHost()), Result::FeatureRefused);
    EXPECT_EQ(BodyRecorded().of(kReportRegister), (std::vector<std::int32_t>{LUM_STATUS_ERROR}));
    EXPECT_EQ(Recorded().stopped, 1);
}

// The admitted native feature matches the built-in trace, outcomes and state.
TEST(BodyFeatureAdmission, TrustNativeMatchesBuiltIn) {
    const auto path = Plugin("body_feature");
    ASSERT_TRUE(std::filesystem::is_regular_file(path));
    const auto pin = Pin(path);
    const Session builtin = RunSession(std::make_shared<const BuiltInWalk>());
    ASSERT_TRUE(builtin.ok) << builtin.failure;
    for (const auto mode : {kBodyNormal, kBodyRetain}) {
        Recorded() = {};
        BodyRecorded() = {};
        BodyRecorded().mode = mode;
        NativePluginLoader loader;
        ASSERT_EQ(loader.load(path, pin, true, BodyHost(), kAuthority), Result::Loaded) << mode;
        const auto features = loader.body_features();
        ASSERT_EQ(features.size(), 1U);
        const auto native = features.front()->describe();
        const auto expected = BuiltInWalk().describe();
        EXPECT_EQ(native.id, expected.id);
        EXPECT_EQ(native.module, expected.module);
        EXPECT_EQ(native.state_schema, expected.state_schema);
        EXPECT_EQ(native.state_bytes, expected.state_bytes);
        EXPECT_EQ(native.residency, expected.residency);
        EXPECT_EQ(native.phase, expected.phase);
        EXPECT_EQ(native.writes, expected.writes);
        const Session trusted = RunSession(features.front());
        ASSERT_TRUE(trusted.ok) << trusted.failure;
        EXPECT_EQ(trusted.traces, builtin.traces) << mode;
        EXPECT_EQ(trusted.outcomes, builtin.outcomes) << mode;
        EXPECT_EQ(trusted.slices, builtin.slices) << mode;
        EXPECT_EQ(trusted.encoded, builtin.encoded) << mode;
        EXPECT_EQ(BodyRecorded().of(kReportPropose).size(), builtin.traces.size()) << mode;
        if (mode == kBodyRetain) {
            // A retained query handle or registration entry is refused after its call.
            const auto casts = BodyRecorded().of(kReportRetainedCast);
            ASSERT_EQ(casts.size(), builtin.traces.size());
            for (const auto status : casts) {
                EXPECT_EQ(status, LUM_BODY_REFUSED);
            }
            for (const auto status : BodyRecorded().of(kReportLateRegister)) {
                EXPECT_EQ(status, LUM_STATUS_ERROR);
            }
        }
    }
}

// Shutdown quiesces: no table callback runs afterwards and the tick fails closed.
TEST(BodyFeatureAdmission, TrustShutdownQuiesces) {
    const auto path = Plugin("body_feature");
    ASSERT_TRUE(std::filesystem::is_regular_file(path));
    const auto pin = Pin(path);
    Recorded() = {};
    BodyRecorded() = {};
    BodyRecorded().mode = kBodyNormal;
    std::shared_ptr<const body::Feature> revoked;
    {
        NativePluginLoader loader;
        ASSERT_EQ(loader.load(path, pin, true, BodyHost(), kAuthority), Result::Loaded);
        revoked = loader.body_features().front();
        const body::RigGeometry rig = TrustRig();
        body::ProfileInputs inputs;
        inputs.profile = kTrustProfile;
        inputs.rig = &rig;
        inputs.rig_authority = kTrustPin;
        std::shared_ptr<const body::BodyProfile> profile;
        body::ProfileError profile_error;
        ASSERT_TRUE(body::CompileBodyProfile(inputs, profile, profile_error)) << profile_error.rule;
        body::FeatureRegistry registry;
        body::GraphError error;
        std::vector<body::ModuleSlice> slices;
        ASSERT_TRUE(registry.Bind(revoked, error) && registry.Compile(profile, rig, {}, error) &&
                    registry.Initialize(body::SpawnView{5, 0x1234}, slices, error))
            << error.rule;
        FloorWorld world;
        ASSERT_TRUE(registry.Step(body::TickView{10, 0, 0}, slices, &world).published);
        loader.shutdown();
        EXPECT_EQ(Recorded().stopped, 1);
        const auto before = slices;
        const auto calls = BodyRecorded().reports.size();
        const auto step = registry.Step(body::TickView{11, 0, 0}, slices, &world);
        EXPECT_FALSE(step.published);
        EXPECT_EQ(step.fault, "graph.fault");
        EXPECT_EQ(slices, before);
        EXPECT_EQ(BodyRecorded().reports.size(), calls);
        registry.Shutdown();
    }
    // The adapter outlives the module safely: it answers from its copy or faults.
    EXPECT_EQ(revoked->describe().id, "walk");
    std::array<std::uint8_t, 4> state{};
    body::StateBuffer buffer{state.data(), 4, 0};
    EXPECT_EQ(revoked->initialize(body::SpawnView{}, buffer), body::FeatureStatus::Fault);
    EXPECT_EQ(buffer.size, 0);
    EXPECT_EQ(BodyRecorded().of(kReportPropose).size(), 1U);
}

// Session feature caps. Loads the body fixture in `mode` under `policy` and
// returns the result with every registration status the fixture saw.
struct CapsLoad {
    Result result = Result::Loaded;
    std::size_t admitted = 0;
    std::vector<std::int32_t> registered;
};

CapsLoad LoadWithCaps(std::int32_t mode, const NativePluginPolicy& policy) {
    Recorded() = {};
    BodyRecorded() = {};
    BodyRecorded().mode = mode;
    const auto path = Plugin("body_feature");
    NativePluginLoader loader;
    CapsLoad out;
    out.result = loader.load(path, Pin(path), true, BodyHost(), policy);
    out.admitted = loader.body_features().size();
    out.registered = BodyRecorded().of(kReportRegister);
    return out;
}

NativePluginPolicy
WithCaps(std::uint16_t plugin_features, std::uint16_t state_bytes, std::uint16_t id_length) {
    NativePluginPolicy policy = kAuthority;
    policy.caps.plugin_features = plugin_features;
    policy.caps.state_bytes = state_bytes;
    policy.caps.id_length = id_length;
    return policy;
}

TEST(BodyFeatureAdmission, TrustSessionStateCap) {
    // The default 1024-byte cap still refuses a 1500-byte feature.
    EXPECT_EQ(LoadWithCaps(kBodyLargeState, kAuthority).result, Result::FeatureRefused);
    // A session that raises the cap to 2048 admits it.
    const CapsLoad raised = LoadWithCaps(kBodyLargeState, WithCaps(32, 2048, 64));
    EXPECT_EQ(raised.result, Result::Loaded);
    EXPECT_EQ(raised.admitted, 1U);
    // A session that lowers the cap below the walk's 4 bytes refuses it.
    EXPECT_EQ(LoadWithCaps(kBodyNormal, WithCaps(32, 3, 64)).result, Result::FeatureRefused);
}

TEST(BodyFeatureAdmission, TrustSessionPluginFeatureCap) {
    // Four features per plugin: the fifth registration refuses the load.
    const CapsLoad four = LoadWithCaps(kBodyFive, WithCaps(4, 1024, 64));
    EXPECT_EQ(four.result, Result::FeatureRefused);
    EXPECT_EQ(four.registered,
              (std::vector<std::int32_t>{
                  LUM_STATUS_OK, LUM_STATUS_OK, LUM_STATUS_OK, LUM_STATUS_OK, LUM_STATUS_ERROR}));
    EXPECT_EQ(LoadWithCaps(kBodyFive, kAuthority).admitted, 5U);
    // The default still refuses the 33rd feature; a session cap of 33 admits it.
    const CapsLoad many = LoadWithCaps(kBodyMany, kAuthority);
    EXPECT_EQ(many.result, Result::FeatureRefused);
    ASSERT_EQ(many.registered.size(), 33U);
    EXPECT_EQ(many.registered[31], LUM_STATUS_OK);
    EXPECT_EQ(many.registered[32], LUM_STATUS_ERROR);
    EXPECT_EQ(LoadWithCaps(kBodyMany, WithCaps(33, 1024, 64)).admitted, 33U);
}

TEST(BodyFeatureAdmission, TrustSessionIdCap) {
    // The default 64-byte ID cap still refuses an 80-byte ID; 96 admits it.
    EXPECT_EQ(LoadWithCaps(kBodyLongId, kAuthority).result, Result::FeatureRefused);
    EXPECT_EQ(LoadWithCaps(kBodyLongId, WithCaps(32, 1024, 96)).result, Result::Loaded);
    EXPECT_EQ(LoadWithCaps(kBodyLongId, WithCaps(32, 1024, 79)).result, Result::FeatureRefused);
}

TEST(BodyFeatureAdmission, TrustSessionCapsValidated) {
    // Zero or above-ceiling caps refuse before the file is opened or init runs.
    NativePluginPolicy events = kAuthority;
    events.caps.events = body::kFeatureEventsCeiling + 1;
    for (const NativePluginPolicy& policy : {WithCaps(0, 1024, 64),
                                             WithCaps(body::kPluginFeaturesCeiling + 1, 1024, 64),
                                             WithCaps(32, 0, 64),
                                             WithCaps(32, body::kFeatureStateBytesCeiling + 1, 64),
                                             WithCaps(32, 1024, 0),
                                             WithCaps(32, 1024, body::kFeatureIdLengthCeiling + 1),
                                             events}) {
        const CapsLoad refused = LoadWithCaps(kBodyNormal, policy);
        EXPECT_EQ(refused.result, Result::InvalidPolicy);
        EXPECT_EQ(Recorded().initialized, 0);
    }
    // The ceilings themselves are valid.
    const CapsLoad ceiling = LoadWithCaps(kBodyNormal,
                                          WithCaps(body::kPluginFeaturesCeiling,
                                                   body::kFeatureStateBytesCeiling,
                                                   body::kFeatureIdLengthCeiling));
    EXPECT_EQ(ceiling.result, Result::Loaded);
}
} // namespace
