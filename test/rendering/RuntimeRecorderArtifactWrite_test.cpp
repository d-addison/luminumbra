#include "../support/UniqueTempPath.h"
#include "app/RuntimeStateRecorder.h"
#include "core/Log.h"
#include "core/LogDispatcherSink.h"
#include "rendering/Camera.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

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

class ArtifactErrors final : public spdlog::sinks::base_sink<std::mutex> {
public:
    explicit ArtifactErrors(const std::filesystem::path& artifact)
        : m_filename(artifact.filename().string()) {}

    bool reported() {
        std::lock_guard lock(mutex_);
        return m_reported;
    }

private:
    void sink_it_(const spdlog::details::log_msg& message) override {
        const std::string_view text(message.payload.data(), message.payload.size());
        if (message.level >= spdlog::level::err &&
            text.find(m_filename) != std::string_view::npos) {
            m_reported = true;
        }
    }
    void flush_() override {}

    const std::string m_filename;
    bool m_reported = false;
};

template<typename WriteArtifact>
void ExpectReportedArtifactWriteFailure(const std::filesystem::path& artifact,
                                        const WriteArtifact& write_artifact) {
    ExpectArtifactWriteFailure(artifact, [&] {
        const auto errors = std::make_shared<ArtifactErrors>(artifact);
        Log::GetDispatcherSink()->Attach(errors);
        struct Detach {
            const std::shared_ptr<ArtifactErrors>& sink;
            ~Detach() {
                Log::GetDispatcherSink()->Detach(sink);
            }
        } detach{errors};
        write_artifact();
        return !errors->reported();
    });
}

TEST(RuntimeRecorderArtifactWrite, LastKnownReportsWriteFailure) {
    const ScopedDirectory directory;
    std::unique_ptr<Luminumbra::Rendering::Camera> camera;
    RuntimeScenarioConfig config;
    config.artifact_dir = directory.path();
    RuntimeStateRecorder recorder(config, camera);
    ExpectReportedArtifactWriteFailure(directory.path() / "last-known-runtime.json", [&] {
        recorder.capture("test", nullptr, nullptr, nullptr, 0, {});
    });
}

TEST(RuntimeRecorderArtifactWrite, ExceptionLastKnownReportsWriteFailure) {
    const ScopedDirectory directory;
    std::unique_ptr<Luminumbra::Rendering::Camera> camera;
    RuntimeScenarioConfig config;
    config.artifact_dir = directory.path();
    RuntimeStateRecorder recorder(config, camera);
    ExpectReportedArtifactWriteFailure(directory.path() / "last-known-runtime.json",
                                       [&] { recorder.mark_unhandled_exception(42); });
}

TEST(RuntimeRecorderArtifactWrite, MemoryWatermarkReportsWriteFailure) {
    const ScopedDirectory directory;
    std::unique_ptr<Luminumbra::Rendering::Camera> camera;
    RuntimeScenarioConfig config;
    config.artifact_dir = directory.path();
    RuntimeStateRecorder recorder(config, camera);
    ExpectReportedArtifactWriteFailure(directory.path() / "memory-watermark.json", [&] {
        EXPECT_FALSE(recorder.write_memory_watermark("test", {}, 1024));
    });
}

TEST(RuntimeRecorderArtifactWrite, ShutdownReportsWriteFailure) {
    const ScopedDirectory directory;
    std::unique_ptr<Luminumbra::Rendering::Camera> camera;
    RuntimeScenarioConfig config;
    config.artifact_dir = directory.path();
    RuntimeStateRecorder recorder(config, camera);
    ExpectReportedArtifactWriteFailure(directory.path() / "shutdown.json", [&] {
        EXPECT_FALSE(recorder.write_shutdown({"job_system_shutdown"}, {}));
    });
}

TEST(RuntimeRecorderArtifactWrite, ShutdownProgressReportsWriteFailure) {
    const ScopedDirectory directory;
    std::unique_ptr<Luminumbra::Rendering::Camera> camera;
    RuntimeScenarioConfig config;
    config.artifact_dir = directory.path();
    RuntimeStateRecorder recorder(config, camera);
    ExpectReportedArtifactWriteFailure(directory.path() / "shutdown.json", [&] {
        EXPECT_FALSE(recorder.write_shutdown_progress({"world_save_started"}));
    });
}

TEST(RuntimeRecorderArtifactWrite, StateRecorderWritesCompleteFiles) {
    const ScopedDirectory directory;
    std::unique_ptr<Luminumbra::Rendering::Camera> camera;
    RuntimeScenarioConfig config;
    config.artifact_dir = directory.path();
    RuntimeStateRecorder recorder(config, camera);
    recorder.capture("test", nullptr, nullptr, nullptr, 7, {});
    const auto state = nlohmann::json::parse(ReadAll(directory.path() / "last-known-runtime.json"));
    EXPECT_EQ(state.at("phase"), "test");
    EXPECT_EQ(state.at("frame_count"), 7);
    recorder.mark_unhandled_exception(42);
    const auto exception =
        nlohmann::json::parse(ReadAll(directory.path() / "last-known-runtime.json"));
    EXPECT_EQ(exception.at("phase"), "unhandled_exception");
    EXPECT_EQ(exception.at("exception_code"), 42);

    ASSERT_TRUE(recorder.write_memory_watermark("test", {}, 1024));
    const auto watermark =
        nlohmann::json::parse(ReadAll(directory.path() / "memory-watermark.json"));
    EXPECT_EQ(watermark.at("phase"), "test");
    EXPECT_EQ(watermark.at("measured_bytes"), 1024);

    Luminumbra::JobSystem::RuntimeStats jobs;
    jobs.accepting_jobs = false;
    const std::vector<std::string> milestones = {"job_system_shutdown"};
    ASSERT_TRUE(recorder.write_shutdown(milestones, jobs));
    const auto shutdown = nlohmann::json::parse(ReadAll(directory.path() / "shutdown.json"));
    EXPECT_EQ(shutdown.at("milestones"), milestones);
    EXPECT_EQ(shutdown.at("jobs_drained"), true);
    EXPECT_FALSE(shutdown.contains("complete"));

    ASSERT_TRUE(recorder.write_shutdown_progress({}));
    const auto progress = nlohmann::json::parse(ReadAll(directory.path() / "shutdown.json"));
    EXPECT_EQ(progress.at("milestones"), nlohmann::json::array());
    EXPECT_EQ(progress.at("complete"), false);
    ASSERT_TRUE(recorder.write_shutdown(milestones, jobs));
    const auto complete = nlohmann::json::parse(ReadAll(directory.path() / "shutdown.json"));
    EXPECT_EQ(complete.at("milestones"), milestones);
    EXPECT_EQ(complete.at("complete"), true);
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
