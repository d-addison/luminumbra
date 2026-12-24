#include "WaterfallPass.h"
#include "../DiagnosticDrawTable.h"
#include "../FallFrame.h"
#include "../GBufferTargets.h"
#include "../WaterfallWater.h"
#include "../rhi/DrawResources.h"
#include "core/Profiler.h"

#include "ParticlePass.h"
#include "core/Log.h"
#include "rendering/Camera.h"
#include "rendering/Shader.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <optional>

namespace Luminumbra::Rendering {

namespace {
// Whether any baked site would submit a sheet this frame: the draw loop skips factors below
// 0.02, and a capture scans at most the baked site factors with the same rule.
bool AnyLiveSheet(const std::vector<float>& live_factors) {
    return std::any_of(
        live_factors.begin(), live_factors.end(), [](float live) { return !(live < 0.02f); });
}

constexpr float kPoolLift = 0.10f;
constexpr std::size_t kMaxSpray = Falls::limit;

float SupportedHeight(const Systems::SHIELD_WorldSystem& world,
                      const glm::vec3& point,
                      const std::optional<LiveWaterCell>& cell) {
    const float bed = world.GetTerrainHeightAt(point.x, point.z);
    return cell && cell->depth_mm > 0 ? std::max(bed, cell->surface_y) : bed;
}
} // namespace

WaterfallPass::WaterfallPass() = default;
WaterfallPass::~WaterfallPass() = default;

void WaterfallPass::init_shader(const std::filesystem::path& root_path) {
    // The waterfall falling-sheet shader. Drawn over detected waterfall sites
    // (waterfall_sites) on a world-deterministic site; the dressing is
    // render-only and never hashed. Reuses the basic vertex stage
    // (world-position + normal varyings) the sheet quad is built with.
    m_sheet_locations = {};
    m_shader =
        std::make_unique<Shader>((root_path / "res/shaders/basic.vert").string().c_str(),
                                 (root_path / "res/shaders/waterfall.frag").string().c_str());
}

void WaterfallPass::reset_shader() {
    m_sheet_locations = {};
    m_shader.reset();
}

void WaterfallPass::destroy_geometry() {
    m_geometry.reset();
    m_visible = {};
    m_vertices = std::vector<float>{};
    m_uploaded_floats = 0;
    m_adopted_spray = 0;
    m_replace_spray = false;
    m_sheet_sites.clear();
    m_live_factors.clear();
    m_sheet_grids.clear();
    m_height_cursor = 0;
    m_sheet_draws.clear();
    m_frame_sheet_draws = 0;
    m_sites.clear();
    m_geometry_built = false;
}

void WaterfallPass::update_liveness(const Systems::SHIELD_WorldSystem& world,
                                    ParticlePass* particle_pass,
                                    glm::vec3 camera) {
    reset_draw_diagnostics();
    Falls::Frame frame;
    if (m_geometry_built) {
        update_sheet_heights(world);
        for (std::size_t i = 0; i < m_sheet_sites.size(); ++i) {
            const auto& site = m_sheet_sites[i];
            m_live_factors[i] = Rendering::LiveWaterFactorAt(world, m_sheet_sites[i]);
            if (site.drop_height <= 0.0f)
                continue;
            // Only live water can level out; until it is there the surveyed drop stands.
            const bool live = LiveWaterCellAt(world, site.crest).has_value();
            const float top_y = m_vertices[i * kFloatsPerSite + 1];
            const float foot_y = m_vertices[i * kFloatsPerSite + 7];
            const float drop = live ? top_y - foot_y : site.drop_height;
            m_live_factors[i] *= VisibleFallFactor(site.drop_height, drop) *
                                 DistantFallFactor(drop, glm::distance(site.crest, camera), live);
        }
        frame = Falls::Select(m_sheet_sites, m_live_factors, camera);
        for (std::size_t i = 0; i < frame.count; ++i) {
            auto& spray = frame.selected[i];
            spray.foot.y = sheet_uniforms(spray.index).foot_y;
            spray.live *= SprayDistanceFactor(glm::distance(spray.foot, camera));
        }
    }
    if (particle_pass)
        particle_pass->bind_waterfall_frame(frame.spray());
}

float WaterfallPass::VisibleFallFactor(float site_drop, float drop) {
    if (site_drop <= 0.0f)
        return 1.0f; // no surveyed drop to compare with
    return glm::smoothstep(0.2f, 0.6f, drop / site_drop);
}

float WaterfallPass::DistantFallFactor(float drop, float metres, bool live_water) {
    const float distant = live_water ? glm::smoothstep(100.0f, 160.0f, metres) : 1.0f;
    return glm::mix(1.0f, glm::smoothstep(6.0f, 8.0f, drop), distant);
}

float WaterfallPass::SprayDistanceFactor(float metres) {
    return 1.0f - glm::smoothstep(60.0f, 140.0f, metres);
}

void WaterfallPass::update_sheet_heights(const Systems::SHIELD_WorldSystem& world) {
    // At most 16 visits and 16 whole-site writes (4608 bytes) per frame.
    const auto count = std::min(std::size_t{16}, m_sheet_sites.size());
    for (std::size_t checked = 0; checked < count; ++checked) {
        const auto index = m_height_cursor;
        m_height_cursor = (m_height_cursor + 1) % m_sheet_sites.size();
        const auto& site = m_sheet_sites[index];
        auto& grids = m_sheet_grids[index];
        auto* vertices = m_vertices.data() + index * kFloatsPerSite;
        const auto changed =
            [&](const glm::vec3& point, std::optional<bool>& grid, float previous) {
                const auto cell = LiveWaterCellAt(world, point);
                const float height = SupportedHeight(world, point, cell);
                // Grid arrival/removal takes effect even below the drift threshold.
                const bool update =
                    grid ? (*grid != cell.has_value() || std::abs(height - previous) > 0.05f)
                         : height != previous;
                grid = cell.has_value();
                return update ? height : previous;
            };
        const float top_y = changed(site.crest, grids.crest, vertices[1]);
        const float foot_y = changed(site.foot, grids.foot, vertices[7]);
        if (top_y == vertices[1] && foot_y == vertices[7])
            continue;
        for (const auto vertex : std::array<std::size_t, 3>{0, 3, 5})
            vertices[vertex * 6 + 1] = top_y;
        for (const auto vertex : std::array<std::size_t, 3>{1, 2, 4})
            vertices[vertex * 6 + 1] = foot_y;
        for (std::size_t vertex = 6; vertex < 12; ++vertex)
            vertices[vertex * 6 + 1] = foot_y + kPoolLift;
        m_geometry.update(index, std::span<const float, kFloatsPerSite>(vertices, kFloatsPerSite));
    }
}

void WaterfallPass::reset_draw_diagnostics() {
    // Bounded by the baked site set, just like the liveness and submission loops.
    std::fill(m_sheet_draws.begin(), m_sheet_draws.end(), 0);
    m_frame_sheet_draws = 0;
}

WaterfallPass::RoarSource WaterfallPass::SelectRoarSource(std::span<const WaterfallSite> sites,
                                                          std::span<const float> live_factors,
                                                          const glm::vec3& listener) {
    const auto source = Falls::Nearest(sites, live_factors, listener);
    return {.site = source.site, .live_factor = source.live_factor};
}

void WaterfallPass::execute(const RenderContext& ctx) {
    LUMIN_PROFILE_ZONE_N("GL WaterfallPass.execute");
    reset_draw_diagnostics();
    // 7-W. WATERFALL SHEETS (, ): the animated falling-sheet veil drawn
    // over each detected waterfall site. Render-only dressing on a world-
    // deterministic site set (never hashed). Drawn after water, into the lit FBO,
    // as a translucent double-sided veil (depth-test on, depth-write off, blend on
    // so it layers over the scene + each other). A no-op (zero draws) when no
    // sites were baked, so existing visual gates stay byte-stable.
    if (m_geometry_built && m_geometry.handle() && !m_sheet_sites.empty() && m_shader &&
        m_shader->IsValid()) {
        if (!ctx.camera)
            return;
        m_visible.clear();
        for (std::size_t i = 0; i < m_sheet_sites.size(); ++i) {
            const auto uniforms = sheet_uniforms(i);
            const float live = uniforms.live_factor;
            if (live < 0.02f) {
                continue; // extinguished: no sheet, no plunge pool
            }
            m_visible.push_back({i, uniforms});
        }
        const auto write = [&](Rhi::ProgramHandle program) {
            Rhi::set_uniform(program, "model", glm::mat4(1.0f));
            Rhi::set_uniform(program, "view", ctx.view);
            Rhi::set_uniform(program, "projection", ctx.projection);
            Rhi::set_uniform(program, "normalMatrix", glm::mat3(1.0f));
            // The per-frame wall-clock SNAPSHOT (prepare_frame), not a live
            // glfwGetTime read — dispatch must be bit-idempotent per prepared frame
            // (sub-µs sway phase shift; render-only).
            Rhi::set_uniform(program, "u_time", ctx.time_seconds);
            Rhi::set_uniform(program, "u_camera_pos", ctx.camera->Position);
            const glm::vec3 sun_color =
                (ctx.sun.color != glm::vec3(0.0f)) ? ctx.sun.color : glm::vec3(1.0f);
            Rhi::set_uniform(program, "u_sun_color", sun_color);
            // Scene-light the waterfall (bright-waterfall fix): drive u_scene_light from the
            // sun-up factor with a small night floor so the cascade is LIT by the scene and
            // darkens at dusk/night instead of emitting near-white.  (the standalone
            // WaterfallVisual gate never sets this uniform -> it keeps the shader default 1.0).
            const float waterfall_scene_lit =
                0.10f + 0.90f * glm::clamp(ctx.sun.intensity, 0.0f, 1.0f);
            Rhi::set_uniform(program, "u_scene_light", glm::vec3(waterfall_scene_lit));
        };
        auto& registry = ctx.registry ? *ctx.registry : m_external;
        const auto target = Rhi::draw_inputs(ctx, registry).shared.scene.target;
        // Direct hosts without a registry can draw to their window. A failed
        // resolution of an offscreen handle must never select that path.
        const bool window = !ctx.registry && !ctx.offscreen_active && !ctx.presentation &&
                            !ctx.fullscreen.scene.target;
        const Rhi::WaterfallDraw draw{.resources = registry,
                                      .target = target,
                                      .window = window,
                                      .extent = {ctx.internal_w(), ctx.internal_h()},
                                      .program = m_shader->handle(),
                                      .bindings = m_sheet_locations,
                                      .geometry = m_geometry.handle(),
                                      .sheets = m_visible,
                                      .submitted = m_sheet_draws,
                                      .write = Rhi::ParameterWriter(write),
                                      .diagnostic_source = m_shader.get()};
        if (Rhi::current_device().graphics().draw_waterfalls(draw))
            m_frame_sheet_draws = m_visible.size();
    } else if (auto* capture = GBufferDiagnosticCapture::Current();
               capture && m_geometry_built && m_geometry.handle() && !m_sheet_sites.empty() &&
               AnyLiveSheet(m_live_factors)) {
        // Live sheets exist but the program cannot run, so they are omitted from the frame.
        // Record that as unsupported coverage instead of silently certifying the capture.
        capture->unsupported(
            "waterfall_shader_unavailable", 0, DiagnosticOwnership::Live, DiagnosticPass::Forward);
    }
}

// Bake the live waterfall DRESSING for `world`. Builds one vertical
// world-space quad per detected site in page order and emits one
// spray emitter per site (capped). The SITES are a pure function of
// the generated world (camera/frame independent, same seed -> same sites), but
// the dressing geometry/spray are never hashed (one-way, regression review/).
WaterfallPass::PreparedGeometry
WaterfallPass::build_geometry(const Systems::SHIELD_WorldSystem& world) {
    // Every world entry gets a fresh survey: seed and water epoch alone
    // cannot distinguish terrain presets. Both entry paths build here.
    m_sites.clear();
    PreparedGeometry geometry;
    const auto& sites = waterfall_sites(world);
    // 12 vertices * 6 floats per site. Check both CPU and GL sizes BEFORE
    // copying/allocating, including the GLint vertex offsets used by execute.
    const auto max_gl_bytes = static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max());
    if (sites.size() > geometry.vertices.max_size() / kFloatsPerSite ||
        sites.size() > max_gl_bytes / sizeof(float) / kFloatsPerSite ||
        sites.size() > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max()) / 12) {
        throw std::length_error("Waterfall geometry exceeds addressable size");
    }
    geometry.sites = sites;
    auto& verts = geometry.vertices;
    // Interleaved pos(3) + normal(3) per vertex; 12 verts per site = the vertical SHEET (6) +
    // a horizontal plunge-POOL quad at the foot (6) so the fall visibly lands in water (the
    // "connect to water" fix — the pool reads as roiling foam because the shader's fall_t≈1 there).
    verts.reserve(sites.size() * kFloatsPerSite);

    const glm::vec3 up(0.0f, 1.0f, 0.0f);

    for (const WaterfallSite& s : sites) {
        // The same frame execute hands to the shader for the edge and pool shaping.
        const WaterfallSheetFrame frame = ComputeWaterfallSheetFrame(s);
        const glm::vec3 flow_dir(frame.flow.x, 0.0f, frame.flow.y);
        // Cross-flow axis (the sheet's horizontal width direction): perpendicular
        // to flow in XZ. cross(up, flow_dir) is unit (both unit + orthogonal).
        const glm::vec3 cross_axis = glm::cross(up, flow_dir);

        const float half_w = frame.half_width;
        const float run = frame.run;

        // Lip (top) at the crest XZ; foot (bottom) advanced downstream by the run.
        // Both ends follow the bed until the respective live grid arrives.
        const float top_y = SupportedHeight(world, s.crest, LiveWaterCellAt(world, s.crest));
        const float bot_y = SupportedHeight(world, s.foot, LiveWaterCellAt(world, s.foot));
        const glm::vec3 top_center(s.crest.x, top_y, s.crest.z);
        const glm::vec3 bot_center =
            top_center + flow_dir * run + glm::vec3(0.0f, bot_y - top_y, 0.0f);

        // Four corners of the vertical sheet (left/right along the cross axis).
        const glm::vec3 tl = top_center - cross_axis * half_w;
        const glm::vec3 tr = top_center + cross_axis * half_w;
        const glm::vec3 bl = bot_center - cross_axis * half_w;
        const glm::vec3 br = bot_center + cross_axis * half_w;

        // Normal: horizontal, perpendicular to the sheet. cross(cross_axis, up)
        // == flow_dir (the downstream-facing horizontal normal). The sheet is
        // drawn double-sided (cull off) so the exact orientation is cosmetic.
        glm::vec3 n = glm::cross(cross_axis, up);
        float nlen = glm::length(n);
        n = (nlen > 1e-5f) ? (n / nlen) : glm::vec3(0.0f, 0.0f, 1.0f);

        auto push_vert = [&](const glm::vec3& p) {
            verts.push_back(p.x);
            verts.push_back(p.y);
            verts.push_back(p.z);
            verts.push_back(n.x);
            verts.push_back(n.y);
            verts.push_back(n.z);
        };
        // Triangle 1: tl, bl, br; Triangle 2: tl, br, tr.
        push_vert(tl);
        push_vert(bl);
        push_vert(br);
        push_vert(tl);
        push_vert(br);
        push_vert(tr);

        // PLUNGE POOL: a horizontal foamy water quad at the foot so the fall lands IN water
        // (visually connects sheet -> pool). Centred at the foot, sized ~1.6x the sheet width,
        // facing UP; at y≈foot the shader's fall_t≈1 -> roiling plunge foam, so it reads as a pool.
        n = up; // these 6 verts face up (overrides the sheet's horizontal normal in push_vert)
        const float pool_half = frame.pool_half;
        const glm::vec3 pc(bot_center.x, bot_y + kPoolLift, bot_center.z);
        const glm::vec3 pa = cross_axis * pool_half; // width axis
        const glm::vec3 pb = flow_dir * pool_half;   // downstream axis
        const glm::vec3 ptl = pc - pa - pb;
        const glm::vec3 ptr = pc + pa - pb;
        const glm::vec3 pbl = pc - pa + pb;
        const glm::vec3 pbr = pc + pa + pb;
        push_vert(ptl);
        push_vert(pbl);
        push_vert(pbr);
        push_vert(ptl);
        push_vert(pbr);
        push_vert(ptr);
    }

    return geometry;
}

