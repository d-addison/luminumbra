#include "../support/UniqueTempPath.h"
#include "core/RuntimeScenarioConfig.h"
#include "luminumbra_client/app/RenderBenchmarkReport.h"
#include "luminumbra_common/core/Environment.h"
#include "rendering/DiagnosticCapture.h"
#include "rendering/DiagnosticDrawTable.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <optional>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <streambuf>
#include <string>
#include <string_view>
#include <vector>

namespace {
using namespace Luminumbra::Rendering;
namespace Harness = Luminumbra::Client::ScenarioHarness;

// Match the rendering tests' scoped overrides, including the Windows unset form.
class ScopedEnv {
public:
    ScopedEnv(const char* name, const char* value)
        : name_(name)
        , previous_(Luminumbra::Core::ReadEnvironment(name)) {
        if (assign(name_, value) != 0) {
            throw std::runtime_error("Cannot override test environment");
        }
    }
    ~ScopedEnv() {
        EXPECT_EQ(assign(name_, previous_ ? previous_->c_str() : nullptr), 0);
    }
    ScopedEnv(const ScopedEnv&) = delete;
    ScopedEnv& operator=(const ScopedEnv&) = delete;

private:
    static int assign(const char* name, const char* value) {
#if defined(_WIN32)
        return _putenv_s(name, value ? value : "");
#else
        return value ? setenv(name, value, 1) : unsetenv(name);
#endif
    }
    const char* name_;
    const std::optional<std::string> previous_;
};

TEST(RenderBenchmarkOverrides, JobThrottleEnvironmentValueIsRecordedVerbatim) {
    for (const char* value : {"0", "1", "invalid"}) {
        const ScopedEnv environment("LUMINUMBRA_JOB_THROTTLE", value);
        const auto overrides = Luminumbra::Client::Measurement::render_overrides(0, nullptr);
        ASSERT_TRUE(overrides.contains("env:LUMINUMBRA_JOB_THROTTLE"));
        EXPECT_EQ(overrides.at("env:LUMINUMBRA_JOB_THROTTLE"), value);
        const nlohmann::json report = {{"settings", {{"render_overrides", overrides}}}};
        const auto decoded = nlohmann::json::parse(report.dump());
        EXPECT_EQ(decoded.at("settings").at("render_overrides").at("env:LUMINUMBRA_JOB_THROTTLE"),
                  value);
    }
    const ScopedEnv absent("LUMINUMBRA_JOB_THROTTLE", nullptr);
    EXPECT_FALSE(Luminumbra::Client::Measurement::render_overrides(0, nullptr)
                     .contains("env:LUMINUMBRA_JOB_THROTTLE"));
}

template<std::size_t Count>
auto Arguments(std::array<std::string, Count>& text) {
    std::array<char*, Count> arguments{};
    for (std::size_t index = 0; index < Count; ++index) {
        arguments[index] = text[index].data();
    }
    return arguments;
}

DiagnosticCaptureOptions Options(std::initializer_list<std::string_view> arguments,
                                 std::optional<std::string_view> environment = std::nullopt) {
    return ResolveDiagnosticCaptureOptions({arguments.begin(), arguments.size()}, environment);
}

std::string ReadFile(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

std::string ReadSourceFile(const std::filesystem::path& path) {
    auto text = ReadFile(path);
    // Source contracts compare logical lines; retain all non-CRLF bytes.
    // This in-place pass is bounded by the source bytes already read.
    std::size_t output = 0;
    for (std::size_t input = 0; input < text.size(); ++input) {
        if (text[input] != '\r' || input + 1 == text.size() || text[input + 1] != '\n') {
            text[output++] = text[input];
        }
    }
    text.resize(output);
    return text;
}

std::uint32_t Word(std::string_view bytes, std::size_t offset) {
    std::uint32_t word = 0;
    for (unsigned int channel = 0; channel < 4; ++channel) {
        word |= static_cast<std::uint32_t>(static_cast<unsigned char>(bytes.at(offset + channel)))
                << (channel * 8U);
    }
    return word;
}

class FrameSource : public DiagnosticBundleSource {
public:
    std::array<DiagnosticId, 4> identities{};
    int reads = 0;
    int fail_read = 0;
    bool short_ids = false;
    bool invalid_material = false;
    bool throw_read = false;
    bool read_aov(DiagnosticAov aov, std::span<float> samples) override {
        ++reads;
        if (throw_read) {
            throw std::runtime_error("read refused");
        }
        if (reads == fail_read) {
            return false;
        }
        const std::size_t channels =
            aov == DiagnosticAov::Albedo || aov == DiagnosticAov::Normal ? 3 : 1;
        for (std::size_t pixel = 0; pixel < 4; ++pixel) {
            for (std::size_t channel = 0; channel < channels; ++channel) {
                samples[pixel * channels + channel] = static_cast<float>(pixel * 10 + channel);
            }
        }
        if (invalid_material && aov == DiagnosticAov::Material) {
            samples.back() = 0.5f;
        }
        return true;
    }
    bool read_ids(std::span<DiagnosticId> pixels) override {
        ++reads;
        if (reads == fail_read) {
            return false;
        }
        const auto available =
            std::span(identities).first(identities.size() - (short_ids ? 1u : 0u));
        if (available.size() != pixels.size())
            return false;
        std::copy(available.begin(), available.end(), pixels.begin());
        return true;
    }
};

class LimitedBuffer : public std::stringbuf {
public:
    std::size_t limit = std::numeric_limits<std::size_t>::max();

private:
    std::streamsize xsputn(const char* bytes, std::streamsize count) override {
        const auto accepted = (std::min)(static_cast<std::size_t>(count), limit);
        limit -= accepted;
        return std::stringbuf::xsputn(bytes, static_cast<std::streamsize>(accepted));
    }
};

class MemoryOutput : public DiagnosticBundleOutput {
public:
    enum class Failure {
        None,
        Reserve,
        Open,
        Write,
        Flush,
        Close,
        Commit,
        Exception
    };
    Failure failure = Failure::None;
    std::size_t fail_index = 0;
    int reservations = 0;
    int rollbacks = 0;
    bool published = false;
    std::vector<std::string> names;
    std::vector<std::string> payloads;
    bool reserve(std::span<const std::string> filenames) override {
        ++reservations;
        if (failure == Failure::Reserve) {
            return false;
        }
        names.assign(filenames.begin(), filenames.end());
        return true;
    }
    std::ostream* open(std::size_t index) override {
        current_ = index;
        if (index == fail_index && failure == Failure::Open) {
            return nullptr;
        }
        buffer_.str("");
        buffer_.limit = index == fail_index && failure == Failure::Write
                            ? 3U
                            : std::numeric_limits<std::size_t>::max();
        stream_.clear();
        return &stream_;
    }
    bool close() override {
        if (current_ == fail_index && failure == Failure::Exception) {
            throw std::runtime_error("close refused");
        }
        stream_.flush();
        if (!stream_ ||
            (current_ == fail_index && (failure == Failure::Flush || failure == Failure::Close))) {
            return false;
        }
        payloads.push_back(buffer_.str());
        return true;
    }
    bool commit() override {
        if (failure == Failure::Commit) {
            return false;
        }
        published = true;
        return true;
    }
    void rollback() noexcept override {
        ++rollbacks;
        payloads.clear();
        published = false;
    }

private:
    std::size_t current_ = 0;
    LimitedBuffer buffer_;
    std::ostream stream_{&buffer_};
};

class DiagnosticBundleTest : public testing::Test {
protected:
    void SetUp() override {
        directory = Luminumbra::TestSupport::CreateUniqueTempDirectory("diagnostic-bundle-");
        for (std::uint32_t index = 0; index < 4; ++index) {
            ASSERT_TRUE(draws.submit({.mesh_path = "res/meshes/rock.lmesh",
                                      .shader_variant = "deferred",
                                      .chunk = {},
                                      .lod = index,
                                      .ownership = DiagnosticOwnership::Live,
                                      .pass = DiagnosticPass::GBuffer,
                                      .provenance = DiagnosticProvenance::Mesh},
                                     source.identities[index]));
        }
    }
    void TearDown() override {
        std::error_code error;
        std::filesystem::remove_all(directory, error);
    }
    bool write(MemoryOutput& output) {
        return WriteDiagnosticBundle(options, frame, draws, source, output);
    }
    bool write_files() {
        return WriteDiagnosticBundle(
            directory / frame.capture_filename, options, frame, draws, source);
    }
    void create_completed_capture() {
        std::ofstream image(directory / frame.capture_filename, std::ios::binary);
        image << "existing capture";
        ASSERT_TRUE(image.good());
        std::ofstream manifest(directory / frame.manifest_filename, std::ios::binary);
        manifest << nlohmann::json{
            {"schema", 1},
            {"status", "complete"},
            {"resolution", {{"width", frame.extent.width}, {"height", frame.extent.height}}},
            {"camera", {{"view", frame.view}, {"projection", frame.projection}}}};
        ASSERT_TRUE(manifest.good());
    }
    std::filesystem::path directory;
    DiagnosticDrawTable draws;
    FrameSource source;
    DiagnosticCaptureOptions options{.enabled = true, .probe = std::array<std::uint32_t, 2>{1, 0}};
    DiagnosticBundleFrame frame{.extent = {2, 2},
                                .frame = 42,
                                .view = {},
                                .projection = {},
                                .reversed_z = true,
                                .identity_complete = true,
                                .staging_bytes = 64,
                                .capture_filename = "view.png",
                                .manifest_filename = "view.manifest.json"};
};

TEST(RenderBenchmarkOverrides, RecordsExactPerfLeverEnvironmentValue) {
    using Luminumbra::Client::Measurement::render_overrides;
    constexpr auto name = "LUMIN_PERF_LEVERS_OFF";
    constexpr auto key = "env:LUMIN_PERF_LEVERS_OFF";
    constexpr auto value = "water_caustics_skip,static_prop_spatial";
    const ScopedEnv unset(name, nullptr);
    EXPECT_FALSE(render_overrides(0, nullptr).contains(key));
    const ScopedEnv disabled(name, value);
    EXPECT_EQ(render_overrides(0, nullptr).at(key), value);
}

TEST(DiagnosticBundleOptions, ResolvesOptInAndCliPrecedence) {
    EXPECT_FALSE(Options({}).enabled);
    EXPECT_FALSE(Options({}, "0").enabled);
    EXPECT_TRUE(Options({}, "1").enabled);
    EXPECT_TRUE(Options({"--capture-diagnostics"}, "0").enabled);
    EXPECT_TRUE(Options({"--capture-diagnostics"}, "invalid").enabled);
    EXPECT_TRUE(Options({"--capture-diagnostics"}, "").enabled);
    EXPECT_EQ(Options({"--capture-diagnostics", "--capture-probe=0,0"}).probe,
              (std::array<std::uint32_t, 2>{0, 0}));
    EXPECT_EQ(Options({"--capture-probe", "4294967295,1"}, "1").probe,
              (std::array<std::uint32_t, 2>{4294967295U, 1}));
    EXPECT_FALSE(Options({"--unrelated"}).probe.has_value());
}

TEST(DiagnosticBundleOptions, RefusesEveryMalformedEnvironmentAndProbe) {
    for (const auto* value : {"", "00", "01", "true", "false", "2", "-1", " 1", "1 "}) {
        EXPECT_THROW(Options({}, value), std::invalid_argument) << value;
    }
    for (const auto* value : {"",
                              "0",
                              "0,",
                              ",0",
                              "-1,0",
                              "0,-1",
                              "+1,0",
                              "1,2,3",
                              "1.0,2",
                              "1, 2",
                              "4294967296,0",
                              "0,4294967296",
                              "0,1x"}) {
        const std::array<std::string_view, 2> arguments{"--capture-diagnostics", ""};
        const std::string probe = std::string("--capture-probe=") + value;
        auto invalid = arguments;
        invalid[1] = probe;
        EXPECT_THROW(ResolveDiagnosticCaptureOptions(invalid, std::nullopt), std::invalid_argument)
            << value;
    }
    EXPECT_THROW(Options({"--capture-probe=0,0"}), std::invalid_argument);
    EXPECT_THROW(Options({"--capture-diagnostics", "--capture-probe"}), std::invalid_argument);
    EXPECT_THROW(Options({"--capture-diagnostics=1"}), std::invalid_argument);
    EXPECT_THROW(Options({"--capture-diagnostics", "--capture-probe=0,0", "--capture-probe=1,1"}),
                 std::invalid_argument);
    EXPECT_THROW(Options({"--capture-probe=bad", "--capture-diagnostics"}), std::invalid_argument);
}

TEST_F(DiagnosticBundleTest, RuntimeAdmissionRefusesBeforeSaveRootOutput) {
    auto program = std::string("client");
    auto diagnostics = std::string("--capture-diagnostics");
    auto save_option = std::string("--save-root");
    auto save_root = (directory / "must-not-exist").string();
    std::array arguments{program.data(), diagnostics.data(), save_option.data(), save_root.data()};
    EXPECT_THROW(Luminumbra::Client::ScenarioHarness::ParseRuntimePathOptions(
                     static_cast<int>(arguments.size()), arguments.data()),
                 std::invalid_argument);
    EXPECT_FALSE(std::filesystem::exists(directory / "must-not-exist"));
    diagnostics = "--capture-probe=broken";
    arguments[1] = diagnostics.data();
    EXPECT_THROW(Luminumbra::Client::ScenarioHarness::ParseRuntimePathOptions(
                     static_cast<int>(arguments.size()), arguments.data()),
                 std::invalid_argument);
    EXPECT_FALSE(std::filesystem::exists(directory / "must-not-exist"));
}

TEST_F(DiagnosticBundleTest, RuntimeAdmissionRetainsResolvedCaptureOptions) {
    std::array<std::string, 4> text{
        "client", "--capture-diagnostics", "--capture-probe=0,1", "--scenario=world_visual_sweep"};
    std::array<char*, 4> arguments{};
    for (std::size_t i = 0; i < text.size(); ++i) {
        arguments[i] = text[i].data();
    }
    const auto resolved = Luminumbra::Client::ScenarioHarness::ParseRuntimePathOptions(
        static_cast<int>(arguments.size()), arguments.data());
    EXPECT_TRUE(resolved.diagnostics.enabled);
    EXPECT_EQ(resolved.diagnostics.probe, (std::array<std::uint32_t, 2>{0, 1}));
    for (const auto path : {"--frame-scan=view.json", "--render-benchmark-screenshot=view.ppm"}) {
        text[3] = path;
        arguments[3] = text[3].data();
        if (text[3].starts_with("--render-benchmark-screenshot")) {
            text[2] = "--render-benchmark=2";
            arguments[2] = text[2].data();
        }
        EXPECT_TRUE(Luminumbra::Client::ScenarioHarness::ParseRuntimePathOptions(
                        static_cast<int>(arguments.size()), arguments.data())
                        .diagnostics.enabled);
    }
    std::array<std::string, 6> refused_text{"client",
                                            "--capture-diagnostics",
                                            "--scenario=weather_visual_smoke",
                                            "--frame-scan=view.json",
                                            "--save-root",
                                            (directory / "must-not-exist").string()};
    std::array<char*, 6> refused_arguments{};
    for (std::size_t i = 0; i < refused_text.size(); ++i) {
        refused_arguments[i] = refused_text[i].data();
    }
    EXPECT_THROW(Luminumbra::Client::ScenarioHarness::ParseRuntimePathOptions(
                     static_cast<int>(refused_arguments.size()), refused_arguments.data()),
                 std::invalid_argument);
    EXPECT_FALSE(std::filesystem::exists(directory / "must-not-exist"));
}

TEST_F(DiagnosticBundleTest, RuntimeAdmissionRoutesSpecializedTimedAndMotionScenarios) {
    for (const auto* scenario : {"lod_seam_arrival_smoke",
                                 "lod_ground_smoke",
                                 "skybox_visual_smoke",
                                 "cloud_shadow_smoke",
                                 "timeofday_sweep_smoke",
                                 "player_view_smoke",
                                 "skinned_mesh_visual_smoke",
                                 "creature_slice_smoke"}) {
        SCOPED_TRACE(scenario);
        std::array<std::string, 5> text{"client",
                                        "--capture-diagnostics",
                                        "--capture-probe=0,1",
                                        std::string("--scenario=") + scenario,
                                        "--hidden-window"};
        std::array<char*, 5> arguments{};
        for (std::size_t i = 0; i < text.size(); ++i) {
            arguments[i] = text[i].data();
        }
        const auto resolved = Luminumbra::Client::ScenarioHarness::ParseRuntimePathOptions(
            static_cast<int>(arguments.size()), arguments.data());
        EXPECT_TRUE(resolved.diagnostics.enabled);
        EXPECT_EQ(resolved.diagnostics.probe, (std::array<std::uint32_t, 2>{0, 1}));
        EXPECT_TRUE(std::filesystem::is_empty(directory));
    }
}

TEST_F(DiagnosticBundleTest, RuntimeAdmissionNamesUnsupportedProducersBeforeAnyOutput) {
    for (const auto* unsupported : {"--scenario=window_mode_stress_smoke",
                                    "--scenario=material_visual_smoke",
                                    "--scenario=farlod_horizon_smoke",
                                    "--scenario=water_visual_smoke",
                                    "--scenario=weather_visual_smoke",
                                    "--scenario=particle_emitter_determinism_smoke",
                                    "--scenario=foliage_visual_smoke",
                                    "--scenario=precipitation_smoke",
                                    "--scenario=unknown",
                                    "--render-parity-ssao=parity",
                                    "--bake-tree-impostor=atlas.ppm",
                                    "--survey=survey",
                                    "--ui-screenshot=menu",
                                    "--ui-thumbs=1",
                                    "--scene-config=scene.json",
                                    "--timelapse",
                                    "--timelapse-frames=1"}) {
        SCOPED_TRACE(unsupported);
        const auto option = std::string_view(unsupported);
        std::array<std::string, 6> text{
            "client",
            "--capture-diagnostics",
            unsupported,
            option.starts_with("--scenario=") ? "--hidden-window" : "--scenario=lod_ground_smoke",
            "--save-root",
            (directory / "save").string()};
        std::array<char*, 6> arguments{};
        for (std::size_t i = 0; i < text.size(); ++i) {
            arguments[i] = text[i].data();
        }
        try {
            (void)Luminumbra::Client::ScenarioHarness::ParseRuntimePathOptions(
                static_cast<int>(arguments.size()), arguments.data());
            FAIL() << "unsupported producer admitted";
        } catch (const std::invalid_argument& error) {
            const auto name = option.starts_with("--scenario=")
                                  ? option.substr(11)
                                  : option.substr(0, option.find('='));
            EXPECT_NE(std::string(error.what()).find(name), std::string::npos);
        }
        EXPECT_TRUE(std::filesystem::is_empty(directory));
    }
}

TEST_F(DiagnosticBundleTest, RuntimeAdmissionNamesConflictingCaptureDriversBeforeOutput) {
    for (const auto* driver : {"--frame-scan=view.json", "--render-benchmark=2"}) {
        std::array<std::string, 6> text{"client",
                                        "--capture-diagnostics",
                                        "--scenario=lod_ground_smoke",
                                        driver,
                                        "--save-root",
                                        (directory / "save").string()};
        std::array<char*, 6> arguments{};
        for (std::size_t i = 0; i < text.size(); ++i) {
            arguments[i] = text[i].data();
        }
        try {
            (void)Luminumbra::Client::ScenarioHarness::ParseRuntimePathOptions(
                static_cast<int>(arguments.size()), arguments.data());
            FAIL() << "conflicting capture drivers admitted";
        } catch (const std::invalid_argument& error) {
            EXPECT_NE(std::string(error.what()).find("multiple capture drivers"),
                      std::string::npos);
        }
        EXPECT_TRUE(std::filesystem::is_empty(directory));
    }
}

TEST_F(DiagnosticBundleTest, RuntimeAdmissionRefusesScanAndBenchmarkWithoutScenarioBeforeOutput) {
    const ScopedEnv sweep("LUMINUMBRA_VISUAL_SWEEP", nullptr);
    for (const bool environment : {false, true}) {
        const ScopedEnv diagnostics("LUMIN_CAPTURE_DIAGNOSTICS", environment ? "1" : nullptr);
        for (const bool attached : {false, true}) {
            for (const bool empty_values : {false, true}) {
                SCOPED_TRACE(testing::Message()
                             << environment << ':' << attached << ':' << empty_values);
                std::vector<std::string> text{
                    "client", "--save-root", (directory / "save").string()};
                if (!environment) {
                    text.emplace_back("--capture-diagnostics");
                }
                if (attached) {
                    text.emplace_back(empty_values ? "--frame-scan=" : "--frame-scan=view.json");
                    text.emplace_back(empty_values ? "--render-benchmark="
                                                   : "--render-benchmark=2");
                } else {
                    text.insert(text.end(),
                                {"--frame-scan",
                                 empty_values ? "" : "view.json",
                                 "--render-benchmark",
                                 empty_values ? "" : "2"});
                }
                std::vector<char*> arguments;
                for (auto& argument : text) {
                    arguments.push_back(argument.data());
                }
                try {
                    (void)Harness::ParseRuntimePathOptions(static_cast<int>(arguments.size()),
                                                           arguments.data());
                    FAIL() << "conflicting capture drivers admitted";
                } catch (const std::invalid_argument& error) {
                    EXPECT_NE(std::string(error.what()).find("multiple capture drivers"),
                              std::string::npos);
                }
                EXPECT_TRUE(std::filesystem::is_empty(directory));
            }
        }
    }
}

TEST(DiagnosticBundleWiring, EveryScenarioWriterUsesTheCompletedFrameAdapter) {
    const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT);
    const auto source = ReadFile(root / "src/luminumbra_client/core/ScenarioRunnerCapture.cpp");
    const auto header = ReadFile(root / "src/luminumbra_client/core/ScenarioRunnerImpl.h");
    // Each family must route every image, including secondary and motion images.
    const std::array<std::pair<std::string_view, std::size_t>, 18> families{
        {{"captureWindowModeStress", 1},
         {"captureLodSeamArrival", 1},
         {"captureLodGround", 1},
         {"captureWaterVisual", 2},
         {"captureMaterialVisual", 2},
         {"captureSkyboxVisual", 1},
         {"captureWeatherVisual", 2},
         {"captureLightningStrike", 2},
         {"captureCloudShadow", 2},
         {"captureParticleDeterminism", 1},
         {"captureAtmosMotion", 1},
         {"captureFoliageVisual", 1},
         {"capturePrecipitation", 2},
         {"captureTimeOfDaySweep", 2},
         {"capturePlayerView", 1},
         {"captureFarLodHorizon", 1},
         {"captureSkinnedMeshVisual", 1},
         {"captureCreatureSlice", 1}}};
    for (const auto& [family, expected] : families) {
        SCOPED_TRACE(family);
        const auto begin = source.find("void ScenarioRunnerImpl::" + std::string(family) + "(");
        ASSERT_NE(begin, std::string::npos);
        const auto end = source.find("\nvoid ScenarioRunnerImpl::", begin + 1);
        const auto body = source.substr(begin, end - begin);
        EXPECT_EQ(body.find("WritePixelBufferPpm("), std::string::npos);
        EXPECT_EQ(body.find("WriteBackbufferPpm("), std::string::npos);
        const std::regex writer(R"(writeScenario(Pixels|Backbuffer)\()");
        EXPECT_EQ(
            static_cast<std::size_t>(std::distance(
                std::sregex_iterator(body.begin(), body.end(), writer), std::sregex_iterator())),
            expected);
    }
    const auto showcase =
        source.substr(source.find("void ScenarioRunnerImpl::captureShowcaseVideo("));
    EXPECT_NE(showcase.find("writeScenarioPixels(scenario_config.artifact_dir / vname"),
              std::string::npos);
    const auto post_begin = source.find("void ScenarioRunnerImpl::onPostRenderCapture(");
    ASSERT_NE(post_begin, std::string::npos);
    const auto post_end = source.find("\nvoid ScenarioRunnerImpl::", post_begin + 1);
    const auto post = source.substr(post_begin, post_end - post_begin);
    EXPECT_NE(post.find("RenderPipeline::CaptureCleanup diagnostic_cleanup(renderPipeline);"),
              std::string::npos);
    EXPECT_NE(header.find("renderPipeline.with_diagnostic_capture("), std::string::npos);
    EXPECT_LT(header.find("scenarioCaptureReady(width, height)"),
              header.find("with_diagnostic_capture("));
    EXPECT_NE(post.find("scenarioCaptureReady(width, height)"), std::string::npos);
    EXPECT_LT(post.find("scenarioCaptureReady(width, height)"),
              post.find("++scenario_frame_count"));
    EXPECT_NE(source.find("input.simulation_tick = gameSession->GetSimulationTickCount()"),
              std::string::npos);
    EXPECT_NE(source.find("input.world_seed = gameSession->GetMetadata().seed"), std::string::npos);
    EXPECT_NE(source.find("gameSession->PresetContentHash()"), std::string::npos);
}

TEST(DiagnosticBundleWiring, CompletedFrameAdmissionAndRetentionPrecedeOutput) {
    const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT);
    const auto pipeline_header =
        ReadFile(root / "src/luminumbra_client/rendering/RenderPipeline.h");
    const auto pipeline = ReadFile(root / "src/luminumbra_client/rendering/RenderPipeline.cpp");
    const auto readback = ReadFile(root / "src/luminumbra_client/rendering/DiagnosticReadback.h");
    const auto runner = ReadFile(root / "src/luminumbra_client/core/ScenarioRunnerCapture.cpp");
    const auto runner_header = ReadFile(root / "src/luminumbra_client/core/ScenarioRunnerImpl.h");
    EXPECT_LT(pipeline_header.find("diagnostic_capture_refusal().empty() &&"),
              pipeline_header.find("WithCaptureManifest(path, observe(), write_capture)"));
    EXPECT_NE(readback.find("return scope_ ? scope_->complete() : identity_complete_;"),
              std::string::npos);
    const auto begin = pipeline.find("bool RenderPipeline::capture_diagnostics(");
    ASSERT_NE(begin, std::string::npos);
    const auto end = pipeline.find("\nvoid RenderPipeline::", begin);
    const auto body = pipeline.substr(begin, end - begin);
    EXPECT_EQ(body.find("std::move(m_diagnostic_capture)"), std::string::npos);
    EXPECT_NE(body.find("m_diagnostic_capture->finish("), std::string::npos);
    EXPECT_NE(runner.find("capture_extent_mismatch"), std::string::npos);
    EXPECT_LT(runner_header.find("scenarioCaptureReady(width, height)"),
              runner_header.find("renderPipeline.with_diagnostic_capture("));
    EXPECT_LT(runner.find("CapturePixelBytes(width, height, 3, bytes)"),
              runner.find("return writeScenarioCapture("));
}

