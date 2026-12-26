#include "rendering/ShadowAtlasBudget.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <glm/geometric.hpp>
#include <glm/vec3.hpp>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Luminumbra::Rendering {
namespace {

constexpr std::uint64_t kFnvOffsetBasis = 14695981039346656037ULL;
constexpr std::uint64_t kFnvPrime = 1099511628211ULL;

constexpr std::string_view kReasonDoesNotCastShadows = "light does not cast shadows";
constexpr std::string_view kReasonInvalidContribution =
    "light has non-positive or invalid lighting contribution";
constexpr std::string_view kReasonLightBudgetExceeded = "shadow atlas light budget exceeded";
constexpr std::string_view kReasonPixelBudgetExceeded = "shadow atlas pixel budget exceeded";

struct AtlasDimensions {
    std::uint32_t width = 0u;
    std::uint32_t height = 0u;
};

struct AtlasRect {
    std::uint32_t x = 0u;
    std::uint32_t y = 0u;
    std::uint32_t width = 0u;
    std::uint32_t height = 0u;
};

struct ScoredCandidate {
    std::uint32_t id = 0u;
    bool casts_shadow = false;
    bool valid_contribution = false;
    bool is_spot = false;
    float effective_priority = 0.0f;
    float radius = 0.0f;
    float intensity = 0.0f;
};

void HashByte(std::uint64_t& hash, std::uint8_t byte) noexcept {
    hash ^= static_cast<std::uint64_t>(byte);
    hash *= kFnvPrime;
}

void HashU32(std::uint64_t& hash, std::uint32_t value) noexcept {
    for (std::uint32_t shift = 0u; shift < 32u; shift += 8u) {
        HashByte(hash, static_cast<std::uint8_t>((value >> shift) & 0xFFu));
    }
}

void HashU64(std::uint64_t& hash, std::uint64_t value) noexcept {
    for (std::uint32_t shift = 0u; shift < 64u; shift += 8u) {
        HashByte(hash, static_cast<std::uint8_t>((value >> shift) & 0xFFULL));
    }
}

void HashString(std::uint64_t& hash, std::string_view text) noexcept {
    HashU64(hash, static_cast<std::uint64_t>(text.size()));
    for (const char ch : text) {
        HashByte(hash, static_cast<std::uint8_t>(static_cast<unsigned char>(ch)));
    }
}

std::uint32_t CanonicalFloatBits(float value) noexcept {
    if (value == 0.0f) {
        return 0u;
    }
    return std::bit_cast<std::uint32_t>(value);
}

bool IsFiniteVec3(const glm::vec3& v) noexcept {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

glm::vec3 SanitizePosition(const glm::vec3& position) noexcept {
    return IsFiniteVec3(position) ? position : glm::vec3(0.0f, 0.0f, 0.0f);
}

glm::vec3 SanitizeForward(const glm::vec3& forward) noexcept {
    if (!IsFiniteVec3(forward)) {
        return glm::vec3(0.0f, 0.0f, -1.0f);
    }
    const float len = glm::length(forward);
    if (!std::isfinite(len) || len <= 1e-6f) {
        return glm::vec3(0.0f, 0.0f, -1.0f);
    }
    return forward / len;
}

std::uint64_t FootprintWidthU64(std::uint32_t tile_size, std::uint32_t face_count) noexcept {
    const auto s = static_cast<std::uint64_t>(tile_size);
    return face_count == 6u ? s * 3ULL : s * static_cast<std::uint64_t>(face_count);
}

std::uint64_t FootprintHeightU64(std::uint32_t tile_size, std::uint32_t face_count) noexcept {
    const auto s = static_cast<std::uint64_t>(tile_size);
    return face_count == 6u ? s * 2ULL : s;
}

bool RectsOverlap(const AtlasRect& a, const AtlasRect& b) noexcept {
    const auto ax0 = static_cast<std::uint64_t>(a.x);
    const auto ay0 = static_cast<std::uint64_t>(a.y);
    const auto ax1 = ax0 + static_cast<std::uint64_t>(a.width);
    const auto ay1 = ay0 + static_cast<std::uint64_t>(a.height);
    const auto bx0 = static_cast<std::uint64_t>(b.x);
    const auto by0 = static_cast<std::uint64_t>(b.y);
    const auto bx1 = bx0 + static_cast<std::uint64_t>(b.width);
    const auto by1 = by0 + static_cast<std::uint64_t>(b.height);
    return ax0 < bx1 && bx0 < ax1 && ay0 < by1 && by0 < ay1;
}

bool RectContains(const AtlasRect& outer, const AtlasRect& inner) noexcept {
    const auto outer_right =
        static_cast<std::uint64_t>(outer.x) + static_cast<std::uint64_t>(outer.width);
    const auto outer_bottom =
        static_cast<std::uint64_t>(outer.y) + static_cast<std::uint64_t>(outer.height);
    const auto inner_right =
        static_cast<std::uint64_t>(inner.x) + static_cast<std::uint64_t>(inner.width);
    const auto inner_bottom =
        static_cast<std::uint64_t>(inner.y) + static_cast<std::uint64_t>(inner.height);
    return outer.x <= inner.x && outer.y <= inner.y && outer_right >= inner_right &&
           outer_bottom >= inner_bottom;
}

class MaxRectsPacker {
public:
    explicit MaxRectsPacker(AtlasDimensions atlas_dims) {
        if (atlas_dims.width > 0u && atlas_dims.height > 0u) {
            free_rects_.push_back(AtlasRect{0u, 0u, atlas_dims.width, atlas_dims.height});
        }
    }

    [[nodiscard]] std::optional<AtlasRect> try_place(AtlasDimensions dims) {
        if (dims.width == 0u || dims.height == 0u) {
            return std::nullopt;
        }

        bool found = false;
        AtlasRect best{};
        for (const AtlasRect& free_rect : free_rects_) {
            if (free_rect.width < dims.width || free_rect.height < dims.height) {
                continue;
            }
            if (!found || free_rect.y < best.y || (free_rect.y == best.y && free_rect.x < best.x)) {
                found = true;
                best = AtlasRect{free_rect.x, free_rect.y, dims.width, dims.height};
            }
        }
        if (!found) {
            return std::nullopt;
        }

        split_and_prune(best);
        return best;
    }

private:
    void split_and_prune(const AtlasRect& placed) {
        std::vector<AtlasRect> next_free;
        next_free.reserve(free_rects_.size() + 4u);

        const auto placed_right =
            static_cast<std::uint64_t>(placed.x) + static_cast<std::uint64_t>(placed.width);
        const auto placed_bottom =
            static_cast<std::uint64_t>(placed.y) + static_cast<std::uint64_t>(placed.height);

        for (const AtlasRect& free_rect : free_rects_) {
            if (!RectsOverlap(free_rect, placed)) {
                next_free.push_back(free_rect);
                continue;
            }

            const auto free_right = static_cast<std::uint64_t>(free_rect.x) +
                                    static_cast<std::uint64_t>(free_rect.width);
            const auto free_bottom = static_cast<std::uint64_t>(free_rect.y) +
                                     static_cast<std::uint64_t>(free_rect.height);

            if (placed.x > free_rect.x) {
                next_free.push_back(
                    AtlasRect{free_rect.x, free_rect.y, placed.x - free_rect.x, free_rect.height});
            }
            if (placed_right < free_right) {
                next_free.push_back(AtlasRect{static_cast<std::uint32_t>(placed_right),
                                              free_rect.y,
                                              static_cast<std::uint32_t>(free_right - placed_right),
                                              free_rect.height});
            }
            if (placed.y > free_rect.y) {
                next_free.push_back(
                    AtlasRect{free_rect.x, free_rect.y, free_rect.width, placed.y - free_rect.y});
            }
            if (placed_bottom < free_bottom) {
                next_free.push_back(
                    AtlasRect{free_rect.x,
                              static_cast<std::uint32_t>(placed_bottom),
                              free_rect.width,
                              static_cast<std::uint32_t>(free_bottom - placed_bottom)});
            }
        }

        std::vector<AtlasRect> pruned;
        pruned.reserve(next_free.size());
        for (std::size_t i = 0u; i < next_free.size(); ++i) {
            bool redundant = false;
            for (std::size_t j = 0u; j < next_free.size(); ++j) {
                if (i == j) {
                    continue;
                }
                if (RectContains(next_free[j], next_free[i])) {
                    if (!RectContains(next_free[i], next_free[j]) || j < i) {
                        redundant = true;
                        break;
                    }
                }
            }
            if (!redundant) {
                pruned.push_back(next_free[i]);
            }
        }

        free_rects_ = std::move(pruned);
    }

    std::vector<AtlasRect> free_rects_;
};

std::vector<std::uint32_t> BuildCandidateTileSizes(const ShadowAtlasConfig& cfg) {
    std::vector<std::uint32_t> sizes;
    if (cfg.atlas_width == 0u || cfg.atlas_height == 0u || cfg.min_tile_size == 0u ||
        cfg.max_tile_size == 0u || cfg.min_tile_size > cfg.max_tile_size) {
        return sizes;
    }

    std::uint32_t current = cfg.max_tile_size;
    while (current >= cfg.min_tile_size) {
        sizes.push_back(current);
        if (current == cfg.min_tile_size) {
            break;
        }
        const std::uint32_t halved = current / 2u;
        if (halved < cfg.min_tile_size) {
            sizes.push_back(cfg.min_tile_size);
            break;
        }
        current = halved;
    }
    return sizes;
}

float ComputeBasePriority(const glm::vec3& camera_pos,
                          const glm::vec3& camera_forward,
                          const ShadowCandidateLight& light) noexcept {
    const glm::vec3 to_light = light.position - camera_pos;
    const float dist = glm::length(to_light);
    if (!std::isfinite(dist)) {
        return 0.0f;
    }

    const float safe_radius = std::max(light.radius, 0.25f);
    const float rel_dist = dist / safe_radius;
    const float distance_weight = 1.0f / (1.0f + rel_dist * rel_dist);
    const float size_weight = std::sqrt(light.radius);

    float alignment = 1.0f;
    if (dist > 1e-4f) {
        const glm::vec3 dir_to_light = to_light / dist;
        alignment = std::clamp(glm::dot(camera_forward, dir_to_light), -1.0f, 1.0f);
    }
    float view_weight = 0.25f + 0.75f * (0.5f * (alignment + 1.0f));

    if (light.is_spot && IsFiniteVec3(light.direction)) {
        const float dir_len = glm::length(light.direction);
        if (std::isfinite(dir_len) && dir_len > 1e-6f) {
            const glm::vec3 spot_dir = light.direction / dir_len;
            const glm::vec3 lit_focus = light.position + spot_dir * (0.35f * light.radius);
            const glm::vec3 to_focus = lit_focus - camera_pos;
            const float focus_dist = glm::length(to_focus);
            if (std::isfinite(focus_dist) && focus_dist > 1e-4f) {
                const float focus_alignment =
                    std::clamp(glm::dot(camera_forward, to_focus / focus_dist), -1.0f, 1.0f);
                const float spot_focus_weight = 0.9f + 0.2f * (0.5f * (focus_alignment + 1.0f));
                view_weight *= spot_focus_weight;
            }
        }
    }

    const float score = light.intensity * size_weight * distance_weight * view_weight;
    return (std::isfinite(score) && score > 0.0f) ? score : 0.0f;
}

bool HasCanonicalTileOrder(const ShadowAtlasTile& a, const ShadowAtlasTile& b) noexcept {
    if (a.size != b.size) {
        return a.size > b.size;
    }
    if (a.face_count != b.face_count) {
        return a.face_count > b.face_count;
    }
    return a.light_id < b.light_id;
}

std::vector<ShadowAtlasTile> StabilizeTileSlots(const ShadowAtlasConfig& cfg,
                                                std::vector<ShadowAtlasTile> admitted) {
    if (admitted.empty()) {
        return admitted;
    }

    std::vector<ShadowAtlasTile> canonical = admitted;
    std::sort(canonical.begin(), canonical.end(), HasCanonicalTileOrder);

    MaxRectsPacker canonical_packer(AtlasDimensions{cfg.atlas_width, cfg.atlas_height});
    bool all_placed = true;
    for (ShadowAtlasTile& tile : canonical) {
        const auto placement = canonical_packer.try_place(
            AtlasDimensions{tile.footprint_width(), tile.footprint_height()});
        if (!placement) {
            all_placed = false;
            break;
        }
        tile.x = placement->x;
        tile.y = placement->y;
    }

    if (all_placed) {
        return canonical;
    }

    std::sort(admitted.begin(), admitted.end(), HasCanonicalTileOrder);
    return admitted;
}

bool ValidateTileBoundsAndBudget(const ShadowAtlasConfig& cfg,
                                 const ShadowAtlasTile& tile,
                                 std::uint64_t& tile_texels) noexcept {
    if (tile.face_count != 1u && tile.face_count != 6u) {
        return false;
    }
    if (cfg.min_tile_size == 0u || cfg.max_tile_size == 0u ||
        cfg.min_tile_size > cfg.max_tile_size) {
        return false;
    }
    if (tile.size < cfg.min_tile_size || tile.size > cfg.max_tile_size) {
        return false;
    }
    if (!std::isfinite(tile.priority_score) || tile.priority_score < 0.0f) {
        return false;
    }

    const std::uint64_t width = FootprintWidthU64(tile.size, tile.face_count);
    const std::uint64_t height = FootprintHeightU64(tile.size, tile.face_count);
    if (width == 0ULL || height == 0ULL) {
        return false;
    }
    if (static_cast<std::uint64_t>(tile.x) + width > static_cast<std::uint64_t>(cfg.atlas_width)) {
        return false;
    }
    if (static_cast<std::uint64_t>(tile.y) + height >
        static_cast<std::uint64_t>(cfg.atlas_height)) {
        return false;
    }

    tile_texels = width * height;
    return tile_texels == tile.texel_count();
}

bool TilesOverlap(const ShadowAtlasTile& a, const ShadowAtlasTile& b) noexcept {
    const auto ax0 = static_cast<std::uint64_t>(a.x);
    const auto ay0 = static_cast<std::uint64_t>(a.y);
    const auto ax1 = ax0 + FootprintWidthU64(a.size, a.face_count);
    const auto ay1 = ay0 + FootprintHeightU64(a.size, a.face_count);
    const auto bx0 = static_cast<std::uint64_t>(b.x);
    const auto by0 = static_cast<std::uint64_t>(b.y);
    const auto bx1 = bx0 + FootprintWidthU64(b.size, b.face_count);
    const auto by1 = by0 + FootprintHeightU64(b.size, b.face_count);
    return ax0 < bx1 && bx0 < ax1 && ay0 < by1 && by0 < ay1;
}

} // namespace

std::uint64_t ShadowAtlasSelection::deterministic_hash() const noexcept {
    std::uint64_t hash = kFnvOffsetBasis;
    HashU64(hash, used_texels);
    HashU64(hash, total_texels);
    HashByte(hash, budget_respected ? 1u : 0u);

    HashU64(hash, static_cast<std::uint64_t>(tiles.size()));
    for (const ShadowAtlasTile& tile : tiles) {
        HashU32(hash, tile.light_id);
        HashU32(hash, tile.x);
        HashU32(hash, tile.y);
        HashU32(hash, tile.size);
        HashU32(hash, tile.face_count);
        HashU32(hash, CanonicalFloatBits(tile.priority_score));
    }

    HashU64(hash, static_cast<std::uint64_t>(unshadowed_fallbacks.size()));
    for (const UnshadowedFallbackEntry& entry : unshadowed_fallbacks) {
        HashU32(hash, entry.light_id);
        HashString(hash, entry.reason);
    }
    return hash;
}

ShadowAtlasSelector::ShadowAtlasSelector(ShadowAtlasConfig config) noexcept
    : config_(config) {}

ShadowAtlasSelection ShadowAtlasSelector::select(const glm::vec3& camera_pos,
                                                 const glm::vec3& camera_forward,
                                                 std::span<const ShadowCandidateLight> candidates) {
    ShadowAtlasSelection selection;
    selection.total_texels = static_cast<std::uint64_t>(config_.atlas_width) *
                             static_cast<std::uint64_t>(config_.atlas_height);
    selection.used_texels = 0u;
    selection.budget_respected = true;

    const glm::vec3 safe_cam_pos = SanitizePosition(camera_pos);
    const glm::vec3 safe_cam_fwd = SanitizeForward(camera_forward);
    const float safe_hysteresis =
        (std::isfinite(config_.hysteresis_bonus) && config_.hysteresis_bonus > 0.0f)
            ? config_.hysteresis_bonus
            : 0.0f;

    std::vector<ScoredCandidate> normalized;
    normalized.reserve(candidates.size());
    for (const ShadowCandidateLight& candidate : candidates) {
        ScoredCandidate scored;
        scored.id = candidate.id;
        scored.casts_shadow = candidate.casts_shadow;
        scored.is_spot = candidate.is_spot;
        scored.radius = std::isfinite(candidate.radius) ? candidate.radius : 0.0f;
        scored.intensity = std::isfinite(candidate.intensity) ? candidate.intensity : 0.0f;

        if (candidate.casts_shadow && IsFiniteVec3(candidate.position) &&
            std::isfinite(candidate.radius) && candidate.radius > 0.0f &&
            std::isfinite(candidate.intensity) && candidate.intensity > 0.0f) {
            // Keep the existing retention bonus for near ties. A fire's flicker and
            // the direction the player looks must not move its shadow to a distant fire.
            const auto offset = candidate.position - safe_cam_pos;
            const float base_priority =
                config_.prefer_nearest ? 1.f / (1.f + glm::dot(offset, offset))
                                       : ComputeBasePriority(safe_cam_pos, safe_cam_fwd, candidate);
            if (base_priority > 0.0f) {
                scored.valid_contribution = true;
                const bool was_shadowed = std::binary_search(
                    previous_shadowed_ids_.begin(), previous_shadowed_ids_.end(), candidate.id);
                const float multiplier = was_shadowed ? (1.0f + safe_hysteresis) : 1.0f;
                const float effective = base_priority * multiplier;
                scored.effective_priority = std::isfinite(effective) ? effective : base_priority;
            }
        }
        normalized.push_back(scored);
    }

    // Deduplicate duplicate light IDs canonically so selection remains
    // completely invariant to input ordering.
    std::sort(normalized.begin(),
              normalized.end(),
              [](const ScoredCandidate& a, const ScoredCandidate& b) {
                  if (a.id != b.id) {
                      return a.id < b.id;
                  }
                  if (a.casts_shadow != b.casts_shadow) {
                      return a.casts_shadow && !b.casts_shadow;
                  }
                  if (a.valid_contribution != b.valid_contribution) {
                      return a.valid_contribution && !b.valid_contribution;
                  }
                  if (a.effective_priority != b.effective_priority) {
                      return a.effective_priority > b.effective_priority;
                  }
                  if (a.is_spot != b.is_spot) {
                      return a.is_spot && !b.is_spot;
                  }
                  if (a.radius != b.radius) {
                      return a.radius > b.radius;
                  }
                  return a.intensity > b.intensity;
              });

    std::vector<ScoredCandidate> eligible;
    eligible.reserve(normalized.size());
    for (std::size_t i = 0u; i < normalized.size(); ++i) {
        if (i > 0u && normalized[i].id == normalized[i - 1u].id) {
            continue;
        }
        const ScoredCandidate& item = normalized[i];
        if (!item.casts_shadow) {
            selection.unshadowed_fallbacks.push_back(
                UnshadowedFallbackEntry{item.id, std::string(kReasonDoesNotCastShadows)});
            continue;
        }
        if (!item.valid_contribution) {
            selection.unshadowed_fallbacks.push_back(
                UnshadowedFallbackEntry{item.id, std::string(kReasonInvalidContribution)});
            continue;
        }
        eligible.push_back(item);
    }

    // Rank eligible shadow-casting lights strictly by descending priority,
    // tie-broken by ascending light_id.
    std::sort(
        eligible.begin(), eligible.end(), [](const ScoredCandidate& a, const ScoredCandidate& b) {
            if (a.effective_priority != b.effective_priority) {
                return a.effective_priority > b.effective_priority;
            }
            return a.id < b.id;
        });

    const std::size_t light_cap =
        std::min(eligible.size(), static_cast<std::size_t>(config_.max_shadowed_lights));
    for (std::size_t i = light_cap; i < eligible.size(); ++i) {
        selection.unshadowed_fallbacks.push_back(
            UnshadowedFallbackEntry{eligible[i].id, std::string(kReasonLightBudgetExceeded)});
    }

    const std::vector<std::uint32_t> candidate_sizes = BuildCandidateTileSizes(config_);
    MaxRectsPacker packer(AtlasDimensions{config_.atlas_width, config_.atlas_height});
    std::vector<ShadowAtlasTile> admitted;
    admitted.reserve(light_cap);

    for (std::size_t i = 0u; i < light_cap; ++i) {
        const ScoredCandidate& item = eligible[i];
        const std::uint32_t face_count = item.is_spot ? 1u : 6u;
        bool placed_light = false;

        for (const std::uint32_t tile_size : candidate_sizes) {
            const std::uint64_t width_u64 = FootprintWidthU64(tile_size, face_count);
            const std::uint64_t height_u64 = FootprintHeightU64(tile_size, face_count);
            if (width_u64 > static_cast<std::uint64_t>(config_.atlas_width) ||
                height_u64 > static_cast<std::uint64_t>(config_.atlas_height)) {
                continue;
            }
            const auto placement = packer.try_place(AtlasDimensions{
                static_cast<std::uint32_t>(width_u64), static_cast<std::uint32_t>(height_u64)});
            if (!placement) {
                continue;
            }

            ShadowAtlasTile tile;
            tile.light_id = item.id;
            tile.x = placement->x;
            tile.y = placement->y;
            tile.size = tile_size;
            tile.face_count = face_count;
            tile.priority_score = item.effective_priority;
            admitted.push_back(tile);
            placed_light = true;
            break;
        }

        if (!placed_light) {
            selection.unshadowed_fallbacks.push_back(
                UnshadowedFallbackEntry{item.id, std::string(kReasonPixelBudgetExceeded)});
        }
    }

    selection.tiles = StabilizeTileSlots(config_, std::move(admitted));

    std::uint64_t used_texels = 0u;
    previous_shadowed_ids_.clear();
    previous_shadowed_ids_.reserve(selection.tiles.size());
    for (const ShadowAtlasTile& tile : selection.tiles) {
        used_texels += tile.texel_count();
        previous_shadowed_ids_.push_back(tile.light_id);
    }
    std::sort(previous_shadowed_ids_.begin(), previous_shadowed_ids_.end());

    std::sort(selection.unshadowed_fallbacks.begin(),
              selection.unshadowed_fallbacks.end(),
              [](const UnshadowedFallbackEntry& a, const UnshadowedFallbackEntry& b) {
                  return a.light_id < b.light_id;
              });

    selection.used_texels = used_texels;
    selection.budget_respected = VerifyShadowAtlasSelection(config_, selection);
    return selection;
}

bool VerifyShadowAtlasSelection(const ShadowAtlasConfig& cfg, const ShadowAtlasSelection& sel) {
    const std::uint64_t expected_total =
        static_cast<std::uint64_t>(cfg.atlas_width) * static_cast<std::uint64_t>(cfg.atlas_height);
    if (sel.total_texels != expected_total) {
        return false;
    }
    if (sel.tiles.size() > static_cast<std::size_t>(cfg.max_shadowed_lights)) {
        return false;
    }

    std::unordered_set<std::uint32_t> seen_tile_ids;
    seen_tile_ids.reserve(sel.tiles.size());
    std::uint64_t computed_used_texels = 0u;

    for (const ShadowAtlasTile& tile : sel.tiles) {
        if (!seen_tile_ids.insert(tile.light_id).second) {
            return false;
        }
        std::uint64_t tile_texels = 0u;
        if (!ValidateTileBoundsAndBudget(cfg, tile, tile_texels)) {
            return false;
        }
        if (tile_texels > std::numeric_limits<std::uint64_t>::max() - computed_used_texels) {
            return false;
        }
        computed_used_texels += tile_texels;
    }

    for (std::size_t i = 0u; i < sel.tiles.size(); ++i) {
        for (std::size_t j = i + 1u; j < sel.tiles.size(); ++j) {
            if (TilesOverlap(sel.tiles[i], sel.tiles[j])) {
                return false;
            }
        }
    }

    if (computed_used_texels != sel.used_texels) {
        return false;
    }
    if (sel.used_texels > sel.total_texels) {
        return false;
    }

    std::unordered_set<std::uint32_t> seen_fallback_ids;
    seen_fallback_ids.reserve(sel.unshadowed_fallbacks.size());
    for (const UnshadowedFallbackEntry& entry : sel.unshadowed_fallbacks) {
        if (entry.reason.empty()) {
            return false;
        }
        if (seen_tile_ids.contains(entry.light_id)) {
            return false;
        }
        if (!seen_fallback_ids.insert(entry.light_id).second) {
            return false;
        }
    }

    return sel.budget_respected;
}

bool VerifyShadowAtlasSelection(const ShadowAtlasConfig& cfg,
                                const ShadowAtlasSelection& sel,
                                std::span<const ShadowCandidateLight> candidates) {
    if (!VerifyShadowAtlasSelection(cfg, sel)) {
        return false;
    }

    std::unordered_map<std::uint32_t, bool> candidate_casts_shadow;
    candidate_casts_shadow.reserve(candidates.size());
    for (const ShadowCandidateLight& candidate : candidates) {
        auto [it, inserted] = candidate_casts_shadow.emplace(candidate.id, candidate.casts_shadow);
        if (!inserted && candidate.casts_shadow) {
            it->second = true;
        }
    }

    std::unordered_set<std::uint32_t> accounted_ids;
    accounted_ids.reserve(sel.tiles.size() + sel.unshadowed_fallbacks.size());

    for (const ShadowAtlasTile& tile : sel.tiles) {
        const auto it = candidate_casts_shadow.find(tile.light_id);
        if (it == candidate_casts_shadow.end() || !it->second) {
            return false;
        }
        accounted_ids.insert(tile.light_id);
    }

    for (const UnshadowedFallbackEntry& entry : sel.unshadowed_fallbacks) {
        if (!candidate_casts_shadow.contains(entry.light_id)) {
            return false;
        }
        accounted_ids.insert(entry.light_id);
    }

    return accounted_ids.size() == candidate_casts_shadow.size();
}

} // namespace Luminumbra::Rendering