void WaterfallPass::begin_adoption(PreparedGeometry geometry) {
    const auto max_bytes = static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max());
    if (geometry.sites.size() > max_bytes / sizeof(float) / kFloatsPerSite ||
        geometry.sites.size() >
            static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max()) / 12 ||
        geometry.vertices.size() != geometry.sites.size() * kFloatsPerSite)
        throw std::length_error("Invalid prepared waterfall geometry");
    // The CPU preparation already surveyed this world. Replacing GPU geometry
    // must retain that cache for the first audio query after adoption.
    std::vector<float> live_factors(geometry.sites.size(), 0.0f);
    std::vector<unsigned char> sheet_draws(geometry.sites.size(), 0);
    std::vector<SheetGrids> sheet_grids(geometry.sites.size());
    auto prepared_sites = std::move(m_sites);
    destroy_geometry();
    m_sites = std::move(prepared_sites);
    m_sheet_sites = std::move(geometry.sites);
    m_live_factors = std::move(live_factors);
    m_sheet_draws = std::move(sheet_draws);
    m_sheet_grids = std::move(sheet_grids);
    m_vertices = std::move(geometry.vertices);
    m_visible.reserve(m_sheet_sites.size());
    m_geometry.begin(m_sheet_sites.size());
    m_replace_spray = true;
}