TEST_F(DiagnosticBundleTest, RuntimeAdmissionAcceptsEnvironmentSweepDiagnostics) {
    const ScopedEnv diagnostics("LUMIN_CAPTURE_DIAGNOSTICS", nullptr);
    std::array<std::string, 2> text{"client", "--capture-diagnostics"};
    auto arguments = Arguments(text);
    const auto argc = static_cast<int>(arguments.size());
    for (const auto* value : {"1", "enabled"}) {
        const ScopedEnv sweep("LUMINUMBRA_VISUAL_SWEEP", value);
        const auto paths = Harness::ParseRuntimePathOptions(argc, arguments.data());
        const auto config = Harness::ParseRuntimeScenarioConfig(argc, arguments.data(), directory);
        EXPECT_TRUE(paths.diagnostics.enabled);
        EXPECT_FALSE(paths.diagnostics.probe.has_value());
        EXPECT_EQ(config.scenario, "world_visual_sweep");
        EXPECT_TRUE(config.world_visual_sweep());
        EXPECT_TRUE(config.auto_create_world);
        EXPECT_TRUE(config.auto_enter_world);
        EXPECT_EQ(config.timed_run_seconds, 60);
        // Exercise the parsed opt-in through the bundle consumer without GL.
        MemoryOutput output;
        ASSERT_TRUE(WriteDiagnosticBundle(paths.diagnostics, frame, draws, source, output));
        EXPECT_TRUE(output.published);
    }
}

