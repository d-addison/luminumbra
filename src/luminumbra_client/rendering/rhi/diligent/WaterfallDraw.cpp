#include "../WaterfallDraw.h"
#include "../../Shader.h"
#include "ForwardIdentities.h"
#include "FullscreenDevice.h"

#include <algorithm>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {
namespace {
using namespace Diligent;

constexpr std::uint32_t site_vertices = 12; // A sheet and its plunge pool.
constexpr std::array sheet_parameters{
    "u_live_factor", "u_crest_y", "u_foot_y", "u_sheet_frame", "u_sheet_extent"};
} // namespace

bool FullscreenDevice::plan_waterfalls(const WaterfallDraw& draw, Program& program, Steps& steps) {
    const auto* sites = lookup(geometry_, draw.geometry);
    if (!sites || sites->indices || sites->count != draw.submitted.size() * site_vertices)
        return refuse("the waterfall geometry is not registered");
    // Strictly increasing, as the pass bakes them. This also bounds their number.
    std::size_t next = 0;
    for (const auto& sheet : draw.sheets) {
        if (sheet.index < next || sheet.index >= draw.submitted.size())
            return refuse("the waterfall sheets are out of order");
        next = sheet.index + 1;
    }
    if (draw.window && draw.target)
        return refuse("waterfalls cannot go to the window and an image");
    const auto* target = output(draw.target, draw.window);
    if (!target || !target->color)
        return refuse(draw.window ? "there is no Vulkan window"
                                  : "the waterfall target is not registered");
    const auto& size = target->color->GetDesc();
    if (size.Width != draw.extent.width || size.Height != draw.extent.height)
        return refuse("the waterfall target has another size");
    for (const auto* name : sheet_parameters)
        if (!program.source.locate(name))
            return refuse("the waterfall program has no '" + std::string(name) + "'");
    if (!set_parameters(program, draw.write))
        return false;

    Step step;
    use(*sites, step);
    step.outputs[0] = target->color;
    step.depth = target->depth;
    step.extent = draw.extent;
    step.count = site_vertices;
    step.state.depth_test = step.depth ? DepthTest::Greater : DepthTest::None;
    step.state.blending[0] = {true,
                              BLEND_FACTOR_SRC_ALPHA,
                              BLEND_FACTOR_INV_SRC_ALPHA,
                              BLEND_FACTOR_SRC_ALPHA,
                              BLEND_FACTOR_INV_SRC_ALPHA};
    // A sheet hugs the cliff behind it. This pulls it toward the camera.
    step.state.depth_bias = 1;
    step.state.slope_bias = 1;
    const Views views(program.source.samplers.size());
    for (const auto& [index, uniforms] : draw.sheets) {
        const auto write = [&, &values = uniforms](ProgramHandle handle) {
            set_uniform(handle, sheet_parameters[0], values.live_factor);
            set_uniform(handle, sheet_parameters[1], values.crest_y);
            set_uniform(handle, sheet_parameters[2], values.foot_y);
            set_uniform(handle, sheet_parameters[3], values.frame);
            set_uniform(handle, sheet_parameters[4], values.extent);
        };
        if (!set_parameters(program, ParameterWriter(write)))
            return false;
        auto sheet = step;
        sheet.first = static_cast<std::uint32_t>(index) * site_vertices;
        auto* capture = GBufferDiagnosticCapture::Current();
        if (!capture) {
            if (!prepare(program, views, std::move(sheet), steps))
                return false;
            continue;
        }
        // As on OpenGL, the falling sheet and its pool have an identity each.
        sheet.count = site_vertices / 2;
        const auto name = "waterfall/sheet-pool/" + std::to_string(index);
        for (const auto& mesh : {name, name + "/pool"}) {
            capture->write_current({.mesh_path = {},
                                    .shader_variant = "waterfall",
                                    .chunk = {},
                                    .lod = 0,
                                    .ownership = DiagnosticOwnership::Live,
                                    .pass = DiagnosticPass::Forward,
                                    .provenance = DiagnosticProvenance::Mesh,
                                    .generated_mesh = mesh});
            if (!prepare(program, views, sheet, steps))
                return false;
            sheet.first += sheet.count;
        }
    }
    return true;
}

bool FullscreenDevice::draw_waterfalls(const WaterfallDraw& draw) {
    if (!draw.diagnostic_source || draw.diagnostic_source->handle() != draw.program)
        return refuse("the waterfall program is not registered");
    if (draw.sheets.empty() && GBufferDiagnosticCapture::Current())
        return true;
    const ForwardIdentities identities(
        draw.program, draw.diagnostic_source, draw.target, draw.extent);
    auto* program = lookup(programs_, identities.program());
    if (!program)
        return refuse("the waterfall program is not registered");
    const auto kept = program->values;
    Steps steps;
    if (!plan_waterfalls(draw, *program, steps)) {
        program->values = kept;
        return false;
    }
    if (!record(steps))
        return false;
    for (const auto& sheet : draw.sheets)
        draw.submitted[sheet.index] = 1;
    return true;
}
} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
