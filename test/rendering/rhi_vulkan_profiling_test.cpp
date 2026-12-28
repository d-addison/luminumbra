#include "../support/UniqueTempPath.h"
#include "renderdoc/renderdoc_app.h"
#include "rendering/passes/GodRaysPass.h"
#include "rendering/rhi/DebugGroups.h"
#include "rendering/rhi/diligent/FrameProfiler.h"
#include "rhi_vulkan_pass_fixture.h"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <vector>

// The first measured draw: a production pass on Vulkan with engine scopes, real
// timestamps, the ordinary reports, and an honest capture result.
namespace {
using namespace VulkanTest;
using Luminumbra::TestSupport::ScopedTempFile;

std::string report(const std::filesystem::path& path) {
    std::ifstream input(path);
    EXPECT_TRUE(input.is_open()) << path;
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

// The columns of the only row for a pass: frame, attribution, status, pass, CPU, GPU.
std::vector<std::string> row(const std::string& csv, const std::string& pass) {
    std::istringstream lines(csv);
    std::vector<std::string> found;
    for (std::string line; std::getline(lines, line);) {
        std::vector<std::string> cells;
        std::istringstream columns(line);
        for (std::string cell; std::getline(columns, cell, ',');)
            cells.push_back(cell);
        if (line.ends_with(','))
            cells.emplace_back(); // an outermost pass has no parent
        if (cells.size() == 7 && cells[3] == pass) {
            EXPECT_TRUE(found.empty()) << "a second row: " << line;
            found = cells;
        }
    }
    return found;
}

int starts = 0;
int ends = 0;
std::vector<std::string> order;

class RhiVulkanProfiling : public RhiVulkanPass {
protected:
    void SetUp() override {
        RhiVulkanPass::SetUp();
        if (HasFatalFailure())
            return;
        ctx.screen_width = ctx.internal_width = width;
        ctx.screen_height = ctx.internal_height = height;
        ctx.registry = &registry;
        output("lighting_fbo");
        Resources::import_texture(registry, "lighting_color", target);
        image("lighting_opaque_color", pattern(0));
        image("gbuffer_depth", solid(1));
        ctx.fullscreen = Resources::fullscreen_inputs(registry, vertex_array);
        ASSERT_TRUE(draws->bind_quad(ctx.fullscreen_inputs().quad, corners));
        ctx.sun_uv_x = 0.4f;
        ctx.sun_uv_y = 0.7f;
        ctx.sun_visible = 1;
        rays.init_shader(LUMINUMBRA_SOURCE_ROOT);
        ASSERT_TRUE(rays.shader() && rays.shader()->IsValid());
        ASSERT_NO_FATAL_FAILURE(add(*rays.shader()));
    }
    void TearDown() override {
        Luminumbra::Rendering::detail::SetRenderDocApiForTesting(nullptr);
        RhiVulkanPass::TearDown();
    }

    // The same scope the frame graph opens around the pass.
    void draw_rays() {
        const Rhi::DeviceScope scope(*draws);
        const Rhi::ScopedDebugGroup group("god_rays");
        const auto before = draws->draws();
        rays.execute(ctx);
        EXPECT_EQ(draws->draws(), before + 1) << draws->last_refusal();
    }

    RenderContext ctx;
    GodRaysPass rays;
};

TEST_F(RhiVulkanProfiling, TimesAProductionPassFromItsOrdinaryScope) {
    if (!vulkan->snapshot().adapter.timestamps)
        FAIL() << "this driver offers no timestamps\n" << joined(vulkan->snapshot());
    auto identity = Vk::profiling_device(vulkan->snapshot());
    EXPECT_EQ(identity.renderer, vulkan->snapshot().adapter.name);
    EXPECT_NE(identity.version.find("Vulkan 1."), std::string::npos);
    const bool software = identity.software;
    // The reports refuse software timings. The query path is what this test needs, so
    // it hides that fact here, and the next test checks the honest answer.
    identity.software = false;
    const ScopedTempFile scratch("vulkan-timing-", "");
    Vk::FrameProfiler profiler(*vulkan, identity, scratch.Path());
    draw_rays(); // Outside a frame: nothing may be recorded.
    profiler.begin_frame();
    {
        const Rhi::ScopedDebugGroup unknown("not_a_timed_pass");
        draw_rays();
    }
    ASSERT_TRUE(profiler.end_frame(17));
    EXPECT_EQ(Rhi::group_timing().owner, nullptr);
    ASSERT_TRUE(profiler.finish());

    const auto cells = row(report(scratch.Path() / "pass-attribution.csv"), "god_rays");
    ASSERT_EQ(cells.size(), 7u);
    EXPECT_EQ(cells[0], "1");
    EXPECT_EQ(cells[1], "17");
    EXPECT_EQ(cells[2], "ok");
    ASSERT_NE(cells[5], "unavailable");
    EXPECT_GE(std::stod(cells[5]), 0.0);
    EXPECT_LT(std::stod(cells[5]), 10'000.0) << "ticks were not converted";
    const auto sidecar = report(scratch.Path() / "gpu-pass-timing.json");
    EXPECT_NE(sidecar.find(vulkan->snapshot().adapter.name), std::string::npos) << sidecar;
    RecordProperty("software_adapter", software ? "yes" : "no");
}

TEST_F(RhiVulkanProfiling, ReportsSoftwareTimingAsUnsupported) {
    auto identity = Vk::profiling_device(vulkan->snapshot());
    EXPECT_EQ(identity.software, vulkan->snapshot().adapter.kind == Vk::AdapterKind::Software);
    identity.software = true;
    const ScopedTempFile scratch("vulkan-software-", "");
    Vk::FrameProfiler profiler(*vulkan, identity, scratch.Path());
    profiler.begin_frame();
    draw_rays();
    profiler.end_frame();
    ASSERT_TRUE(profiler.finish());
    const auto cells = row(report(scratch.Path() / "pass-attribution.csv"), "god_rays");
    ASSERT_EQ(cells.size(), 7u);
    EXPECT_EQ(cells[2], "unsupported");
    EXPECT_EQ(cells[5], "unavailable");
}

TEST_F(RhiVulkanProfiling, CapturesTheSubmittedFrameOnce) {
    namespace Capture = Luminumbra::Rendering;
    starts = ends = 0;
    order.clear();
    RENDERDOC_API_1_6_0 api{};
    api.StartFrameCapture = [](void*, void*) {
        ++starts;
        order.emplace_back("start");
    };
    api.EndFrameCapture = [](void*, void*) {
        ++ends;
        order.emplace_back("end");
        return 1u;
    };
    Capture::detail::SetRenderDocApiForTesting(&api);
    const auto frame = [&] {
        draw_rays();
        order.emplace_back("draw");
    };
    auto result = Vk::capture_frame(*vulkan, "god rays", "", frame);
    EXPECT_TRUE(result.capture_started) << result.diagnostic;
    EXPECT_EQ(result.backend, "RenderDoc");
    EXPECT_EQ(order, (std::vector<std::string>{"start", "draw", "end"}));

    // PIX cannot see Vulkan. The frame is still drawn, and nothing claims a capture.
    result = Vk::capture_frame(*vulkan, "god rays", "", frame, Capture::CaptureBackend::PIX);
    EXPECT_FALSE(result.capture_started);
    EXPECT_EQ(result.marker, "luminumbra.capture.ready:god_rays:PIX");
    EXPECT_EQ(order.back(), "draw");
    EXPECT_EQ(starts, 1);
    EXPECT_EQ(ends, 1);
}
} // namespace
