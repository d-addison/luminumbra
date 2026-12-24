#pragma once

#include "../RenderContext.h"
#include "../RenderResourceRegistry.h"
#include "../WaterfallDetect.h"
#include "../rhi/WaterfallDraw.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace Luminumbra::Rendering {

class ParticlePass;
class Shader;

struct SurveyWaterfallSelection {
    std::array<std::size_t, 2> indices{};
    std::size_t count = 0;
};

// Preserve baked indices for draw diagnostics. Crests at least
// kWaterfallFullCrestDepth deep always rank before shallower ones, so a shallow
// trickle with a tall drop cannot displace a real waterfall; within a class the
// taller drop wins. One bounded pass, no site copies; equal drops retain baked
// order. `crest_depth` maps a site to its generated crest water depth in metres
// and runs once per site. Unused indices equal sites.size().
template<class CrestDepthFn>
inline SurveyWaterfallSelection SelectSurveyWaterfalls(std::span<const WaterfallSite> sites,
                                                       CrestDepthFn&& crest_depth) {
    SurveyWaterfallSelection selected{.indices = {sites.size(), sites.size()},
                                      .count = std::min(std::size_t{2}, sites.size())};
    std::array<bool, 2> selected_deep{};
    for (std::size_t site_index = 0; site_index < sites.size(); ++site_index) {
        const bool deep = crest_depth(sites[site_index]) >= kWaterfallFullCrestDepth;
        for (std::size_t rank = 0; rank < selected.count; ++rank) {
            const bool empty = selected.indices[rank] == sites.size();
            const bool outranks = !empty && (deep != selected_deep[rank]
                                                 ? deep
                                                 : sites[site_index].drop_height >
                                                       sites[selected.indices[rank]].drop_height);
            if (empty || outranks) {
                if (rank == 0) {
                    selected.indices[1] = selected.indices[0];
                    selected_deep[1] = selected_deep[0];
                }
                selected.indices[rank] = site_index;
                selected_deep[rank] = deep;
                break;
            }
        }
    }
    return selected;
}

// Stand downstream so the slope cannot hide a sheet viewed from upstream.
inline glm::vec3 SurveyWaterfallDownstream(const WaterfallSite& site) {
    const glm::vec3 delta(site.foot.x - site.crest.x, 0.0f, site.foot.z - site.crest.z);
    const float run = glm::length(delta);
    return run > 1e-3f && std::isfinite(run) ? delta / run : glm::vec3(1.0f, 0.0f, 0.0f);
}

// Horizontal frame of one baked sheet: the crest XZ, the unit downstream azimuth,
// and the sheet/pool extents. build_geometry bakes the quads from it and execute
// hands the same values to the shader, which fades the curtain sides and shapes
// the plunge pool in that frame instead of drawing two hard-edged flat quads.
struct WaterfallSheetFrame {
    glm::vec2 crest_xz{0.0f};
    glm::vec2 flow{1.0f, 0.0f};
    float half_width = 0.0f;
    float run = 0.0f;
    float pool_half = 0.0f;
};

inline WaterfallSheetFrame ComputeWaterfallSheetFrame(const WaterfallSite& site) {
    constexpr float kMinWidth = 2.0f; // a sane minimum sheet width (m)
    constexpr float kMinRun = 0.5f;   // ensure the foot is advanced downstream
    // Downhill flow azimuth in XZ. Guard div-by-zero on normalize (fallback +X).
    glm::vec2 flow = site.flow_dir;
    const float flow_len = std::sqrt(flow.x * flow.x + flow.y * flow.y);
    flow = flow_len > 1e-5f ? flow / flow_len : glm::vec2(1.0f, 0.0f);
    const float half_width = std::max(site.width, kMinWidth) * 0.5f;
    return {.crest_xz = glm::vec2(site.crest.x, site.crest.z),
            .flow = flow,
            .half_width = half_width,
            .run = std::max(site.run_length, kMinRun),
            .pool_half = std::max(half_width * 1.6f, 2.0f)};
}

// Waterfall dressing pass extracted from RenderPipeline. The world-deterministic
// site cache, baked sheet geometry, shader, bake, and draw stay together under
// one owner; per-frame state arrives through RenderContext.
class WaterfallPass {
public:
    WaterfallPass();
    ~WaterfallPass();

    void init_shader(const std::filesystem::path& root_path);
    void reset_shader();
    void destroy_geometry();
    void execute(const RenderContext& ctx);

    // Main thread, once before particle motion. Shares the existing per-site
    // world queries between sheets, spray and audio; no frame allocations.
    void update_liveness(const Systems::SHIELD_WorldSystem& world,
                         ParticlePass* particle_pass,
                         glm::vec3 camera = {});

    // 0 once the water has levelled out most of the surveyed drop, 1 at a real fall.
    static float VisibleFallFactor(float site_drop, float drop);
    // From afar, and on the distant river sheet, the water slopes smoothly over
    // a low step, so only a tall fall is drawn there; a low one would lie on the
    // river as a white sliver.
    static float DistantFallFactor(float drop, float metres, bool live_water);
    // Far droplets are single bright pixels, so the spray ends before that.
    static float SprayDistanceFactor(float metres);