TEST_F(DiagnosticBundleTest, RuntimeAdmissionKeepsExplicitScenarioPrecedence) {
    const ScopedEnv diagnostics("LUMIN_CAPTURE_DIAGNOSTICS", nullptr);
    const ScopedEnv sweep("LUMINUMBRA_VISUAL_SWEEP", "1");
    std::array<std::string, 2> baseline_text{"client", "--capture-diagnostics"};
    auto baseline_arguments = Arguments(baseline_text);
    ASSERT_TRUE(Harness::ParseRuntimePathOptions(static_cast<int>(baseline_arguments.size()),
                                                 baseline_arguments.data())
                    .diagnostics.enabled);
    for (const auto* scenario : {"weather_visual_smoke", "unknown"}) {
        for (const bool assigned : {false, true}) {
            std::array<std::string, 6> text{"client",
                                            "--capture-diagnostics",
                                            assigned ? std::string("--scenario=") + scenario
                                                     : "--scenario",
                                            assigned ? "" : scenario,
                                            "--save-root",
                                            (directory / "must-not-exist").string()};
            auto arguments = Arguments(text);
            const auto argc = static_cast<int>(arguments.size());
            if (std::string_view(scenario) == "unknown") {
                EXPECT_THROW(
                    (void)Harness::ParseRuntimeScenarioConfig(argc, arguments.data(), directory),
                    std::invalid_argument);
            } else {
                const auto config =
                    Harness::ParseRuntimeScenarioConfig(argc, arguments.data(), directory);
                EXPECT_EQ(config.scenario, scenario);
                EXPECT_FALSE(config.world_visual_sweep());
            }
            EXPECT_THROW(Harness::ParseRuntimePathOptions(argc, arguments.data()),
                         std::invalid_argument);
            EXPECT_FALSE(std::filesystem::exists(directory / "must-not-exist"));
        }
    }
}

