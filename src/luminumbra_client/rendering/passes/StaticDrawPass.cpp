#include "StaticDrawPass.h"
#include "../DiagnosticDrawTable.h"
#include "../GBufferTargets.h"
#include "../GroundPatch.h"
#include "../PassShaderLayouts.h"
#include "../Shader.h"
#include "../StaticCasters.h"
#include "../SurfaceWeatherFrame.h"
#include "../kit/SurfaceStateModel.h"
#include "../rhi/DebugGroups.h"
#include "../rhi/GraphicsDevice.h"
#include "../rhi/StaticDraw.h"

#include <algorithm>
#include <array>
#include <glm/gtc/type_ptr.hpp>
#include <luminumbra/rendering/RenderView.h>
#include <luminumbra/rendering/StaticScene.h>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <vector>

namespace Luminumbra::Rendering {
namespace {
void Require(bool condition, const char* message) {
    if (!condition)
        throw std::invalid_argument(message);
}

auto key(const StaticDraw* draw) {
    return std::tie(draw->key.instance_id, draw->key.node_id, draw->key.primitive_index);
}

// Sort only the scratch views. The original snapshot order reaches the encoder.
template<class T, class Size>
std::uint64_t unique_bytes(std::vector<const T*>& resources, Size size) {
    const auto identity = [](const T* item) -> std::string_view {
        return item->identity;
    };
    std::ranges::sort(resources, {}, identity);
    const auto duplicates = std::ranges::unique(resources, {}, identity);
    std::uint64_t bytes = 0;
    for (auto item = resources.begin(); item != duplicates.begin(); ++item)
        bytes += size(**item);
    return bytes;
}
} // namespace

struct StaticDrawPass::Impl {
    explicit Impl(const std::filesystem::path& root)
        : shader((root / "res/shaders/static_asset.vert").string().c_str(),
                 (root / "res/shaders/static_asset.frag").string().c_str())
        , resources(shader.handle()) {
        const auto* layout = FindPassExpectedLayout("gbuffer_authored");
        Require(layout && shader.ValidateLayout(*layout),
                "Static material sampler layout mismatch");
        for (const auto& sampler : layout->samplers)
            Require(shader.Reflected().find_sampler(sampler.name),
                    "Static material sampler missing");
    }
    Shader shader;
    Rhi::StaticResources resources;
    std::shared_ptr<const StaticDrawSnapshot> previous;
    // Each published key list lives with its source. Shadows may have admitted
    // a new snapshot while motion history still describes the previous camera.
    std::shared_ptr<const StaticDrawSnapshot> staged;
    StaticDrawStats staged_stats;
    TexturePoolConfig staged_pool;
    std::array<std::array<float, 4>, 6> staged_planes{};
    std::vector<const StaticDraw*> previous_keys, staged_keys, keys;
    ModelDetailStats opaque, blended;
    std::vector<const StaticMesh*> meshes;
    std::vector<const StaticTexture*> textures;
    std::vector<const StaticTextureArray*> libraries;

    // Keep scratch capacity, but no borrowed pointers after an upload or refusal.
    struct ScratchReset {
        Impl& pass;
        ~ScratchReset() {
            pass.keys.clear();
            pass.meshes.clear();
            pass.textures.clear();
            pass.libraries.clear();
        }
    };

    // Only the equipment suffix mutates in place. Keep values, not references into it.
    // The snapshot owns stable keys, so a new list can recover slots by draw identity.
    struct Movement {
        StaticMatrix4 model;
        glm::mat4 prior;
        std::uint32_t generation;
        bool submitted = false;
    };
    std::vector<Movement> motion, pending;
    std::optional<HistoryKey> published;

    static std::size_t first_equipment(const StaticDrawSnapshot& snapshot) {
        return snapshot.draws.size() - snapshot.equipment_count;
    }

