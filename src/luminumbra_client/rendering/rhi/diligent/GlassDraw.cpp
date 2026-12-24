#include "../GlassDraw.h"
#include "../../RenderInputs.h"
#include "ForwardIdentities.h"
#include "FullscreenDevice.h"

#include "TextureView.h"

#include <algorithm>
#include <cmath>
#include <glm/gtc/type_ptr.hpp>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {
namespace {
using namespace Diligent;

constexpr std::uint32_t pane_vertices = 6;
constexpr float nothing[] = {0, 0, 0, 0};
constexpr float uncovered[] = {1, 1, 1, 1};

bool image_fits(const ITexture* image, Extent extent) {
    return image && image->GetDesc().Type == RESOURCE_DIM_TEX_2D &&
           image->GetDesc().Width == extent.width && image->GetDesc().Height == extent.height;
}

bool valid(const RuntimeGlassBatch& batch) {
    return !batch.models.empty() && batch.indices && batch.material.valid() &&
           batch.material.alpha_mode == Authoring::LMeshAlphaMode::Blend &&
           (batch.optics.transmission == 0 || batch.optics.valid());
}
} // namespace

const FullscreenDevice::GlassImages* FullscreenDevice::glass_images(TargetHandle handle,
                                                                    Extent extent) {
    if (!handle || !extent.width || !extent.height)
        return nullptr;
    const auto* known = lookup(glass_, handle);
    if (known && image_fits(known->accum, extent))
        return known;
    const auto [width, height] = extent;
    GlassImages created{
        handle,
        device_.create_target("Glass color", width, height, TEX_FORMAT_RGBA16_FLOAT),
        device_.create_target("Glass reveal", width, height, TEX_FORMAT_R16_FLOAT)};
    if (!created.accum || !created.reveal)
        return nullptr;
    store(glass_, std::move(created));
    return lookup(glass_, handle);
}

// The images of glass belong to its target.
void FullscreenDevice::drop_target(TargetHandle target) {
    std::erase_if(glass_, [&](const auto& known) { return known.handle == target; });
}

