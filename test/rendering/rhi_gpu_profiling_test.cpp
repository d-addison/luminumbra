#include "../support/UniqueTempPath.h"
#include "renderdoc/renderdoc_app.h"
#include "rendering/CaptureHooks.h"
#include "rendering/rhi/GpuProfiling.h"
#include "rendering/rhi/Timestamps.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <array>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <numeric>
#include <string>
#include <utility>
#include <vector>

namespace {

namespace R = Luminumbra::Rendering;
namespace Rhi = R::Rhi;
namespace Measurement = Luminumbra::Client::Measurement;
namespace fs = std::filesystem;
using Rhi::GraphicsApi;
using Rhi::RhiResourceKind;

constexpr auto kApis =
    std::to_array({GraphicsApi::OpenGL, GraphicsApi::Vulkan, GraphicsApi::D3D12});

static_assert(Rhi::PassTimingQueryBackend<Rhi::Timestamps>);

struct FixedCpuClock : std::chrono::steady_clock {
    static time_point now() {
        return {};
    }
};

// One millisecond per submission, with different device periods and handle sizes.
template<class Handle, std::uint64_t NanosecondsPerTick>
struct SimulatedQueries {
    using Query = Handle;
    std::vector<std::uint64_t> ticks;
    std::uint64_t current = 0;
    bool ready = true;

