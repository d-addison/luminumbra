#pragma once

// Pure, deterministic, GL-free budgeted shadow atlas allocator and stable
// selector for shadowed local lights.
//
// Each frame, candidate local lights are scored deterministically from visual
// importance (intensity, radius, distance, view alignment) with an optional
// hysteresis margin for lights that held a shadow slot on the previous frame.
// Selection enforces both the fixed shadowed-light cap and non-overlapping 2D
// tile packing inside [0, atlas_width) x [0, atlas_height). Every unshadowed
// light is recorded explicitly with a fallback reason rather than silently
// dropped.

#include <cstdint>
#include <glm/vec3.hpp>
#include <span>
#include <string>
#include <vector>

namespace Luminumbra::Rendering {

struct ShadowAtlasConfig {
    std::uint32_t atlas_width = 2048u;
    std::uint32_t atlas_height = 2048u;
    std::uint32_t max_shadowed_lights = 8u;
    std::uint32_t min_tile_size = 256u;
    std::uint32_t max_tile_size = 512u;
    // Fractional priority margin granted to lights shadowed on the previous
    // frame (e.g. 0.25 grants a 25% retention bonus) to prevent shadow popping
    // under small camera motion.
    float hysteresis_bonus = 0.25f;
    // Local fires compete by distance. Other atlas users rank by visible contribution.
    bool prefer_nearest = false;

    bool operator==(const ShadowAtlasConfig&) const = default;
};

struct ShadowCandidateLight {
    std::uint32_t id = 0u;
    bool is_spot = false;
    glm::vec3 position = glm::vec3(0.0f, 0.0f, 0.0f);
    glm::vec3 direction = glm::vec3(0.0f, -1.0f, 0.0f);
    float radius = 10.0f;
    float intensity = 1.0f;
    bool casts_shadow = true;

    bool operator==(const ShadowCandidateLight&) const = default;
};

struct ShadowAtlasTile {
    std::uint32_t light_id = 0u;
    std::uint32_t x = 0u;
    std::uint32_t y = 0u;
    // Edge length in texels of a single shadow face.
    std::uint32_t size = 0u;
    // 1 for spot lights (1x1 face), 6 for point lights (3x2 tiled cubemap faces).
    std::uint32_t face_count = 1u;
    float priority_score = 0.0f;

    [[nodiscard]] constexpr std::uint32_t footprint_width() const noexcept {
        return face_count == 6u ? size * 3u : size * face_count;
    }

    [[nodiscard]] constexpr std::uint32_t footprint_height() const noexcept {
        return face_count == 6u ? size * 2u : size;
    }

    [[nodiscard]] constexpr std::uint64_t texel_count() const noexcept {
        return static_cast<std::uint64_t>(size) * static_cast<std::uint64_t>(size) *
               static_cast<std::uint64_t>(face_count);
    }

    bool operator==(const ShadowAtlasTile&) const = default;
};

struct UnshadowedFallbackEntry {
    std::uint32_t light_id = 0u;
    std::string reason;

    bool operator==(const UnshadowedFallbackEntry&) const = default;
};

struct ShadowAtlasSelection {
    std::vector<ShadowAtlasTile> tiles;
    std::vector<UnshadowedFallbackEntry> unshadowed_fallbacks;
    std::uint64_t used_texels = 0u;
    std::uint64_t total_texels = 0u;
    bool budget_respected = true;

    [[nodiscard]] std::uint64_t deterministic_hash() const noexcept;
};

class ShadowAtlasSelector {
public:
    explicit ShadowAtlasSelector(ShadowAtlasConfig config = {}) noexcept;

    [[nodiscard]] const ShadowAtlasConfig& config() const noexcept {
        return config_;
    }

    void reset_history() noexcept {
        previous_shadowed_ids_.clear();
    }

    [[nodiscard]] ShadowAtlasSelection select(const glm::vec3& camera_pos,
                                              const glm::vec3& camera_forward,
                                              std::span<const ShadowCandidateLight> candidates);

private:
    ShadowAtlasConfig config_;
    std::vector<std::uint32_t> previous_shadowed_ids_;
};

// Verifies light cap compliance, atlas bounds, zero tile overlap, texel budget
// accounting, and fallback hygiene.
[[nodiscard]] bool VerifyShadowAtlasSelection(const ShadowAtlasConfig& cfg,
                                              const ShadowAtlasSelection& sel);

// Overload that additionally verifies every unique input candidate is accounted
// for in either tiles or unshadowed_fallbacks and no non-shadow-casting light
// received a tile.
[[nodiscard]] bool VerifyShadowAtlasSelection(const ShadowAtlasConfig& cfg,
                                              const ShadowAtlasSelection& sel,
                                              std::span<const ShadowCandidateLight> candidates);

} // namespace Luminumbra::Rendering
