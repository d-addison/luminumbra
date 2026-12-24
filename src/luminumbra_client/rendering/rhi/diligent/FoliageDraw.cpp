#include "../FoliageDraw.h"
#include "../../RenderFrameTypes.h"
#include "../../SurfaceWeatherFrame.h"
#include "../AsyncReadbackRing.h"
#include "../SceneDraw.h"
#include "FullscreenDevice.h"

#include <array>
#include <cstddef>
#include <cstring>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {
namespace {
using namespace Diligent;

constexpr std::uint32_t blade_vertices = 12;
constexpr std::size_t ramp_words = 3; // Red, green and blue keys, packed.
constexpr const char* ramp_name = "u_seasonRamps";
constexpr const char* cover_pages = "u_coverPage";
constexpr std::array<const char*, 3> cover_images = {"u_coverColor", "u_coverNormal", "u_coverOrm"};

// Diligent has no transform feedback, so the vertex stage stores the same eight numbers for
// each vertex itself. It runs before the flip for Vulkan, so the position is that of OpenGL.
constexpr std::uint32_t feedback_binding = 15;
constexpr const char* feedback_first = "lumin_first";
constexpr std::string_view feedback_main = R"(
layout(std430, binding = 15) writeonly buffer LuminFeedback { float lumin_feedback[]; };
uniform int lumin_first;
void main() {
    lumin_foliage_main();
    int at = ((gl_InstanceID - lumin_first) * 12 + gl_VertexID) * 8;
    lumin_feedback[at] = vs_out.worldPos.x;
    lumin_feedback[at + 1] = vs_out.worldPos.y;
    lumin_feedback[at + 2] = vs_out.worldPos.z;
    lumin_feedback[at + 3] = vs_out.heightT;
    lumin_feedback[at + 4] = gl_Position.x;
    lumin_feedback[at + 5] = gl_Position.y;
    lumin_feedback[at + 6] = gl_Position.z;
    lumin_feedback[at + 7] = gl_Position.w;
}
)";

const VertexLayout& blade_layout() {
    constexpr auto at = [](std::size_t offset) {
        return static_cast<std::uint32_t>(offset);
    };
    static const VertexLayout layout{
        {{0, 0, 3, VT_FLOAT32, false, at(offsetof(FoliageInstance, pos))},
         {1, 0, 2, VT_FLOAT32, false, at(offsetof(FoliageInstance, size))},
         {2, 0, 4, VT_UINT8, true, at(offsetof(FoliageInstance, color))},
         {3, 0, 2, VT_FLOAT32, false, at(offsetof(FoliageInstance, sway))},
         {4, 0, 1, VT_FLOAT16, false, at(offsetof(FoliageInstance, phase))},
         {5, 0, 1, VT_FLOAT16, false, at(offsetof(FoliageInstance, facing))},
         {6, 0, 1, VT_FLOAT32, false, at(offsetof(FoliageInstance, rampIndex))}},
        {{sizeof(FoliageInstance), true}}};
    return layout;
}