    static bool supported() {
        return true;
    }
    static unsigned counter_bits() {
        return 64;
    }
    void create(Query* queries, std::size_t count) {
        std::iota(queries, queries + count, static_cast<Query>(ticks.size()));
        ticks.resize(ticks.size() + count);
    }
    static void destroy(const Query*, std::size_t) {}
    void stamp(Query query) {
        current += 1'000'000 / NanosecondsPerTick;
        ticks.at(query) = current;
    }
    bool available(Query) const {
        return ready;
    }
    std::uint64_t result(Query query) const {
        EXPECT_TRUE(ready);
        return ticks.at(query) * NanosecondsPerTick;
    }
};

using GlQueries = SimulatedQueries<std::uint32_t, 1>;
using VulkanQueries = SimulatedQueries<std::uint64_t, 4>;
using D3D12Queries = SimulatedQueries<std::uint32_t, 100>;

std::string ReadReport(const fs::path& path) {
    std::ifstream input(path);
    EXPECT_TRUE(input.is_open()) << path;
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

void RecordGlReference(const fs::path& logs) {
    Measurement::GpuPassTimingRing<GlQueries, FixedCpuClock> timing;
    timing.initialize(true);
    timing.begin_presentation();
    for (std::size_t pass = 0; pass < Measurement::kAttributedPassCount; ++pass) {
        timing.begin_pass(pass);
        timing.end_pass(pass);
    }
    timing.end_presentation(17);
    Measurement::GpuPassTimingFrame frame;
    ASSERT_TRUE(timing.pop(frame));
    const nlohmann::json report = {{"schema", "luminumbra.gpu_pass_timing.v1"},
                                   {"gl_renderer",
                                    {{"vendor", "Vendor"},
                                     {"renderer", "Device"},
                                     {"version", "Driver"},
                                     {"software", false}}}};
    Measurement::GpuPassTimingRecorder recorder(true, logs, report.dump());
    ASSERT_TRUE(recorder.record(frame));
    ASSERT_TRUE(recorder.finish());
}

template<class Queries>
void CompareScene(const fs::path& reference, const fs::path& logs) {
    Rhi::GpuProfilingSession<Queries, FixedCpuClock> session(
        Queries{}, {"Vendor", "Device", "Driver"}, logs);
    EXPECT_FALSE(session.BeginPass("terrain"));
    session.BeginPresentation();
    EXPECT_FALSE(session.BeginPass("unregistered"));
    std::size_t index = 0;
    for (const char* pass : Measurement::kAttributedPassNames) {
        EXPECT_EQ(Rhi::AttributedPassIndex(pass), index) << pass;
        ++index;
        ASSERT_TRUE(session.BeginPass(pass)) << pass;
        ASSERT_TRUE(session.EndPass(pass)) << pass;
    }
    ASSERT_TRUE(session.EndPresentation(17));
    ASSERT_TRUE(session.Finish());
    EXPECT_FALSE(session.EndPresentation());
    for (const auto* file : {"gpu-pass-timing.csv",
                             "gpu-pass-timing-summary.csv",
                             "pass-attribution.csv",
                             "pass-attribution-summary.csv",
                             "gpu-pass-timing.json"}) {
        const auto expected = ReadReport(reference / file);
        ASSERT_FALSE(expected.empty()) << file;
        EXPECT_EQ(ReadReport(logs / file), expected) << file;
    }
    const auto paired = ReadReport(logs / "pass-attribution.csv");
    for (const char* pass : Measurement::kAttributedPassNames) {
        EXPECT_NE(paired.find(std::string("1,17,ok,") + pass + ",0.0000,1.0000,\n"),
                  std::string::npos)
            << pass;
    }
}

TEST(RhiGpuProfiling, AllPassesAndReportsMatchGlReference) {
    const Luminumbra::TestSupport::ScopedTempFile scratch("gpu-timing-", "");
    const auto& root = scratch.Path();
    const auto reference = root / "reference";
    RecordGlReference(reference);
    CompareScene<GlQueries>(reference, root / "opengl");
    CompareScene<VulkanQueries>(reference, root / "vulkan");
    CompareScene<D3D12Queries>(reference, root / "d3d12");
}

TEST(RhiGpuProfiling, UnresolvedQueriesAreDroppedWithoutReading) {
    const Luminumbra::TestSupport::ScopedTempFile scratch("gpu-pending-", "");
    VulkanQueries queries;
    queries.ready = false;
    Rhi::GpuProfilingSession<VulkanQueries, FixedCpuClock> session(
        queries, {"Vendor", "Device", "Driver"}, scratch.Path());
    session.BeginPresentation();
    ASSERT_TRUE(session.BeginPass("terrain"));
    ASSERT_TRUE(session.EndPass("terrain"));
    ASSERT_TRUE(session.EndPresentation());
    ASSERT_TRUE(session.Finish());
    EXPECT_EQ(ReadReport(scratch.Path() / "pass-attribution.csv"),
              "frame,attribution_frame,status,pass,cpu_ms,gpu_ms,parent\n"
              "1,,dropped,terrain,0.0000,unavailable,\n");
}

TEST(RhiGpuProfiling, NestedMarkersAndLabelsReachOnlyTheActiveQueue) {
    for (const auto active : kApis) {
        std::vector<std::string> events;
        const auto sink = [&](GraphicsApi api) -> Rhi::GpuMarkerSink {
            return {[&, api](const char* name) {
                        EXPECT_EQ(api, active);
                        if (std::string_view(name) == "refused")
                            return false;
                        events.emplace_back(name);
                        return true;
                    },
                    [&, api] {
                        EXPECT_EQ(api, active);
                        events.emplace_back("pop");
                    },
                    [&, api](RhiResourceKind kind, std::uint64_t id, const std::string& label) {
                        EXPECT_EQ(api, active);
                        EXPECT_EQ(kind, RhiResourceKind::Texture);
                        EXPECT_EQ(id, 42u);
                        events.push_back(label);
                        return true;
                    }};
        };
        Rhi::GpuDebugMarkers markers(
            active,
            {sink(GraphicsApi::OpenGL), sink(GraphicsApi::Vulkan), sink(GraphicsApi::D3D12)});
        EXPECT_FALSE(markers.PopDebugGroup());
        ASSERT_TRUE(markers.PushDebugGroup("gbuffer"));
        EXPECT_FALSE(markers.PushDebugGroup("refused"));
        ASSERT_TRUE(markers.PushDebugGroup("terrain"));
        EXPECT_FALSE(markers.LabelResource(RhiResourceKind::Texture, 0, "missing"));
        ASSERT_TRUE(markers.LabelResource(RhiResourceKind::Texture, 42, "terrain.albedo"));
        EXPECT_TRUE(markers.PopDebugGroup());
        EXPECT_TRUE(markers.PopDebugGroup());
        EXPECT_FALSE(markers.PopDebugGroup());
        EXPECT_EQ(events,
                  (std::vector<std::string>{"gbuffer", "terrain", "terrain.albedo", "pop", "pop"}));
    }
}

TEST(RhiGpuProfiling, IncompleteMarkerSinkCannotOpenAnUnclosableGroup) {
    Rhi::GpuMarkerSinks sinks;
    sinks.vulkan.push = [](const char*) {
        ADD_FAILURE() << "Missing pop callback";
        return true;
    };
    Rhi::GpuDebugMarkers markers(GraphicsApi::Vulkan, std::move(sinks));
    EXPECT_FALSE(markers.PushDebugGroup("gbuffer"));
    EXPECT_FALSE(markers.PopDebugGroup());
    EXPECT_FALSE(markers.LabelResource(RhiResourceKind::Buffer, 1, "vertices"));
}

struct PixCalls {
    int begins = 0;
    int ends = 0;
    long begin_result = 0;
    long end_result = 0;
};

PixCalls& Calls() {
    static thread_local PixCalls calls;
    return calls;
}

class RhiPixCapture : public testing::Test {
protected:
    void SetUp() override {
        Calls() = {};
        R::detail::SetPixApiForTesting(&api_);
    }
    void TearDown() override {
        R::detail::SetPixApiForTesting(nullptr);
    }

    R::PixCaptureApi api_{[](unsigned long flags, const R::PixCaptureParameters* params) {
                              ++Calls().begins;
                              EXPECT_EQ(flags, 2UL);
                              if (!params || !params->gpu_capture_file_name)
                                  return -1L;
                              EXPECT_EQ(fs::path(params->gpu_capture_file_name),
                                        fs::path("logs") / "heavy_view.wpix");
                              return Calls().begin_result;
                          },
                          [](int discard) {
                              ++Calls().ends;
                              EXPECT_EQ(discard, 0);
                              return Calls().end_result;
                          }};
};

TEST_F(RhiPixCapture, OnlyD3D12CanStartAndComplete) {
    for (const auto api : kApis) {
        const bool supported = api == GraphicsApi::D3D12;
        EXPECT_EQ(R::IsCaptureSdkAvailable(R::CaptureBackend::PIX, api), supported);
        EXPECT_EQ(R::CaptureToolSupport(R::CaptureBackend::PIX, api),
                  supported ? R::CaptureSupport::Programmatic : R::CaptureSupport::Unsupported);
        auto session = R::BeginFrameCapture({"heavy view", R::CaptureBackend::PIX, api}, "logs");
        EXPECT_EQ(session.active, supported);
        EXPECT_EQ(session.diagnostic.find("started") != std::string::npos, supported);
        EXPECT_EQ(session.marker, "luminumbra.capture.ready:heavy_view:PIX");
        const auto result = R::EndFrameCapture(session);
        EXPECT_EQ(result.capture_started, supported);
        EXPECT_EQ(fs::path(result.capture_file),
                  supported ? fs::path("logs") / "heavy_view.wpix" : fs::path{});
        EXPECT_FALSE(R::EndFrameCapture(session).capture_started);
    }
    EXPECT_EQ(Calls().begins, 1);
    EXPECT_EQ(Calls().ends, 1);
}

TEST_F(RhiPixCapture, StaleSessionsCannotEndPixOnOtherApis) {
    for (const auto api : {GraphicsApi::OpenGL, GraphicsApi::Vulkan}) {
        auto session = R::BeginFrameCapture({"heavy view", R::CaptureBackend::PIX, api}, "logs");
        session.active = true;
        session.sdk_backend = R::CaptureBackend::PIX;
        session.pix_end = api_.EndCapture;
        EXPECT_FALSE(R::EndFrameCapture(session).capture_started);
    }
    EXPECT_EQ(Calls().ends, 0);
}

TEST_F(RhiPixCapture, IncompleteOrFailedTriggerCannotCertifyCapture) {
    const R::CaptureRequest request{"heavy view", R::CaptureBackend::PIX, GraphicsApi::D3D12};
    Calls().begin_result = -1;
    auto session = R::BeginFrameCapture(request, "logs");
    EXPECT_FALSE(session.active);
    EXPECT_FALSE(R::EndFrameCapture(session).capture_started);
    EXPECT_EQ(Calls().ends, 0);

    Calls().begin_result = 0;
    Calls().end_result = -1;
    session = R::BeginFrameCapture(request, "logs");
    ASSERT_TRUE(session.active);
    const auto failed = R::EndFrameCapture(session);
    EXPECT_FALSE(failed.capture_started);
    EXPECT_TRUE(failed.capture_file.empty());
    api_.EndCapture = nullptr;
    EXPECT_FALSE(R::IsCaptureSdkAvailable(request.preferred_backend, request.graphics_api));
    EXPECT_FALSE(R::BeginFrameCapture(request, "logs").active);
    EXPECT_EQ(Calls().begins, 2);
    EXPECT_EQ(Calls().ends, 1);
}

TEST(RhiGpuProfiling, RoutesProgrammaticAndExternalToolsByApi) {
    RENDERDOC_API_1_6_0 renderdoc{};
    renderdoc.StartFrameCapture = [](void*, void*) {
    };
    renderdoc.EndFrameCapture = [](void*, void*) {
        return 1u;
    };
    R::NsightCaptureApi nsight{[] { return 1u; },
                               [] {
                                   return 1u;
                               }};
    R::detail::SetRenderDocApiForTesting(&renderdoc);
    R::detail::SetNsightApiForTesting(&nsight);
    for (const auto api : kApis) {
        for (const auto tool : {R::CaptureBackend::RenderDoc, R::CaptureBackend::Nsight}) {
            EXPECT_EQ(R::CaptureToolSupport(tool, api), R::CaptureSupport::Programmatic);
            auto session = R::BeginFrameCapture({"scene", tool, api}, "");
            EXPECT_TRUE(session.active);
            EXPECT_TRUE(R::EndFrameCapture(session).capture_started);
        }
        EXPECT_EQ(R::CaptureToolSupport(R::CaptureBackend::RGP, api),
                  api == GraphicsApi::OpenGL ? R::CaptureSupport::Unsupported
                                             : R::CaptureSupport::External);
        auto rgp = R::BeginFrameCapture({"scene", R::CaptureBackend::RGP, api}, "");
        EXPECT_FALSE(rgp.active);
        EXPECT_FALSE(R::EndFrameCapture(rgp).capture_started);
        EXPECT_EQ(rgp.marker, "luminumbra.capture.ready:scene:RGP");
    }
    R::detail::SetRenderDocApiForTesting(nullptr);
    R::detail::SetNsightApiForTesting(nullptr);
}

} // namespace
