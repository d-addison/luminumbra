#pragma once

// Hunting animals that attack players: they warn, close in, wind up, strike and let go.
//
// A session module, like BodyHealth. The numbers of each species are in its data file
// (ai/CreatureAttackParams.h) and the state of an attack is on the animal
// (Components::CreatureThreatComponent), so it is saved, hashed and replicated with it. The
// module holds the world rule, free cameras and each player's wait between strikes.
//
// docs/hunter-attacks.md explains the rules.

#include "../body/BodyState.h"
#include "SessionModule.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Luminumbra::world {

class BodyHealthModule;
class Hearths;

// What holds for every species, for 30 ticks per second.
struct HunterTuning {
    std::uint32_t attack_points = 1'000;
    std::int64_t notice_height_mm = 3'000;
    std::int64_t strike_height_mm = 1'200;
    std::int64_t company_mm = 8'000;
    std::int64_t fire_mm = 10'000;      // no hunter attacks this near to a burning hearth
    std::int64_t safe_mm = 16'000;      // and walks away from a player that just returned
    std::size_t hunters_per_player = 2; // that warn or attack; one of them closes in
    std::size_t notice_queries = 8;
    std::size_t moves_per_stage = 8; // Close and Leave each have their own allowance
    std::uint64_t strike_gap_ticks = 45;
    std::uint64_t walk_ticks = 150; // away, after it gave up
    std::uint64_t stuck_ticks = 45; // without stuck_mm of progress it cannot reach the player
    std::int64_t stuck_mm = 500;
    double step_m = 0.6; // looks this far ahead
    double step_rise_m = 0.7;
    double wade_m = 0.5;
    float deep_water_m = 1.0f;
};

class HunterAttacks {
public:
    static constexpr std::size_t kMaxWatching = 256;
    static constexpr std::string_view kModule = "hunter_attacks";
    static constexpr std::string_view kComponent = "game.hunter_attacks";
    // Raise it when a record, a rule or a tuning number changes.
    static constexpr std::uint32_t kComponentVersion = 1;
    static constexpr HunterTuning kTuning{};

    // Both must outlive this object and be registered before it.
    HunterAttacks(const Hearths& hearths, const BodyHealthModule& health);
    HunterAttacks(const HunterAttacks&) = delete;
    HunterAttacks& operator=(const HunterAttacks&) = delete;

    // Register before a world opens. This object must outlive the registration.
    [[nodiscard]] SessionModule Module();
    [[nodiscard]] bool Register(SessionModuleHost& session, std::string& error);

    // Whoever creates a world may turn this off. It is saved with the world.
    [[nodiscard]] bool attack_players() const {
        return m_attack_players;
    }
    // Whether this body stands still while its player looks around. Saved as well.
    [[nodiscard]] bool watching(std::uint64_t body_id) const;
    // Hunters near enough to a player to be looked at in the last tick. For tests.
    [[nodiscard]] std::size_t considered() const {
        return m_considered;
    }

    [[nodiscard]] std::size_t notice_queries() const {
        return m_notice_queries;
    }

    // --- Between ticks ---

    void SetAttackPlayers(bool attack) {
        m_attack_players = attack;
    }
    // False for too many bodies.
    bool SetWatching(std::uint64_t body_id, bool watching);
    // The bodies whose players are not connected. Follows from the roster, so it is not saved.
    void SetAbsent(std::vector<luminumbra::body::BodyKey> absent) {
        m_absent = std::move(absent);
    }

private:
    struct Person;
    struct Hunter;
    struct Scene;
    struct StrikeWait {
        luminumbra::body::BodyKey key;
        std::uint64_t remaining = 0;
    };

    [[nodiscard]] ComponentCodec Codec();
    [[nodiscard]] ComponentCodec StrikeWaitCodec();
    void Decide(GameSession& session, std::uint64_t tick);
    void Gather(GameSession& session, Scene& scene) const;
    void Continue(Scene& scene, Hunter& hunter);
    void CloseIn(Scene& scene, Hunter& hunter, const Person& person) const;
    void Strike(Scene& scene, Hunter& hunter, Person& person);
    void Notice(Scene& scene, std::span<const Hunter> calm);
    void RecordWait(const luminumbra::body::BodyKey& key, std::uint64_t remaining);
    void AfterStep(GameSession& session, std::uint64_t tick);

    const Hearths& m_hearths;
    const BodyHealthModule& m_health;
    std::vector<std::uint64_t> m_watching; // ascending
    std::vector<StrikeWait> m_waits;
    std::vector<luminumbra::body::BodyKey> m_absent;
    std::size_t m_considered = 0;
    std::size_t m_notice_queries = 0;
    bool m_attack_players = true;
};

} // namespace Luminumbra::world