TEST_F(DiagnosticBundleTest, RuntimeSweepEnvironmentWithoutDiagnosticsIsUnchanged) {
    const ScopedEnv diagnostics("LUMIN_CAPTURE_DIAGNOSTICS", nullptr);
    for (const auto* value :
         std::array<const char*, 7>{nullptr, "", "0", "00", "0enabled", "1", "enabled"}) {
        const ScopedEnv sweep("LUMINUMBRA_VISUAL_SWEEP", value);
        const bool selected = value != nullptr && value[0] != '\0' && value[0] != '0';
        for (const auto* scenario : {"", "--scenario=", "--scenario"}) {
            std::array<std::string, 2> text{"client", scenario};
            auto arguments = Arguments(text);
            const auto argc = scenario[0] == '\0' ? 1 : static_cast<int>(arguments.size());
            const auto paths = Harness::ParseRuntimePathOptions(argc, arguments.data());
            const auto config =
                Harness::ParseRuntimeScenarioConfig(argc, arguments.data(), directory);
            EXPECT_FALSE(paths.diagnostics.enabled);
            EXPECT_FALSE(paths.diagnostics.probe.has_value());
            EXPECT_EQ(config.scenario, selected ? "world_visual_sweep" : "");
            EXPECT_EQ(config.world_visual_sweep(), selected);
            EXPECT_EQ(config.auto_create_world, selected);
            EXPECT_EQ(config.auto_enter_world, selected);
            EXPECT_EQ(config.timed_run_seconds, selected ? 60 : 0);
            // The same selection must govern admission when diagnostics are requested.
            text[1] = "--capture-diagnostics";
            arguments = Arguments(text);
            if (selected) {
                EXPECT_TRUE(
                    Harness::ParseRuntimePathOptions(2, arguments.data()).diagnostics.enabled);
            } else {
                EXPECT_THROW(Harness::ParseRuntimePathOptions(2, arguments.data()),
                             std::invalid_argument);
            }
        }
    }
}

TEST_F(DiagnosticBundleTest, SourceReaderNormalizesOnlyCrLf) {
    const auto path = directory / "source.cpp";
    constexpr std::array<std::string_view, 7> inputs{"",
                                                     "one\ntwo\n",
                                                     "one\r\ntwo\r\n",
                                                     "one\rtwo\r",
                                                     "one\r\ntwo\nthree\r\n",
                                                     "\r\r\nlast\r",
                                                     "no terminator"};
    constexpr std::array<std::string_view, 7> expected{"",
                                                       "one\ntwo\n",
                                                       "one\ntwo\n",
                                                       "one\rtwo\r",
                                                       "one\ntwo\nthree\n",
                                                       "\r\nlast\r",
                                                       "no terminator"};
    for (std::size_t index = 0; index < inputs.size(); ++index) {
        SCOPED_TRACE(index);
        {
            std::ofstream output(path, std::ios::binary);
            output << inputs[index];
            output.close();
            ASSERT_TRUE(output.good());
        }
        EXPECT_EQ(ReadFile(path), inputs[index]);
        EXPECT_EQ(ReadSourceFile(path), expected[index]);
    }
    EXPECT_TRUE(std::filesystem::remove_all(directory));
    EXPECT_TRUE(ReadSourceFile(path).empty());
}

