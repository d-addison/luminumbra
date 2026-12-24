#include "../TerrainCulling.h"
#include "FullscreenDevice.h"

#include <cstddef>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {
namespace {
using namespace Diligent;

constexpr std::uint32_t origin_location = 3;

bool inside(const TerrainStream::Command& chunk, std::uint32_t indices, std::uint32_t vertices) {
    return chunk.count && chunk.instanceCount == 1 && chunk.baseVertex < vertices &&
           std::uint64_t{chunk.firstIndex} + chunk.count <= indices;
}
} // namespace

// The callback of the pass only knows chunks. What they are drawn with is kept here, with
// its images, from the moment the pass chose it.
void FullscreenDevice::keep_terrain(ProgramHandle program, Step step, Views views) {
    TerrainState state{program, std::move(step), std::move(views), {}};
    for (auto* image : state.step.outputs)
        state.images.emplace_back(image);
    state.images.emplace_back(state.step.depth);
    terrain_ = std::move(state);
}

bool FullscreenDevice::takes_commands(std::size_t count) {
    const auto& limits = device_.device().GetAdapterInfo().DrawCommand;
    constexpr auto needed =
        DRAW_COMMAND_CAP_FLAG_DRAW_INDIRECT | DRAW_COMMAND_CAP_FLAG_DRAW_INDIRECT_FIRST_INSTANCE;
    return (limits.CapFlags & needed) == needed && count <= limits.MaxDrawIndirectCount;
}

bool FullscreenDevice::counts_commands() const {
    return (device_.device().GetAdapterInfo().DrawCommand.CapFlags &
            DRAW_COMMAND_CAP_FLAG_DRAW_INDIRECT_COUNTER_BUFFER) != 0;
}

bool FullscreenDevice::plan_terrain(const TerrainDraw& draw,
                                    const CulledTerrain& culled,
                                    Program& program,
                                    Steps& steps) {
    if (!terrain_)
        return refuse("no pass is drawing terrain");
    const auto& terrain = *terrain_;
    if (draw.origins.empty() || draw.buckets.empty())
        return refuse("there is no terrain to draw");
    auto origins = terrain.step;
    auto* places = own(origins, std::as_bytes(draw.origins), BIND_VERTEX_BUFFER, "Terrain origins");
    if (!places)
        return refuse("the places of the terrain could not be uploaded");
    auto* capture = draw.capture;
    if (capture && (!draw.write_identity || draw.diagnostics.size() != draw.origins.size()))
        return refuse("the identities of the terrain do not match its chunks");
    std::size_t bucket_index = 0, first = 0;
    for (const auto& bucket : draw.buckets) {
        const auto index = bucket_index++, start = first;
        first += bucket.commands.size();
        if (bucket.commands.empty())
            continue;
        const auto* mesh = lookup(geometry_, bucket.geometry);
        if (!mesh || !mesh->indices)
            return refuse("a block of the terrain is not registered");
        auto step = origins;
        use(*mesh, step);
        auto& layout = step.state.layout;
        const auto slot = static_cast<std::uint32_t>(layout.slots.size());
        layout.slots.push_back({sizeof(glm::vec4), true});
        std::erase_if(layout.attributes, [](const VertexLayout::Attribute& known) {
            return known.location == origin_location;
        });
        layout.attributes.push_back({origin_location, slot, 3, VT_FLOAT32, false, 0});
        step.vertices.push_back(places);
        step.fill_attributes = true; // Terrain has no texture coordinates or wind.
        for (const auto& chunk : bucket.commands)
            if (!inside(chunk, mesh->count, mesh->vertex_count) ||
                chunk.baseInstance >= draw.origins.size())
                return refuse("a chunk lies outside its block");
        // Blocks are large, so all their chunks go in one step.
        if (culled.commands) {
            step.indirect.commands = culled.commands;
            step.indirect.offset = start * sizeof(TerrainStream::Command);
            step.indirect.counts = culled.counts;
            step.indirect.count_offset = terrain_count_offset(index);
        } else {
            step.indirect.commands = own(
                step, std::as_bytes(bucket.commands), BIND_INDIRECT_DRAW_ARGS, "Terrain commands");
        }
        if (!step.indirect.commands)
            return refuse("the terrain commands could not be uploaded");
        if (!takes_commands(bucket.commands.size()))
            return refuse("the graphics card cannot take this many indirect draws");
        step.indirect.capacity = static_cast<std::uint32_t>(bucket.commands.size());
        std::size_t alone = 0;
        for (; capture && alone < bucket.commands.size(); ++alone) {
            draw.write_identity(capture, draw.diagnostics[start + alone], draw.ladder);
            if (!capture)
                break;
            auto chunk = step;
            chunk.indirect.offset += alone * sizeof(TerrainStream::Command);
            chunk.indirect.capacity = 1;
            if (!prepare(program, terrain.views, std::move(chunk), steps))
                return false;
        }
        if (alone == bucket.commands.size())
            continue;
        step.indirect.offset += alone * sizeof(TerrainStream::Command);
        step.indirect.capacity -= static_cast<std::uint32_t>(alone);
        if (!prepare(program, terrain.views, std::move(step), steps))
            return false;
    }
    return true;
}

bool FullscreenDevice::draw_terrain(const TerrainDraw& draw) {
    return draw_culled_terrain(draw, {});
}

bool FullscreenDevice::draw_culled_terrain(const TerrainDraw& draw, const CulledTerrain& culled) {
    if (!terrain_)
        return refuse("no pass is drawing terrain");
    auto* program = lookup(programs_, terrain_->program);
    if (!program)
        return refuse("the terrain program is not registered");
    return run(*program, [&](Steps& steps) { return plan_terrain(draw, culled, *program, steps); });
}
} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