// The parameters of the OpenGL draw, by the same names.
template<class Set>
void set_blade_parameters(const FoliageDraw& draw, const Set& set) {
    auto steady = draw.projection;
    steady[2][0] -= draw.jitter_ndc.x;
    steady[2][1] -= draw.jitter_ndc.y;
    set("u_view", draw.view);
    set("u_projection", draw.projection);
    set("u_cameraPos", draw.camera);
    set("u_time", draw.time);
    set("u_prevTime", draw.prev_time);
    set("u_prev_view_proj", draw.prev_view_proj);
    set("u_unjittered_view_proj", glm::mat4(steady * draw.view));
    set("u_jitter_ndc", draw.jitter_ndc);
    set("u_renderSize",
        glm::vec2(static_cast<float>(draw.extent.width), static_cast<float>(draw.extent.height)));
    set("u_swayMotionEnabled", int{draw.sway_motion_enabled});
    set("u_seasonPhase", draw.season_phase);
    set("u_swayAmplitude", draw.sway_amplitude);
    set("u_swaySpeed", draw.sway_speed);
    set("u_fadeStart", draw.fade_start);
    set("u_fadeEnd", draw.fade_end);

    const auto& light = draw.inputs;
    set("u_sunDirection", light.sun.direction);
    set("u_sunColor", light.sun.color);
    set("u_sunIntensity", light.sun.intensity);
    set("u_ambientColor", light.sky_ambient_color);
    set("u_moonDir", light.moon_light_dir);
    set("u_moonRadiance", light.moon_radiance);
    set("u_moonIllum", light.moon_illumination);
    const auto& cloud = light.cloud_state;
    set("u_cloudShadowEnabled", int{cloud.enabled && cloud.shadow_enabled});
    set("u_cloudScrollOffset", cloud.scroll_offset);
    set("u_cloudCoverageAmount", cloud.coverage_amount);
    set("u_cloudBiomeVariation", cloud.biome_variation);
    set("u_cloudPlaneHeight", cloud.plane_height);
    set("u_cloudShadowStrength", cloud.shadow_strength);
    set("u_cloudSunDir", cloud.sun_travel_dir);

    const auto* surface = draw.surface_weather;
    set("u_surfaceHistory", surface ? surface->history : glm::vec4(0));
    set("u_surfaceGrid", surface ? surface->grid : glm::vec3(0));
    set("u_snowCover", surface ? surface->snow_cover : 0.0f);
    if (!surface)
        return;
    set("u_surfaceResponse", surface->Profile("fibre"));
    set("u_surfaceGround", surface->ground);
    set("u_surfaceRoof", surface->local.roof);
    set("u_surfaceHeights", surface->local.heights);
    set("u_surfaceCatchment", surface->local.catchment);
    if (surface->grid.z <= 0)
        return;
    set("u_surfaceFilm", surface->film);
    set("u_surfacePores", surface->pores);
    set("u_surfaceDust", surface->dust);
    set("u_surfaceMoss", surface->moss);
}
} // namespace

bool FullscreenDevice::write_foliage(GeometryHandle handle,
                                     std::span<const FoliageInstance> blades) {
    if (!handle || blades.empty() || blades.size() > FoliageBuffers::capacity)
        return false;
    if (!lookup(foliage_, handle))
        store(foliage_, Foliage{handle, {}, 0});
    auto& kept = *lookup(foliage_, handle);
    const auto bytes = std::as_bytes(blades);
    kept.count = 0;
    if (!kept.blades || kept.blades->GetDesc().Size < bytes.size()) {
        BufferDesc desc;
        desc.Name = "Foliage";
        desc.Size = bytes.size();
        desc.BindFlags = BIND_VERTEX_BUFFER;
        desc.Usage = USAGE_DEFAULT;
        kept.blades.Release();
        device_.device().CreateBuffer(desc, nullptr, &kept.blades);
        if (!kept.blades)
            return false;
    }
    device_.context().UpdateBuffer(
        kept.blades, 0, bytes.size(), bytes.data(), RESOURCE_STATE_TRANSITION_MODE_TRANSITION);
    kept.count = static_cast<std::uint32_t>(blades.size());
    return true;
}

// The ramps are the only unsigned parameters of a draw. Each takes 16 bytes in the block.
bool FullscreenDevice::set_ramps(Program& program, std::span<const u32> packed) {
    const auto field = program.source.locate(ramp_name);
    if (packed.empty() || !field)
        return true;
    if (field->type != UniformType::UVec3 || packed.size() / ramp_words > field->count)
        return refuse("the seasonal colors do not fit the program");
    for (std::size_t i = 0; i < packed.size() / ramp_words; ++i)
        std::memcpy(program.values.data() + field->offset + i * field->stride,
                    packed.data() + i * ramp_words,
                    ramp_words * sizeof(u32));
    return true;
}

// Every vector is written, so a draw without a surface clears what an earlier one left.
bool FullscreenDevice::set_cover(Program& program, const CoverMaps& cover) {
    const auto field = program.source.locate(cover_pages);
    if (!field)
        return true;
    if (field->type != UniformType::Vec4 || cover.pages.size() > field->count ||
        cover.pages.size() % CoverMaps::vectors_per_page != 0)
        return refuse("the cover surface does not fit the program");
    for (std::size_t i = 0; i < field->count; ++i) {
        const Vec4 value = i < cover.pages.size() ? cover.pages[i] : Vec4(0);
        std::memcpy(
            program.values.data() + field->offset + i * field->stride, &value, sizeof(Vec4));
    }
    return true;
}

bool FullscreenDevice::give_cover(const Program& program, Views& views, const CoverMaps& cover) {
    for (std::size_t map = 0; map < cover.maps.size(); ++map) {
        if (!cover.maps[map])
            continue;
        const auto* image = images_.find(cover.maps[map]);
        if (!image || image->texture->GetDesc().Type != RESOURCE_DIM_TEX_2D_ARRAY)
            return refuse("the cover surface image is not registered");
        give(program, views, cover_images[map], image->view);
    }
    return true;
}