TEST(DiagnosticBundleWiring, SharedAdapterOwnsEveryAdmittedCapturePath) {
    const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT);
    const auto pipeline =
        ReadSourceFile(root / "src/luminumbra_client/rendering/RenderPipeline.cpp");
    const auto main = ReadSourceFile(root / "src/luminumbra_client/main_client.cpp");
    const auto sweep =
        ReadSourceFile(root / "src/luminumbra_client/core/scenarios/WorldVisualSweep.cpp");
    const auto hooks =
        ReadSourceFile(root / "src/luminumbra_client/core/ScenarioRunnerCapture.cpp");
    EXPECT_NE(pipeline.find("DiagnosticFrameCapture::Admitted"), std::string::npos);
    EXPECT_NE(pipeline.find("scope->unsupported(\"later_deferred_contributors\")"),
              std::string::npos);
    EXPECT_NE(pipeline.find("scope->unsupported(\"forward_contributors\")"), std::string::npos);
    EXPECT_NE(pipeline.find("!m_glass_pane_items.empty()"), std::string::npos);
    EXPECT_NE(pipeline.find("m_capture_waterfall_geometry)"), std::string::npos);
    EXPECT_NE(pipeline.find("m_capture_waterfall_geometry = "
                            "!m_waterfall_pass->waterfall_sites(world).empty()"),
              std::string::npos);
    EXPECT_NE(pipeline.find(
                  "m_diagnostic_capture->finish(capture, m_capture_diagnostics, frame, gbuffer())"),
              std::string::npos);
    EXPECT_NE(main.find("renderPipeline.set_capture_diagnostics(path_options.diagnostics)"),
              std::string::npos);
    EXPECT_NE(main.find("capture_finished = renderPipeline.capture_diagnostics(image)"),
              std::string::npos);
    EXPECT_NE(main.find("destination_reservation(renderPipeline, screenshot, screenshot_sidecars)"),
              std::string::npos);
    EXPECT_NE(sweep.find("pipeline->with_diagnostic_capture("), std::string::npos);
    EXPECT_NE(sweep.find("pipeline->end_diagnostic_capture()"), std::string::npos);
    EXPECT_NE(hooks.find("renderPipeline.end_diagnostic_capture()"), std::string::npos);
    const auto header = ReadSourceFile(root / "src/luminumbra_client/rendering/RenderPipeline.h");
    EXPECT_NE(header.find("const bool has_sheets = !geometry.sites.empty()"), std::string::npos);
    EXPECT_NE(header.find("m_capture_waterfall_geometry = has_sheets"), std::string::npos);
    EXPECT_NE(
        header.find("if (!m_capture_diagnostics.enabled) {\n            return write_capture();"),
        std::string::npos);
    EXPECT_EQ(pipeline.find("ReadEnvironment(\"LUMIN_CAPTURE_DIAGNOSTICS\")"), std::string::npos);
}

TEST(DiagnosticBundleWiring, DestinationAdmissionPrecedesEveryCaptureWriter) {
    const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT);
    const auto header = ReadSourceFile(root / "src/luminumbra_client/rendering/RenderPipeline.h");
    const auto pipeline =
        ReadSourceFile(root / "src/luminumbra_client/rendering/RenderPipeline.cpp");
    const auto main = ReadSourceFile(root / "src/luminumbra_client/main_client.cpp");
    const auto readback =
        ReadSourceFile(root / "src/luminumbra_client/rendering/DiagnosticReadback.h");
    EXPECT_NE(header.find("reservation.acquired() && diagnostic_capture_ready() &&"),
              std::string::npos);
    EXPECT_LT(header.find("reservation.acquired() && diagnostic_capture_ready() &&"),
              header.find("WithCaptureManifest(path, observe(), write_capture)"));
    EXPECT_NE(pipeline.find("return DiagnosticCaptureDestinationAvailable(capture, "
                            "m_capture_diagnostics, false, sidecars);"),
              std::string::npos);
    const std::regex scan_writer(
        R"(destination_available =\s*destination_reservation.acquired\(\);\s*bool capture_finished =\s*destination_available &&\s*renderPipeline.diagnostic_capture_ready\(\) &&\s*Luminumbra::Rendering::WithCaptureManifest\()");
    EXPECT_TRUE(std::regex_search(main, scan_writer));
    const std::regex scan_refusal(
        R"(if \(!destination_available\) \{\s*exit_code = 2;\s*LUMINUMBRA_CORE_ERROR\(\s*"Frame-scan destination occupied or inaccessible: \{\}",\s*diagnostic_image.string\(\)\);\s*\} else if \(!capture_finished\)\s*capture_failure)");
    const std::regex benchmark_refusal(
        R"(if \(!destination_available\) \{\s*exit_code = 2;\s*LUMINUMBRA_CORE_ERROR\("Benchmark capture destination occupied or inaccessible: \{\}",\s*screenshot.string\(\)\);\s*\} else if \(!screenshot_complete\)\s*capture_failure)");
    EXPECT_TRUE(std::regex_search(main, scan_refusal));
    EXPECT_TRUE(std::regex_search(main, benchmark_refusal));
    const std::regex benchmark_disabled(
        R"(if \(!renderPipeline.capture_diagnostics_enabled\(\)\) \{\s*screenshot_complete = write_screenshot\(\);\s*\} else \{\s*screenshot_complete =\s*renderPipeline.diagnostic_capture_ready\(\) &&)");
    EXPECT_TRUE(std::regex_search(main, benchmark_disabled));
    EXPECT_NE(readback.find("if (!vacant(capture) || !vacant(manifest))"), std::string::npos);
    EXPECT_NE(readback.find("std::filesystem::symlink_status(path, error)"), std::string::npos);
    EXPECT_NE(readback.find("status.type() == std::filesystem::file_type::not_found"),
              std::string::npos);
    EXPECT_NE(readback.find("if (!vacant(member))"), std::string::npos);
    EXPECT_NE(readback.find("if (!vacant(probe))"), std::string::npos);
    for (const auto* suffix : {".albedo.pfm",
                               ".normal.pfm",
                               ".depth.pfm",
                               ".material.pfm",
                               ".ids.bin",
                               ".draws.json",
                               ".diagnostics.json",
                               ".diagnostics.json.pending",
                               ".probe-",
                               ".tmp"}) {
        EXPECT_NE(readback.find(suffix), std::string::npos) << suffix;
    }
}

TEST(DiagnosticBundleWiring, ReservationOwnsAdmissionBeforeEveryPayload) {
    const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT);
    const auto pipeline =
        ReadSourceFile(root / "src/luminumbra_client/rendering/RenderPipeline.cpp");
    const auto header = ReadSourceFile(root / "src/luminumbra_client/rendering/RenderPipeline.h");
    const auto main = ReadSourceFile(root / "src/luminumbra_client/main_client.cpp");
    const auto sweep =
        ReadSourceFile(root / "src/luminumbra_client/core/scenarios/WorldVisualSweep.cpp");
    const auto artifacts =
        ReadSourceFile(root / "src/luminumbra_common/persistence/CreatedWorldArtifacts.h");
    EXPECT_NE(pipeline.find("pending->journal.write_file(marker, \"\");"), std::string::npos);
    EXPECT_NE(pipeline.find("marker += \".lck\";"), std::string::npos);
    EXPECT_NE(pipeline.find("std::filesystem::create_directories(parent, error);"),
              std::string::npos);
    EXPECT_LT(pipeline.find("std::filesystem::create_directories(parent, error);"),
              pipeline.find("pending->journal.bind_existing_root(parent);"));
    EXPECT_LT(pipeline.find("pending->journal.write_file(marker, \"\");"),
              pipeline.find("if (DiagnosticCaptureDestinationAvailable(\n"));
    EXPECT_NE(pipeline.find("(void)journal.rollback();"), std::string::npos);
    EXPECT_NE(artifacts.find("CREATE_NEW,"), std::string::npos);
    EXPECT_NE(artifacts.find("std::fopen(path.c_str(), \"wbx\")"), std::string::npos);
    EXPECT_LT(header.find("const CaptureDestinationReservation reservation(*this, path);"),
              header.find("WithCaptureManifest(path, observe(), write_capture)"));
    EXPECT_NE(main.find("renderPipeline, diagnostic_image, frame_scan_sidecars);"),
              std::string::npos);
    EXPECT_NE(main.find("destination_reservation(renderPipeline, screenshot, screenshot_sidecars)"),
              std::string::npos);
    EXPECT_NE(sweep.find("write_water_mask();"), std::string::npos);
    EXPECT_LT(sweep.find("cell.produced = pipeline->with_diagnostic_capture("),
              sweep.find("write_water_mask();"));
}

TEST(DiagnosticBundleWiring, DiagnosticRefusalCannotLeaveACompleteManifest) {
    const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT);
    const auto pipeline =
        ReadSourceFile(root / "src/luminumbra_client/rendering/RenderPipeline.cpp");
    const auto header = ReadSourceFile(root / "src/luminumbra_client/rendering/RenderPipeline.h");
    const auto main = ReadSourceFile(root / "src/luminumbra_client/main_client.cpp");
    EXPECT_NE(header.find("reservation.acquired() && diagnostic_capture_ready() &&"),
              std::string::npos);
    EXPECT_NE(main.find("renderPipeline.diagnostic_capture_ready() &&"), std::string::npos);
    EXPECT_NE(pipeline.find("manifest_rollback.emplace(capture);"), std::string::npos);
    EXPECT_LT(pipeline.find("manifest_rollback.emplace(capture);"),
              pipeline.find("m_diagnostic_capture->finish(capture, m_capture_diagnostics"));
    // A failed rollback acquisition retracts the already published manifest.
    EXPECT_LT(pipeline.find("manifest_rollback.emplace(capture);"),
              pipeline.find("RetractPublishedCaptureManifest(capture);"));
    EXPECT_NE(pipeline.find("journal_.record_staged_file(manifest, file);"), std::string::npos);
    EXPECT_NE(pipeline.find("(void)journal_.rollback();"), std::string::npos);
    EXPECT_NE(pipeline.find("if (captured) {\n            manifest_rollback->preserve();"),
              std::string::npos);
}