    std::size_t stage_motion(const StaticDrawSnapshot& snapshot, const StaticCallerState* caller) {
        pending.clear();
        pending.reserve(snapshot.equipment_count);
        const bool replay = caller && caller->replay;
        const bool continuous =
            !caller || !caller->pending_motion || (published && published == caller->prior_motion);
        std::size_t updated = 0;
        for (std::size_t i = first_equipment(snapshot); i < snapshot.draws.size(); ++i) {
            const auto& draw = snapshot.draws[i];
            const StaticDraw* old = nullptr;
            if (previous.get() == &snapshot) {
                old = &draw;
            } else {
                const auto found = std::ranges::lower_bound(previous_keys, key(&draw), {}, key);
                if (found != previous_keys.end() && key(*found) == key(&draw))
                    old = *found;
            }
            const Movement* last = nullptr;
            if (old && old->mesh == draw.mesh) {
                const auto index = static_cast<std::size_t>(old - previous->draws.data());
                const auto first = first_equipment(*previous);
                if (index >= first && index - first < motion.size()) {
                    const auto& saved = motion[index - first];
                    if (saved.generation == draw.motion_generation)
                        last = &saved;
                }
            }
            if (!last || last->model != draw.model || old->material != draw.material)
                ++updated;
            auto prior = glm::mat4(glm::make_mat4(draw.model.data()));
            if (last && continuous && last->submitted)
                prior = replay ? last->prior : glm::mat4(glm::make_mat4(last->model.data()));
            pending.push_back({draw.model, prior, draw.motion_generation});
        }
        return updated;
    }

