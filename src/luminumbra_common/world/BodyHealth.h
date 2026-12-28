#pragma once

// Health, injury and death of the people in a session.
//
// A session module, like BodyNeeds. It saves, hashes, checkpoints and replicates one record for
// each avatar body. What hurts comes from the body step: the published impacts of
// BodyEffects::Evaluate and hard landings. What a wound does to a body goes through
// body::BodyCondition. Being cold, wet or hungry slows healing and never hurts.
//
// docs/damage-and-death.md explains the rules.

#include "../body/BodyResources.h"
#include "../body/BodyState.h"
#include "SessionModule.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace luminumbra::body {
struct BodyImpact;
}

namespace Luminumbra::world {

class BodyNeedsModule;
class Hearths;

inline constexpr std::uint32_t kFullHealth = 1'000'000;

// What death does to the things a player carries. The player chooses.
enum class DeathCost : std::uint8_t {
    Drop = 0, // the pack lies where the body fell, what was in the hand beside it
    Keep = 1,
    Lose = 2, // gone for good
};
inline constexpr std::uint32_t kDeathCosts = 3;

enum class HurtBy : std::uint8_t {
    Nothing = 0,
    Fall = 1,
    Player = 2,
    Creature = 3,
};

// The gear of a dead body. Dropping waits for ground that can hold it, and a body that never
// finds such ground keeps its gear.
enum class DeathGear : std::uint8_t {
    Settled = 0,
    Waiting = 1,
    Landing = 2, // the next tick puts it down
};

// 10 s without a hit before healing starts.
inline constexpr std::uint32_t kQuietTicks = 300;

struct BodyHealth {
    std::uint32_t health = kFullHealth;
    std::uint32_t leg_ticks = 0;             // left on a leg injury
    std::uint32_t quiet_ticks = kQuietTicks; // since the last hit, up to the start of healing
    std::uint32_t down_ticks = 0;            // until a dead body returns, 0 while alive
    std::uint32_t safe_ticks = 0;            // nothing hurts a body that just returned
    HurtBy last = HurtBy::Nothing;           // what hurt it last
    DeathGear gear = DeathGear::Settled;
    DeathCost cost = DeathCost::Drop;
    // Pushed by a player who may not hurt it, and not steady since. Falls cost nothing.
    bool pushed = false;

    [[nodiscard]] bool down() const {
        return down_ticks != 0;
    }
    friend bool operator==(const BodyHealth&, const BodyHealth&) = default;
};

// Every tuning number, for 30 ticks per second.
struct BodyHealthTuning {
    std::uint32_t per_point = 10'000; // health lost for one point of BodyImpact::damage

    // A landing at `fall_from` costs `fall_least`, one at `fall_deadly` everything.
    std::int32_t fall_from_mm_s = 8'000; // where a landing already knocks a body down
    std::int32_t fall_deadly_mm_s = 18'000;
    std::uint32_t fall_least = 50'000;
    std::int32_t fall_leg_mm_s = 12'000; // from here on it also injures the legs

    std::uint32_t leg_ticks = 1'800;      // 1 min
    std::int32_t leg_speed_ppm = 700'000; // while the legs are injured
    std::uint32_t weak = 300'000;         // below this health
    std::int32_t weak_speed_ppm = 850'000;

    std::uint32_t quiet_ticks = kQuietTicks;
    std::uint32_t heal_per_tick = 56; // empty to full in 10 min
    std::uint32_t rest_factor = 2;    // at rest beside a fire
    std::uint32_t needy_divisor = 4;  // while cold, wet or hungry

    std::uint32_t down_ticks = 240; // 8 s
    std::uint32_t retry_ticks = 30; // until the next search if no place was free
    std::uint32_t safe_ticks = 300; // 10 s

    std::uint32_t rest_ticks = 150;     // standing still by a fire this long is a rest
    std::int32_t rest_speed_mm_s = 100; // still
    std::int64_t rest_reach_mm = 3'000; // the warm reach of a hearth
};

// What one tick does to a body.
struct BodyHealthTick {
    std::uint32_t player_points = 0;
    std::uint32_t creature_points = 0;
    std::int32_t landing_mm_s = 0;
    bool leg_hit = false;
    bool struck_out = false; // its own strike landed on somebody
    bool resting = false;    // beside a fire
    bool needy = false;
    bool pushed = false; // by a player who may not hurt it
    bool steady = true;  // on its feet, with ground under them
};

// Pure integer rules, equal on every platform.
class BodyHealthRules {
public:
    static constexpr BodyHealthTuning kTuning{};