TEST(DiagnosticBundleWiring, CaptureSidecarsAreAdmittedAndReservedWithTheirImage) {
    const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT);
    const auto main = ReadSourceFile(root / "src/luminumbra_client/main_client.cpp");
    const auto readback =
        ReadSourceFile(root / "src/luminumbra_client/rendering/DiagnosticReadback.h");
    // One naming helper owns each sidecar, so admission and the writers cannot drift.
    EXPECT_EQ(main.find(".health.json"), std::string::npos);
    EXPECT_EQ(main.find("render_benchmark_screenshot + \".json\""), std::string::npos);
    EXPECT_NE(main.find("Luminumbra::Rendering::FrameScanHealthPath("), std::string::npos);
    // The frame-scan reservation names the scan report and health sidecars before
    // the manifest-wrapped writer runs.
    const std::regex scan_admission(
        R"(frame_scan_sidecars =[\s\S]*?destination_reservation\(\s*renderPipeline, diagnostic_image, frame_scan_sidecars\);[\s\S]*?WithCaptureManifest\(\s*std::filesystem::path\(g_app.capture.frame_scan_path\))");
    EXPECT_TRUE(std::regex_search(main, scan_admission));
    EXPECT_NE(main.find("diagnostic_failure_sidecars = "
                        "Luminumbra::Rendering::FrameScanCaptureSidecars(report);"),
              std::string::npos);
    EXPECT_NE(main.find("diagnostic_failure_sidecars = {report};"), std::string::npos);
    EXPECT_NE(main.find("const std::vector<std::filesystem::path> screenshot_sidecars{"),
              std::string::npos);
    // Admission checks every sidecar after the fixed bundle names and the probe.
    EXPECT_LT(readback.find("for (const auto& sidecar : sidecars) {"),
              readback.find("inline bool DiagnosticReadbackBudget("));
    EXPECT_NE(readback.find("if (sidecar.empty() || !vacant(sidecar)) {"), std::string::npos);
}

TEST(DiagnosticBundleWiring, FailureReportsReserveDiagnosticDestinations) {
    const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT);
    const auto main = ReadSourceFile(root / "src/luminumbra_client/main_client.cpp");
    EXPECT_NE(main.find("const auto write_capture_failure_report ="), std::string::npos);
    EXPECT_NE(
        main.find("if (!renderPipeline.capture_diagnostics_enabled() || destination_reserved)"),
        std::string::npos);
    EXPECT_NE(main.find("renderPipeline, diagnostic_failure_image, diagnostic_failure_sidecars);"),
              std::string::npos);
    EXPECT_NE(main.find("return reservation.acquired() && write_report();"), std::string::npos);
    const std::regex failure_guarded(
        R"(const auto capture_failure =[\s\S]*?if \(!write_capture_failure_report\(\s*report,\s*\[&\] \{\s*if \(!Luminumbra::Rendering::WriteCaptureText\(report, failure.dump\(2\))");
    const std::regex settling_guarded(
        R"(if \(!report.empty\(\)\) \{\s*if \(!write_capture_failure_report\(report, \[&\] \{\s*return Luminumbra::Rendering::WriteCaptureText\(report,\s*failure.dump\(2\))");
    EXPECT_TRUE(std::regex_search(main, failure_guarded));
    EXPECT_TRUE(std::regex_search(main, settling_guarded));
    const std::regex scan_owned(
        R"(capture_failure\(g_app.capture.frame_scan_path,\s*"frame_capture_incomplete",\s*true\);)");
    const std::regex benchmark_owned(
        R"(capture_failure\(Luminumbra::Rendering::BenchmarkScreenshotFailureReport\(\s*g_app.capture.render_benchmark_screenshot\),\s*"benchmark_screenshot_incomplete",\s*true\);)");
    EXPECT_TRUE(std::regex_search(main, scan_owned));
    EXPECT_TRUE(std::regex_search(main, benchmark_owned));
}

TEST(DiagnosticBundleWiring, BenchmarkArmsOnlyTheUnmeasuredCaptureFrame) {
    const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT);
    const auto main = ReadSourceFile(root / "src/luminumbra_client/main_client.cpp");
    const auto pipeline =
        ReadSourceFile(root / "src/luminumbra_client/rendering/RenderPipeline.cpp");
    const std::regex startup(
        R"(renderPipeline.set_capture_diagnostics\(path_options.diagnostics\);\s*renderPipeline.set_diagnostic_capture_armed\(g_app.capture.render_benchmark_path.empty\(\)\);)");
    const std::regex capture_frame(
        R"(renderPipeline.set_diagnostic_capture_armed\(\s*!g_rb_active \|\|\s*g_app.benchmark.measuredFrames == g_app.capture.render_benchmark_frames\);)");
    EXPECT_TRUE(std::regex_search(main, startup));
    std::smatch armed;
    ASSERT_TRUE(std::regex_search(main, armed, capture_frame));
    // The capture frame is drawn next, and nothing changes the arming in between.
    const auto after = static_cast<std::size_t>(armed.position() + armed.length());
    const auto draw = main.find("renderPipeline.render_frame(", after);
    ASSERT_NE(draw, std::string::npos);
    EXPECT_GT(main.find("set_diagnostic_capture_armed(", after), draw);
    EXPECT_NE(pipeline.find("m_capture_diagnostics.enabled && m_diagnostic_capture_armed &&"),
              std::string::npos);
}

TEST(DiagnosticBundleWiring, ParityRefusalPrecedesPathOutput) {
    const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT);
    const auto config =
        ReadSourceFile(root / "src/luminumbra_client/core/RuntimeScenarioConfig.cpp");
    const auto main = ReadSourceFile(root / "src/luminumbra_client/main_client.cpp");
    EXPECT_NE(
        config.find(
            "for (const auto* parity : {\"--render-parity-frame\", \"--upscale-seam-parity\"})"),
        std::string::npos);
    EXPECT_NE(config.find("if (!GetCommandLineOption(argc, argv, parity, \"\").empty())"),
              std::string::npos);
    EXPECT_NE(
        config.find(
            "throw std::invalid_argument(std::string(\"capture diagnostics refuse \") + parity +"),
        std::string::npos);
    EXPECT_LT(config.find("capture diagnostics refuse"),
              config.find("options.diagnostics = diagnostics;"));
    EXPECT_NE(main.find("path_options = ParseRuntimePathOptions(argc, argv);"), std::string::npos);
    EXPECT_NE(main.find("catch (const std::exception& error)"), std::string::npos);
}

TEST_F(DiagnosticBundleTest, RuntimeAdmissionRefusesRedispatchParityBeforeOutput) {
    for (const auto* parity : {"--render-parity-frame", "--upscale-seam-parity"}) {
        std::array<std::string, 7> text{"client",
                                        "--capture-diagnostics",
                                        "--frame-scan=view.json",
                                        parity,
                                        (directory / "parity").string(),
                                        "--save-root",
                                        (directory / "must-not-exist").string()};
        std::array<char*, 7> arguments{};
        for (std::size_t i = 0; i < text.size(); ++i) {
            arguments[i] = text[i].data();
        }
        try {
            (void)Luminumbra::Client::ScenarioHarness::ParseRuntimePathOptions(
                static_cast<int>(arguments.size()), arguments.data());
            FAIL() << "diagnostics admitted redispatch parity";
        } catch (const std::invalid_argument& error) {
            EXPECT_NE(std::string(error.what()).find(parity), std::string::npos);
        }
        EXPECT_TRUE(std::filesystem::is_empty(directory));
    }
}