    struct RoarSource {
        const WaterfallSite* site = nullptr;
        float live_factor = 0.0f;
        float gain(float base_gain) const {
            return base_gain * live_factor;
        }
    };
    // Read-only presentation selection. Missing/unprepared factors are silent.
    static RoarSource SelectRoarSource(std::span<const WaterfallSite> sites,
                                       std::span<const float> live_factors,
                                       const glm::vec3& listener);
    RoarSource roar_source(const glm::vec3& listener) const {
        return SelectRoarSource(m_sheet_sites, m_live_factors, listener);
    }

    // CPU payload in stable site order; render-only, never simulation authority.
    struct PreparedGeometry {
        std::vector<WaterfallSite> sites;
        std::vector<float> vertices;
    };

    // CPU-only; the caller must exclude other users of this pass/site cache
    // and retain the immutable world until its job is drained.
    PreparedGeometry build_geometry(const Systems::SHIELD_WorldSystem& world);
    // Main thread: validate sizes and transfer CPU storage, without uploading.
    void begin_adoption(PreparedGeometry geometry);
    // At most 64 KiB of vertices and one spray emitter per call. Main/GL thread.
    bool adopt_next(ParticlePass* particle_pass, const std::filesystem::path& root_path);

    // Synchronous convenience for non-interactive hosts, using the same build
    // and adoption operations. Spray retains the existing 24-emitter cap.
    void prepare(const Systems::SHIELD_WorldSystem& world,
                 ParticlePass* particle_pass,
                 const std::filesystem::path& root_path);

    const std::vector<WaterfallSite>& waterfall_sites(const Systems::SHIELD_WorldSystem& world,
                                                      const WaterfallDetectParams& params = {}) {
        return m_sites.sites_for(world, params);
    }
    // Owner-thread diagnostics: the exact baked order, even after the detection cache re-keys.
    const std::vector<WaterfallSite>& waterfall_sites() const {
        return m_sheet_sites;
    }
    struct SheetDiagnostic {
        std::size_t frame_sheet_draws = 0;
        unsigned sheet_draws = 0;
        float live_factor = 0.0f;
        // Actual adopted/uploaded height, never a world-state recomputation.
        // Zero for absent sites; available during partial adoption as well.
        float top_y = 0.0f;
        float foot_y = 0.0f;
    };
    // Most recent frame's submissions, excluding pool-only ranges. Zero after
    // preparation until execute submits, including frames that bypass the pass.
    SheetDiagnostic sheet_diagnostic(std::size_t site_index) const {
        const auto uniforms = sheet_uniforms(site_index);
        return {.frame_sheet_draws = m_frame_sheet_draws,
                .sheet_draws = site_index < m_sheet_draws.size() ? m_sheet_draws[site_index] : 0u,
                .live_factor = uniforms.live_factor,
                .top_y = uniforms.crest_y,
                .foot_y = uniforms.foot_y};
    }
    using SheetUniforms = Rhi::WaterfallUniforms;
    // Exact per-site values submitted by execute; no world queries or GL context.
    // Use the same two heights as the VBO, including during partial adoption.
    SheetUniforms sheet_uniforms(std::size_t site_index) const {
        if (site_index >= m_sheet_sites.size())
            return {};
        const auto base = site_index * kFloatsPerSite;
        const auto frame = ComputeWaterfallSheetFrame(m_sheet_sites[site_index]);
        return {.live_factor = m_live_factors[site_index],
                .crest_y = m_vertices[base + 1],
                .foot_y = m_vertices[base + 7],
                .frame = glm::vec4(frame.crest_xz, frame.flow),
                .extent = glm::vec3(frame.half_width, frame.run, frame.pool_half)};
    }
    WaterfallSiteCache& waterfall_cache() {
        return m_sites;
    }
    const std::unique_ptr<Shader>& shader() const {
        return m_shader;
    }

private:
    void reset_draw_diagnostics();
    void update_sheet_heights(const Systems::SHIELD_WorldSystem& world);
    WaterfallSiteCache m_sites;
    std::unique_ptr<Shader> m_shader;
    Rhi::WaterfallBindings m_sheet_locations;
    RenderResourceRegistry m_external;
    static constexpr std::size_t kFloatsPerSite = Rhi::WaterfallGeometry::kFloatsPerSite;
    static constexpr std::size_t kSitesPerPage = Rhi::WaterfallGeometry::kSitesPerPage;
    Rhi::WaterfallGeometry m_geometry;
    // Scratch capacity is reserved at adoption. Keep baked indices in the compact live list.
    std::vector<Rhi::WaterfallSheet> m_visible;
    std::vector<WaterfallSite> m_sheet_sites;
    std::vector<float> m_live_factors;
    struct SheetGrids {
        std::optional<bool> crest;
        std::optional<bool> foot;
    };
    std::vector<SheetGrids> m_sheet_grids;
    std::size_t m_height_cursor = 0;
    // One byte per baked site, allocated only during adoption; no frame allocation.
    std::vector<unsigned char> m_sheet_draws;
    std::size_t m_frame_sheet_draws = 0;
    bool m_geometry_built = false;
    // Retain the interleaved bake (288 bytes/site) for one contiguous in-place
    // upload when either endpoint moves. No per-frame allocation or GPU reads.
    std::vector<float> m_vertices;
    std::size_t m_uploaded_floats = 0;
    std::size_t m_adopted_spray = 0;
    bool m_replace_spray = false;
};

} // namespace Luminumbra::Rendering
