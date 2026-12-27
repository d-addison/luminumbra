#include "../support/ActiveRegionAcceptanceWorld.h"
#include "core/EngineVersion.h"
#include "core/Environment.h"
#include "core/ModuleRegistry.h"
#include "core/NvmlSampler.h"
#include "debug/LocalCapture.h"
#include "debug/widgets/PassiveDeveloperWidgets.h"
#include "renderdoc/renderdoc_app.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <chrono>
#include <cstring>
#include <fstream>
#include <iostream>
#include <limits>

namespace {
using namespace Luminumbra::Client::Debug;
using Luminumbra::TestSupport::ReadClockTestFile;
namespace fs = std::filesystem;
namespace Rendering = Luminumbra::Rendering;
using Json = nlohmann::json;

CaptureObservation Frame() {
    CaptureObservation frame;
    frame.revision = "a1b2c3d4";
    frame.version = "local";
    frame.camera.width = 800;
    frame.camera.height = 600;
    frame.camera.position = {120, 30, 45};
    frame.camera.forward = {0, 0, -1};
    frame.camera.world_seed = "private-seed";
    frame.camera.render_settings["private"] = std::string("private-setting");
    return frame;
}

struct CaptureBundle : testing::Test {
    fs::path root = Luminumbra::TestSupport::CreateUniqueTempDirectory("capture_");
    DeveloperConsole console;
    LocalCapture capture;

