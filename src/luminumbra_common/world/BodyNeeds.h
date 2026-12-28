#pragma once

// Warmth, wetness and food of the people in a session.
//
// A session module. It saves, hashes, checkpoints and replicates one record for each avatar
// body, moves the three values once per tick, and slows the body while one is low. Being cold,
// wet or hungry slows the return of stamina first and walking second, both down to a floor. It
// never hurts.
//
// Only the numbers are game rules. Sky and wall rays belong to PhysicsSystem, the fire to
// Hearths and the slowdown to body::BodyCondition.

#include "../body/BodyResources.h"
#include "../body/BodyState.h"
#include "SessionModule.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <glm/vec3.hpp>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::world {

class Hearths;
class LivingDanger;

inline constexpr std::uint32_t kFullNeed = 1'000'000;

struct BodyNeeds {
    std::uint32_t warmth = kFullNeed;
    std::uint32_t wetness = 0;
    std::uint32_t food = kFullNeed;

    friend bool operator==(const BodyNeeds&, const BodyNeeds&) = default;
};

// What reaches a body in one tick.
struct BodySurroundings {
    std::uint32_t rain_milli = 0;     // above the shelter, 0..1000
    std::uint32_t sky_open_milli = 0; // 0..1000
    std::uint32_t water_mm = 0;       // depth above the feet
    std::uint32_t fire_milli = 0;     // from FireWarmth, 0..1000
};

// Every tuning number, for 30 ticks per second. Millionths unless a name says otherwise.
struct BodyNeedsTuning {
    std::uint32_t rain_wet_per_tick = 280;    // dry to soaked in 2 min of the heaviest rain
    std::uint32_t water_wet_per_tick = 6'700; // 5 s, up to the depth of the water
    std::uint32_t air_dry_per_tick = 37;      // soaked to dry in 15 min
    std::uint32_t fire_dry_per_tick = 370;    // 90 s right beside a full fire
    std::uint32_t warmth_per_tick = 56;       // 10 min over the full range
    std::uint32_t cooling_per_tick = 56;      // the same way down
    std::uint32_t fire_warmth_per_tick = 560; // 1 min right beside a full fire
    std::uint32_t soaked_warmth = 200'000;    // where a soaked body settles without a fire
    std::uint32_t hunger_per_tick = 3;        // full to empty in about 3 hours

    std::int64_t fire_near_mm = 1'000; // full effect up to here
    std::int64_t fire_far_mm = 3'000;  // none from here on

    // The worst of warmth, dryness and food decides. Below `tired` stamina returns more slowly, and
    // below `slow` the body also walks more slowly. Both reach their floor at zero.
    std::uint32_t tired = 500'000;
    std::uint32_t slow = 250'000;
    // A soaked body still counts as 300'000 dry, so only the cold that follows slows its walk.
    std::uint32_t wet_weight_milli = 700;
    std::int32_t recovery_floor_ppm = 400'000;
    std::int32_t speed_floor_ppm = 800'000;
};

// The rule of a survival world: needs come sooner and slow the body more. Nothing here
// harms anyone, and the floors stay well above zero.
[[nodiscard]] constexpr BodyNeedsTuning SurvivalNeedsTuning() {
    BodyNeedsTuning tuning;
    tuning.rain_wet_per_tick = 560; // soaked in 1 min of the heaviest rain
    tuning.cooling_per_tick = 140;  // 4 min
    tuning.hunger_per_tick = 8;     // full to empty in about 70 min
    tuning.recovery_floor_ppm = 200'000;
    tuning.speed_floor_ppm = 600'000;
    return tuning;
}

// Pure integer rules, equal on every platform.
class BodyNeedsRules {
public:
    static constexpr BodyNeedsTuning kTuning{};
    static constexpr BodyNeedsTuning kSurvivalTuning = SurvivalNeedsTuning();
    [[nodiscard]] static constexpr const BodyNeedsTuning& Tuning(bool survival) {
        return survival ? kSurvivalTuning : kTuning;
    }