TEST_F(DiagnosticBundleTest, StreamsTopFirstIdsAndSamePixelAovsAndProbe) {
    MemoryOutput output;
    ASSERT_TRUE(write(output));
    ASSERT_TRUE(output.published);
    ASSERT_EQ(output.payloads.size(), 8U);
    EXPECT_EQ(source.reads, 10);
    EXPECT_EQ(output.names,
              (std::vector<std::string>{"view.png.albedo.pfm",
                                        "view.png.normal.pfm",
                                        "view.png.depth.pfm",
                                        "view.png.material.pfm",
                                        "view.png.ids.bin",
                                        "view.png.draws.json",
                                        "view.png.probe-1-0.json",
                                        "view.png.diagnostics.json"}));
    const std::array<std::size_t, 4> top_first{2, 3, 0, 1};
    for (std::size_t pixel = 0; pixel < 4; ++pixel) {
        for (std::size_t channel = 0; channel < 4; ++channel) {
            EXPECT_EQ(Word(output.payloads[4], 16 + pixel * 16 + channel * 4),
                      source.identities[top_first[pixel]][channel]);
        }
    }
    for (std::size_t plane = 0; plane < 4; ++plane) {
        const std::size_t channels = plane < 2 ? 3 : 1;
        const auto header = output.payloads[plane].find("-1.0\n") + 5;
        for (std::size_t pixel = 0; pixel < 4; ++pixel) {
            for (std::size_t channel = 0; channel < channels; ++channel) {
                // PFM returns to bottom-first wire order after normalization.
                EXPECT_EQ(std::bit_cast<float>(Word(output.payloads[plane],
                                                    header + (pixel * channels + channel) * 4)),
                          static_cast<float>(pixel * 10 + channel));
            }
        }
    }
    const auto probe = nlohmann::json::parse(output.payloads[6]);
    EXPECT_EQ(probe.at("id"), source.identities[3]);
    EXPECT_EQ(probe.at("albedo_linear"), (std::array<float, 3>{30, 31, 32}));
    EXPECT_EQ(probe.at("normal_view"), (std::array<float, 3>{30, 31, 32}));
    EXPECT_EQ(probe.at("depth_hardware"), 30);
    EXPECT_EQ(probe.at("material"), 30);
    const auto metadata = nlohmann::json::parse(output.payloads.back());
    EXPECT_EQ(metadata.at("frame"), 42);
    EXPECT_EQ(metadata.at("capture_manifest"), "view.manifest.json");
    EXPECT_EQ(metadata.at("surface"), "deferred_only");
    EXPECT_TRUE(metadata.at("camera").at("reversed_z").get<bool>());
    EXPECT_TRUE(metadata.at("unsupported_producers").empty());
    EXPECT_EQ(metadata.at("files"), output.names);
}

TEST_F(DiagnosticBundleTest, RefusesInvalidFrameAndBudgetBeforeReadbackOrReservation) {
    const auto original = frame;
    for (int variant = 0; variant < 10; ++variant) {
        frame = original;
        switch (variant) {
            case 0:
                frame.extent.width = 0;
                break;
            case 1:
                frame.extent = {16384, 16384};
                break;
            case 2:
                frame.staging_bytes = std::numeric_limits<std::size_t>::max();
                break;
            case 3:
                frame.staging_bytes = 512U * 1024U * 1024U;
                break;
            case 4:
                frame.identity_complete = false;
                break;
            case 5:
                frame.capture_filename = "../escape.png";
                break;
            case 6:
                frame.manifest_filename = "C:escape";
                break;
            case 7:
                frame.view[0] = std::numeric_limits<float>::infinity();
                break;
            case 8:
                frame.extent.width = 1;
                break;
            case 9:
                frame.manifest_filename = "view.png.ids.bin";
                break;
        }
        MemoryOutput output;
        EXPECT_FALSE(write(output)) << variant;
        EXPECT_EQ(source.reads, 0) << variant;
        EXPECT_EQ(output.reservations, 0) << variant;
    }
}

TEST_F(DiagnosticBundleTest, ExactStagingBoundaryIsCheckedBeforeAnyImageStorage) {
    constexpr std::size_t overhead = 64U * 1024U * 1024U + 4096U;
    frame.staging_bytes = 512U * 1024U * 1024U - overhead - 4U * sizeof(DiagnosticId);
    MemoryOutput accepted;
    ASSERT_TRUE(write(accepted));
    ++frame.staging_bytes;
    source.reads = 0;
    MemoryOutput refused;
    EXPECT_FALSE(write(refused));
    EXPECT_EQ(source.reads, 0);
    EXPECT_EQ(refused.reservations, 0);
}

TEST_F(DiagnosticBundleTest, InvalidNamesRefuseBeforeReadbackAndBoundedUtf8NamesSerialize) {
    const auto original = frame;
    const std::array<std::string, 10> invalid{"",
                                              ".",
                                              "..",
                                              "../view.png",
                                              "dir\\view.png",
                                              "C:view.png",
                                              std::string("view\0.png", 9),
                                              std::string("view\x7f.png"),
                                              std::string(1025, 'x'),
                                              std::string(1, static_cast<char>(0xff))};
    for (const auto& name : invalid) {
        for (const bool manifest : {false, true}) {
            frame = original;
            if (manifest) {
                frame.manifest_filename = name;
            } else {
                frame.capture_filename = name;
            }
            MemoryOutput output;
            EXPECT_FALSE(write(output));
            EXPECT_EQ(source.reads, 0);
            EXPECT_EQ(output.reservations, 0);
        }
    }
    frame = original;
    frame.capture_filename = "vue-\xc3\xa9.png";
    MemoryOutput utf8;
    ASSERT_TRUE(write(utf8));
    EXPECT_EQ(utf8.names.front(), "vue-\xc3\xa9.png.albedo.pfm");
    frame.capture_filename.assign(1024, 'x');
    MemoryOutput bounded;
    EXPECT_TRUE(write(bounded));
}

TEST_F(DiagnosticBundleTest, InvalidMaterialsAndUnresolvedOrMismatchedIdsRefuseBeforeOutput) {
    const auto original = source.identities;
    for (int variant = 0; variant < 5; ++variant) {
        source.identities = original;
        source.invalid_material = variant == 0;
        switch (variant) {
            case 1:
                source.identities[0][0] = 99;
                break;
            case 2:
                source.identities[0][1] = 2;
                break;
            case 3:
                source.identities[0][3] = 0x10000;
                break;
            case 4:
                source.identities[0][2] = 255;
                break;
            default:
                break;
        }
        MemoryOutput output;
        EXPECT_FALSE(write(output)) << variant;
        EXPECT_EQ(output.reservations, 0) << variant;
    }
}

TEST_F(DiagnosticBundleTest, ShortIdsRefuseBeforeReservationAndLastMaterialFailureRollsBack) {
    source.short_ids = true;
    MemoryOutput short_plane;
    EXPECT_FALSE(write(short_plane));
    EXPECT_EQ(source.reads, 5);
    EXPECT_EQ(short_plane.reservations, 0);
    EXPECT_FALSE(short_plane.published);
    EXPECT_TRUE(short_plane.payloads.empty());

    source.short_ids = false;
    source.reads = 0;
    source.fail_read = 9; // Material, after three closed files on the second pass.
    MemoryOutput last_aov;
    EXPECT_FALSE(write(last_aov));
    EXPECT_EQ(source.reads, 9);
    EXPECT_EQ(last_aov.reservations, 1);
    EXPECT_EQ(last_aov.rollbacks, 1);
    EXPECT_FALSE(last_aov.published);
    EXPECT_TRUE(last_aov.payloads.empty());
}

TEST_F(DiagnosticBundleTest, EveryReadAndIoFailureLeavesNoPublishedBundle) {
    for (int read = 1; read <= 10; ++read) {
        source.reads = 0;
        source.fail_read = read;
        MemoryOutput output;
        EXPECT_FALSE(write(output)) << read;
        EXPECT_FALSE(output.published) << read;
        EXPECT_TRUE(output.payloads.empty()) << read;
    }
    source.fail_read = 0;
    for (const auto failure : {MemoryOutput::Failure::Reserve,
                               MemoryOutput::Failure::Open,
                               MemoryOutput::Failure::Write,
                               MemoryOutput::Failure::Flush,
                               MemoryOutput::Failure::Close,
                               MemoryOutput::Failure::Commit,
                               MemoryOutput::Failure::Exception}) {
        for (std::size_t index = 0; index < 8; ++index) {
            MemoryOutput output;
            output.failure = failure;
            output.fail_index = index;
            EXPECT_FALSE(write(output)) << static_cast<int>(failure) << ':' << index;
            EXPECT_FALSE(output.published);
            EXPECT_TRUE(output.payloads.empty());
        }
    }
    source.throw_read = true;
    MemoryOutput output;
    EXPECT_FALSE(write(output));
    EXPECT_FALSE(output.published);
}

TEST_F(DiagnosticBundleTest, ForwardIdentitiesCannotDescribeTheDeferredSurface) {
    draws.clear();
    DiagnosticId forward{};
    ASSERT_TRUE(draws.submit({.mesh_path = "res/meshes/rock.lmesh",
                              .shader_variant = "forward",
                              .chunk = {},
                              .lod = 0,
                              .ownership = DiagnosticOwnership::Live,
                              .pass = DiagnosticPass::Forward,
                              .provenance = DiagnosticProvenance::Mesh},
                             forward));
    source.identities.fill(forward);
    MemoryOutput output;
    EXPECT_FALSE(write(output));
    EXPECT_EQ(output.reservations, 0);
}

TEST_F(DiagnosticBundleTest, ExplicitUnsupportedDeferredRecordsRefuseBeforeReadback) {
    DiagnosticId unsupported{};
    ASSERT_TRUE(draws.submit({.mesh_path = "",
                              .shader_variant = "deferred_producer",
                              .chunk = {},
                              .lod = 0,
                              .ownership = DiagnosticOwnership::Live,
                              .pass = DiagnosticPass::GBuffer,
                              .provenance = DiagnosticProvenance::Unsupported},
                             unsupported));
    MemoryOutput output;
    EXPECT_FALSE(write(output));
    EXPECT_EQ(source.reads, 0);
    EXPECT_EQ(output.reservations, 0);
}

