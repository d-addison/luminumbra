#include "HizPyramidPass.h"
#include "../HizPyramidReference.h"
#include "FoliagePass.h"
#include "LuminanceMeterPass.h"
#include "PassGlHelpers.h"
#include "app/FrameAttribution.h"
#include "core/Log.h"
#include "core/Profiler.h"
#include "luminumbra_common/core/CaptureContentPaths.h"
#include "rendering/rhi/GraphicsDevice.h"

#include <cstdint>
#include <filesystem>
#include <sstream>

namespace Luminumbra::Rendering {

namespace {
constexpr u32 kWorkgroupSize = 8; // Matches local_size_x and local_size_y in hiz_pyramid.comp.
constexpr const char* kShaderPath = "res/shaders/hiz_pyramid.comp";
} // namespace

bool HizPyramidPass::ensure_program(const std::filesystem::path& root_path) {
    if (m_program) {
        return true;
    }
    const Client::Attribution::PhaseScope shader_phase(Client::Attribution::Phase::ShaderLoad);
    const Filesystem::ContentInput file(root_path / kShaderPath);
    if (!file) {
        LUMINUMBRA_CORE_ERROR("hiz_pyramid: missing {}", kShaderPath);
        return false;
    }
    std::stringstream source;
    source << file.rdbuf();
    m_program = create_compute_program(source.str().c_str());
    if (!m_program) {
        LUMINUMBRA_CORE_ERROR("hiz_pyramid: compute compile failed; pass disabled for this frame");
        return false;
    }
    m_program.label("shader.hiz_pyramid");
    using Rhi::ValueType;
    if (!Rhi::prepare_compute(
            m_program.handle(),
            {.samples = {{"u_src", Rhi::ViewDimension::Image2D, false, "u_src_level"}},
             .images = {{Rhi::ImageFormat::R32Float, Rhi::Access::Write}},
             .constants = {{"u_src_size", ValueType::Int2},
                           {"u_dst_size", ValueType::Int2},
                           {"u_copy", ValueType::Int}}})) {
        m_program.reset();
        return false;
    }
    return true;
}

bool HizPyramidPass::ensure_pyramid(std::uint32_t width, std::uint32_t height) {
    if (m_pyramid.handle() && m_width == width && m_height == height)
        return true;
    m_pyramid.reset();
    m_level_count = 0;
    const std::uint32_t levels = Hiz::LevelCount(width, height);
    if (!m_pyramid.allocate({Rhi::ImageFormat::R32Float, width, height, 1, levels},
                            "hiz_pyramid.texture"))
        return false;
    m_width = width;
    m_height = height;
    m_level_count = levels;
    return true;
}

bool HizPyramidPass::prewarm(const std::filesystem::path& root_path) {
    if (!m_enabled) {
        return false;
    }
    return ensure_program(root_path);
}

HizPyramidPass::Status HizPyramidPass::execute(const Input& input,
                                               const std::filesystem::path& root_path,
                                               const GpuPassTimer* timer) {
    LUMIN_PROFILE_ZONE_N("GL HizPyramidPass.execute");
    if (!m_enabled) {
        return Status::Disabled;
    }
    if (!input.depth_texture || !input.resources || input.width == 0 || input.height == 0) {
        return Status::Failed;
    }
    if (!ensure_program(root_path) || !ensure_pyramid(input.width, input.height)) {
        return Status::Failed;
    }

    const PassGl::ScopedDebugGroup group("hiz_pyramid");
    if (timer != nullptr) {
        timer->begin();
    }
    auto& encoder = Rhi::current_device().graphics();
    bool built = true;
    for (std::uint32_t level = 0; level < m_level_count; ++level) {
        const Hiz::Extent destination = Hiz::LevelExtent(m_width, m_height, level);
        const bool copy = level == 0;
        const Hiz::Extent source =
            copy ? Hiz::Extent{m_width, m_height} : Hiz::LevelExtent(m_width, m_height, level - 1);
        const Rhi::SampleView sample[]{
            {copy ? input.depth_texture : m_pyramid.handle(), copy ? 0u : level - 1}};
        const Rhi::StorageView output[]{
            {m_pyramid.handle(), level, Rhi::NextUse::Sample | Rhi::NextUse::Storage}};
        const Rhi::ComputeValue constants[]{glm::ivec2(source.width, source.height),
                                            glm::ivec2(destination.width, destination.height),
                                            copy ? 1 : 0};
        built = encoder.dispatch({.program = m_program.handle(),
                                  .x = (destination.width + kWorkgroupSize - 1) / kWorkgroupSize,
                                  .y = (destination.height + kWorkgroupSize - 1) / kWorkgroupSize,
                                  .resources = input.resources,
                                  .samples = sample,
                                  .images = output,
                                  .constants = constants,
                                  .exit = Rhi::ComputeExit::UnbindImagesAndSamples});
        if (!built)
            break;
    }
    if (timer != nullptr) {
        timer->end();
    }
    return built ? Status::Built : Status::Failed;
}

void HizPyramidPass::destroy() {
    m_program.reset();
    m_pyramid.reset();
    m_width = 0;
    m_height = 0;
    m_level_count = 0;
}

} // namespace Luminumbra::Rendering
