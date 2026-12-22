#include "LuminanceMeterPass.h"
#include "app/FrameAttribution.h"
#include "core/Profiler.h"
#include "luminumbra_common/core/CaptureContentPaths.h"
#include "rendering/rhi/GraphicsDevice.h"

#include "core/Log.h"
#include "rendering/Shader.h"

#include <fstream>
#include <sstream>

namespace Luminumbra::Rendering {

namespace {
// Matches the 512-byte info-log buffer the pass used before the shared factory.
constexpr std::size_t kLuminanceInfoLogChars = 511;
} // namespace

Rhi::Program create_compute_program(const char* compute_source) {
    auto result = CreateCachedComputeProgram(compute_source);
    if (result.failure == ComputeProgramFailure::Compile) {
        LUMINUMBRA_CORE_ERROR("Compute shader compilation failed: {}",
                              result.log.substr(0, kLuminanceInfoLogChars));
    } else if (result.failure == ComputeProgramFailure::Link) {
        LUMINUMBRA_CORE_ERROR("Compute program linking failed: {}",
                              result.log.substr(0, kLuminanceInfoLogChars));
    }
    return std::move(result.program);
}

LuminanceMeterPass::LuminanceMeterPass() = default;
LuminanceMeterPass::~LuminanceMeterPass() = default;

bool LuminanceMeterPass::ensure_reduce_program(const std::filesystem::path& root_path) {
    if (!m_reduce_program) {
        const Client::Attribution::PhaseScope shader_phase(Client::Attribution::Phase::ShaderLoad);
        // Build the reduce kernel and 1-float SSBO during world-entry prewarm, or
        // lazily on the first metered frame when prewarm did not run.
        Filesystem::ContentInput file(root_path / "res/shaders/luminance_reduce.comp");
        if (!file) {
            LUMINUMBRA_CORE_ERROR("luminance_meter: missing res/shaders/luminance_reduce.comp");
            return false;
        }
        std::stringstream source;
        source << file.rdbuf();
        m_reduce_program = create_compute_program(source.str().c_str());
        if (!m_reduce_program) {
            LUMINUMBRA_CORE_ERROR("luminance_meter: compute compile failed; metering disabled");
            return false;
        }
        m_reduce_program.label("shader.luminance_reduce");
        if (!Rhi::prepare_compute(m_reduce_program.handle(),
                                  {.samples = {{"u_scene", Rhi::ViewDimension::Image2D}},
                                   .buffers = {{1, Rhi::Access::Write, sizeof(float)}}}) ||
            !m_reduce_ssbo.allocate(
                sizeof(float), "luminance_reduce.ssbo", Rhi::BufferUsage::ReadbackSource)) {
            m_reduce_program.reset();
            return false;
        }
    }
    return true;
}

bool LuminanceMeterPass::prewarm(const RenderContext& ctx, const std::filesystem::path& root_path) {
    if (ctx.frozen_replay) {
        return false;
    }
    return ensure_reduce_program(root_path);
}

bool LuminanceMeterPass::execute(const RenderContext& ctx, const std::filesystem::path& root_path) {
    LUMIN_PROFILE_ZONE_N("GL LuminanceMeterPass.execute");
    if (!ensure_reduce_program(root_path)) {
        return false;
    }
    const Rhi::SampleView scene[]{{ctx.fullscreen.scene.color}};
    const Rhi::BufferView output[]{
        {m_reduce_ssbo.handle(), Rhi::NextUse::Storage | Rhi::NextUse::CopySource}};
    if (!Rhi::current_device().graphics().dispatch({.program = m_reduce_program.handle(),
                                                    .x = 1,
                                                    .resources = ctx.registry,
                                                    .samples = scene,
                                                    .buffers = output,
                                                    .exit = Rhi::ComputeExit::UnbindBuffers}))
        return false;
    if (m_readback.ensure(sizeof(float), 3) && m_readback.begin()) {
        m_readback.copy_region(m_reduce_ssbo.handle(), 0, 0, sizeof(float));
        m_readback.submit(m_history.next_write().generation);
    }
    return true;
}

bool LuminanceMeterPass::consume(const void** out_ptr, std::size_t* out_bytes) {
    // A submission from the old view may finish after the cut. Check its
    // generation before exposing the mapped value to the adaptation servo.
    std::uint64_t generation = 0;
    const void* value = nullptr;
    std::size_t bytes = 0;
    const auto pending = m_history.next_write();
    if (!out_ptr || !out_bytes || !m_readback.consume(&value, &bytes, &generation) ||
        generation != pending.generation || bytes < sizeof(float))
        return false;
    HistoryWrites writes;
    writes.set(static_cast<std::size_t>(HistoryResource::Exposure));
    if (!m_history.publish(pending, writes))
        return false;
    *out_ptr = value;
    *out_bytes = bytes;
    return true;
}

void LuminanceMeterPass::destroy() {
    invalidate_history(HistoryReset::DeviceReset);
    m_reduce_program.reset();
    m_reduce_ssbo.reset();
    m_readback.shutdown();
}

} // namespace Luminumbra::Rendering