TEST_F(DiagnosticBundleTest, FilesystemPublicationIsFreshAndCompletionIsLast) {
    create_completed_capture();
    ASSERT_TRUE(write_files());
    const auto complete = directory / "view.png.diagnostics.json";
    const auto metadata = ReadFile(complete);
    EXPECT_EQ(nlohmann::json::parse(metadata).at("status"), "complete");
    EXPECT_FALSE(std::filesystem::exists(directory / "view.png.diagnostics.json.pending"));
    EXPECT_FALSE(write_files());
    EXPECT_EQ(ReadFile(complete), metadata);
    EXPECT_EQ(std::distance(std::filesystem::directory_iterator(directory),
                            std::filesystem::directory_iterator()),
              10);
}

TEST_F(DiagnosticBundleTest, ExistingPayloadAndStagingRefuseWithoutChangingAnyFiles) {
    create_completed_capture();
    for (const auto* suffix : {".albedo.pfm",
                               ".normal.pfm",
                               ".depth.pfm",
                               ".material.pfm",
                               ".ids.bin",
                               ".draws.json",
                               ".probe-1-0.json",
                               ".diagnostics.json",
                               ".diagnostics.json.pending"}) {
        const auto existing = directory / (std::string("view.png") + suffix);
        {
            std::ofstream file(existing);
            file << "original";
        }
        EXPECT_FALSE(write_files()) << suffix;
        EXPECT_EQ(ReadFile(existing), "original") << suffix;
        EXPECT_EQ(std::distance(std::filesystem::directory_iterator(directory),
                                std::filesystem::directory_iterator()),
                  3)
            << suffix;
        std::filesystem::remove(existing);
    }
}

TEST_F(DiagnosticBundleTest, FilesystemReadFailureRollsBackOnlyOwnedArtifacts) {
    create_completed_capture();
    source.fail_read = 8;
    const auto unrelated = directory / "keep.txt";
    {
        std::ofstream file(unrelated);
        file << "keep";
    }
    EXPECT_FALSE(write_files());
    EXPECT_FALSE(std::filesystem::exists(directory / "view.png.diagnostics.json"));
    EXPECT_EQ(ReadFile(unrelated), "keep");
    EXPECT_EQ(std::distance(std::filesystem::directory_iterator(directory),
                            std::filesystem::directory_iterator()),
              3);
}

TEST_F(DiagnosticBundleTest, MissingPartialOrMismatchedManifestRefusesBeforeReadback) {
    EXPECT_FALSE(write_files());
    EXPECT_EQ(source.reads, 0);
    create_completed_capture();
    const auto original = ReadFile(directory / frame.manifest_filename);
    for (int variant = 0; variant < 7; ++variant) {
        auto document = nlohmann::json::parse(original);
        switch (variant) {
            case 0:
                document["status"] = "incomplete";
                break;
            case 1:
                document["resolution"]["width"] = 3;
                break;
            case 2:
                document["camera"]["view"][0] = 1;
                break;
            case 3:
                document.erase("camera");
                break;
            case 4:
                document["schema"] = 2;
                break;
            default:
                break;
        }
        {
            std::ofstream manifest(directory / frame.manifest_filename, std::ios::binary);
            if (variant == 5) {
                manifest << "{partial";
            } else if (variant == 6) {
                manifest << std::string(1024U * 1024U + 1U, ' ');
            } else {
                manifest << document;
            }
        }
        EXPECT_FALSE(write_files()) << variant;
        EXPECT_EQ(source.reads, 0) << variant;
        EXPECT_FALSE(std::filesystem::exists(directory / "view.png.diagnostics.json"));
    }
    { std::ofstream image(directory / frame.capture_filename, std::ios::binary); }
    EXPECT_FALSE(write_files());
    EXPECT_EQ(source.reads, 0);
}

TEST_F(DiagnosticBundleTest, CaptureAndManifestWrongTypesOrLinksNeverAuthorizeReadback) {
    create_completed_capture();
    for (const auto& filename : {frame.capture_filename, frame.manifest_filename}) {
        const auto input = directory / filename;
        auto retained = input;
        retained += ".retained";
        std::filesystem::rename(input, retained);
        std::filesystem::create_directory(input);
        EXPECT_FALSE(write_files());
        EXPECT_EQ(source.reads, 0);
        std::filesystem::remove(input);
        std::error_code error;
        std::filesystem::create_symlink(retained, input, error);
        // Denied symlink creation also leaves a missing input and must refuse;
        // neither platform branch skips its admission assertions.
        EXPECT_FALSE(write_files());
        EXPECT_EQ(source.reads, 0);
        EXPECT_FALSE(std::filesystem::exists(directory / "view.png.diagnostics.json"));
        if (!error) {
            EXPECT_TRUE(std::filesystem::is_symlink(input));
            std::filesystem::remove(input);
        } else {
            EXPECT_FALSE(std::filesystem::exists(input));
        }
        std::filesystem::rename(retained, input);
    }
}

class ReplacingSource : public FrameSource {
public:
    std::filesystem::path payload;
    bool read_aov(DiagnosticAov aov, std::span<float> samples) override {
        if (reads == 6) {
            // Rename the closed payload away, preserving its original identity;
            // the newly created occupant must never be claimed by rollback.
            auto retired = payload;
            retired += ".retired";
            std::filesystem::rename(payload, retired);
            std::ofstream replacement(payload, std::ios::binary);
            replacement << "replacement";
            return false;
        }
        return FrameSource::read_aov(aov, samples);
    }
};

TEST_F(DiagnosticBundleTest, RollbackPreservesAReplacementInsteadOfRemovingByName) {
    create_completed_capture();
    ReplacingSource replacement;
    replacement.identities = source.identities;
    replacement.payload = directory / "view.png.albedo.pfm";
    EXPECT_FALSE(WriteDiagnosticBundle(
        directory / frame.capture_filename, options, frame, draws, replacement));
    EXPECT_EQ(ReadFile(replacement.payload), "replacement");
    EXPECT_TRUE(std::filesystem::exists(directory / "view.png.albedo.pfm.retired"));
    EXPECT_FALSE(std::filesystem::exists(directory / "view.png.diagnostics.json"));
}

TEST_F(DiagnosticBundleTest, UnsupportedCoverageUsesOnlyExplicitSubmissionRecords) {
    DiagnosticId unsupported{};
    ASSERT_TRUE(draws.submit({.mesh_path = "",
                              .shader_variant = "forward_contributor",
                              .chunk = {},
                              .lod = 0,
                              .ownership = DiagnosticOwnership::Live,
                              .pass = DiagnosticPass::Forward,
                              .provenance = DiagnosticProvenance::Unsupported},
                             unsupported));
    MemoryOutput output;
    ASSERT_TRUE(write(output));
    const auto metadata = nlohmann::json::parse(output.payloads.back());
    EXPECT_FALSE(metadata.at("coverage_complete").get<bool>());
    ASSERT_EQ(metadata.at("unsupported_producers").size(), 1U);
    EXPECT_EQ(metadata.at("unsupported_producers")[0].at("shader_variant"), "forward_contributor");
    EXPECT_EQ(metadata.at("unsupported_producers")[0].at("id"), unsupported[0]);
}

TEST_F(DiagnosticBundleTest, OffIsNoOpEvenWithInvalidInputsAndFailingTransports) {
    options.enabled = false;
    frame = {};
    source.throw_read = true;
    MemoryOutput output;
    output.failure = MemoryOutput::Failure::Exception;
    EXPECT_TRUE(write(output));
    EXPECT_EQ(source.reads, 0);
    EXPECT_EQ(output.reservations, 0);
    EXPECT_EQ(output.rollbacks, 0);
    EXPECT_TRUE(WriteDiagnosticBundle({}, options, frame, draws, source));
    EXPECT_TRUE(std::filesystem::is_empty(directory));
}

TEST_F(DiagnosticBundleTest, OptionalProbeAndBackgroundAndMissingDestination) {
    options.probe.reset();
    source.identities.fill({});
    draws.clear();
    MemoryOutput output;
    ASSERT_TRUE(write(output));
    EXPECT_EQ(output.payloads.size(), 7U);
    EXPECT_EQ(output.names.back(), "view.png.diagnostics.json");
    EXPECT_FALSE(
        WriteDiagnosticBundle(directory / "missing" / "view.png", options, frame, draws, source));
    EXPECT_FALSE(std::filesystem::exists(directory / "missing"));
    EXPECT_FALSE(WriteDiagnosticBundle(directory / "other.png", options, frame, draws, source));
    EXPECT_TRUE(std::filesystem::is_empty(directory));
}
} // namespace
