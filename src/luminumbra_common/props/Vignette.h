#pragma once

#include "../authoring/VariationSet.h"
#include "../persistence/PropState.h"

#include <glm/vec2.hpp>

#include <array>
#include <functional>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Props {

struct VignetteSite {
    Id seed{}, revision{};
    std::int32_t cellX{}, cellZ{};
    std::uint32_t ordinal{};
    bool operator==(const VignetteSite&) const = default;
};

enum class SupportRule {
    Ground,
    Socket,
    Surface
};

using PositionMm = std::array<std::int64_t, 3>;
// Return the immutable support anchor in world millimetres. A missing anchor skips the copy.
// Ground/surface queries receive jittered XZ. Socket queries also receive the slot ID.
using SupportQuery =
    std::function<std::optional<PositionMm>(SupportRule, std::string_view, const PositionMm&)>;

struct VignettePiece {
    std::string slot, part;
    PositionMm position{};
    std::array<float, 4> rotation{};
    // UNORM8 in age, neglect, burn, flood_line, damage order.
    std::array<std::uint8_t, 5> story{};
    std::vector<std::string> traceStamps;
    std::string lootHook;
    Id persistentId{};
    bool operator==(const VignettePiece&) const = default;
};

[[nodiscard]] constexpr StoryState ToStoryState(const std::array<std::uint8_t, 5>& channels) {
    return StoryState{channels[0], channels[1], channels[2], channels[3], channels[4], 0, 0};
}

struct StorylineLink {
    std::string storySeed;
    std::uint32_t order{};
    std::optional<std::string> previous;
    std::optional<std::string> next;
    std::vector<std::string> traceStamps;
    std::array<double, 5> story{};
    std::array<double, 5> storyJitter{};
    std::array<bool, 5> hasStory{};
    std::array<bool, 5> hasStoryJitter{};
    bool operator==(const StorylineLink&) const = default;
};

class Storyline;

class Vignette {
public:
    // Joins the complete kit's vignette_slots bindings and filters before normalizing weights.
    static Vignette Load(std::string_view sidecar,
                         const Authoring::VariationSets& sets,
                         const std::set<std::string>& cultures = {});

    [[nodiscard]] const std::string& id() const {
        return m_id;
    }
    [[nodiscard]] const std::string& kitId() const {
        return m_kit;
    }
    [[nodiscard]] const std::optional<StorylineLink>& storyline() const {
        return m_storyline;
    }

    [[nodiscard]] std::vector<VignettePiece> cosmetics(const VignetteSite& site,
                                                       const SupportQuery& support) const;
    // Server only. Atomically applies and returns the prop delta. An empty string means no
    // new authority sites. Invalid state or missing part defaults fail without publication.
    [[nodiscard]] std::string place(State& server,
                                    const Defaults& defaults,
                                    const VignetteSite& site,
                                    const SupportQuery& support) const;
    // Recover current live authority pieces from a replica or checkpoint without resampling.
    [[nodiscard]] std::vector<VignettePiece> authority(const State& state,
                                                       const VignetteSite& site) const;

private:
    friend class Storyline;

    struct PlacementContext {
        std::optional<PositionMm> anchorOverride;
        std::array<std::uint8_t, 5> storyOverride{};
        std::array<bool, 5> storyOverrideMask{};
    };

    struct Slot {
        std::string id;
        Id baseline{};
        bool authority{};
        SupportRule support{};
        Authoring::VariationSet choices;
        std::uint32_t minimum{1}, maximum{1}, stride{};
        double probability{1};
        std::array<double, 3> position{}, jitter{};
        double yaw{}, yawJitter{};
        std::array<double, 5> story{}, storyJitter{};
        std::vector<std::string> stamps;
        std::string loot;
    };
    Vignette() = default;
    [[nodiscard]] std::size_t cycleIndex(const Slot&, const VignetteSite&, std::uint32_t) const;
    [[nodiscard]] std::uint32_t count(const Slot&, const VignetteSite&) const;
    [[nodiscard]] std::optional<VignettePiece> sample(const Slot&,
                                                      const VignetteSite&,
                                                      std::uint32_t,
                                                      const SupportQuery&,
                                                      const PlacementContext& context) const;
    [[nodiscard]] std::vector<VignettePiece>
    cosmeticsWithContext(const VignetteSite& site,
                         const SupportQuery& support,
                         const PlacementContext& context) const;
    [[nodiscard]] std::string placeWithContext(State& server,
                                               const Defaults& defaults,
                                               const VignetteSite& site,
                                               const SupportQuery& support,
                                               const PlacementContext& context) const;

