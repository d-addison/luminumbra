#include "../ParticleDraw.h"
#include "../../RenderResourceRegistry.h"
#include "ForwardIdentities.h"
#include "FullscreenDevice.h"

#include <algorithm>
#include <cstddef>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {
namespace {
using namespace Diligent;

// Rotation is read twice: as an angle, and as the raw code that marks ambient dust.
const VertexLayout& billboard_layout() {
    constexpr auto at = [](std::size_t offset) {
        return static_cast<std::uint32_t>(offset);
    };
    static const VertexLayout layout{
        {{0, 0, 3, VT_FLOAT32, false, at(offsetof(ParticleInstance, pos))},
         {1, 0, 1, VT_FLOAT32, false, at(offsetof(ParticleInstance, size))},
         {2, 0, 4, VT_UINT8, true, at(offsetof(ParticleInstance, color))},
         // One word: the layer, then rotation and streak. The shader takes it apart.
         {3, 0, 1, VT_UINT32, false, at(offsetof(ParticleInstance, atlas_layer))},
         {7, 1, 4, VT_FLOAT32, false, at(offsetof(ParticleMotionHistory, prev_pos))}},
        {{sizeof(ParticleInstance), true}, {sizeof(ParticleMotionHistory), true}},
        true};
    return layout;
}
} // namespace

bool FullscreenDevice::write_particles(GeometryHandle handle,
                                       std::size_t ring,
                                       std::span<const ParticleInstance> instances,
                                       std::span<const ParticleMotionHistory> history) {
    if (!handle || ring >= ParticleBuffers::kRingFrames || instances.empty() ||
        instances.size() > ParticleBuffers::kMaxInstances || history.size() != instances.size())
        return false;
    if (!lookup(particles_, handle))
        store(particles_,
              Particles{handle, std::vector<ParticleRing>(ParticleBuffers::kRingFrames)});
    auto& slot = lookup(particles_, handle)->rings[ring];
    const auto write = [&](Ref<IBuffer>& buffer, std::span<const std::byte> bytes) {
        if (!buffer || buffer->GetDesc().Size < bytes.size()) {
            BufferDesc desc;
            desc.Name = "Particles";
            desc.Size = bytes.size();
            desc.BindFlags = BIND_VERTEX_BUFFER;
            desc.Usage = USAGE_DEFAULT;
            buffer.Release();
            device_.device().CreateBuffer(desc, nullptr, &buffer);
        }
        if (buffer)
            device_.context().UpdateBuffer(
                buffer, 0, bytes.size(), bytes.data(), RESOURCE_STATE_TRANSITION_MODE_TRANSITION);
        return static_cast<bool>(buffer);
    };
    const bool ready = write(slot.instances, std::as_bytes(instances)) &&
                       write(slot.history, std::as_bytes(history));
    slot.count = ready ? static_cast<std::uint32_t>(instances.size()) : 0;
    return ready;
}

bool FullscreenDevice::plan_particles(const ParticleDraw& draw, Program& program, Steps& steps) {
    const auto* billboards = lookup(particles_, draw.geometry);
    if (!billboards || draw.ring >= billboards->rings.size() || !draw.count ||
        draw.count > billboards->rings[draw.ring].count)
        return refuse("the particles are not registered");
    const auto& ring = billboards->rings[draw.ring];
    const auto* target = images_.find(draw.target);
    if (!target || !target->color)
        return refuse("the particle target is not registered");
    const auto& size = target->color->GetDesc();
    if (size.Width != draw.extent.width || size.Height != draw.extent.height)
        return refuse("the particle target has another size");
    // Dust is lit from three images. They come together or not at all.
    const auto lit = [](const SampledTexture& input) {
        return static_cast<bool>(input.texture);
    };
    if (!lit(draw.textures[0]) ||
        (std::any_of(draw.textures.begin() + 1, draw.textures.end(), lit) &&
         !std::ranges::all_of(draw.textures, lit)))
        return refuse("the particle images are incomplete");
    Views views;
    if (!set_parameters(program, draw.write) || !resolve_inputs(program, draw.textures, views))
        return false;

    Step step;
    step.state.layout = billboard_layout();
    step.vertices = {ring.instances, ring.history};
    step.count = 4;
    step.instances = static_cast<std::uint32_t>(draw.count);
    step.extent = draw.extent;
    step.outputs[0] = target->color;
    step.depth = target->depth;
    step.state.depth_test = step.depth ? DepthTest::GreaterEqual : DepthTest::None;
    // Any fragment covers the dome of the lit scene. Other targets keep their alpha.
    const bool covers_scene = draw.target == draw.resources.fbo("lighting_fbo");
    step.state.blending[0] = {true,
                              BLEND_FACTOR_ONE,
                              BLEND_FACTOR_INV_SRC_ALPHA,
                              BLEND_FACTOR_ZERO,
                              covers_scene ? BLEND_FACTOR_ZERO : BLEND_FACTOR_ONE};
    if (draw.motion_target) {
        step.outputs[1] = texture(draw.motion_target);
        if (!step.outputs[1] || step.outputs[1]->GetDesc().Format != TEX_FORMAT_RG16_FLOAT)
            return refuse("the particle motion image is not registered");
    }
    if (auto* capture = GBufferDiagnosticCapture::Current())
        capture->write_current({.mesh_path = {},
                                .shader_variant = "magical_particles",
                                .chunk = {},
                                .lod = 0,
                                .ownership = DiagnosticOwnership::Live,
                                .pass = DiagnosticPass::Forward,
                                .provenance = DiagnosticProvenance::Mesh,
                                .generated_mesh = "particles/instanced-billboards"});
    return prepare(program, views, std::move(step), steps);
}

bool FullscreenDevice::draw_particles(const ParticleDraw& draw) {
    if (draw.topology != ParticleTopology::BillboardStrip)
        return refuse("particles are only drawn as billboards on Vulkan");
    const ForwardIdentities identities(
        draw.program, draw.diagnostic_source, draw.target, draw.extent);
    auto* program = lookup(programs_, identities.program());
    if (!program)
        return refuse("the particle program is not registered");
    const auto kept = program->values;
    Steps steps;
    if (!plan_particles(draw, *program, steps)) {
        program->values = kept;
        return false;
    }
    return record(steps);
}
} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