bool FullscreenDevice::plan_blades(const FoliageDraw& draw, Step& step) {
    step.state.layout = blade_layout();
    step.count = blade_vertices;
    if (!draw.indirect) {
        const auto* kept = lookup(foliage_, draw.geometry);
        if (!kept || draw.feedback || draw.instance_limit > kept->count)
            return refuse("the plants are not registered");
        step.vertices = {kept->blades};
        step.instances = static_cast<std::uint32_t>(draw.instance_limit);
        return true;
    }
    const auto& args = *draw.indirect;
    if (args.offset != sizeof(u32) || draw.instance_limit != FoliageBuffers::capacity)
        return refuse("the range of plants is not valid");
    if (draw.feedback && (draw.feedback->total > draw.instance_limit ||
                          draw.feedback->first > draw.feedback->total ||
                          draw.feedback->total - draw.feedback->first < FoliageFeedback::samples))
        return refuse("the sampled plants are out of range");
    const auto find =
        [&](BufferHandle handle, BufferUsage usage, NextUse next, std::uint64_t bytes) {
            const auto* found = compute_.find(handle);
            const bool ready = found && found->usage == usage &&
                               (found->after | next) == found->after &&
                               found->buffer->GetDesc().Size >= bytes;
            return ready ? found->buffer.RawPtr() : nullptr;
        };
    auto* blades = find(args.blades,
                        BufferUsage::Vertex,
                        NextUse::Vertex | NextUse::CopySource | NextUse::Storage,
                        FoliageBuffers::capacity * sizeof(FoliageInstance));
    auto* command = find(args.command,
                         BufferUsage::Indirect,
                         NextUse::Indirect | NextUse::CopySource,
                         args.offset + sizeof(ArrayRange));
    if (!blades || !command || blades == command)
        return refuse("the plants were not prepared for drawing");
    const auto& limits = device_.device().GetAdapterInfo().DrawCommand;
    if (!(limits.CapFlags & DRAW_COMMAND_CAP_FLAG_DRAW_INDIRECT))
        return refuse("the graphics card cannot take indirect draws");
    step.vertices = {blades};
    step.indirect.commands = command;
    step.indirect.offset = args.offset;
    step.indirect.capacity = 1;
    return true;
}

bool FullscreenDevice::add_foliage_feedback(ProgramHandle handle,
                                            std::string_view vertex,
                                            std::string_view fragment,
                                            std::string& error) {
    if (device_.device().GetDeviceInfo().Features.VertexPipelineUAVWritesAndAtomics !=
        DEVICE_FEATURE_STATE_ENABLED) {
        error = "the vertex stage of this device cannot write to a buffer";
        return false;
    }
    constexpr std::string_view entry = "void main()";
    const auto main = vertex.rfind(entry);
    if (!lookup(programs_, handle) || main == std::string_view::npos) {
        error = "the plant program is not registered";
        return false;
    }
    std::string text(vertex);
    text.replace(main, entry.size(), "void lumin_foliage_main()");
    text += feedback_main;
    auto source = to_vulkan(text, fragment, error);
    if (!source)
        return false;
    Program program;
    program.handle = handle;
    program.source = std::move(*source);
    if (!link(program, error, true))
        return false;
    if (!captured_vertices_) {
        const auto minted = handles_.insert_buffer(1, FoliageFeedback::bytes);
        if (!compute_.create_buffer(
                minted, FoliageFeedback::bytes, BufferUsage::ReadbackSource, "Plant vertices")) {
            error = "the buffer for the vertices could not be created";
            return false;
        }
        captured_vertices_ = minted;
    }
    store(foliage_feedback_, std::move(program));
    return true;
}