    [[nodiscard]] static bool Valid(const BodyNeeds& needs);
    static void Advance(BodyNeeds& needs, const BodySurroundings& around);
    static void
    Advance(BodyNeeds& needs, const BodySurroundings& around, const BodyNeedsTuning& tuning);
    // Nobody eats on a nearly full stomach, so a meal is not wasted by accident.
    static constexpr std::uint32_t kFedEnough = 950'000;
    [[nodiscard]] static constexpr bool Hungry(const BodyNeeds& needs) {
        return needs.food < kFedEnough;
    }
    // Neutral while all three values are fine.
    [[nodiscard]] static luminumbra::body::BodyCondition Condition(const BodyNeeds& needs);
    [[nodiscard]] static luminumbra::body::BodyCondition Condition(const BodyNeeds& needs,
                                                                   const BodyNeedsTuning& tuning);
    // The effect of a fire of the given heat (0..1000) at a distance, 0..1000.
    [[nodiscard]] static std::uint32_t FireWarmth(std::uint32_t heat_milli,
                                                  std::int64_t distance_squared_mm);
};

struct BodyNeedsRecord {
    luminumbra::body::BodyKey key;
    BodyNeeds needs;
    // Measured twice a second and kept between, so a restored world continues exactly.
    std::uint32_t sky_open_milli = 0;
};

class BodyNeedsModule {
public:
    static constexpr std::size_t kMaxPeople = 256;
    static constexpr std::string_view kModule = "body_needs";
    static constexpr std::string_view kComponent = "game.body_needs";
    // Raise it when the record, a rule or a tuning number changes.
    static constexpr std::uint32_t kComponentVersion = 1;

    // The hearths must outlive this object and be registered before it.
    explicit BodyNeedsModule(const Hearths& hearths);
    // Burning plants warm a body as a hearth does. The same rules hold for `danger`.
    BodyNeedsModule(const Hearths& hearths, const LivingDanger& danger);
    BodyNeedsModule(const BodyNeedsModule&) = delete;
    BodyNeedsModule& operator=(const BodyNeedsModule&) = delete;

    // Register before a world opens. This object must outlive the registration.
    [[nodiscard]] SessionModule Module();
    [[nodiscard]] bool Register(SessionModuleHost& session, std::string& error);

    // Ascending by body id. A body appears in the first tick in which it takes part, and
    // stays when it leaves. The same id with a new generation starts afresh.
    [[nodiscard]] std::span<const BodyNeedsRecord> All() const {
        return m_people;
    }
    [[nodiscard]] const BodyNeedsRecord* Find(std::uint64_t body_id) const;
    // The rule of this world, gentle unless its maker chose survival. It is saved with the
    // needs, and only a survival world has a record of it.
    [[nodiscard]] bool survival() const {
        return m_survival;
    }

    // --- Between ticks ---

    // Food for an item that was eaten. False, and nothing changes, for an unknown body, for
    // nothing, or if the body is full.
    bool Eat(std::uint64_t body_id, std::uint32_t food);
    // Replaces the three values. False for an unknown body or an impossible value.
    bool Set(std::uint64_t body_id, const BodyNeeds& needs);
    void SetSurvival(bool survival) {
        m_survival = survival;
    }

    // --- Time ---

    struct Person {
        luminumbra::body::BodyKey key;
        glm::vec3 feet{0.0f};
        std::uint32_t water_mm = 0;
        bool suspended = false;
    };
    // How a tick sees the world. The session supplies physics and weather, tests their own.
    struct Probe {
        std::function<std::uint32_t(const glm::vec3&)> rain_milli;
        std::function<std::uint32_t(const glm::vec3&)> sky_open_milli;
        std::function<bool(const glm::vec3&, const glm::vec3&)> blocked;
    };
    // Completes `tick` for these people, in any order and each once.
    void Advance(std::uint64_t tick, std::span<const Person> people, const Probe& probe);

private:
    [[nodiscard]] ComponentCodec Codec();
    [[nodiscard]] BodyNeedsRecord* Mutable(std::uint64_t body_id);
    [[nodiscard]] BodyNeedsRecord*
    Admit(const luminumbra::body::BodyKey& key, std::span<const Person> people, bool& added);
    [[nodiscard]] std::uint32_t FireAt(const glm::vec3& feet, const Probe& probe) const;

    const Hearths& m_hearths;
    const LivingDanger* m_danger = nullptr;
    std::vector<BodyNeedsRecord> m_people;
    bool m_survival = false;
    GameSession* m_session = nullptr; // while its world is open
};

} // namespace Luminumbra::world