    std::size_t prepare(const std::shared_ptr<const StaticDrawSnapshot>& source) {
        Require(source && source->draws.size() <= 65536,
                "Missing or oversized static draw snapshot");
        const auto& snapshot = *source;
        Require(snapshot.equipment_count <= snapshot.draws.size(), "Invalid equipment range");
        if (source == previous)
            return 0;
        if (source == staged)
            return staged_stats.updated_instances;
        keys.reserve(snapshot.draws.size());
        meshes.reserve(snapshot.draws.size());
        textures.reserve(snapshot.draws.size() * kStaticTextureCount);
        for (const auto& draw : snapshot.draws) {
            Require(draw.mesh && draw.material, "Missing static mesh/material binding");
            Require(draw.lod_level < opaque.lod_histogram.size(), "Invalid static mesh LOD");
            Require(draw.story.base.Valid(), "Invalid static prop story");
            Require(draw.surface.Valid(), "Invalid static prop surface state");
            const auto& row = draw.variation;
            Require(row.tint >= -PropVariationRanges::maxTint &&
                        row.tint <= PropVariationRanges::maxTint && row.dirt >= 0 &&
                        row.dirt <= 1 && row.edgeWear >= 0 && row.edgeWear <= 1,
                    "Invalid static prop variation");
            keys.push_back(&draw);
            meshes.push_back(draw.mesh.get());
            if (draw.material->library)
                libraries.push_back(draw.material->library.get());
            for (const auto& binding : draw.material->textures)
                if (binding.texture)
                    textures.push_back(binding.texture.get());
        }
        const auto mesh_bytes = unique_bytes(meshes, [](const StaticMesh& mesh) {
            return mesh.vertices.size() * sizeof(StaticVertex) +
                   mesh.indices.size() * sizeof(std::uint32_t) + mesh.wear.size() * 4 +
                   mesh.wind.size() * 4;
        });
        auto texture_bytes = unique_bytes(textures, [](const StaticTexture& texture) {
            std::uint64_t bytes = 0;
            for (const auto& mip : texture.mips)
                bytes += mip.rgba8.size();
            return bytes;
        });
        texture_bytes += unique_bytes(libraries, [](const StaticTextureArray& array) {
            // Full square mip chain including the terminal 1x1 level.
            const auto bytes = array.base_srgb8_alpha8.size() + array.data_rgba8.size();
            return (4ull * bytes - 12ull * array.entries) / 3;
        });
        Require(mesh_bytes + texture_bytes <= 512ull * 1024 * 1024,
                "Static draw resource set exceeds 512 MiB");

        std::ranges::sort(keys, {}, key);
        const StaticDraw* last = nullptr;
        std::size_t updated = 0;
        for (const auto* draw : keys) {
            Require(!last || key(last) != key(draw), "Duplicate draw identity or missing material");
            last = draw;
            if (draw >= snapshot.draws.data() + first_equipment(snapshot))
                continue; // Counted against the copied transform in stage_motion.
            const auto found = std::ranges::lower_bound(previous_keys, key(draw), {}, key);
            if (found == previous_keys.end() || key(*found) != key(draw) ||
                (*found)->model != draw->model || (*found)->material != draw->material ||
                (*found)->mesh != draw->mesh || (*found)->variation != draw->variation ||
                (*found)->story != draw->story ||
                (*found)->story_origin_y != draw->story_origin_y ||
                (*found)->surface != draw->surface) {
                ++updated;
            }
        }
        return updated;
    }
};

StaticDrawPass::StaticDrawPass(const std::filesystem::path& root)
    : m_impl(std::make_unique<Impl>(root)) {}
StaticDrawPass::~StaticDrawPass() = default;

StaticDrawStats StaticDrawPass::Render(const RenderView& view,
                                       std::shared_ptr<const StaticDrawSnapshot> snapshot,
                                       const GBuffer& target,
                                       bool temporal_enabled,
                                       const CallerState* caller) {
    Rhi::ScopedDebugGroup group("authored_mesh");
    Require(!temporal_enabled,
            "Static inspection draws have no temporal history; TAAU must be disabled");
    auto& impl = *m_impl;
    Impl::ScratchReset reset{impl};
    StaticDrawStats stats;
    stats.updated_instances = impl.prepare(snapshot);
    const bool staged = impl.staged == snapshot;
    const auto pool = caller ? caller->texture_pool
                             : TexturePoolConfig{.budget = std::uint64_t{2048} * kTextureMiB};
    const bool prepared = staged && impl.staged_planes == view.frustum_planes() &&
                          impl.staged_pool.budget == pool.budget &&
                          impl.staged_pool.pinned == pool.pinned &&
                          impl.staged_pool.small_gpu == pool.small_gpu;
    if (staged) {
        stats.uploaded_meshes = impl.staged_stats.uploaded_meshes;
        stats.uploaded_textures = impl.staged_stats.uploaded_textures;
    }
    stats.updated_instances += impl.stage_motion(*snapshot, caller);
    // Both submissions identify the same immutable mesh. Forward draws use
    // the diagnostic program already bound by the glass pass.
    static const auto write_identity = [](const StaticDraw& draw,
                                          GBufferDiagnosticCapture* capture,
                                          Shader* shader,
                                          std::string& mesh_key) {
        if (capture) {
            const auto& identity = draw.mesh->identity;
            constexpr std::string_view mesh_prefix = "authored/";
            // Hex encoding is injective and bounded by the 1,024-byte registry key.
            if (identity.empty() || identity.size() > (1024 - mesh_prefix.size()) / 2) {
                if (shader)
                    capture->unsupported("authored_static_surface");
                else
                    capture->unsupported(
                        "authored_glass", 0, DiagnosticOwnership::Live, DiagnosticPass::Forward);
                capture->clear_current_identity();
            } else {
                mesh_key.assign(mesh_prefix);
                mesh_key.reserve(1024);
                constexpr std::string_view digits = "0123456789abcdef";
                for (const char character : identity) {
                    const auto byte = static_cast<unsigned char>(character);
                    mesh_key += digits[byte >> 4];
                    mesh_key += digits[byte & 15];
                }
                if (shader)
                    capture->write(*shader,
                                   {.mesh_path = {},
                                    .shader_variant = "static_asset",
                                    .chunk = {},
                                    .lod = 0,
                                    .ownership = DiagnosticOwnership::Live,
                                    .pass = DiagnosticPass::GBuffer,
                                    .provenance = DiagnosticProvenance::Mesh,
                                    .generated_mesh = mesh_key});
                else
                    capture->write_current({.mesh_path = {},
                                            .shader_variant = "glass_oit",
                                            .pass = DiagnosticPass::Forward,
                                            .provenance = DiagnosticProvenance::Mesh,
                                            .generated_mesh = mesh_key});
            }
        }
    };
    auto* capture = GBufferDiagnosticCapture::Current();
    if (capture && !capture->deferred_attached()) {
        capture = nullptr;
    }
    Shader* selected_shader = &impl.shader;
    if (capture) {
        selected_shader = capture->variant(selected_shader, false);
    }
    auto& shader = *selected_shader;
    std::string mesh_key;
    const auto* surface = caller ? caller->surface_weather : nullptr;
    const StaticDraw* first_draw = nullptr;
    const bool culls = caller && caller->frustum_cull;
    ModelDetailStats visible;
    const StaticDraw* last_visible = nullptr;
    const auto write_deferred = [&](const StaticDraw& draw) {
        const auto index = static_cast<std::size_t>(&draw - snapshot->draws.data());
        const auto first = Impl::first_equipment(*snapshot);
        if (index >= first) {
            auto& movement = impl.pending[index - first];
            movement.submitted = true;
            if (caller && caller->temporal) {
                shader.setInt("u_hasPreviousModel", 1);
                shader.setMat4("u_previousModel", movement.prior);
            }
        }
        // A culled snapshot counts only submitted placements, whose draws are contiguous.
        if (culls && (!last_visible || last_visible->key.instance_id != draw.key.instance_id)) {
            if (draw.merged_proxy)
                ++visible.merged_proxies;
            else
                ++visible.lod_histogram[draw.lod_level];
            last_visible = &draw;
        }
        // The batch binds its program before this per-draw callback.
        if (!first_draw || first_draw == &draw) {
            UploadSurfaceWeather(shader, surface, "matte_dielectric");
            const float snow = surface ? surface->snow_cover : 0.0f;
            shader.setFloat("u_snowCover", snow);
            shader.setFloat("u_surfaceCold", SurfaceStateModel::FreezingFromSnow(snow));
            first_draw = &draw;
        }
        const auto& bounds = draw.world_bounds;
        UploadGroundContact(shader,
                            surface,
                            ContactBand(static_cast<float>(bounds.maximum[1] - bounds.minimum[1])));
        if (surface)
            shader.setVec4("u_surfaceResponse",
                           surface->Profile(draw.material_id, draw.material->metallic > 0.5));
        write_identity(draw, capture, selected_shader, mesh_key);
    };
    const Rhi::StaticBatch batch{impl.resources,
                                 shader.handle(),
                                 selected_shader != &impl.shader,
                                 view,
                                 target,
                                 caller,
                                 snapshot,
                                 Rhi::StaticIdentity(write_deferred),
                                 stats,
                                 prepared};
    Require(Rhi::current_device().graphics().draw_static(batch), "Invalid static draw bindings");
    if (!caller || !caller->replay) {
        impl.motion.swap(impl.pending);
        impl.published = caller ? caller->pending_motion : std::nullopt;
    }
    if (stats.glass) {
        stats.glass.write_identity = [](const StaticDraw& draw) {
            std::string key;
            write_identity(draw, GBufferDiagnosticCapture::Current(), nullptr, key);
        };
    }
    if (impl.previous != snapshot) {
        impl.previous_keys.swap(staged ? impl.staged_keys : impl.keys);
        impl.previous = std::move(snapshot);
        // The encoder submits every primitive of the validated snapshot. Count a
        // placement once per pass even when several nodes share its instance ID.
        impl.opaque = {};
        impl.blended = {};
        const StaticDraw* lastOpaque = nullptr;
        const StaticDraw* lastBlended = nullptr;
        for (const auto* draw : impl.previous_keys) {
            const bool glass = draw->material->alpha_mode == StaticAlphaMode::Blend;
            auto& last = glass ? lastBlended : lastOpaque;
            if (!last || last->key.instance_id != draw->key.instance_id) {
                auto& detail = glass ? impl.blended : impl.opaque;
                if (draw->merged_proxy)
                    ++detail.merged_proxies;
                else
                    ++detail.lod_histogram[draw->lod_level];
                last = draw;
            }
        }
    }
    impl.staged_keys.clear();
    impl.staged.reset();
    stats.model_detail = culls ? visible : impl.opaque;
    stats.model_detail.submitted_triangles = stats.indices / 3;
    stats.glass_detail = impl.blended;
    stats.glass_detail.submitted_triangles = stats.glass.indices / 3;
    return stats;
}

StaticDrawStats
StaticDrawPass::PrepareCasters(const RenderView& view,
                               const std::shared_ptr<const StaticDrawSnapshot>& snapshot,
                               const TexturePoolConfig& pool) {
    auto& impl = *m_impl;
    Impl::ScratchReset reset{impl};
    StaticDrawStats stats;
    stats.updated_instances = impl.prepare(snapshot);
    if (snapshot == (impl.staged ? impl.staged : impl.previous))
        return {};
    Rhi::current_device().graphics().prepare_static_casters(
        {impl.resources, view, snapshot, pool, stats});
    impl.staged_keys.swap(impl.keys);
    impl.staged = snapshot;
    impl.staged_stats = stats;
    impl.staged_pool = pool;
    impl.staged_planes = view.frustum_planes();
    return stats;
}

bool StaticDrawPass::DrawCasters(Rhi::ProgramHandle program, const StaticCasterGroup& group) {
    const Rhi::StaticCasterBatch batch{
        m_impl->resources, program, group, group.mesh->wind.empty() ? 0.0f : StaticWind{}.strength};
    return Rhi::current_device().graphics().draw_static_casters(batch);
}

} // namespace Luminumbra::Rendering
