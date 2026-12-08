#include "../support/UniqueTempPath.h"
#include "app/RuntimeStateRecorder.h"
#include "rendering/Camera.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <system_error>

namespace {

using Luminumbra::Client::App::ProcessMemoryStats;
using Luminumbra::Client::App::RuntimeBootMetricsRecorder;
using Luminumbra::Client::App::RuntimeScenarioFrameRecorder;
using Luminumbra::Client::App::RuntimeStateRecorder;
using Luminumbra::Client::ScenarioHarness::RuntimeScenarioConfig;

constexpr const char* kFullDevice = "/dev/full";

class ScopedDirectory {
public:
    ScopedDirectory()
        : m_path(Luminumbra::TestSupport::CreateUniqueTempDirectory("recorder_")) {}
    ScopedDirectory(const ScopedDirectory&) = delete;
    ScopedDirectory& operator=(const ScopedDirectory&) = delete;
    ~ScopedDirectory() {
        std::error_code error;
        std::filesystem::remove_all(m_path, error);
    }
    const std::filesystem::path& path() const {
        return m_path;
    }

private:
    std::filesystem::path m_path;
};

template<typename WriteArtifacts>
void ExpectArtifactWriteFailure(const std::filesystem::path& artifact,
                                const WriteArtifacts& write_artifacts) {
    // A directory at the file path refuses output on Windows and POSIX, without
    // permissions or symlink privileges. The writer must leave the blocker intact.
    ASSERT_TRUE(std::filesystem::create_directory(artifact));
    EXPECT_FALSE(write_artifacts());
    EXPECT_TRUE(std::filesystem::is_directory(artifact));
    EXPECT_TRUE(std::filesystem::is_empty(artifact));
    ASSERT_TRUE(std::filesystem::remove(artifact));

    // Also retain the late-write regression wherever the full device is available:
    // opening succeeds, but flushing fails with ENOSPC. The portable fault above
    // always runs, including when this supplemental device does not exist.
    std::error_code error;
    const bool full_device_available = std::filesystem::exists(kFullDevice, error);
    ASSERT_FALSE(error) << error.message();
    if (!full_device_available) {
        return;
    }
    std::filesystem::create_symlink(kFullDevice, artifact, error);
    ASSERT_FALSE(error) << error.message();
    EXPECT_FALSE(write_artifacts());
}

std::string ReadAll(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

RuntimeScenarioConfig ConfigWithArtifactDir(const std::filesystem::path& directory) {
    RuntimeScenarioConfig config;
    config.scenario = "recorder_artifact_write";
    config.artifact_dir = directory;
    return config;
}

nlohmann::json ReadJson(const std::filesystem::path& path) {
    return nlohmann::json::parse(ReadAll(path));
}

TEST(RuntimeRecorderArtifactWrite, BootMetricsReportSuccessWithCompleteFiles) {
    const ScopedDirectory directory;
    const RuntimeBootMetricsRecorder recorder(true, 1, directory.path());
    ASSERT_TRUE(recorder.write_artifacts());
    const auto artifact = nlohmann::json::parse(ReadAll(directory.path() / "runtime_boot.json"));
    EXPECT_TRUE(artifact.contains("schema"));
    const std::string csv = ReadAll(directory.path() / "runtime_boot.csv");
    EXPECT_EQ(csv.rfind("frame,delta_ms,", 0), 0u);
    ASSERT_FALSE(csv.empty());
    EXPECT_EQ(csv.back(), '\n');
}

TEST(RuntimeRecorderArtifactWrite, BootMetricsReportJsonWriteFailure) {
    const ScopedDirectory directory;
    const RuntimeBootMetricsRecorder recorder(true, 1, directory.path());
    ExpectArtifactWriteFailure(directory.path() / "runtime_boot.json",
                               [&recorder] { return recorder.write_artifacts(); });
}

TEST(RuntimeRecorderArtifactWrite, BootMetricsReportCsvWriteFailure) {
    const ScopedDirectory directory;
    const RuntimeBootMetricsRecorder recorder(true, 1, directory.path());
    ExpectArtifactWriteFailure(directory.path() / "runtime_boot.csv",
                               [&recorder] { return recorder.write_artifacts(); });
}

TEST(RuntimeRecorderArtifactWrite, FrameRecorderReportsSuccessWithCompleteFiles) {
    const ScopedDirectory directory;
    std::unique_ptr<Luminumbra::Rendering::Camera> camera;
    const RuntimeScenarioFrameRecorder recorder(true, 1, directory.path(), camera);
    ASSERT_TRUE(recorder.write_artifacts());
    const auto artifact = nlohmann::json::parse(ReadAll(directory.path() / "runtime-frames.json"));
    EXPECT_EQ(artifact.at("frames_recorded"), 0);
    const std::string csv = ReadAll(directory.path() / "runtime-frames.csv");
    EXPECT_EQ(csv.rfind("frame,elapsed_seconds,", 0), 0u);
    ASSERT_FALSE(csv.empty());
    EXPECT_EQ(csv.back(), '\n');
}

TEST(RuntimeRecorderArtifactWrite, FrameRecorderReportsJsonWriteFailure) {
    const ScopedDirectory directory;
    std::unique_ptr<Luminumbra::Rendering::Camera> camera;
    const RuntimeScenarioFrameRecorder recorder(true, 1, directory.path(), camera);
    ExpectArtifactWriteFailure(directory.path() / "runtime-frames.json",
                               [&recorder] { return recorder.write_artifacts(); });
}

TEST(RuntimeRecorderArtifactWrite, FrameRecorderReportsCsvWriteFailure) {
    const ScopedDirectory directory;
    std::unique_ptr<Luminumbra::Rendering::Camera> camera;
    const RuntimeScenarioFrameRecorder recorder(true, 1, directory.path(), camera);
    ExpectArtifactWriteFailure(directory.path() / "runtime-frames.csv",
                               [&recorder] { return recorder.write_artifacts(); });
}

TEST(RuntimeRecorderArtifactWrite, StateRecorderWritesCompleteRecords) {
    const ScopedDirectory directory;
    std::unique_ptr<Luminumbra::Rendering::Camera> camera;
    RuntimeStateRecorder recorder(ConfigWithArtifactDir(directory.path()), camera);

    ASSERT_TRUE(recorder.capture("startup_requested", nullptr, nullptr, nullptr, 0, {}));
    const auto last_known = ReadJson(directory.path() / "last-known-runtime.json");
    EXPECT_EQ(last_known.at("phase"), "startup_requested");
    const std::string last_known_text = ReadAll(directory.path() / "last-known-runtime.json");
    ASSERT_FALSE(last_known_text.empty());
    EXPECT_EQ(last_known_text.back(), '\n');

    ProcessMemoryStats memory;
    ASSERT_TRUE(recorder.write_memory_watermark("main_loop", memory, 4096));
    const auto watermark = ReadJson(directory.path() / "memory-watermark.json");
    EXPECT_EQ(watermark.at("schema"), "luminumbra.memory_watermark.v1");
    EXPECT_EQ(watermark.at("measured_bytes"), 4096);

    ASSERT_TRUE(recorder.write_shutdown_progress({"query_cleanup_started"}));
    const auto progress = ReadJson(directory.path() / "shutdown.json");
    EXPECT_EQ(progress.at("complete"), false);
    ASSERT_EQ(progress.at("milestones").size(), 1u);

    const Luminumbra::JobSystem::RuntimeStats job_stats;
    ASSERT_TRUE(
        recorder.write_shutdown({"query_cleanup_started", "job_system_shutdown"}, job_stats));
    const auto shutdown = ReadJson(directory.path() / "shutdown.json");
    EXPECT_EQ(shutdown.at("schema"), "luminumbra.shutdown.v1");
    EXPECT_EQ(shutdown.at("complete"), true);
    EXPECT_EQ(shutdown.at("milestones").size(), 2u);
    const std::string shutdown_text = ReadAll(directory.path() / "shutdown.json");
    ASSERT_FALSE(shutdown_text.empty());
    EXPECT_EQ(shutdown_text.back(), '\n');

    ASSERT_TRUE(recorder.mark_unhandled_exception(7));
    EXPECT_EQ(ReadJson(directory.path() / "last-known-runtime.json").at("phase"),
              "unhandled_exception");
}

TEST(RuntimeRecorderArtifactWrite, StateRecorderReportsLastKnownWriteFailure) {
    const ScopedDirectory directory;
    if (!LinkArtifactToFullDevice(directory.path() / "last-known-runtime.json")) {
        GTEST_SKIP() << "A full-device symlink is unavailable on this platform";
    }
    std::unique_ptr<Luminumbra::Rendering::Camera> camera;
    RuntimeStateRecorder recorder(ConfigWithArtifactDir(directory.path()), camera);
    EXPECT_FALSE(recorder.capture("startup_requested", nullptr, nullptr, nullptr, 0, {}));
    EXPECT_FALSE(recorder.mark_unhandled_exception(7));
}

TEST(RuntimeRecorderArtifactWrite, StateRecorderReportsMemoryWatermarkWriteFailure) {
    const ScopedDirectory directory;
    if (!LinkArtifactToFullDevice(directory.path() / "memory-watermark.json")) {
        GTEST_SKIP() << "A full-device symlink is unavailable on this platform";
    }
    std::unique_ptr<Luminumbra::Rendering::Camera> camera;
    RuntimeStateRecorder recorder(ConfigWithArtifactDir(directory.path()), camera);
    EXPECT_FALSE(recorder.write_memory_watermark("main_loop", ProcessMemoryStats{}, 4096));
}

TEST(RuntimeRecorderArtifactWrite, StateRecorderReportsShutdownWriteFailure) {
    const ScopedDirectory directory;
    if (!LinkArtifactToFullDevice(directory.path() / "shutdown.json")) {
        GTEST_SKIP() << "A full-device symlink is unavailable on this platform";
    }
    std::unique_ptr<Luminumbra::Rendering::Camera> camera;
    RuntimeStateRecorder recorder(ConfigWithArtifactDir(directory.path()), camera);
    const Luminumbra::JobSystem::RuntimeStats job_stats;
    EXPECT_FALSE(recorder.write_shutdown({"job_system_shutdown"}, job_stats));
}

TEST(RuntimeRecorderArtifactWrite, StateRecorderReportsShutdownProgressWriteFailure) {
    const ScopedDirectory directory;
    if (!LinkArtifactToFullDevice(directory.path() / "shutdown.json")) {
        GTEST_SKIP() << "A full-device symlink is unavailable on this platform";
    }
    std::unique_ptr<Luminumbra::Rendering::Camera> camera;
    RuntimeStateRecorder recorder(ConfigWithArtifactDir(directory.path()), camera);
    EXPECT_FALSE(recorder.write_shutdown_progress({"query_cleanup_started"}));
}

} // namespace