bool FullscreenDevice::plan_glass(const GlassAccum& draw, Program& program, Steps& steps) {
    const auto* target = glass_images(draw.targets, draw.extent);
    const auto* depth = images_.find(draw.depth);
    const auto* opaque = images_.find(draw.opaque);
    if (!target || !depth || !image_fits(depth->texture, draw.extent) || !opaque ||
        !image_fits(opaque->texture, draw.extent))
        return refuse("the glass targets or the opaque scene are not registered");
    Views views;
    if (!empty_views(program, views))
        return false;
    give(program, views, "u_opaqueScene", opaque->view);

    Step step;
    if (!resolve_masks(draw.transparency, draw.extent, false, step))
        return false;
    step.extent = draw.extent;
    step.outputs = {target->accum, target->reveal, nullptr};
    step.clears = {nothing, uncovered, nullptr};
    step.depth = depth->texture;
    step.state.depth_test = DepthTest::Greater;
    step.state.blending[0] = {
        true, BLEND_FACTOR_ONE, BLEND_FACTOR_ONE, BLEND_FACTOR_ONE, BLEND_FACTOR_ONE};
    step.state.blending[1] = {true,
                              BLEND_FACTOR_ZERO,
                              BLEND_FACTOR_INV_SRC_ALPHA,
                              BLEND_FACTOR_ZERO,
                              BLEND_FACTOR_INV_SRC_ALPHA};
    const bool track = static_cast<bool>(draw.transparency);
    if (track) {
        const auto* sampled_depth = images_.find(draw.sampled_depth);
        const auto* motion = images_.find(draw.motion);
        if (!sampled_depth || !motion || !image_fits(sampled_depth->texture, draw.extent) ||
            !image_fits(motion->texture, draw.extent))
            return refuse("the glass depth or motion image is not registered");
        // This mask is made later in the frame. Until then it counts the layers.
        step.outputs[2] = texture(draw.transparency.disocclusion);
        step.clears[2] = nothing;
        step.state.blending[2] = step.state.blending[0];
        give(program, views, "u_opaqueDepth", sampled_depth->view);
        give(program, views, "u_opaqueMotion", motion->view);
        set_uniform(program.handle, "u_previousViewProjection", draw.previous_view_projection);
        set_uniform(program.handle, "u_transformsChanged", int{draw.transforms_changed});
    }
    set_uniform(program.handle, "u_mesh", 0);
    set_uniform(program.handle, "u_runtimeMesh", 0);
    set_uniform(program.handle, "u_lodFade", 0);
    set_uniform(program.handle, "u_view", draw.view);
    set_uniform(program.handle, "u_projection", draw.projection);
    set_uniform(program.handle, "u_trackGlass", int{track});
    set_uniform(program.handle, "u_screenSize", glm::vec2(draw.extent.width, draw.extent.height));
    set_uniform(program.handle, "u_cameraPos", draw.camera);
    set_uniform(program.handle, "u_refractionStrength", .35f);

    if (!draw.panes.empty()) {
        const auto* mesh = lookup(geometry_, draw.pane);
        if (!mesh || mesh->indices || mesh->count < pane_vertices)
            return refuse("the glass pane is not registered");
        // The shader names two inputs that a pane never reads. OpenGL fills them with
        // zeros, and any other numbers would do as well, so they repeat the position.
        auto pane = step;
        use(*mesh, pane);
        pane.count = pane_vertices;
        auto& attributes = pane.state.layout.attributes;
        const auto position = std::ranges::find(attributes, 0u, &VertexLayout::Attribute::location);
        if (position == attributes.end())
            return refuse("the glass pane has no position");
        const auto known = *position;
        for (const auto& input : program.source.inputs)
            if (std::ranges::find(attributes, input.location, &VertexLayout::Attribute::location) ==
                attributes.end()) {
                auto repeated = known;
                repeated.location = input.location;
                attributes.push_back(repeated);
            }
        for (const auto& item : draw.panes) {
            set_uniform(program.handle, "u_model", item.model);
            set_uniform(program.handle, "u_tint", item.tint);
            set_uniform(program.handle, "u_thickness", item.thickness);
            set_uniform(program.handle, "u_opacity", item.opacity);
            if (auto* capture = GBufferDiagnosticCapture::Current())
                capture->write_current({.mesh_path = {},
                                        .shader_variant = "glass_oit",
                                        .chunk = {},
                                        .lod = 0,
                                        .ownership = DiagnosticOwnership::Live,
                                        .pass = DiagnosticPass::Forward,
                                        .provenance = DiagnosticProvenance::Mesh,
                                        .generated_mesh = "glass/unit-pane"});
            if (!prepare(program, views, pane, steps))
                return false;
            pane.clears = step.clears = {}; // Only the first draw may clear.
        }
    }
    return plan_glass_meshes(draw, program, views, step, steps);
}

bool FullscreenDevice::plan_glass_meshes(
    const GlassAccum& draw, Program& program, const Views& views, Step& next, Steps& steps) {
    if (draw.meshes.authored &&
        !plan_static_glass(draw.meshes.authored, program, views, next, steps))
        return false;
    if (!draw.meshes.runtime.empty()) {
        set_uniform(program.handle, "u_mesh", 1);
        set_uniform(program.handle, "u_runtimeMesh", 1);
    }
    for (const auto& batch : draw.meshes.runtime) {
        const auto* mesh = lookup(geometry_, batch.geometry);
        if (!valid(batch) || !mesh || !mesh->indices || mesh->count != batch.indices)
            return refuse("a glass mesh is not registered or its material is not glass");
        const auto& material = batch.material;
        const auto& optics = batch.optics;
        set_uniform(program.handle, "u_lodFade", batch.fade);
        set_uniform(program.handle, "u_baseFactor", glm::make_vec4(material.base_color.data()));
        set_uniform(program.handle,
                    "u_emissiveFactor",
                    glm::make_vec3(material.emissive.data()) * material.emission_intensity);
        set_uniform(
            program.handle,
            "u_glass",
            glm::vec4(
                optics.transmission, optics.ior, optics.thickness, optics.attenuation_distance));
        set_uniform(
            program.handle, "u_attenuation", glm::make_vec3(optics.attenuation_color.data()));
        set_uniform(program.handle, "u_roughnessFactor", optics.roughness);
        set_uniform(program.handle, "u_runtimeBase", int{static_cast<bool>(mesh->base)});
        set_uniform(program.handle, "u_runtimeEmission", int{static_cast<bool>(mesh->emission)});
        auto maps = views;
        if (const auto* base = images_.find(mesh->base))
            give(program, maps, "u_baseColor", base->view);
        if (const auto* emission = images_.find(mesh->emission))
            give(program, maps, "u_emissive", emission->view);
        for (const auto& model : batch.models) {
            const glm::mat3 linear(model);
            const float determinant = glm::determinant(linear);
            if (!std::isfinite(determinant) || determinant == 0)
                continue;
            set_uniform(program.handle, "u_model", model);
            set_uniform(program.handle, "u_normal", glm::transpose(glm::inverse(linear)));
            if (auto* capture = GBufferDiagnosticCapture::Current()) {
                const bool missing = batch.mesh_path.empty() && batch.generated_mesh.empty();
                capture->write_current({.mesh_path = batch.mesh_path,
                                        .shader_variant = "glass_oit",
                                        .chunk = {},
                                        .lod = batch.lod,
                                        .ownership = DiagnosticOwnership::Live,
                                        .pass = DiagnosticPass::Forward,
                                        .provenance = missing ? DiagnosticProvenance::Unsupported
                                                              : DiagnosticProvenance::Mesh,
                                        .generated_mesh = batch.generated_mesh});
            }
            auto step = next;
            use(*mesh, step);
            step.state.cull = determinant < 0 ? Cull::BackMirrored : Cull::Back;
            if (!prepare(program, maps, std::move(step), steps))
                return false;
            next.clears = {};
        }
    }
    // If every mesh is flat, the images are still cleared, or old glass would show.
    if (steps.empty())
        steps.push_back(next);
    return true;
}

