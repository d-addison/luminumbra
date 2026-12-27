#pragma once

#include "../ModelDetail.h"
#include "../RenderHistory.h"
#include "../StaticTemporalView.h"
#include "../TexturePool.h"
#include "../rhi/StaticDraw.h"
#include "PassDepthState.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>

namespace Luminumbra::Rendering {
class RenderView;
struct StaticDrawSnapshot;
struct GBuffer;
struct StaticCasterGroup;

struct StaticDrawStats {
    std::size_t draws = 0, indices = 0;
    std::size_t culled = 0; // Opaque draws outside the view, when the caller asks for culling.
    std::size_t uploaded_meshes = 0, uploaded_textures = 0;
    std::size_t updated_instances = 0;
    TextureResidency residency{};
    ModelDetailStats model_detail;
    ModelDetailStats glass_detail;
    Rhi::StaticGlass glass; // Prepared here, submitted after lighting by GlassOitPass.
};

struct SurfaceWeatherFrame;
// Specular antialiasing graphics settings for specular_aa.glsl. The defaults are
// Filament's and match the shader's own uniform defaults.
struct SpecularAntialiasing {
    float variance = 0.15f; // Screen-space variance; the normal kernel weight is twice this.
    float threshold = 0.2f; // Cap on the added variance, which also bounds glossy widening.
};

struct StaticCallerState {
    PassDepthState depth{};
    std::uint32_t draw_framebuffer = 0;
    const SurfaceWeatherFrame* surface_weather = nullptr;
    // Only a caller with resolved graphics settings supplies these; without a
    // caller the static preview host keeps the defaults.
    SpecularAntialiasing specular_aa{};
    std::uint64_t world_tick = 0;
    TexturePoolConfig texture_pool{};
    bool replay = false;
    std::optional<StaticTemporalView> temporal{};
    std::optional<StaticWind> wind{};
    std::optional<HistoryKey> prior_motion{}, pending_motion{};
    bool frustum_cull = false; // World placements skip off-screen draws. Inspection draws all.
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
    // Admit the camera snapshot before its first cascade. Render includes these
    // uploads in its frame totals, even if the equipment is hidden from the eye.
    StaticDrawStats PrepareCasters(const RenderView& view,
                                   const std::shared_ptr<const StaticDrawSnapshot>& snapshot,
                                   const TexturePoolConfig& pool);
    // Draws one sun-shadow group with the bound shadow-caster program. False when its mesh or
    // cutout texture is not resident yet; this never uploads either.
    bool DrawCasters(Rhi::ProgramHandle program, const StaticCasterGroup& group);

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};
} // namespace Luminumbra::Rendering
