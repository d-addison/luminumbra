#pragma once

#include "../authoring/VariationSet.h"
#include "../persistence/PropState.h"

#include <array>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Props {

struct VignetteSite {
    Id seed{}, revision{};
    std::int32_t cellX{}, cellZ{};
    std::uint32_t ordinal{};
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

class Vignette {
public:
    // Joins the complete kit's vignette_slots bindings and filters before normalizing weights.
    static Vignette Load(std::string_view sidecar,
                         const Authoring::VariationSets& sets,
                         const std::set<std::string>& cultures = {});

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
    [[nodiscard]] std::optional<VignettePiece>
    sample(const Slot&, const VignetteSite&, std::uint32_t, const SupportQuery&) const;

    std::string m_kit;
    std::uint32_t m_rowStep{1};
    std::vector<Slot> m_slots;
};

} // namespace Luminumbra::Props