bool WaterfallPass::adopt_next(ParticlePass* particle_pass,
                               const std::filesystem::path& root_path) {
    if (m_geometry_built || (m_sheet_sites.empty() && !m_replace_spray))
        return true;
    constexpr std::size_t kFloatsPerPage = kSitesPerPage * kFloatsPerSite;
    const auto remaining = m_vertices.size() - m_uploaded_floats;
    const auto count = std::min(remaining, kFloatsPerPage);
    if (count != 0) {
        // Exactly one page, bounded to 64 KiB including buffer allocation.
        m_geometry.append(std::span(m_vertices).subspan(m_uploaded_floats, count));
        m_uploaded_floats += count;
    }
    // Defer emitter replacement until validated adoption advances. CPU
    // preparation, refused payloads and cancellation before adoption leave the
    // old world's spray intact. Empty replacement worlds must clear it too.
    if (m_replace_spray && particle_pass) {
        particle_pass->clear_waterfall_spray();
        m_replace_spray = false;
    }
    const auto spray_count = particle_pass ? std::min(m_sheet_sites.size(), kMaxSpray) : 0;
    if (m_adopted_spray < spray_count) {
        const auto site_index = m_adopted_spray++;
        const auto& site = m_sheet_sites[site_index];
        particle_pass->add_waterfall_spray(root_path / "data/common/particles/waterfall_spray.json",
                                           site.foot,
                                           site.drop_height,
                                           site.width,
                                           site_index);
    }
    if (m_uploaded_floats != m_vertices.size() || m_adopted_spray != spray_count)
        return false;
    m_geometry_built = true;
    LUMINUMBRA_CORE_INFO(
        "[waterfall] prepared {} sites ({} spray emitters)", m_sheet_sites.size(), spray_count);
    return true;
}

void WaterfallPass::prepare(const Systems::SHIELD_WorldSystem& world,
                            ParticlePass* particle_pass,
                            const std::filesystem::path& root_path) {
    begin_adoption(build_geometry(world));
    while (!adopt_next(particle_pass, root_path)) {}
}

} // namespace Luminumbra::Rendering
