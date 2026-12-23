#include "RenderPipeline.h"
#include "rhi/CoverageCapture.h"
#include "rhi/ReadPixels.h"

#include "Camera.h"
#include "FarLodSystem.h"
#include "Shader.h"
#include "UploadBudget.h"
#include "WeatherOverlayModel.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "passes/AerialPass.h"
#include "passes/FroxelPass.h"
#include "passes/LightingPass.h"

#include <glm/gtc/type_ptr.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <fstream>
#include <limits>
#include <span>
#include <tuple>

namespace Luminumbra::Rendering {
namespace {
using Json = nlohmann::json;

Json Vec(const glm::vec3& v) {
    return {v.x, v.y, v.z};
}

// PFM preserves the readback floats without display mapping. Its row order is
// bottom-up, unlike the paired top-down PPM/PGM. The scale sign declares endian.
bool WriteFloatPlane(const std::filesystem::path& path,
                     u32 width,
                     u32 height,
                     int channels,
                     std::span<const float> values) {
    std::ofstream out(path, std::ios::binary);
    out << (channels == 3 ? "PF\n" : "Pf\n") << width << ' ' << height << '\n'
        << (std::endian::native == std::endian::little ? "-1.0\n" : "1.0\n");
    out.write(reinterpret_cast<const char*>(values.data()),
              static_cast<std::streamsize>(values.size() * sizeof(float)));
    out.close();
    return !out.fail();
}

bool WriteBytePlane(const std::filesystem::path& path,
                    u32 width,
                    u32 height,
                    int channels,
                    std::span<const unsigned char> values) {
    std::ofstream out(path, std::ios::binary);
    out << (channels == 3 ? "P6\n" : "P5\n") << width << ' ' << height << "\n255\n";
    const auto stride = static_cast<std::size_t>(width) * static_cast<std::size_t>(channels);
    for (u32 row = height; row > 0; --row)
        out.write(reinterpret_cast<const char*>(values.data() + (row - 1) * stride),
                  static_cast<std::streamsize>(stride));
    out.close();
    return !out.fail();
}

bool WriteCoveragePlane(const std::filesystem::path& directory,
                        const Rhi::CoveragePlane& plane,
                        Json& sources) {
    auto& source = sources[plane.name];
    if (!plane.texture) {
        source = {{"status", "unavailable"}};
        return true;
    }
    const auto [width, height] = plane.extent;
    const std::string file = std::string(plane.name) + "-" + std::to_string(plane.layer) + ".pfm";
    if (!WriteFloatPlane(directory / file, width, height, plane.channels, plane.values))
        return false;
    if (!plane.layer)
        source = {{"status", "captured"},
                  {"texture", plane.texture},
                  {"dimensions", {width, height, plane.layers}},
                  {"channels", plane.channels},
                  {"files", Json::array()}};
    source["files"].push_back(file);
    return true;
}

bool CaptureGBuffer(const std::filesystem::path& directory,
                    const GBuffer& gbuffer,
                    Rhi::Extent extent) {
    if (!gbuffer.owner || !Rhi::coverage_target_valid(gbuffer, extent))
        return false;
    const auto [width, height] = extent;
    const auto pixels = static_cast<std::size_t>(width) * height;
    const Rhi::PixelRegion region{0, 0, extent};
    const auto color = [&](u32 index) {
        return Rhi::ColorAttachment{*gbuffer.owner, gbuffer.target, index};
    };
    const auto plane =
        [&](const char* name, Rhi::PixelSource source, Rhi::PixelFormat format, int channels) {
            std::vector<float> values(pixels * static_cast<std::size_t>(channels));
            return Rhi::read_pixels(
                       source, region, format, std::as_writable_bytes(std::span(values))) &&
                   WriteFloatPlane(directory / name, width, height, channels, values);
        };
    const Rhi::TextureSlice depth{*gbuffer.owner, gbuffer.images[5]};
    if (!plane("depth.pfm", depth, Rhi::PixelFormat::Depth32F, 1) ||
        !plane("position.pfm", color(0), Rhi::PixelFormat::RGB32F, 3) ||
        !plane("albedo.pfm", color(2), Rhi::PixelFormat::RGB32F, 3))
        return false;

    // One RGBA32F allocation. Decode RGB into the first three quarters and
    // compact material IDs in place over already consumed RGBA8 pixels.
    std::vector<float> storage(pixels * 4);
    const auto normals = std::span(storage).first(pixels * 3);
    const auto encoded =
        std::span(reinterpret_cast<unsigned char*>(storage.data() + pixels * 3), pixels * 4);
    if (!Rhi::read_pixels(color(1), region, Rhi::PixelFormat::RGBA8, encoded))
        return false;
    for (std::size_t i = 0; i < pixels; ++i) {
        const glm::vec2 e = glm::vec2(encoded[i * 4], encoded[i * 4 + 1]) / 255.0f * 2.0f - 1.0f;
        glm::vec3 n(e, 1.0f - std::abs(e.x) - std::abs(e.y));
        if (n.z < 0.0f) {
            n.x = (1.0f - std::abs(e.y)) * (e.x >= 0.0f ? 1.0f : -1.0f);
            n.y = (1.0f - std::abs(e.x)) * (e.y >= 0.0f ? 1.0f : -1.0f);
        }
        encoded[i] = encoded[i * 4 + 3];
        n = glm::normalize(n);
        for (int c = 0; c < 3; ++c)
            normals[i * 3 + static_cast<std::size_t>(c)] = n[c];
    }

    return WriteFloatPlane(directory / "normal.pfm", width, height, 3, normals) &&
           WriteBytePlane(directory / "material.pgm", width, height, 1, encoded.first(pixels));
}

Rhi::ProgramHandle ProgramOf(const Shader* shader) {
    return shader ? shader->handle() : Rhi::ProgramHandle{};
}
} // namespace

nlohmann::json RenderPipeline::terrain_peak_diagnostics(const glm::vec3& target) const {
    Json out = {{"status", "no_prepared_frame"},
                {"centre", nullptr},
                {"target", nullptr},
                {"ownership_scope", "terrain_fragment_policy_not_prop_draw_identity"}};
    const auto* world = m_frame_prepared.world_system;
    if (!m_frame_prepared.valid || !world || !gbuffer().target || !m_internal_width ||
        !m_internal_height) {
        return out;
    }
    out["far_mode"] = FarWorldModeName(m_frame_far_selection.effective);
    out["far_draws"] = m_last_render_pass_stats.far_region_draws;
    if (const auto* legacy = legacy_far_compatibility(); legacy && legacy->preview_anchored()) {
        out["status"] = "preview_ownership_unavailable";
        return out;
    }
    const auto& ownership = m_far_world->LiveOwnership();
    out["live_ownership_complete"] = ownership.complete();
    const auto inverse_view = glm::inverse(glm::dmat4(m_frame_prepared.view));
    const auto describe = [&](const std::array<double, 3>& position) {
        Json point = {{"position", position},
                      {"lod", nullptr},
                      {"sample_step_m", nullptr},
                      {"mesh_path", "unknown"},
                      {"mesh_metadata_status", "no_snapshot"},
                      {"live_upload_present", false},
                      {"live_upload_current", false},
                      {"terrain_owner", "unresolved"}};
        FarWorldLiveCell cell;
        if (!FarWorldChunkCell(position, cell)) {
            point["mesh_metadata_status"] = "invalid_position";
            return point;
        }
        point["chunk"] = {cell.x, cell.y, cell.z};
        bool presented = false;
        // Capture-only: at most two searches of the admitted 8192 live cells.
        // Do not copy meshes or traverse the world's requested/resident store.
        const auto& snapshots = m_frame_prepared.renderable_chunk_snapshots;
        const auto count = std::min(snapshots.size(), kFarWorldLiveCellLimit);
        point["snapshot_search_truncated"] = snapshots.size() > count;
        for (std::size_t index = 0; index < count; ++index) {
            const auto& snapshot = snapshots[index];
            if (snapshot.coords != IVec3(cell.x, cell.y, cell.z)) {
                continue;
            }
            const auto found = m_chunk_render_data.find(snapshot.id);
            presented = found != m_chunk_render_data.end() &&
                        m_chunk_geometry_pool.valid_allocation(found->second.pool_handle,
                                                               found->second.element_count) &&
                        found->second.element_count != 0;
            const bool current = presented && found->second.mesh_version == snapshot.mesh_version;
            point["live_upload_present"] = presented;
            point["live_upload_current"] = current;
            point["snapshot_mesh_version"] = snapshot.mesh_version;
            const auto* source = snapshot.source_chunk;
            if (!current || !source ||
                source->mesh_version.load(std::memory_order_acquire) != snapshot.mesh_version) {
                point["mesh_metadata_status"] = "mesh_version_unavailable";
                break;
            }
            if (source->pending_lod.load(std::memory_order_acquire) >= 0 ||
                source->get_state() != ChunkState::Ready) {
                point["mesh_metadata_status"] = "mesh_publication_pending";
                break;
            }
            const int lod = source->current_lod.load(std::memory_order_acquire);
            point["mesh_metadata_status"] = "unknown_lod";
            for (const auto& level : world->get_lod_levels()) {
                if (level.level != lod) {
                    continue;
                }
                point["lod"] = lod;
                point["sample_step_m"] = level.step;
                constexpr std::size_t full_lattice =
                    (CHUNK_SIZE_X + 1u) * (CHUNK_SIZE_Y + 1u) * (CHUNK_SIZE_Z + 1u);
                point["sdf_samples"] = source->sdf_data.size();
                if (source->sdf_data.size() == full_lattice) {
                    point["mesh_path"] = "sdf";
                    point["mesh_metadata_status"] = "current";
                } else if (source->sdf_data.empty() && level.step > 1) {
                    point["mesh_path"] = "heightfield";
                    point["mesh_metadata_status"] = "current";
                } else {
                    point["mesh_metadata_status"] = "invalid_lattice";
                }
                break;
            }
            break;
        }
        const glm::dvec3 relative =
            glm::dvec3(position[0], position[1], position[2]) - glm::dvec3(inverse_view[3]);
        const bool inner =
            glm::dot(relative, relative) < kFarWorldInnerRadiusMeters * kFarWorldInnerRadiusMeters;
        const bool ladder_owned = ownership.complete() && ownership.Owns(position);
        point["far_excluded_by_inner_radius"] = inner;
        point["ladder_live_owned"] = ladder_owned;
        // Legacy has depth-biased overlap rather than a cell mask. Outside the
        // inner sphere, a live upload alone cannot prove which surface won.
        const bool exclusive_live =
            inner || m_last_render_pass_stats.far_region_draws == 0 ||
            (m_frame_far_selection.effective == FarWorldMode::Ladder && ladder_owned);
        if (presented && exclusive_live) {
            point["terrain_owner"] = "live";
        } else if (!presented && snapshots.size() == count && !inner &&
                   m_last_render_pass_stats.far_region_draws != 0 &&
                   (m_frame_far_selection.effective != FarWorldMode::Ladder ||
                    (ownership.complete() && !ladder_owned))) {
            point["terrain_owner"] = "far";
        }
        return point;
    };
    out["target"] = describe({target.x, target.y, target.z});
    float depth = std::numeric_limits<float>::quiet_NaN();
    const u32 pixel_x = m_internal_width / 2u;
    const u32 pixel_y = m_internal_height / 2u;
    Rhi::read_coverage_peak(gbuffer(), {m_internal_width, m_internal_height}, depth);
    // Leave GL errors available to the existing gates. A failed one-pixel read
    // leaves the NaN sentinel; no error-queue drain can hide a frame failure.
    out["status"] = "invalid_depth";
    if (!std::isfinite(depth) || depth < 0.0f || depth > 1.0f) {
        return out;
    }
    out["centre_depth"] = depth;
    out["centre_pixel"] = {pixel_x, pixel_y};
    if (depth == 0.0f) {
        out["status"] = "background";
        return out;
    }
    auto projection = m_frame_prepared.projection;
    projection[2][0] += m_taau_jitter_ndc.x;
    projection[2][1] += m_taau_jitter_ndc.y;
    const glm::dvec4 clip(2.0 * (static_cast<double>(pixel_x) + 0.5) / m_internal_width - 1.0,
                          2.0 * (static_cast<double>(pixel_y) + 0.5) / m_internal_height - 1.0,
                          depth,
                          1.0);
    const auto homogeneous = inverse_view * glm::inverse(glm::dmat4(projection)) * clip;
    if (!std::isfinite(homogeneous.w) || homogeneous.w == 0.0) {
        return out;
    }
    const auto position = glm::dvec3(homogeneous) / homogeneous.w;
    out["centre"] = describe({position.x, position.y, position.z});
    out["status"] = "observed";
    return out;
}

void RenderPipeline::set_terrain_coverage_diagnostics_enabled(bool enabled,
                                                              bool bypass_camera_region_guard) {
    m_terrain_coverage_enabled = enabled;
    if (auto* legacy = legacy_far_compatibility()) {
        legacy->set_coverage_diagnostics_enabled(enabled);
        legacy->set_coverage_camera_region_guard_bypass(bypass_camera_region_guard);
    }
}

nlohmann::json RenderPipeline::terrain_coverage_diagnostics(bool include_live_chunks) const {
    Json out = {{"enabled", m_terrain_coverage_enabled},
                {"render_frame", m_terrain_coverage_frame}};
    if (!m_terrain_coverage_enabled)
        return out;
    if (const auto* legacy = legacy_far_compatibility()) {
        const auto& d = legacy->coverage_diagnostics();
        const auto& s = legacy->stats();
        auto rows = Json::array();
        for (const auto& r : d.neighbourhood) {
            Json row = {{"region", {r.rx, r.rz}},
                        {"wanted", r.wanted},
                        {"wanted_tier", static_cast<int>(r.wanted_tier)},
                        {"pending", r.pending},
                        {"resident", r.resident},
                        {"current", r.current},
                        {"authority_revision", r.authority_revision},
                        {"terrain_decision", r.terrain_decision},
                        {"water_decision", r.water_decision}};
            if (r.resident) {
                row["resident_tier"] = static_cast<int>(r.resident_tier);
                row["resident_authority_revision"] = r.resident_authority_revision;
                row["persistence_pending"] = r.persistence_pending;
                row["has_edited_samples"] =
                    r.edited_samples_observed ? Json(r.has_edited_samples) : Json(nullptr);
                row["aabb_min"] = Vec(r.aabb_min);
                row["aabb_max"] = Vec(r.aabb_max);
                row["terrain_indices"] = r.terrain_indices;
                row["water_indices"] = r.water_indices;
            }
            rows.push_back(std::move(row));
        }
        out["far"] = {{"update_frame", d.update_frame},
                      {"enabled", s.enabled},
                      {"draw_observed", d.draw_observed},
                      {"camera", Vec(d.camera)},
                      {"wanted", d.wanted},
                      {"resident_wanted", d.resident},
                      {"missing_after_eviction", d.missing},
                      {"stale_after_eviction", d.stale},
                      {"pending", d.pending},
                      {"resident_bytes", s.resident_bytes},
                      {"draws", s.region_draws},
                      {"indices", s.indices_drawn},
                      {"builds_failed_total", s.builds_failed_total},
                      {"authority_build_failures", s.authority_build_failures},
                      {"stale_results_rejected", s.stale_results_rejected},
                      {"camera_region_guard_bypassed", d.camera_region_guard_bypassed},
                      {"preview_anchored", d.preview_anchored},
                      {"preview_anchor", Vec(d.preview_anchor)},
                      {"preview_inner_radius_m", d.preview_inner_radius},
                      {"clip_inner_radius_m", FarLodSystem::kFarClipInnerRadiusMeters},
                      {"clip_outer_radius_m", FarLodSystem::kFarClipOuterRadiusMeters},
                      {"camera_neighbourhood", std::move(rows)}};
    } else if (far_world_selection().effective == FarWorldMode::Ladder) {
        out["far"] = FarWorldDiagnosticJson(far_world_diagnostic());
    } else {
        out["far"] = nullptr;
    }
    const auto& ownership = m_far_world->LiveOwnership();
    out["live_ownership"] = {{"frame", ownership.frame()},
                             {"complete", ownership.complete()},
                             {"cells", ownership.cells().size()},
                             {"limit", kFarWorldLiveCellLimit}};
    const auto& uploads = get_last_mesh_upload_stats();
    const auto upload_work = [](const UploadWorkStats& work) {
        return Json{{"attempts", work.attempts},
                    {"adopted", work.adopted},
                    {"bytes", work.bytes},
                    {"byte_overshoot", work.byte_overshoot},
                    {"elapsed_ms", work.elapsed_ms},
                    {"overshoot_ms", work.overshoot_ms}};
    };
    out["live"]["render_uploads_settled"] = render_uploads_settled();
    out["live"]["terrain_upload_budget"] = upload_work(uploads.terrain_budget);
    out["live"]["water_upload_budget"] = upload_work(uploads.water_budget);
    out["live"]["streaming"] = {{"terrain_uploads_pending", uploads.terrain_uploads_deferred},
                                {"water_uploads_pending", uploads.water_uploads_deferred}};
    if (const auto* world = m_frame_prepared.world_system; m_frame_prepared.valid && world) {
        const auto& s = world->get_last_streaming_budget_stats();
        out["live"]["streaming"].update({{"requested_radius_chunks", s.requested_render_radius},
                                         {"target_radius_chunks", s.target_render_radius},
                                         {"generation_pending", s.deferred_generation},
                                         {"meshing_pending", s.deferred_meshing}});
    }
    if (!include_live_chunks || !m_frame_prepared.valid)
        return out;
    // Bound output and sort independently of unordered-map/culler iteration.
    constexpr std::size_t limit = 8192;
    auto snapshots = m_frame_prepared.renderable_chunk_snapshots;
    std::sort(snapshots.begin(), snapshots.end(), [](const auto& a, const auto& b) {
        return std::tie(a.coords.z, a.coords.y, a.coords.x) <
               std::tie(b.coords.z, b.coords.y, b.coords.x);
    });
    auto rows = Json::array();
    for (const auto& chunk : snapshots) {
        if (rows.size() == limit)
            break;
        const auto found = m_chunk_render_data.find(chunk.id);
        const bool allocated =
            found != m_chunk_render_data.end() &&
            found->second.pool_handle != ChunkRenderData::kInvalidPoolHandle &&
            m_chunk_geometry_pool.allocation(found->second.pool_handle).live &&
            m_chunk_geometry_pool.allocation(found->second.pool_handle).index_count ==
                found->second.element_count;
        const FarWorldLiveUpload upload{
            {chunk.coords.x, chunk.coords.y, chunk.coords.z, 0},
            chunk.mesh_version,
            found != m_chunk_render_data.end() ? found->second.mesh_version : 0,
            found != m_chunk_render_data.end() ? found->second.element_count : 0,
            allocated};
        const bool uploaded = IsFarWorldLiveUploadCurrent(upload);
        const bool visible = m_terrain_coverage_visible.count(chunk.id) != 0;
        Json row = {{"id", chunk.id},
                    {"coords", {chunk.coords.x, chunk.coords.y, chunk.coords.z}},
                    {"snapshot_mesh_version", chunk.mesh_version},
                    {"snapshot_indices", chunk.terrain_index_count},
                    {"pool_resident", uploaded},
                    {"pool_allocation_valid", allocated},
                    {"current_uploaded_coverage", uploaded},
                    {"culler_visible", visible},
                    {"submitted",
                     m_terrain_coverage_live_submit_observed && visible && allocated &&
                         upload.uploaded_indices != 0}};
        if (chunk.source_chunk)
            row["source_lod_observed_at_capture"] = chunk.source_chunk->current_lod.load();
        if (found != m_chunk_render_data.end()) {
            row["uploaded_mesh_version"] = found->second.mesh_version;
            row["uploaded_indices"] = found->second.element_count;
        }
        rows.push_back(std::move(row));
    }
    out["live"].update({{"submit_observed", m_terrain_coverage_live_submit_observed},
                        {"snapshot_count", snapshots.size()},
                        {"truncated", snapshots.size() > limit},
                        {"scope", "prepared_renderable_snapshots_not_all_requested_chunks"},
                        {"chunks", std::move(rows)}});
    return out;
}

nlohmann::json RenderPipeline::terrain_coverage_camera_metadata() const {
    Json metadata;
    // Describe the stored scene depth, not the conventional shadow-map depth.
    metadata["depth_convention"] = {{"schema", "luminumbra.depth_convention.v1"},
                                    {"direction", "reversed"},
                                    {"clip_depth_range", "zero_to_one"},
                                    {"clear_value", 0.0f},
                                    {"near_plane_depth", 1.0f},
                                    {"far_plane_depth", 0.0f},
                                    {"near_plane_m", NEAR_PLANE},
                                    {"far_plane_m", m_frame_prepared.far_plane},
                                    {"storage_format", "GL_DEPTH_COMPONENT32F"}};
    metadata["view"] = std::vector<float>(glm::value_ptr(m_frame_prepared.view),
                                          glm::value_ptr(m_frame_prepared.view) + 16);
    auto projection = m_frame_prepared.projection;
    projection[2][0] += m_taau_jitter_ndc.x;
    projection[2][1] += m_taau_jitter_ndc.y;
    metadata["gbuffer_projection"] =
        std::vector<float>(glm::value_ptr(projection), glm::value_ptr(projection) + 16);
    metadata["jitter_ndc"] = {m_taau_jitter_ndc.x, m_taau_jitter_ndc.y};
    metadata["taau_enabled"] = m_taau_enabled;
    return metadata;
}

bool RenderPipeline::capture_terrain_coverage(const std::filesystem::path& out_dir) const {
    // A capture is immutable. Failure leaves no complete manifest, and reruns
    // must choose a new directory. Bound memory/I/O before any readback.
    const Rhi::Extent internal{m_internal_width, m_internal_height};
    const Rhi::Extent output{m_screen_width, m_screen_height};
    if (!m_terrain_coverage_enabled || !m_frame_prepared.valid || !render_uploads_settled() ||
        m_offscreen_target_active || !gbuffer().target ||
        !Rhi::coverage_extent_supported(internal) || !Rhi::coverage_extent_supported(output))
        return false;
    std::error_code ec;
    if (!std::filesystem::create_directory(out_dir, ec) || ec)
        return false;
    Json receipt = terrain_coverage_diagnostics(true);
    receipt["schema"] = "luminumbra.terrain_coverage_capture.v1";
    receipt["capture_phase"] = "same_rendered_frame_after_postprocessing_before_present_unmeasured";
    receipt["color_dimensions"] = {m_screen_width, m_screen_height};
    receipt["gbuffer_dimensions"] = {m_internal_width, m_internal_height};
    receipt["time_of_day"] = get_time_of_day();
    receipt["matrix_layout"] = "column_major";
    receipt.update(terrain_coverage_camera_metadata());
    receipt["limitations"] = {"G-buffer coverage is not final transparent-surface coverage",
                              "color may include overlays; use --no-ui for a scene-only capture",
                              "TAAU color includes temporal history when taau_enabled; disable it "
                              "for spatial coverage comparisons",
                              "residency and draw submission do not prove per-pixel coverage",
                              "raw readback and file writes are excluded from measured frames"};
    {
        std::vector<unsigned char> color(static_cast<std::size_t>(output.width) * output.height *
                                         3);
        if (!Rhi::read_pixels(
                Rhi::WindowBackBuffer{output}, {0, 0, output}, Rhi::PixelFormat::RGB8, color) ||
            !WriteBytePlane(out_dir / "color.ppm", output.width, output.height, 3, color))
            return false;
    }
    if (!CaptureGBuffer(out_dir, gbuffer(), internal))
        return false;

    // These are source attachments, not independent additive lighting AOVs.
    // Fog is replayed separately; canopy visibility has no standalone target.
    // Lighting's context contains its reads, not scene outputs or aerial LUTs.
    // Wrap the frame owners here without changing ordinary lighting dispatch.
    auto context = m_frame_lighting_ctx;
    context.lit_scene_color =
        adopt_texture(m_lighting_pass ? m_lighting_pass->lighting_fbo().color_texture : 0);
    context.opaque_scene =
        adopt_texture(m_lighting_pass ? m_lighting_pass->lighting_fbo().opaque_color_texture : 0);
    context.sky_view_lut = adopt_texture(m_sky_lut.sky_view_texture());
    context.transmittance_lut = adopt_texture(m_sky_lut.transmittance_texture());
    Json sources = Json::object();
    const auto integrated =
        m_froxel_pass ? m_froxel_pass->integrated_texture() : Rhi::TextureHandle{};
    const bool aerial_available =
        m_aerial_pass && m_aerial_pass->shader() && m_aerial_pass->shader()->IsValid() &&
        m_isolation_config.renders(Client::ScenarioHarness::IsolationLayer::Aerial);
    if (aerial_available && !m_sky_lut.ready())
        return false;
    const auto aerial = ProgramOf(m_aerial_pass ? m_aerial_pass->shader().get() : nullptr);
    const auto write = [&](const Rhi::CoveragePlane& plane) {
        return WriteCoveragePlane(out_dir, plane, sources);
    };
    if (!Rhi::capture_coverage_sources(
            context, integrated, aerial_available ? aerial : Rhi::ProgramHandle{}, write))
        return false;
    if (!aerial_available)
        sources["aerial"] = {{"status", "unavailable"}};
    receipt["lighting_sources"] = std::move(sources);
    receipt["lighting_uniforms"] = Rhi::capture_coverage_uniforms(
        ProgramOf(m_lighting_pass ? m_lighting_pass->shader().get() : nullptr));
    receipt["fog_uniforms"] = Rhi::capture_coverage_uniforms(aerial);
    if (receipt["lighting_uniforms"].contains("status") ||
        receipt["fog_uniforms"].contains("status")) {
        return false;
    }
    receipt["volumetric_quality"] = m_volumetric_quality;
    receipt["ambient_color"] = Vec(context.sky_ambient_color);
    receipt["clouds"] = {
        {"enabled", m_cloud_state.enabled},
        {"coverage", m_cloud_state.coverage_amount},
        {"scroll_offset", {m_cloud_state.scroll_offset.x, m_cloud_state.scroll_offset.y}}};
    const auto weather = ResolveWeatherOverlayState(
        get_weather_state(), get_weather_type(), get_weather_intensity());
    receipt["weather"] = {{"driven", weather.driven},
                          {"rain_intensity", weather.rain_intensity},
                          {"fog_density", weather.fog_density}};
    receipt["lighting_source_scope"] = "raw_pass_inputs_and_composites_not_additive_terms";
    receipt["unavailable_terms"] = {"canopy_visibility_no_standalone_target"};
    receipt["attachments"] = {
        {"color.ppm", "RGB8 final display output; top-down; no additional transfer conversion"},
        {"depth.pfm",
         "float32 reversed-Z OpenGL window depth [0,1], near=1, far/clear=0; bottom-up"},
        {"position.pfm", "float32 RGB view-space metres expanded from RGB16F; bottom-up"},
        {"normal.pfm",
         "float32 RGB view-space unit normal decoded from octahedral RG8; bottom-up; ignore "
         "clear-depth pixels"},
        {"albedo.pfm", "float32 RGB linear albedo expanded from RGBA8; bottom-up"},
        {"material.pgm", "uint8 material ID from normal attachment alpha; top-down; clear=255"}};
    receipt["complete"] = true;
    const auto temporary = out_dir / "manifest.json.tmp";
    std::ofstream out(temporary, std::ios::binary);
    out << receipt.dump(2) << '\n';
    out.close();
    if (out.fail())
        return false;
    std::filesystem::rename(temporary, out_dir / "manifest.json", ec);
    return !ec;
}
} // namespace Luminumbra::Rendering
