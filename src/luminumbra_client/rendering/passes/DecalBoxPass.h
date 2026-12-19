#pragma once

#include "../DecalStampInstances.h"
#include "../rhi/DecalBoxDraw.h"

#include "luminumbra_common/materials/DecalStamps.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <vector>

namespace Luminumbra::Rendering {

class Shader;
struct RenderContext;

// Counts from the last execute, for budget tests and diagnostics. Deterministic: no timing.
struct DecalBoxStats {
    std::uint32_t submitted = 0;
    std::uint32_t drawn = 0;
    std::uint32_t culled_by_distance = 0;
    std::uint32_t culled_by_frustum = 0;
    std::uint32_t culled_by_cap = 0;
    std::uint32_t draw_calls = 0;
};

// Instanced oriented-box deferred decals. Runs after the G-buffer is complete and before SSAO,
// writing albedo, a reoriented normal and a roughness delta into it (see docs/decals.md,
// {#decals}). With no instances, a quality of Off, or no valid shader it issues no GL call at all,
// so a scene without decals is byte-identical to a build without this pass.
class DecalBoxPass {
public:
    DecalBoxPass();
    ~DecalBoxPass();

    void init_shader(const std::filesystem::path& root_path);
    void init_buffers();
    void destroy_buffers();
    void reset_shader();

    // Bakes the procedural atlas and the material-id receiver table from the manifest. The
    // manifest must outlive the pass (the engine holds it for the process lifetime).
    void configure(const Materials::DecalManifest& manifest);
    void set_quality(Materials::DecalQuality quality) {
        m_quality = quality;
    }
    [[nodiscard]] Materials::DecalQuality quality() const {
        return m_quality;
    }
    // Receiver mask applied to authored kit pixels (they carry no per-part material id yet).
    void set_authored_receiver_mask(std::uint16_t mask) {
        m_authored_mask = mask;
    }
    // Replaces this frame's decals. The caller derives them from retained part state each frame
    // (AppendPartDecals); nothing here is saved or replicated.
    void set_instances(std::vector<DecalWorldInstance> instances) {
        m_instances = std::move(instances);
    }

    [[nodiscard]] bool active() const {
        return m_manifest != nullptr && m_quality != Materials::DecalQuality::Off &&
               !m_instances.empty();
    }
    [[nodiscard]] const DecalBoxStats& stats() const {
        return m_stats;
    }

    // `view` is the camera view matrix the G-buffer positions are expressed in.
    void execute(const RenderContext& ctx, const GBuffer& gbuffer, const glm::mat4& view);

private:
    std::unique_ptr<Shader> m_shader;
    Rhi::DecalBoxDraw m_draw;
    const Materials::DecalManifest* m_manifest = nullptr;
    Materials::DecalQuality m_quality = Materials::DecalQuality::Medium;
    std::uint16_t m_authored_mask = 0;
    std::vector<DecalWorldInstance> m_instances;
    DecalBoxStats m_stats;
};

} // namespace Luminumbra::Rendering