    [[nodiscard]] static bool Valid(const BodyHealth& health);
    // The health that a landing at this speed costs.
    [[nodiscard]] static std::uint32_t FallLoss(std::int32_t landing_mm_s);
    // True in the tick in which the body dies. A body that is down only counts down, and stops
    // at 1: the host brings it back with Return, or lets it wait.
    static bool Advance(BodyHealth& health, const BodyHealthTick& tick);
    // Whole, unhurt and safe for a while. The choice of the player stays.
    static void Return(BodyHealth& health);
    // `base` is what the needs allow. The worse of the two decides.
    [[nodiscard]] static luminumbra::body::BodyCondition
    Condition(const BodyHealth& health, const luminumbra::body::BodyCondition& base);
};

struct BodyHealthRecord {
    luminumbra::body::BodyKey key;
    BodyHealth health{};
    std::array<std::int32_t, 3> start_mm{}; // the first ground under it in this world
    // The last campfire this player rested at. Ids are used again, so the position belongs to it.
    std::uint32_t fire = 0; // 0: none yet
    std::array<std::int32_t, 3> fire_mm{};
    std::uint32_t rest_ticks = 0;
    std::uint32_t rest_fire = 0; // the campfire that `rest_ticks` counts for
    bool started = false;        // `start_mm` is ground, not the place of the join
    bool suspended = false;      // its player is away, so everything waits
};

class BodyHealthModule {
public:
    static constexpr std::size_t kMaxPeople = 256;
    static constexpr std::string_view kModule = "body_health";
    static constexpr std::string_view kComponent = "game.body_health";
    // Raise it when the record, a rule or a tuning number changes.
    static constexpr std::uint32_t kComponentVersion = 1;

    // Both must outlive this object and be registered before it.
    BodyHealthModule(const Hearths& hearths, BodyNeedsModule& needs);
    BodyHealthModule(const BodyHealthModule&) = delete;
    BodyHealthModule& operator=(const BodyHealthModule&) = delete;

    // Register before a world opens. This object must outlive the registration.
    [[nodiscard]] SessionModule Module();
    [[nodiscard]] bool Register(SessionModuleHost& session, std::string& error);

    // Ascending by body id. A body appears in the first tick in which it takes part, and stays
    // when it leaves. The same id with a new generation starts afresh.
    [[nodiscard]] std::span<const BodyHealthRecord> All() const {
        return m_people;
    }
    [[nodiscard]] const BodyHealthRecord* Find(std::uint64_t body_id) const;
    // Resolve a proposed step without changing health before publication.
    [[nodiscard]] bool WouldDie(const luminumbra::body::BodyProfile& profile,
                                const luminumbra::body::BodyState& state,
                                std::span<const luminumbra::body::BodyImpact> impacts) const;
    // Whoever creates a world may turn this off. It is saved with the world.
    [[nodiscard]] bool players_hurt() const {
        return m_players_hurt;
    }

    // --- Between ticks ---

    void SetPlayersHurt(bool hurt) {
        m_players_hurt = hurt;
    }
    // False for an unknown body or choice, and for a body that is down: its death has its cost.
    bool Choose(std::uint64_t body_id, DeathCost cost);
    // Replaces the state of a body. False for an unknown body or an impossible value.
    bool Set(std::uint64_t body_id, const BodyHealth& health);
    // While its player is away a body does not heal, count down, settle or return.
    void Suspend(const GameSession& session, const luminumbra::body::BodyKey& key, bool away);
    // Its own strike landed on somebody, so its protection ends.
    void StruckOut(const luminumbra::body::BodyKey& key);
    // The body leaves for good, and what death costs is settled. True when its gear is lost.
    [[nodiscard]] bool Leave(const luminumbra::body::BodyKey& key);
    // Nobody who gets this id later may inherit the record.
    void Forget(std::uint64_t body_id);
    // Nothing touches a body that is down, just returned or without its player.
    [[nodiscard]] bool Sheltered(const luminumbra::body::BodyKey& key) const;

private:
    [[nodiscard]] ComponentCodec Codec();
    [[nodiscard]] BodyHealthRecord* Mutable(std::uint64_t body_id);
    [[nodiscard]] BodyHealthRecord* Mutable(const luminumbra::body::BodyKey& key);
    [[nodiscard]] BodyHealthRecord* Admit(const luminumbra::body::BodyKey& key,
                                          const GameSession& session);
    void Apply(GameSession& session);
    void Advance(GameSession& session, std::uint64_t tick);
    [[nodiscard]] bool Rest(BodyHealthRecord& person, GameSession& session) const;
    void SettleGear(BodyHealthRecord& person, GameSession& session) const;
    void BringBack(BodyHealthRecord& person, GameSession& session);

    const Hearths& m_hearths;
    BodyNeedsModule& m_needs;
    std::vector<BodyHealthRecord> m_people;
    bool m_players_hurt = true;
};

} // namespace Luminumbra::world
