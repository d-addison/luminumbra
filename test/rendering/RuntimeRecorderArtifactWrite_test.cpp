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

// Opening the artifact succeeds but every flush to it fails with ENOSPC, so a writer that does
// not check its stream after writing and closing reports success for a truncated file.
bool LinkArtifactToFullDevice(const std::filesystem::path& artifact) {
    std::error_code error;
    if (!std::filesystem::exists(kFullDevice, error)) {
        return false;
    }
    std::filesystem::create_symlink(kFullDevice, artifact, error);
    return !error;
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
    if (!LinkArtifactToFullDevice(directory.path() / "runtime_boot.json")) {
        GTEST_SKIP() << "A full-device symlink is unavailable on this platform";
    }
    const RuntimeBootMetricsRecorder recorder(true, 1, directory.path());
    EXPECT_FALSE(recorder.write_artifacts());
}

TEST(RuntimeRecorderArtifactWrite, BootMetricsReportCsvWriteFailure) {
    const ScopedDirectory directory;
    if (!LinkArtifactToFullDevice(directory.path() / "runtime_boot.csv")) {
        GTEST_SKIP() << "A full-device symlink is unavailable on this platform";
    }
    const RuntimeBootMetricsRecorder recorder(true, 1, directory.path());
    EXPECT_FALSE(recorder.write_artifacts());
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
    if (!LinkArtifactToFullDevice(directory.path() / "runtime-frames.json")) {
        GTEST_SKIP() << "A full-device symlink is unavailable on this platform";
    }
    std::unique_ptr<Luminumbra::Rendering::Camera> camera;
    const RuntimeScenarioFrameRecorder recorder(true, 1, directory.path(), camera);
    EXPECT_FALSE(recorder.write_artifacts());
}

TEST(RuntimeRecorderArtifactWrite, FrameRecorderReportsCsvWriteFailure) {
    const ScopedDirectory directory;
    if (!LinkArtifactToFullDevice(directory.path() / "runtime-frames.csv")) {
        GTEST_SKIP() << "A full-device symlink is unavailable on this platform";
    }
    std::unique_ptr<Luminumbra::Rendering::Camera> camera;
    const RuntimeScenarioFrameRecorder recorder(true, 1, directory.path(), camera);
    EXPECT_FALSE(recorder.write_artifacts());
}

} // namespace
