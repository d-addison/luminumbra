#include "../LoadingDraw.h"
#include "FullscreenDevice.h"

#include <cstddef>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {
using namespace Diligent;

bool FullscreenDevice::draw_lines(const LineDraw& draw) {
    auto* program = lookup(programs_, draw.program);
    if (!program)
        return refuse("the line program is not registered");
    if (!window_.color || !window_.depth)
        return refuse("there is no Vulkan window with depth");
    if (draw.corners.empty() || draw.lines.empty() || draw.lines.size() % 2 ||
        draw.instances.empty())
        return refuse("the lines are not complete");
    for (const auto corner : draw.lines)
        if (corner >= draw.corners.size())
            return refuse("a line has no such corner");
    return run(*program, [&](Steps& steps) {
        Step step;
        auto* corners =
            own(step, std::as_bytes(draw.corners), BIND_VERTEX_BUFFER, "Loading corners");
        auto* instances =
            own(step, std::as_bytes(draw.instances), BIND_VERTEX_BUFFER, "Loading instances");
        step.indices = own(step, std::as_bytes(draw.lines), BIND_INDEX_BUFFER, "Loading lines");
        if (!corners || !instances || !step.indices)
            return refuse("the buffers of the lines could not be created");
        step.vertices = {corners, instances};
        step.count = static_cast<std::uint32_t>(draw.lines.size());
        step.instances = static_cast<std::uint32_t>(draw.instances.size());
        step.outputs[0] = window_.color;
        step.depth = window_.depth;
        const auto& size = window_.color->GetDesc();
        step.extent = {size.Width, size.Height};

        auto& state = step.state;
        // One pixel wide. OpenGL asks for one and a half, but Vulkan has wider lines only as
        // an option that many devices lack.
        state.topology = PRIMITIVE_TOPOLOGY_LINE_LIST;
        state.layout.slots = {{sizeof(Vec3)}, {sizeof(LoadingInstance), true}};
        state.layout.attributes = {{0, 0, 3}};
        for (std::uint32_t column = 0; column < 4; ++column)
            state.layout.attributes.push_back(
                {1 + column,
                 1,
                 4,
                 VT_FLOAT32,
                 false,
                 static_cast<std::uint32_t>(offsetof(LoadingInstance, transform) +
                                            column * sizeof(Vec4))});
        state.layout.attributes.push_back(
            {5, 1, 4, VT_FLOAT32, false, offsetof(LoadingInstance, color)});
        state.depth_test = DepthTest::Greater;
        state.depth_write = true;
        state.blending[0] = {true,
                             BLEND_FACTOR_SRC_ALPHA,
                             BLEND_FACTOR_INV_SRC_ALPHA,
                             BLEND_FACTOR_SRC_ALPHA,
                             BLEND_FACTOR_INV_SRC_ALPHA};
        Views views;
        return empty_views(*program, views) && prepare(*program, views, std::move(step), steps);
    });
}

} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
