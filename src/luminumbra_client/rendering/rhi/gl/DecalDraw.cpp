#include "../DecalDraw.h"
#include "../../GBufferTargets.h"
#include "../../RenderContext.h"
#include "../../ScentFieldRenderMirror.h"
#include "../../TraceFieldRenderMirror.h"
#include "../DrawResources.h"
#include "../PassResources.h"
#include "LegacyLabels.h"
#include "Resources.h"

#include <array>
#include <glad/glad.h>
#include <vector>

namespace Luminumbra::Rendering::Rhi {
namespace {
constexpr const char* scent_key = "scent";
}

struct DecalDraw::Storage {
    SceneGeometry triangle;
    RenderResourceRegistry resources;
    TextureHandle scent;
    TextureHandle traces;
    std::vector<Vec4> trace_texels; // Only without OpenGL, where an image is written whole.
    std::array<SampledTexture, 3> samples{};
};

DecalDraw::DecalDraw() = default;
DecalDraw::~DecalDraw() = default;

void DecalDraw::init_buffers() {
    if (!storage_)
        storage_ = std::make_unique<Storage>();
    storage_->triangle = SceneGeometry::generated(3);
    if (const auto vao = Gl::Resources::mesh_names(storage_->triangle.handle()).vao)
        Gl::label_gl_object(GL_VERTEX_ARRAY, vao, "ground_decal.vao");
}

void DecalDraw::destroy_buffers() {
    storage_.reset();
    traces_active_ = false;
    active_ = false;
}

void DecalDraw::update_scent(const ScentFieldRenderMirror& mirror) {
    active_ = false;
    if (!mirror.valid || !mirror.any_scent || mirror.cells <= 0)
        return;
    const auto n = static_cast<u32>(mirror.cells);
    if (mirror.rg.size() != static_cast<u64>(n) * n * 2)
        return;

    if (!storage_)
        storage_ = std::make_unique<Storage>();
    auto& registry = storage_->resources;
    auto& scent = storage_->scent;
    const auto* desc = registry.owned_texture_desc(scent_key);
    if (!desc || desc->width != n) {
        if (desc)
            registry.destroy_owned(scent_key);
        scent = create_color(registry,
                             scent_key,
                             {n, n},
                             ColorFormat::RG16,
                             Sampling::LinearClamp,
                             "ground_decal.scent_rg16f",
                             ColorUse::Sampled);
    }
    if (auto* device = PassResources::owner(scent)) {
        if (!device->write(scent, mirror.rg))
            return;
    } else {
        const auto texture = Gl::Resources::name(registry, scent);
        if (!texture)
            return;
        // Supply original float pairs so conversion to RG16F stays with the driver.
        glBindTexture(GL_TEXTURE_2D, texture);
        glTexSubImage2D(
            GL_TEXTURE_2D, 0, 0, 0, mirror.cells, mirror.cells, GL_RG, GL_FLOAT, mirror.rg.data());
        glBindTexture(GL_TEXTURE_2D, 0);
    }
    origin_ = {mirror.origin_x, mirror.origin_z};
    const float span = static_cast<float>(n) * mirror.cell_size;
    inverse_span_ = span > 0.f ? 1.f / span : 0.f;
    active_ = true;
}

TraceView DecalDraw::update_traces(const TraceFieldRenderMirror& mirror) {
    constexpr auto size = TraceFieldRenderMirror::extent;
    if (!mirror.active()) {
        if (storage_ && storage_->traces) {
            storage_->resources.destroy_owned("traces");
            storage_->traces = {};
        }
        traces_active_ = false;
        return {};
    }
    if (!storage_)
        storage_ = std::make_unique<Storage>();
    auto& registry = storage_->resources;
    auto& traces = storage_->traces;
    const bool initialize = !traces;
    if (initialize)
        traces = create_color(registry,
                              "traces",
                              {size, size},
                              ColorFormat::RGBA16,
                              Sampling::Nearest,
                              "ground_decal.traces",
                              ColorUse::Sampled);
    if (auto* device = PassResources::owner(traces)) {
        auto& texels = storage_->trace_texels;
        if (initialize)
            texels.assign(std::size_t{size} * size, Vec4(0.0f));
        for (const auto& [index, texel] : mirror.updates())
            texels[static_cast<std::size_t>(index)] = texel;
        traces_active_ = (!initialize && mirror.updates().empty()) ||
                         device->write(traces, {&texels[0].x, texels.size() * 4});
        return traces_active_ ? TraceView{&mirror, &registry, traces} : TraceView{};
    }
    const auto texture = Gl::Resources::name(registry, traces);
    traces_active_ = texture != 0;
    if (!traces_active_)
        return {};
    if (initialize)
        glClearTexImage(texture, 0, GL_RGBA, GL_FLOAT, nullptr);
    for (const auto& [index, texel] : mirror.updates())
        glTextureSubImage2D(
            texture, 0, index % size, index / size, 1, 1, GL_RGBA, GL_FLOAT, &texel.x);
    return {&mirror, &registry, traces};
}

std::optional<SceneDraw>
DecalDraw::prepare(const RenderContext& ctx,
                   ProgramHandle program,
                   std::optional<GBufferDiagnosticAttachment>& diagnostic_attachment,
                   bool traces) {
    const bool vulkan = without_opengl();
    if (!(traces ? traces_active_ : active_) || !storage_ || !storage_->triangle.handle() ||
        (vulkan ? !program || !ctx.gbuffer_fbo : !Gl::program_name(program)))
        return {};
    if (!ctx.registry)
        return {};
    auto& registry = *ctx.registry;
    const bool direct = !ctx.gbuffer_fbo;
    const auto target =
        vulkan ? ctx.gbuffer_fbo
               : Gl::Resources::inherited_target(registry, direct ? nullptr : ctx.registry);
    if (!target || (!direct && ctx.gbuffer_fbo != target))
        return {};
    const auto inputs = draw_inputs(ctx, registry);
    const auto depth = inputs.shared.sampled_depth;
    const auto own = traces ? storage_->traces : storage_->scent;
    const auto field =
        vulkan ? own
               : Gl::Resources::import_texture(registry,
                                               traces ? "decal.traces" : "decal.scent",
                                               Gl::Resources::name(storage_->resources, own));
    if (!registry.valid(inputs.position) ||
        !(vulkan ? storage_->resources : registry).valid(field) ||
        (depth ? !registry.valid(depth) : (!direct || ctx.far_world_ladder)))
        return {};
    // Reflection order differs from the legacy binding order.
    storage_->samples = {{{"gPosition", inputs.position},
                          {"gDepth", depth, ViewDimension::Image2D, !depth, 2},
                          {"u_scentField", field, ViewDimension::Image2D, false, 1}}};
    const Extent extent{ctx.internal_w(), ctx.internal_h()};
    SceneDraw draw{history_class,
                   registry,
                   program,
                   storage_->triangle.handle(),
                   {target, extent, SceneDestination::InheritedStage},
                   ArrayRange{3}};
    draw.textures = storage_->samples;
    draw.raster = {Topology::Triangles,
                   DepthTest::Disabled,
                   false,
                   Cull::None,
                   traces ? SceneBlend::SourceAlpha : SceneBlend::SourceAlphaAdditive};
    if (vulkan) {
        draw.target.first_color = 2;
        if (const auto* capture = GBufferDiagnosticCapture::Current()) {
            diagnostic_attachment.emplace(target, DiagnosticExtent{extent.width, extent.height});
            draw.target.diagnostic_ids = static_cast<bool>(capture->attached_target());
        }
        return draw;
    }
    GLint output = 0;
    glGetIntegerv(GL_DRAW_BUFFER0, &output);
    // A direct single-color host may supply a standalone albedo target.
    if (!direct || output != GL_COLOR_ATTACHMENT0)
        draw.target.first_color = 2;
    if (auto* capture = GBufferDiagnosticCapture::Current()) {
        if (!Gl::validate_stage(draw)) {
            capture->abort();
            return {};
        }
        diagnostic_attachment.emplace(Gl::Resources::name(registry, target),
                                      Gl::Resources::name(registry, inputs.position),
                                      DiagnosticExtent{extent.width, extent.height});
        GLint ids = 0;
        glGetIntegerv(GL_DRAW_BUFFER6, &ids);
        draw.target.diagnostic_ids = ids == GL_COLOR_ATTACHMENT6;
    }
    return draw;
}

} // namespace Luminumbra::Rendering::Rhi