// The plants in up to three draws, of which one reports its vertices. Nothing is refused
// here: whatever stands in the way only means that the plants are drawn as usual.
bool FullscreenDevice::plan_foliage_feedback(const FoliageDraw& draw,
                                             const Step& whole,
                                             Steps& steps) {
    auto* reporting = lookup(foliage_feedback_, draw.program);
    auto* program = lookup(programs_, draw.program);
    if (!draw.feedback || !reporting || !program || !parameter_error_.empty())
        return false;
    const auto& sample = *draw.feedback;
    set_blade_parameters(draw, [&](const char* name, const auto& value) {
        assign(*reporting, name, UniformWrite{value});
    });
    assign(*reporting, feedback_first, UniformWrite{static_cast<int>(sample.first)});
    Views plain, reported;
    if (!set_ramps(*reporting, draw.packed_ramps) || !set_cover(*reporting, draw.cover) ||
        !empty_views(*program, plain) || !empty_views(*reporting, reported) ||
        !give_cover(*program, plain, draw.cover) || !give_cover(*reporting, reported, draw.cover))
        return false;
    Steps planned;
    const auto add =
        [&](Program& with, const Views& views, std::uint32_t first, std::uint32_t count) {
            if (!count)
                return true;
            auto step = whole;
            step.indirect = {};
            step.first_instance = first;
            step.instances = count;
            if (&with == reporting)
                step.storage = {{feedback_binding, compute_.find(captured_vertices_)->buffer}};
            return prepare(with, views, std::move(step), planned);
        };
    const auto after = sample.first + FoliageFeedback::samples;
    if (!add(*program, plain, 0, sample.first) ||
        !add(*reporting, reported, sample.first, FoliageFeedback::samples) ||
        !add(*program, plain, after, static_cast<std::uint32_t>(sample.total) - after))
        return false;
    // Last, because a slot that was begun has to be submitted.
    if (!sample.readback.ensure(FoliageFeedback::bytes, 2) || !sample.readback.begin())
        return false;
    steps = std::move(planned);
    return true;
}

bool FullscreenDevice::plan_foliage(const FoliageDraw& draw,
                                    Program& program,
                                    Steps& steps,
                                    bool& captures) {
    if (!draw.instance_limit || draw.instance_limit > FoliageBuffers::capacity ||
        draw.packed_ramps.size() % ramp_words != 0)
        return refuse("the number of plants or seasonal colors is not valid");
    const auto& scene = draw.inputs.scene;
    const auto* target = images_.find(scene.target);
    const auto* depth = images_.find(scene.depth);
    if (!target || !target->color || (scene.color && texture(scene.color) != target->color) ||
        (scene.depth && (!target->depth || !depth || depth->texture != target->depth)))
        return refuse("the plant target is not registered");
    const auto& size = target->color->GetDesc();
    if (size.Width != draw.extent.width || size.Height != draw.extent.height)
        return refuse("the plant target has another size");

    Step step;
    if (!plan_blades(draw, step))
        return false;
    step.extent = draw.extent;
    step.outputs[0] = target->color;
    step.depth = target->depth;
    step.state.depth_test = step.depth ? DepthTest::GreaterEqual : DepthTest::None;
    step.state.depth_write = static_cast<bool>(step.depth);
    step.state.blending[0] = {true,
                              BLEND_FACTOR_SRC_ALPHA,
                              BLEND_FACTOR_INV_SRC_ALPHA,
                              BLEND_FACTOR_SRC_ALPHA,
                              BLEND_FACTOR_INV_SRC_ALPHA};
    if (draw.inputs.motion_vectors) {
        step.outputs[1] = texture(draw.inputs.motion_vectors);
        if (!step.outputs[1] || step.outputs[1] == target->color ||
            step.outputs[1]->GetDesc().Format != TEX_FORMAT_RG16_FLOAT)
            return refuse("the plant motion image is not registered");
    }
    set_blade_parameters(draw, [&](const char* name, const auto& value) {
        set_uniform(program.handle, name, UniformWrite{value});
    });
    Views views;
    if (!set_ramps(program, draw.packed_ramps) || !set_cover(program, draw.cover) ||
        !empty_views(program, views) || !give_cover(program, views, draw.cover))
        return false;
    captures = plan_foliage_feedback(draw, step, steps);
    return captures || prepare(program, views, std::move(step), steps);
}

FoliageResult FullscreenDevice::draw_foliage(const FoliageDraw& draw) {
    auto* program = lookup(programs_, draw.program);
    if (!program) {
        refuse("the plant program is not registered");
        return {};
    }
    bool captures = false;
    std::size_t count = 0;
    const bool drawn = run(*program, [&](Steps& steps) {
        const bool planned = plan_foliage(draw, *program, steps, captures);
        count = steps.size();
        return planned;
    });
    if (!drawn)
        return {};
    if (captures) {
        auto& readback = draw.feedback->readback;
        captures = readback.copy_region(captured_vertices_, 0, 0, FoliageFeedback::bytes);
        readback.submit(draw.feedback->frame);
    }
    return {count, captures};
}
} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
