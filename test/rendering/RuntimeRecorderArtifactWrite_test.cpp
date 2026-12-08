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
#include <vector>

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

// The state recorder keeps its artifacts under the configured artifact directory.
RuntimeScenarioConfig StateRecorderConfig(const std::filesystem::path& directory) {
    RuntimeScenarioConfig config;
    config.scenario = "recorder_write_test";
    config.memory_watermark_mb = 64;
    config.artifact_dir = directory;
    return config;
}

ProcessMemoryStats SampleMemory() {
    ProcessMemoryStats memory;
    memory.working_set_bytes = 1024;
    memory.private_bytes = 2048;
    return memory;
}

std::string ReadAll(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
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
    RuntimeStateRecorder recorder(StateRecorderConfig(directory.path()), camera);
    const std::vector<std::string> milestones = {"stage_a", "stage_b"};

    ASSERT_TRUE(recorder.capture("phase_one", nullptr, nullptr, nullptr, 0, {}));
    const auto last_known =
        nlohmann::json::parse(ReadAll(directory.path() / "last-known-runtime.json"));
    EXPECT_EQ(last_known.at("phase"), "phase_one");

    ASSERT_TRUE(recorder.mark_unhandled_exception(7));
    const auto crashed =
        nlohmann::json::parse(ReadAll(directory.path() / "last-known-runtime.json"));
    EXPECT_EQ(crashed.at("phase"), "unhandled_exception");
    EXPECT_EQ(crashed.at("exception_code"), 7);

    ASSERT_TRUE(recorder.write_memory_watermark("main_loop", SampleMemory(), 4096));
    const auto watermark =
        nlohmann::json::parse(ReadAll(directory.path() / "memory-watermark.json"));
    EXPECT_EQ(watermark.at("schema"), "luminumbra.memory_watermark.v1");
    EXPECT_EQ(watermark.at("measured_bytes"), 4096);

    ASSERT_TRUE(recorder.write_shutdown_progress(milestones));
    const auto progress = nlohmann::json::parse(ReadAll(directory.path() / "shutdown.json"));
    EXPECT_EQ(progress.at("complete"), false);
    EXPECT_EQ(progress.at("milestones").size(), 2u);

    ASSERT_TRUE(recorder.write_shutdown(milestones, {}));
    const std::string text = ReadAll(directory.path() / "shutdown.json");
    ASSERT_FALSE(text.empty());
    EXPECT_EQ(text.back(), '\n');
    const auto shutdown = nlohmann::json::parse(text);
    EXPECT_EQ(shutdown.at("schema"), "luminumbra.shutdown.v1");
    EXPECT_EQ(shutdown.at("complete"), true);
    EXPECT_EQ(shutdown.at("milestones").size(), 2u);
}

TEST(RuntimeRecorderArtifactWrite, StateRecorderReportsLastKnownWriteFailure) {
    const ScopedDirectory directory;
    if (!LinkArtifactToFullDevice(directory.path() / "last-known-runtime.json")) {
        GTEST_SKIP() << "A full-device symlink is unavailable on this platform";
    }
    std::unique_ptr<Luminumbra::Rendering::Camera> camera;
    RuntimeStateRecorder recorder(StateRecorderConfig(directory.path()), camera);
    EXPECT_FALSE(recorder.capture("phase_one", nullptr, nullptr, nullptr, 0, {}));
    EXPECT_FALSE(recorder.mark_unhandled_exception(7));
}

TEST(RuntimeRecorderArtifactWrite, StateRecorderReportsMemoryWatermarkWriteFailure) {
    const ScopedDirectory directory;
    if (!LinkArtifactToFullDevice(directory.path() / "memory-watermark.json")) {
        GTEST_SKIP() << "A full-device symlink is unavailable on this platform";
    }
    std::unique_ptr<Luminumbra::Rendering::Camera> camera;
    RuntimeStateRecorder recorder(StateRecorderConfig(directory.path()), camera);
    EXPECT_FALSE(recorder.write_memory_watermark("main_loop", SampleMemory(), 4096));
}

TEST(RuntimeRecorderArtifactWrite, StateRecorderReportsShutdownWriteFailure) {
    const ScopedDirectory directory;
    if (!LinkArtifactToFullDevice(directory.path() / "shutdown.json")) {
        GTEST_SKIP() << "A full-device symlink is unavailable on this platform";
    }
    std::unique_ptr<Luminumbra::Rendering::Camera> camera;
    RuntimeStateRecorder recorder(StateRecorderConfig(directory.path()), camera);
    EXPECT_FALSE(recorder.write_shutdown({"stage_a"}, {}));
}

TEST(RuntimeRecorderArtifactWrite, StateRecorderReportsShutdownProgressWriteFailure) {
    const ScopedDirectory directory;
    if (!LinkArtifactToFullDevice(directory.path() / "shutdown.json")) {
        GTEST_SKIP() << "A full-device symlink is unavailable on this platform";
    }
    std::unique_ptr<Luminumbra::Rendering::Camera> camera;
    RuntimeStateRecorder recorder(StateRecorderConfig(directory.path()), camera);
    EXPECT_FALSE(recorder.write_shutdown_progress({"stage_a"}));
}

} // namespace
