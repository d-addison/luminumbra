#pragma once

#include "../rhi/StaticDraw.h"
#include "PassDepthState.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>

namespace Luminumbra::Rendering {
class RenderView;
struct StaticDrawSnapshot;
struct GBuffer;

struct StaticDrawStats {
    std::size_t draws = 0, indices = 0;
    std::size_t uploaded_meshes = 0, uploaded_textures = 0;
    std::size_t updated_instances = 0;
    Rhi::StaticGlass glass; // Prepared here, submitted after lighting by GlassOitPass.
};

struct StaticCallerState {
    PassDepthState depth{};
    std::uint32_t draw_framebuffer = 0;
};

// Production material-aware static geometry stage. Draws into the existing
// deferred targets; both game composition and the installed capture host call
// this same implementation. Retire the adapter resources on the owning context.
class StaticDrawPass {
public:
    using CallerState = StaticCallerState;
    explicit StaticDrawPass(const std::filesystem::path& resource_root);
    ~StaticDrawPass();
    StaticDrawPass(const StaticDrawPass&) = delete;
    StaticDrawPass& operator=(const StaticDrawPass&) = delete;
    // GBufferPass supplies known depth/target state. A null caller explicitly
    // selects external preservation (the installed static preview host).
    // Program, texture, sampler and upload bindings remain unknown at both seams.
    StaticDrawStats Render(const RenderView& view,
                           std::shared_ptr<const StaticDrawSnapshot> snapshot,
                           const GBuffer& target,
                           bool temporal_enabled = false,
                           const CallerState* caller = nullptr);

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};
} // namespace Luminumbra::Rendering