bool FullscreenDevice::draw_glass(const GlassAccum& draw) {
    if (!draw.meshes && draw.panes.empty())
        return refuse("there is no glass to draw");
    // The attachment needs the images of the target, so they are made first.
    if (!glass_images(draw.targets, draw.extent))
        return refuse("the glass targets are not registered");
    const ForwardIdentities identities(
        draw.program, draw.diagnostic_source, draw.targets, draw.extent);
    auto* program = lookup(programs_, identities.program());
    if (!program)
        return refuse("the glass program is not registered");
    const auto kept = program->values;
    parameter_error_.clear();
    Steps steps;
    if (!plan_glass(draw, *program, steps) ||
        (!parameter_error_.empty() && !refuse(parameter_error_))) {
        program->values = kept;
        return false;
    }
    return record(steps);
}

bool FullscreenDevice::plan_glass_resolve(const GlassResolve& draw,
                                          Program& program,
                                          Steps& steps) {
    const auto* glass = lookup(glass_, draw.targets);
    const auto* target = images_.find(draw.destination);
    const auto* quad = lookup(geometry_, draw.quad);
    if (!glass || !image_fits(glass->accum, draw.extent))
        return refuse("no glass was drawn at this size");
    if (!target || !image_fits(target->color, draw.extent) || !quad || quad->count != quad_vertices)
        return refuse("the glass destination or the quad is not registered");
    Views views;
    if (!empty_views(program, views))
        return false;
    TextureViewDesc desc;
    desc.Name = "Glass input";
    desc.ViewType = TEXTURE_VIEW_SHADER_RESOURCE;
    const auto read = [&](std::string_view name, ITexture* image) {
        Ref<ITextureView> view;
        image->CreateView(desc, &view);
        if (view)
            view->SetSampler(images_.sampler(Filter::Nearest, Wrap::Clamp));
        give(program, views, name, view);
    };
    read("u_accum", glass->accum);
    read("u_reveal", glass->reveal);
    Step step;
    use(*quad, step);
    step.extent = draw.extent;
    step.outputs[0] = target->color;
    if (!resolve_masks(draw.transparency, draw.extent, true, step))
        return false;
    if (const auto* mask = images_.find(draw.transparency.disocclusion))
        give(program, views, "u_divergence", mask->view);
    const bool keep = draw.preserve_alpha;
    step.state.blending[0] = {true,
                              BLEND_FACTOR_SRC_ALPHA,
                              BLEND_FACTOR_INV_SRC_ALPHA,
                              keep ? BLEND_FACTOR_ZERO : BLEND_FACTOR_SRC_ALPHA,
                              keep ? BLEND_FACTOR_ONE : BLEND_FACTOR_INV_SRC_ALPHA};
    return prepare(program, views, std::move(step), steps);
}

bool FullscreenDevice::resolve_glass(const GlassResolve& draw) {
    auto* program = lookup(programs_, draw.program);
    if (!program)
        return refuse("the glass resolve program is not registered");
    Steps steps;
    if (!plan_glass_resolve(draw, *program, steps))
        return false;
    return record(steps);
}
} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