    void TearDown() override {
        Rendering::detail::SetRenderDocApiForTesting(nullptr);
        std::error_code error;
        fs::remove_all(root, error);
    }
};

TEST_F(CaptureBundle, PublicDefaultExcludesPrivateContextAndUnknownAdapter) {
    const auto path = root / "public";
    ASSERT_TRUE(console.PublishCaptureContext("game", "private-state"));
    console.Log()->Push(LogSeverity::Info, "private-log");
    auto frame = Frame();
    const GpuInspector inspector(console.Inspectors());
    frame.gpu = inspector.Observe({}, 0);
    ASSERT_TRUE(capture.Begin(path, BundleMode::Public));
    ASSERT_TRUE(capture.Finish(frame, console).success);
    ASSERT_TRUE(LocalCapture::Verify(path));
    const auto manifest = Json::parse(ReadClockTestFile(path / "manifest.json"));
    EXPECT_EQ(manifest.at("revision"), frame.revision);
    EXPECT_EQ(manifest.at("config").at("width"), 800);
    EXPECT_EQ(manifest.at("adapter").at("availability"), "unavailable");
    EXPECT_FALSE(manifest.at("camera").contains("position"));
    EXPECT_EQ(manifest.at("camera").at("vertical_fov_degrees"), 45);
    EXPECT_FALSE(manifest.at("private_world").get<bool>());
    EXPECT_EQ(manifest.at("renderdoc"), "not_requested");
    EXPECT_FALSE(fs::exists(path / "modules.json"));
    for (const auto& file : fs::directory_iterator(path))
        EXPECT_EQ(ReadClockTestFile(file.path()).find("private-"), std::string::npos);
    const auto logs = Json::parse(ReadClockTestFile(path / "logs.json"));
    ASSERT_EQ(logs.size(), 1u);
    EXPECT_TRUE(logs.front().contains("sequence"));
    EXPECT_FALSE(logs.front().contains("message"));
    const auto metrics = Json::parse(ReadClockTestFile(path / "metrics.json"));
    ASSERT_EQ(metrics.size(), Luminumbra::Client::Measurement::kLegacyPassCount);
    for (const auto& row : metrics) {
        EXPECT_EQ(row.at("availability"), "unsupported");
        EXPECT_TRUE(row.at("value").is_null());
        EXPECT_TRUE(row.at("age_frames").is_null());
        EXPECT_NE(row.at("source").get<std::string>().find("GL_TIMESTAMP"), std::string::npos);
    }
}

TEST_F(CaptureBundle, ExplicitPrivateContextIsCopiedAndUnloadedWithModule) {
    const auto path = root / "private";
    auto frame = Frame();
    frame.vendor = "vendor";
    frame.renderer = "adapter";
    std::string state = "private-state";
    ASSERT_TRUE(console.PublishCaptureContext("game", state));
    state.clear();
    EXPECT_FALSE(console.PublishCaptureContext("game", std::string(65537, 'x')));
    EXPECT_FALSE(console.PublishCaptureContext("../game", "invalid"));
    console.Log()->Push(LogSeverity::Info, "private-log");
    ASSERT_TRUE(capture.Begin(path, BundleMode::Private));
    ASSERT_TRUE(capture.Finish(frame, console).success);
    const auto manifest = Json::parse(ReadClockTestFile(path / "manifest.json"));
    EXPECT_EQ(manifest.at("camera").at("position"), Json(frame.camera.position));
    EXPECT_EQ(manifest.at("adapter").at("renderer"), "adapter");
    const auto modules_json = Json::parse(ReadClockTestFile(path / "modules.json"));
    EXPECT_EQ(modules_json.at("game"), "private-state");
    EXPECT_NE(ReadClockTestFile(path / "logs.json").find("private-log"), std::string::npos);

    Luminumbra::ModuleRegistry modules;
    Luminumbra::ModuleDescriptor descriptor;
    descriptor.id = "game";
    descriptor.context = &console;
    descriptor.shutdown = [](void* context) noexcept {
        static_cast<DeveloperConsole*>(context)->UnloadModule("game");
    };
    ASSERT_EQ(modules.register_module(descriptor), Luminumbra::ModuleResult::Ok);
    ASSERT_EQ(modules.startup(), Luminumbra::ModuleResult::Ok);
    constexpr std::array definitions{
        luminumbra::core::InspectorMetricDefinition{"count", "Count", "Snapshot", "items", 1}};
    const auto handle =
        console.Inspectors().RegisterForModule("game", "panel", "Panel", definitions);
    if (!handle)
        FAIL() << "The panel was not registered.";
    WidgetDef widget;
    widget.id = "panel";
    widget.default_visible = true;
    ASSERT_TRUE(console.Widgets().RegisterForModule("game", std::move(widget)));
    ASSERT_EQ(modules.shutdown(), Luminumbra::ModuleResult::Ok);
    EXPECT_FALSE(console.Widgets().Find("panel"));
    EXPECT_FALSE(console.Inspectors().Read(*handle, 0));
    EXPECT_TRUE(console.PrivateCaptureContext().empty());
}

TEST_F(CaptureBundle, InvalidPrivateCameraCannotPublishABundle) {
    auto frame = Frame();
    frame.camera.position.front() = std::numeric_limits<float>::quiet_NaN();
    const auto path = root / "invalid";
    ASSERT_TRUE(capture.Begin(path, BundleMode::Private));
    EXPECT_FALSE(capture.Finish(frame, console).success);
    EXPECT_FALSE(fs::exists(path));
}

TEST_F(CaptureBundle, ExactTotalLimitIncludesManifestAndDetectsSameSizeCorruption) {
    const auto path = root / "baseline";
    ASSERT_TRUE(capture.Begin(path, BundleMode::Public));
    ASSERT_TRUE(capture.Finish(Frame(), console).success);
    EXPECT_FALSE(capture.Begin(path, BundleMode::Public));
    std::size_t total = 0;
    for (const auto& file : fs::directory_iterator(path))
        total += static_cast<std::size_t>(file.file_size());
    ASSERT_GT(total, 1u);
    EXPECT_TRUE(LocalCapture::Verify(path, total));
    EXPECT_FALSE(LocalCapture::Verify(path, total - 1));
    ASSERT_TRUE(capture.Begin(root / "fits", BundleMode::Public, total));
    ASSERT_TRUE(capture.Finish(Frame(), console).success);
    ASSERT_TRUE(capture.Begin(root / "small", BundleMode::Public, total - 1));
    EXPECT_FALSE(capture.Finish(Frame(), console).success);
    EXPECT_FALSE(fs::exists(root / "small"));
    const auto logs = path / "logs.json";
    ASSERT_EQ(fs::file_size(logs), 2u);
    std::ofstream(logs, std::ios::binary) << "{}";
    ASSERT_EQ(fs::file_size(logs), 2u);
    EXPECT_FALSE(LocalCapture::Verify(path));
    std::ofstream(root / "fits" / "extra.txt") << "unlisted";
    EXPECT_FALSE(LocalCapture::Verify(root / "fits"));
}

TEST_F(CaptureBundle, RenderDocBracketsOneFrameAndHashesOnlyANewArtifact) {
    struct Recorder {
        std::string prefix = "original";
        std::string path;
        std::uint32_t captures = 0;
        int starts = 0;
        int ends = 0;
    };
    static Recorder recorder;
    recorder = {};
    RENDERDOC_API_1_6_0 sdk{};
    sdk.GetCaptureFilePathTemplate = [] {
        return recorder.prefix.c_str();
    };
    sdk.SetCaptureFilePathTemplate = [](const char* prefix) {
        recorder.prefix = prefix;
    };
    sdk.GetNumCaptures = [] {
        return recorder.captures;
    };
    sdk.StartFrameCapture = [](RENDERDOC_DevicePointer, RENDERDOC_WindowHandle) {
        ++recorder.starts;
    };
    sdk.IsFrameCapturing = [] {
        return recorder.starts > recorder.ends ? 1u : 0u;
    };
    sdk.EndFrameCapture = [](RENDERDOC_DevicePointer, RENDERDOC_WindowHandle) {
        if (++recorder.ends == 1) {
            recorder.path = recorder.prefix + "_frame1.rdc";
            std::ofstream(recorder.path, std::ios::binary) << "test capture";
            ++recorder.captures;
        }
        return 1u;
    };
    sdk.GetCapture = [](std::uint32_t, char* name, std::uint32_t* length, std::uint64_t*) {
        *length = static_cast<std::uint32_t>(recorder.path.size() + 1);
        if (name)
            std::memcpy(name, recorder.path.c_str(), *length);
        return 1u;
    };
    Rendering::detail::SetRenderDocApiForTesting(&sdk);
    const auto path = root / "record";
    ASSERT_TRUE(capture.Begin(path, BundleMode::PrivateRenderDoc));
    EXPECT_EQ(recorder.starts, 1);
    EXPECT_EQ(recorder.ends, 0);
    ASSERT_TRUE(capture.Finish(Frame(), console).success);
    EXPECT_EQ(recorder.ends, 1);
    EXPECT_EQ(recorder.prefix, "original");
    ASSERT_TRUE(LocalCapture::Verify(path));
    EXPECT_EQ(ReadClockTestFile(path / "frame.rdc"), "test capture");
    std::ofstream(path / "frame.rdc", std::ios::binary) << "bad capture!";
    EXPECT_FALSE(LocalCapture::Verify(path));
    // SDK returns success without advancing its capture list.
    ASSERT_TRUE(capture.Begin(root / "missing", BundleMode::PrivateRenderDoc));
    const auto result = capture.Finish(Frame(), console);
    EXPECT_TRUE(result.success);
    EXPECT_NE(result.message.find("unavailable"), std::string::npos);
    EXPECT_FALSE(fs::exists(root / "missing" / "frame.rdc"));
    EXPECT_EQ(recorder.ends, 2);
}

TEST_F(CaptureBundle, MissingSdkIsUnavailableAndProducesNoGpuArtifact) {
    RENDERDOC_API_1_6_0 incomplete{};
    Rendering::detail::SetRenderDocApiForTesting(&incomplete);
    const auto path = root / "fallback";
    ASSERT_TRUE(capture.Begin(path, BundleMode::PrivateRenderDoc));
    const auto result = capture.Finish(Frame(), console);
    ASSERT_TRUE(result.success);
    EXPECT_NE(result.message.find("unavailable"), std::string::npos);
    const auto manifest = Json::parse(ReadClockTestFile(path / "manifest.json"));
    EXPECT_EQ(manifest.at("renderdoc"), "unavailable");
    EXPECT_FALSE(manifest.at("artifacts").contains("frame.rdc"));
}

TEST(GpuInspectionMetrics, PendingInvalidAndStaleNeverContributeToTotal) {
    using luminumbra::core::MetricAvailability;
    luminumbra::core::InspectorRegistry registry;
    const GpuInspector inspector(registry);
    Luminumbra::Client::Measurement::GpuTimingFrame timing;
    timing.supported = true;
    timing.producer = 4;
    timing.milliseconds.fill(0.25);
    const auto fresh = inspector.Observe(timing, 6);
    EXPECT_EQ(fresh.total_ms, 2.75);
    EXPECT_EQ(fresh.ssao_total_ms, 0.5);
    const auto stale = inspector.Observe(timing, 7);
    const auto& stale_panel = stale.panels.front();
    if (!stale_panel)
        FAIL() << "The stale panel is missing.";
    const auto& sample = stale_panel->metrics.front();
    EXPECT_EQ(sample.age_frames, 3u);
    EXPECT_EQ(sample.availability, MetricAvailability::Stale);
    EXPECT_FALSE(sample.value);
    EXPECT_FALSE(stale.total_ms);
    EXPECT_FALSE(stale.ssao_total_ms);
    timing.pending.front() = true;
    const auto pending = inspector.Observe(timing, 6);
    const auto& pending_panel = pending.panels.front();
    if (!pending_panel)
        FAIL() << "The pending panel is missing.";
    EXPECT_EQ(pending_panel->metrics.front().availability, MetricAvailability::Pending);
    EXPECT_FALSE(pending.total_ms);
    timing.pending.front() = false;
    timing.milliseconds.back() = 0;
    EXPECT_FALSE(inspector.Observe(timing, 6).total_ms);
    timing.milliseconds.back().reset();
    EXPECT_FALSE(inspector.Observe(timing, 6).total_ms);
    const auto& fresh_panel = fresh.panels.front();
    if (!fresh_panel)
        FAIL() << "The fresh panel is missing.";
    EXPECT_EQ(fresh_panel->metrics.front().value, 0.25);
    // A pass the frame never recorded stays unavailable without withholding the sum.
    timing.skipped.back() = true;
    const auto skipped = inspector.Observe(timing, 6);
    EXPECT_EQ(skipped.total_ms, 2.5);
    const auto& skipped_panel = skipped.panels.back();
    if (!skipped_panel)
        FAIL() << "The skipped panel is missing.";
    const auto& absent = skipped_panel->metrics[skipped_panel->metric_count - 1];
    EXPECT_EQ(absent.availability, MetricAvailability::Unavailable);
    EXPECT_FALSE(absent.value);
    timing.skipped.fill(true);
    timing.milliseconds.fill(std::nullopt);
    EXPECT_FALSE(inspector.Observe(timing, 6).total_ms);
}

TEST(GpuInspectionMetrics, RefusesAmbiguousOrUnrelatedBoard) {
    using Luminumbra::Client::NvmlSampler;
    constexpr auto vendor = "NVIDIA Corporation";
    EXPECT_FALSE(NvmlSampler::matches_renderer(vendor, "Board/PCIe", 2, "Board"));
    EXPECT_FALSE(NvmlSampler::matches_renderer(vendor, "Board/PCIe", 1, "Other"));
    EXPECT_FALSE(NvmlSampler::matches_renderer("Other", "Board", 1, "Board"));
    EXPECT_FALSE(NvmlSampler::matches_renderer(vendor, "", 1, ""));
    EXPECT_TRUE(NvmlSampler::matches_renderer(vendor, "Board/PCIe", 1, "Board"));
}

TEST(InspectionAuthority, OffOpenAndRecordingMatchAtEachSimulationBoundary) {
    using Luminumbra::TestSupport::ActiveRegionAcceptanceWorld;
    using Luminumbra::TestSupport::SessionWorldHash;
    using Clock = std::chrono::steady_clock;
    const auto directory = Luminumbra::Core::ReadEnvironment("LUMINUMBRA_INSPECTION_BENCH");
    const int ticks = directory ? 30 : 3;
    std::vector<std::string> expected;
    for (int mode = 0; mode < 3; ++mode) {
        SCOPED_TRACE(mode);
        ActiveRegionAcceptanceWorld world(1);
        Luminumbra::world::GameSession session;
        world.Configure(session);
        ActiveRegionAcceptanceWorld::AdoptAuthority(session);
        DeveloperConsole console;
        luminumbra::core::InspectorPanelHandle panel;
        int draws = 0;
        // Every mode builds the same console and widget. A closed console still draws its
        // passive overlays each frame, so that is the path the closed measurement runs.
        const Presentation presentation =
            mode ? Presentation::ConsolePanel : Presentation::PassiveOverlay;
        const auto registered = RegisterPerfHudInspector(console.Inspectors());
        if (!registered)
            FAIL() << "The performance panel was not registered.";
        panel = *registered;
        WidgetDef widget;
        widget.id = "perf.hud";
        widget.default_visible = true;
        widget.presentation = presentation;
        widget.draw = [&](DeveloperFrameAdapter&) {
            const auto copy =
                console.Inspectors().Read(panel, static_cast<std::uint64_t>(draws + 1));
            ASSERT_TRUE(copy);
            EXPECT_EQ(copy->metrics.front().age_frames, 0u);
            ++draws;
        };
        console.Initialize({}, {widget});
        console.SetOpen(mode != 0);
        const auto initial = SessionWorldHash(session);
        Luminumbra::TestSupport::ClockTestPlant(session.GetRegistry(), {8, 20, 8});
        for (std::uint64_t tick = 1; tick <= static_cast<std::uint64_t>(ticks); ++tick) {
            const auto start = Clock::now();
            ASSERT_EQ(session.TickSimulation(session.GetSimulationClock().fixed_dt()), 1u);
            ASSERT_FALSE(session.GetRegionSchedulerFault());
            ASSERT_EQ(session.GetSimulationTickCount(), tick);
            const auto elapsed = [](Clock::time_point from) {
                return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - from)
                    .count();
            };
            const auto simulation = elapsed(start);
            const auto before = SessionWorldHash(session);
            EXPECT_NE(before, initial);
            const auto path = (directory ? fs::path(*directory) : world.path()) /
                              ("frame-" + std::to_string(tick));
            const auto tools = Clock::now();
            {
                ASSERT_TRUE(
                    PublishPerfHudInspector(console.Inspectors(), panel, {0.02, {}, {}, tick}));
                DeveloperFrameAdapter adapter;
                console.Widgets().DrawVisible(adapter, presentation);
                if (mode == 2) {
                    auto frame = Frame();
                    frame.hud = console.Inspectors().Read(panel, tick);
                    ASSERT_TRUE(console.PublishCaptureContext(
                        "game", std::to_string(session.GetSimulationTickCount())));
                    LocalCapture capture;
                    // The program's own build revision, the one a production capture carries.
                    if (directory)
                        frame.revision = std::string(luminumbra::core::GetEngineGitSha());
                    ASSERT_TRUE(capture.Begin(path, BundleMode::Private));
                    ASSERT_TRUE(capture.Finish(frame, console).success);
                }
            }
            const auto overhead = elapsed(tools);
            if (mode == 2) {
                EXPECT_TRUE(LocalCapture::Verify(path));
            }
            if (directory) {
                std::cout << "inspection_ns " << mode << ' ' << tick << ' ' << simulation << ' '
                          << overhead << ' ' << before << '\n';
            }
            if (mode) {
                EXPECT_EQ(before, expected.at(static_cast<std::size_t>(tick - 1)));
                EXPECT_EQ(SessionWorldHash(session), before);
            } else {
                expected.push_back(before);
            }
        }
        EXPECT_EQ(draws, ticks);
        console.Shutdown();
    }
}
} // namespace
