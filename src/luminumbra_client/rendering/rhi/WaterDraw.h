#pragma once

#include "../RenderInputs.h"
#include "../WaterVisibility.h"
#include "GraphicsDevice.h"

namespace Luminumbra::Rendering::Rhi {

// The four uploaded texels are pass owned. Only the pattern and its target
// belong to the registry. All six are addressed by generation.
struct WaterTextures {
    TextureHandle normal, flow, black, underwater, pattern;
    TargetHandle generator;
    TargetHandle motion_target;
    TextureHandle caustics() const {
        return pattern ? pattern : black;
    }
};
WaterTextures create_water_textures(RenderResourceRegistry&, u32 resolution);
void destroy_water_textures(RenderResourceRegistry&, WaterTextures&);

// Temporary inventory bridge until the pipeline stops counting native names.
struct WaterInventory {
    u32 normal, flow, black, underwater, pattern, generator;
};
WaterInventory water_inventory(const RenderResourceRegistry&, const WaterTextures&);

struct CausticsDraw {
    static constexpr HistoryClass history_class = HistoryClass::Water;

    ProgramHandle program;
    TargetHandle target;
    GeometryHandle quad;
    u32 resolution = 0;
    float time = 0;
};

struct WaterMotionDraw {
    static constexpr HistoryClass history_class = HistoryClass::Water;

    ProgramHandle program;
    TargetHandle target;
    TextureHandle motion_vectors;
    std::span<const SampledTexture> textures;
    ParameterWriter write;
};

// WaterDrawItem borrows the pipeline's mesh slots until 10M. The encoder
// consumes both spans synchronously. The attribution hook runs only on the
// first traversal, after setting the per-chunk transform.
struct WaterDraw {
    static constexpr HistoryClass history_class = HistoryClass::Water;

    RenderResourceRegistry& resources;
    ProgramHandle program;
    TargetHandle target;
    DepthHandle depth;
    Extent extent;
    std::span<const SampledTexture> textures;
    std::span<const WaterDrawItem> items;
    ParameterWriter write;
    void (*attribute)(const WaterDrawItem&);
    CausticsDraw caustics;
    WaterMotionDraw motion{};
    bool capture_visibility;
};

struct WaterResult {
    WaterDrawStats stats;
    WaterVisibilityMask visibility;
    bool generated = false;
    bool motion_written = false;
};

void water_shader_unavailable();
} // namespace Luminumbra::Rendering::Rhi