    std::string m_id;
    std::string m_kit;
    std::uint32_t m_rowStep{1};
    std::optional<StorylineLink> m_storyline;
    std::vector<Slot> m_slots;
};

struct StorylineSite {
    Id seed{};
    Id revision{};
    std::uint32_t ordinal{};
    // Optional explicit story-channel overrides applied consistently across the entire chain.
    std::array<std::uint8_t, 5> storyOverride{};
    std::array<bool, 5> storyOverrideMask{};
};

struct StorylineNode {
    std::string vignetteId;
    std::uint32_t order{};
    double arcLengthM{};
    PositionMm anchor{};
    std::array<float, 2> direction{};
    VignetteSite site{};
    bool operator==(const StorylineNode&) const = default;
};

struct StorylineTraceStamp {
    std::string stamp;
    std::uint32_t fromOrder{};
    std::uint32_t toOrder{};
    double arcLengthM{};
    PositionMm position{};
    std::array<float, 2> direction{};
    std::array<std::uint8_t, 5> story{};
    bool operator==(const StorylineTraceStamp&) const = default;
};

struct StorylineResolvedNode {
    StorylineNode node;
    std::vector<VignettePiece> pieces;
    bool operator==(const StorylineResolvedNode&) const = default;
};

class Storyline {
public:
    static constexpr double kDefaultTraceSpacingM = 1.0;
    static constexpr std::size_t kMaxTraceStamps = 4096;

    // Validates story-seed sharing, contiguous 0..N-1 order, explicit previous/next links,
    // and consistent shared story channel baselines, sorting vignettes into progression order.
    static Storyline Link(std::vector<Vignette> vignettes);

    [[nodiscard]] const std::string& kitId() const {
        return m_kit;
    }
    [[nodiscard]] const std::string& storySeed() const {
        return m_storySeed;
    }
    [[nodiscard]] std::span<const Vignette> vignettes() const {
        return m_vignettes;
    }

    // Deterministically resolves the shared story channels for this chain instance.
    [[nodiscard]] std::array<std::uint8_t, 5> storyState(const StorylineSite& site) const;
    [[nodiscard]] std::array<bool, 5> storyMask(const StorylineSite& site) const;

    // Places the linked vignettes in ascending order along an attract spline (world XZ metres).
    [[nodiscard]] std::vector<StorylineNode> plan(const StorylineSite& site,
                                                  std::span<const glm::dvec2> spline) const;

    // Client-local cosmetic pieces for every linked vignette in spline progression order.
    [[nodiscard]] std::vector<StorylineResolvedNode> cosmetics(const StorylineSite& site,
                                                               std::span<const glm::dvec2> spline,
                                                               const SupportQuery& support) const;

    // Emits deterministic trace stamps strictly between consecutive linked vignettes along
    // the attract spline.
    [[nodiscard]] std::vector<StorylineTraceStamp>
    traceStamps(const StorylineSite& site,
                std::span<const glm::dvec2> spline,
                const SupportQuery& support,
                double spacingM = kDefaultTraceSpacingM) const;

    // Server only. Transactional across the full chain: stages every linked vignette and
    // commits only when all succeed, returning one encoded prop delta per vignette with
    // new authority placements.
    [[nodiscard]] std::vector<std::string> place(State& server,
                                                 const Defaults& defaults,
                                                 const StorylineSite& site,
                                                 std::span<const glm::dvec2> spline,
                                                 const SupportQuery& support) const;

    // Recover current live authority pieces for every linked vignette from a replica or
    // checkpoint without resampling support.
    [[nodiscard]] std::vector<StorylineResolvedNode> authority(
        const State& state, const StorylineSite& site, std::span<const glm::dvec2> spline) const;

private:
    Storyline() = default;
    [[nodiscard]] Vignette::PlacementContext placementContext(const StorylineSite& site,
                                                              const PositionMm& anchor) const;

    std::string m_kit;
    std::string m_storySeed;
    Id m_storyDomain{};
    std::array<double, 5> m_story{};
    std::array<double, 5> m_storyJitter{};
    std::array<bool, 5> m_storyMask{};
    std::vector<Vignette> m_vignettes;
};

} // namespace Luminumbra::Props
