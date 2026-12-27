#pragma once

#include "../body/BodyStep.h"
#include "SessionModule.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <glm/vec3.hpp>

namespace Luminumbra::world {

// Pack names refer to the immutable table of the open session. Body keys are used only
// for collision and presentation. A resident never enters the player or creature roster.
struct Resident {
    std::uint32_t id = 0;
    std::string_view pack;
    std::array<std::int64_t, 3> position_mm{};
    std::int32_t yaw = 0;       // 1/256 degree, as for a body
    std::uint32_t progress = 0; // ticks from home along the walk
    std::uint32_t idle_left = 0;
    bool returning = false;

    [[nodiscard]] luminumbra::body::BodyKey Key() const {
        return {luminumbra::body::BodyKind::Other, (1ULL << 63) | id, 1};
    }
    bool operator==(const Resident&) const = default;
};

class Residents {
public:
    static constexpr std::size_t kMaxResidents = 16;
    static constexpr std::string_view kModule = "residents";
    static constexpr std::string_view kComponent = "game.resident";
    static constexpr const char* kPath = "data/common/game/residents.json";
    // A placement that found no room, and a resident that lost its footing, look again
    // only on ticks divisible by this, since each search samples the terrain many times.
    static constexpr std::uint64_t kRetryTicks = 30;

    [[nodiscard]] bool
    Register(SessionModuleHost& host, const std::filesystem::path& root, std::string& error);
    [[nodiscard]] std::span<const Resident> All() const {
        return m_people;
    }

    // The swept path of a standing animal. Distant travel only knows horizontal coordinates.
    [[nodiscard]] static bool Blocks(std::span<const Resident> people,
                                     const glm::vec3& from,
                                     const glm::vec3& to,
                                     bool horizontal_only = false);
    // Whether a resting body is separated from a resident by less than `below_mm`. The
    // default is the threshold of a saved body's clearance check, so a body that came to
    // rest against a resident is not inside it. A walking resident keeps its own wider
    // margin so it never closes on a body.
    [[nodiscard]] static bool
    OverlapsBody(std::span<const Resident> people,
                 const luminumbra::body::BodyState& state,
                 const luminumbra::body::SweepShapeSet& shapes,
                 std::int64_t below_mm = luminumbra::body::kObstructedGapMm);
    [[nodiscard]] static luminumbra::body::SweepFault Gather(std::span<const Resident> people,
                                                             const luminumbra::body::PathBox& box,
                                                             luminumbra::body::CandidateSet& scene,
                                                             luminumbra::body::WorkBudget& budget);

private:
    struct Definition {
        std::uint32_t id;
        std::string pack;
        std::int32_t x_mm, z_mm;
        std::int32_t yaw;
        std::uint32_t idle_ticks, walk_ticks;
        std::int32_t speed_mm_s;
    };
    using Site = std::array<std::int32_t, 2>; // metres
    void Read(std::string_view bytes);
    void Advance(GameSession& session);
    bool Place(GameSession& session);
    static void Pose(const Definition& def, const Site& site, Resident& person);
    [[nodiscard]] bool
    Decode(std::span<const ComponentRecord> records, std::span<Resident> people, Site& site) const;
    [[nodiscard]] ComponentCodec Codec();

    std::vector<Definition> m_table;
    std::uint64_t m_digest = 0;
    Site m_offset{};
    Site m_site{};
    float m_reachM = 0.0f; // from a site, in metres
    std::vector<Resident> m_people;
};

} // namespace Luminumbra::world
