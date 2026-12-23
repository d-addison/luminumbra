#pragma once

#include "RenderResourceHandles.h"
#include <array>

namespace Luminumbra::Rendering {

class RenderResourceRegistry;

// Transitional names for direct consumers and diagnostics. The registry owns
// the entire attachment group. Only the captured generation can begin a pass.
struct GBuffer {
    u32 fbo_id = 0;
    u32 position_texture = 0;
    u32 normal_texture = 0;
    u32 albedo_texture = 0;
    u32 material_texture = 0;
    // RG16F screen-space motion vectors at COLOR_ATTACHMENT4, consumed by TAAU.
    // The G-buffer reprojects through the previous camera view-projection and
    // instanced foliage evaluates its previous wind-sway position. Independent
    // rigid-object transforms and skinned bone poses still lack previous-frame history.
    u32 motion_vector_texture = 0;
    u32 depth_texture = 0;
    // Optional RGB emission + authored-material flag; zero for legacy geometry.
    u32 authored_texture = 0;
    Rhi::TargetHandle target{};
    std::array<Rhi::TextureHandle, 7> images{};
    RenderResourceRegistry* owner = nullptr;
};

} // namespace Luminumbra::Rendering
