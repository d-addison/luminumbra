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

using Luminumbra::Client::App::RuntimeBootMetricsRecorder;
using Luminumbra::Client::App::RuntimeScenarioFrameRecorder;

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

} // namespace
