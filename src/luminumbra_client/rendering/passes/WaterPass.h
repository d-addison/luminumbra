#pragma once

#include "../RenderContext.h"
#include "../RenderInputs.h"
#include "../WaterMotion.h"
#include "../WaterVisibility.h"
#include "../rhi/WaterDraw.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <vector>

namespace Luminumbra::Rendering {

// Match the signed GLsizei draw limit before treating a mesh as a consumer.
constexpr bool WaterPreparationDrawConsumes(std::uint32_t elements) noexcept {
    return elements != 0 &&
           elements <= static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max());
}

// Consumers of the caustics target generated inside the water pass. The opaque snapshot copy is
// decided by the frame graph's pruning plan instead.
struct WaterPreparationConsumers {
    bool water = false;
    bool capture = false;

    constexpr bool caustics() const noexcept {
        return water || capture;
    }
};

class Camera;
class Shader;
class RenderResourceRegistry;

// Forward water render pass extracted from RenderPipeline.
// Owns the water shader and the solid-color fallback textures (flat normal,
// neutral flow, black, underwater). The pipeline keeps orchestration order,
// the shared water mesh GPU slots, lighting/G-Buffer inputs (read through
// the pass accessors), stats collection, and the GPU timer issue/collect
// calls.
//
// the pass also owns a small offscreen caustics generation target
// (kCausticsResolution^2 RGBA8 texture + FBO) rendered through
// caustics_generator.frag at the start of execute, inside the Water GPU
// timer, only for water draws or an explicit visibility capture. Lighting does
// not sample caustics; water samples the current frame through black_texture.
class WaterPass {
public:
    // Resolution of the offscreen caustics generation target.
    static constexpr int kCausticsResolution = 256;

    // Approximate sky reflection color for SSR rays that leave the screen
    // without hitting geometry. Tracks the skybox day
    // gradient, faded toward the night sky by the sun intensity. Exposed
    // statically so the water visual analysis can use the exact same
    // reference when correlating reflected water hue against the sky.
    static glm::vec3 approximate_sky_reflection_color(float sun_intensity) {
        const glm::vec3 day_sky(0.45f, 0.68f, 0.95f);
        const glm::vec3 night_sky(0.02f, 0.04f, 0.10f);
        const float t = sun_intensity < 0.0f ? 0.0f : (sun_intensity > 1.0f ? 1.0f : sun_intensity);
        return night_sky + (day_sky - night_sky) * t;
    }

    // Sun and sky light on the level water surface relative to clear noon, 0.06..1
    // per channel. The land takes the same sun colour, cosine and ambient, so water
    // and banks darken together as the sun goes down.
    static glm::vec3 incident_light(const glm::vec3& sun_color,
                                    const glm::vec3& sun_travel,
                                    const glm::vec3& sky_ambient) {
        constexpr float kNoonLight = 0.95f; // the noon sun alone fills the scale
        const float cosine = std::max(-sun_travel.y, 0.0f);
        return glm::clamp((sun_color * cosine + sky_ambient) / kNoonLight, 0.06f, 1.0f);
    }

    // The reflected sky under the current ambient: its day part fades with the sky's
    // own light, not only once the sun has left the horizon.
    static glm::vec3 approximate_sky_reflection_color(float sun_intensity,
                                                      const glm::vec3& incident,
                                                      const glm::vec3& sky_ambient) {
        constexpr float kNoonAmbient = 0.42f;
        const glm::vec3 luma(0.2126f, 0.7152f, 0.0722f);
        const float sky =
            std::max(glm::dot(sky_ambient, luma) / kNoonAmbient, glm::dot(incident, luma));
        return approximate_sky_reflection_color(std::clamp(sun_intensity, 0.0f, 1.0f) *
                                                std::clamp(sky, 0.0f, 1.0f));
    }

    WaterPass();
    ~WaterPass();

    void init_shader(const std::filesystem::path& root_path);
    // The registry owns the target. The pass owns the four solid fallback texels.
    void init_water_fallback_textures(RenderResourceRegistry& registry);
    void destroy_water_fallback_textures(RenderResourceRegistry& registry);
    void reset_shader();

    // RenderContext seam. Draw list (WaterPassInput) is
    // captured from scene storage in chunk order (byte-stable);
    // returns water draw/index counts the caller folds into stats.
    WaterDrawStats execute(const RenderContext& ctx,
                           const WaterPassInput& input,
                           const Camera& camera,
                           bool capture_visibility = false);

    // Invalidate at frame start even when submission is omitted.
    void invalidate_visibility() {
        m_visibility_mask = {};
    }

    // Current frame only. Empty when disabled or capture failed; never submission evidence.
    const WaterVisibilityMask& visibility_mask() const {
        return m_visibility_mask;
    }

    const std::unique_ptr<Shader>& shader() const {
        return m_water_shader;
    }
    const std::unique_ptr<Shader>& motion_shader() const {
        return m_water_motion_shader;
    }
    WaterMotionPolicy last_motion_policy() const {
        return m_last_motion_policy;
    }
    bool motion_written() const {
        return m_motion_written;
    }
    u32 flat_normal_texture() const {
        return m_inventory.normal;
    }
    u32 neutral_flow_texture() const {
        return m_inventory.flow;
    }
    // Shared caustics feed accessor (named for its historical fallback): the
    // Water shader binds this as u_caustics_texture. Returns the generated caustics texture when
    // the offscreen pass is available, the black fallback otherwise.
    u32 black_texture() const {
        return m_inventory.pattern != 0 ? m_inventory.pattern : m_inventory.black;
    }
    // Raw black fallback texture (resource-registry accounting + foam slot).
    u32 black_fallback_texture() const {
        return m_inventory.black;
    }
    u32 underwater_texture() const {
        return m_inventory.underwater;
    }
    u32 caustics_texture() const {
        return m_inventory.pattern;
    }
    Rhi::TextureHandle caustics_handle() const {
        return m_textures.pattern;
    }
    u32 caustics_fbo() const {
        return m_inventory.generator;
    }
    // Last execute generated the current frame's pattern. Raw target accessors
    // also serve allocation accounting; their nonzero ids do not imply validity.
    bool caustics_valid() const {
        return m_caustics_valid;
    }

private:
    WaterVisibilityMask m_visibility_mask;
    std::unique_ptr<Shader> m_water_shader;
    std::unique_ptr<Shader> m_water_motion_shader;
    std::unique_ptr<Shader> m_caustics_shader;
    RenderResourceRegistry* m_registry = nullptr;
    Rhi::WaterTextures m_textures{};
    Rhi::WaterInventory m_inventory{};
    bool m_caustics_valid = false;
    bool m_motion_written = false;
    WaterMotionPolicy m_last_motion_policy = WaterMotionPolicy::RejectInvalidHistory;
};

} // namespace Luminumbra::Rendering
