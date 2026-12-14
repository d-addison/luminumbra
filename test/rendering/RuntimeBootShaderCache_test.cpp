#include "../support/UniqueTempPath.h"
#include "app/RuntimeStateRecorder.h"
#include "rendering/ProgramBinaryCache.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <string_view>

namespace {
namespace Cache = Luminumbra::Rendering::ProgramBinaryCache;

class ScopedCacheDiagnostics {
public:
    ScopedCacheDiagnostics() {
        Cache::ResetCountersForTest();
    }
    ~ScopedCacheDiagnostics() {
        Cache::ResetCountersForTest();
    }
};

void CheckRecordedCache(std::string_view state, std::string_view reason) {
    const auto directory = Luminumbra::TestSupport::CreateUniqueTempDirectory("boot_cache_");
    const struct DirectoryCleanup {
        const std::filesystem::path& path;
        ~DirectoryCleanup() {
            std::error_code error;
            std::filesystem::remove_all(path, error);
        }
    } cleanup{directory};
    Luminumbra::Client::App::RuntimeBootMetricsRecorder recorder(true, 1, directory);
    const nlohmann::json renderer = {
        {"vendor", "Mesa"}, {"renderer", "llvmpipe"}, {"version", "4.5"}, {"software", true}};
    recorder.set_gl_renderer(renderer);
    ASSERT_TRUE(recorder.enabled());
    ASSERT_TRUE(recorder.write_artifacts());
    const auto expected = nlohmann::json::parse(
        Cache::FormatSummaryJson(Cache::Counters(), Cache::SessionAvailability()));
    std::ifstream input(directory / "runtime_boot.json");
    ASSERT_TRUE(input.good());
    const auto artifact = nlohmann::json::parse(input);
    ASSERT_EQ(artifact.at("schema"), "luminumbra.runtime_boot.v3");
    EXPECT_EQ(artifact.at("gl_renderer"), renderer);
    ASSERT_TRUE(artifact.contains("shader_cache"));
    const auto& actual = artifact.at("shader_cache");
    ASSERT_EQ(actual.size(), expected.size());
    for (const auto& field : expected.items()) {
        ASSERT_TRUE(actual.contains(field.key()));
        EXPECT_EQ(actual.at(field.key()), field.value());
    }
    EXPECT_EQ(actual.at("state").get<std::string>(), state);
    EXPECT_EQ(actual.at("reason").get<std::string>(), reason);
    // Later stores do not change the already-written snapshot.
    Cache::RecordStore();
    input.close();
    std::ifstream reread(directory / "runtime_boot.json");
    ASSERT_TRUE(reread.good());
    EXPECT_EQ(nlohmann::json::parse(reread).at("shader_cache"), expected);
}

TEST(RuntimeBootShaderCache, RecordsDisabledCacheAndReason) {
    const ScopedCacheDiagnostics diagnostics;
    Cache::NoteSessionUnavailable(Cache::UnavailableReason::FormatCountOutOfRange, 0);
    Cache::RecordMiss();
    Cache::RecordReject();
    Cache::RecordStoreSkip(Cache::StoreSkipReason::ZeroLength);
    CheckRecordedCache("disabled", "format_count_out_of_range");
}

TEST(RuntimeBootShaderCache, RecordsEnabledCacheHitsAndStores) {
    const ScopedCacheDiagnostics diagnostics;
    Cache::NoteSessionAvailable(2);
    Cache::RecordHit();
    Cache::RecordStore();
    Cache::RecordStoreSkip(Cache::StoreSkipReason::WriteFailed);
    CheckRecordedCache("enabled", "none");
    EXPECT_GT(Cache::Counters().hits, 0u);
    EXPECT_GT(Cache::Counters().stores, 0u);
}
} // namespace
