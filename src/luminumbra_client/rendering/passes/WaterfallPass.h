#pragma once

#include "../RenderContext.h"
#include "../WaterfallDetect.h"
#include "PassUniformLocations.h"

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
    void update_liveness(const Systems::SHIELD_WorldSystem& world, ParticlePass* particle_pass);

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
    };
    // Most recent frame's submissions, excluding pool-only ranges. Zero after
    // preparation until execute submits, including frames that bypass the pass.
    SheetDiagnostic sheet_diagnostic(std::size_t site_index) const {
        return {.frame_sheet_draws = m_frame_sheet_draws,
                .sheet_draws = site_index < m_sheet_draws.size() ? m_sheet_draws[site_index] : 0u,
                .live_factor =
                    site_index < m_live_factors.size() ? m_live_factors[site_index] : 0.0f,
                .top_y = site_index < m_sheet_tops.size() ? m_sheet_tops[site_index].y : 0.0f};
    }
    struct SheetUniforms {
        float live_factor = 0.0f;
        float crest_y = 0.0f;
        float foot_y = 0.0f;
    };
    // Exact per-site values submitted by execute; no world queries or GL context.
    // Uploaded geometry owns the crest height, including during partial adoption.
    // Missing sites return zeros, matching sheet_diagnostic.
    SheetUniforms sheet_uniforms(std::size_t site_index) const {
        return {
            .live_factor = site_index < m_live_factors.size() ? m_live_factors[site_index] : 0.0f,
            .crest_y = site_index < m_sheet_tops.size() ? m_sheet_tops[site_index].y : 0.0f,
            .foot_y = site_index < m_sheet_sites.size() ? m_sheet_sites[site_index].foot.y : 0.0f};
    }
    WaterfallSiteCache& waterfall_cache() {
        return m_sites;
    }
    const std::unique_ptr<Shader>& shader() const {
        return m_shader;
    }

private:
    void reset_draw_diagnostics();
    void update_sheet_tops(const Systems::SHIELD_WorldSystem& world);
    WaterfallSiteCache m_sites;
    std::unique_ptr<Shader> m_shader;
    // u_live_factor, u_crest_y, u_foot_y locations for the per-segment loop; diagnostic
    // variants use call-local storage.
    PassUniformLocations<3> m_sheet_locations;
    // Baked waterfall sheet geometry. One vertical world-space quad plus one
    // plunge-pool quad (12 verts, interleaved pos+normal) per detected site,
    // packed in fixed-size pages. Render-only, never hashed.
    // One page per loading frame: at most 64 KiB of allocation AND upload.
    // Each site has 12 vertices of 6 floats; keep whole sites within a page.
    static constexpr std::size_t kSitesPerPage = (64 * 1024) / (72 * sizeof(float));
    struct GeometryPage {
        u32 vao = 0;
        u32 vbo = 0;
    };
    std::vector<GeometryPage> m_pages;
    std::vector<WaterfallSite> m_sheet_sites;
    std::vector<float> m_live_factors;
    struct SheetTop {
        float y = 0.0f;
        std::optional<bool> grid_present;
    };
    std::vector<SheetTop> m_sheet_tops;
    std::size_t m_top_cursor = 0;
    // One byte per baked site, allocated only during adoption; no frame allocation.
    std::vector<unsigned char> m_sheet_draws;
    std::size_t m_frame_sheet_draws = 0;
    bool m_geometry_built = false;
    std::vector<float> m_pending_vertices;
    std::size_t m_uploaded_floats = 0;
    std::size_t m_adopted_spray = 0;
    bool m_replace_spray = false;
};

} // namespace Luminumbra::Rendering
