// The place and the walk that the soundscape renderer and its tests share: a riverside, woods,
// a hill with a cave, and a campfire outside it.
#pragma once

#include "acoustic_test_world.h"
#include "audio/AcousticEnvironmentEstimator.h"
#include "audio/WildSounds.h"
#include "audio/WorldSounds.h"
#include "luminumbra_common/body/BodySoundEvents.h"
#include "luminumbra_common/body/Buoyancy.h"
#include "luminumbra_common/materials/PhysicalMaterial.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <ostream>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <glm/geometric.hpp>

namespace Luminumbra::Client::Audio::Soundscape {

using AcousticTest::BlockWorld;
using AcousticTest::BlockWorldView;

inline constexpr double kSeconds = 174.0;
inline constexpr float kEyeM = 1.6f;
inline constexpr float kStepM = 0.74f;
inline const glm::vec3 kFire(84.0f, 0.2f, 8.0f);

// A value over time: straight lines between the points, flat outside them.
struct Point {
    float t;
    float value;
};
inline float Along(std::span<const Point> points, float t) {
    if (t <= points.front().t)
        return points.front().value;
    for (std::size_t i = 1; i < points.size(); ++i) {
        const Point& from = points[i - 1];
        const Point& to = points[i];
        if (t < to.t)
            return from.value + (to.value - from.value) * (t - from.t) / (to.t - from.t);
    }
    return points.back().value;
}

inline constexpr std::array kPathX{Point{6, 0},
                                   Point{16, 12},
                                   Point{21, 17},
                                   Point{26, 22},
                                   Point{30, 22},
                                   Point{56, 56},
                                   Point{64, 56},
                                   Point{93, 93},
                                   Point{97, 93},
                                   Point{114, 113},
                                   Point{124, 113},
                                   Point{140, 94},
                                   Point{147, 86}};
inline constexpr std::array kPathZ{Point{16, 0},
                                   Point{18, -4.5f},
                                   Point{21, -4.5f},
                                   Point{23.5f, 0},
                                   Point{30, 1},
                                   Point{56, 2},
                                   Point{92, 0},
                                   Point{140, 0},
                                   Point{147, 6}};
inline constexpr std::array kWind{Point{0, 1.0f},
                                  Point{28, 1.8f},
                                  Point{52, 6.5f},
                                  Point{66, 5.0f},
                                  Point{90, 8.0f},
                                  Point{126, 3.0f},
                                  Point{145, 1.2f}};
inline constexpr std::array kRain{
    Point{62, 0}, Point{74, 0.3f}, Point{90, 0.85f}, Point{110, 0.85f}, Point{128, 0}};
// The night falls while the walker is in the cave.
inline constexpr std::array kSun{
    Point{0, 0.03f}, Point{60, 0.35f}, Point{112, 0.2f}, Point{124, -0.4f}};

inline glm::vec3 Walker(float t) {
    return {Along(kPathX, t), 0.0f, Along(kPathZ, t)};
}

// The longer listening route crosses a wooden walk between three workshops.
inline constexpr double kListeningSeconds = 216.0;
inline constexpr double kComparisonSeconds = 36.0;
inline const std::array kStructures{StructureSurface{1, {84, -1, 22}, {88, 0, 52}, "wood_dry"},
                                    StructureSurface{2, {78, 0, 22}, {82, 4, 28}, "stone"},
                                    StructureSurface{3, {90, 0, 31}, {94, 4, 37}, "stone"},
                                    StructureSurface{4, {78, 0, 43}, {82, 4, 49}, "stone"}};

inline BlockWorld MakeWorld(bool listening = false) {
    BlockWorld world;
    world.Set({{-160, 0, -160}, {300, 90, 160}, 0}); // Sky.
    world.Set({{-160, -3, -160}, {92, 0, 160}, 3});  // Grass and soil on stone.
    world.Set({{-160, -1, -8}, {40, 0, -3}, 7});     // The river.
    world.Set({{95, 0, -40}, {160, 26, 40}, 1});     // The hill,
    world.Set({{95, 0, -2}, {112, 4, 2}, 0});        // a way in,
    world.Set({{106, 0, -7}, {124, 7, 7}, 0});       // and its chamber.
    if (listening)
        for (const auto& surface : kStructures)
            world.Set({glm::ivec3(surface.low), glm::ivec3(surface.high), 1});
    return world;
}

inline AcousticProbeFn ProbeOf(const BlockWorld& world) {
    return [&world](const glm::vec3& origin, const glm::vec3& direction, float reach) {
        AcousticProbeHit hit;
        for (float m = 0.0f; m < reach; m += 0.25f) {
            const std::uint8_t material = world.At(glm::ivec3(glm::floor(origin + direction * m)));
            if (material == 0)
                continue;
            hit.hit = true;
            hit.distance = m;
            hit.material_id = material == 1 ? "stone" : "soil";
            return hit;
        }
        return hit;
    };
}

struct Strike {
    float flash_s;
    glm::vec3 at;
    float magnitude;
};
inline constexpr std::array kStrikes{Strike{58.0f, {3'600.0f, 600.0f, -4'200.0f}, 0.6f},
                                     Strike{79.0f, {1'900.0f, 500.0f, 1'300.0f}, 0.8f},
                                     Strike{90.5f, {700.0f, 300.0f, -650.0f}, 0.9f},
                                     Strike{103.0f, {-1'500.0f, 500.0f, 1'600.0f}, 0.8f}};

// What happens to the walker. The defaults are the scripted walk.
struct WalkScript {
    std::function<glm::vec3(float)> walker = Walker;
    std::function<float(float)> wind = [](float t) {
        return Along(kWind, t);
    };
    std::function<float(float)> rain = [](float t) {
        return Along(kRain, t);
    };
    std::function<float(float)> sun = [](float t) {
        return Along(kSun, t);
    };
    // Only weather, water and wildlife: no steps, thunder, animals or fire.
    bool only_surroundings = false;
    bool listening = false;
    std::ostream* log = nullptr; // Every request that starts, for the time list.
};

class Walk {
public:
    Walk(SoundMixer& sounds,
         const Luminumbra::Materials::PhysicalMaterialRegistry& materials,
         WalkScript script = {})
        : m_sounds(sounds)
        , m_materials(materials)
        , m_script(std::move(script))
        , m_world(MakeWorld(m_script.listening)) {
        m_estimator.SetMaterialRegistry(&materials);
        m_last = m_script.walker(0.0f);
    }

    void Frame(float t, float dt) {
        const glm::vec3 feet = m_script.walker(t);
        const glm::vec3 ear = feet + glm::vec3(0.0f, t > 150.0f ? 1.1f : kEyeM, 0.0f);
        Look(t, feet, dt);
        m_sounds.SetListener({.position = ear, .forward = m_forward});
        m_estimator.Update(ear, dt, ProbeOf(m_world));
        const auto& space = m_estimator.SmoothedEstimate();
        const WeatherHeard weather{.wind_mps = {m_script.wind(t), 0.3f * m_script.wind(t)},
                                   .precipitation = m_script.rain(t)};
        std::optional<TreeHeard> tree;
        if (feet.x > 18.0f && feet.x < 93.0f)
            tree = TreeHeard{{feet.x + 6.0f - std::fmod(feet.x, 9.0f), 7.0f, 7.0f},
                             weather.precipitation};
        std::optional<glm::vec3> shore;
        if (feet.x < 70.0f)
            shore = glm::vec3(std::min(feet.x, 40.0f), 0.0f, std::min(feet.z, -3.0f));
        const auto around = m_shelter.Follow(
            {.position = ear, .openness = space.openness, .opening = space.open_direction}, dt);
        Send(t, SurroundingSounds(around, weather, tree, shore));
        const WildPlace place{.listener = ear,
                              .openness = around.openness,
                              .underground = feet.x > 95.0f,
                              .sun_height = m_script.sun(t),
                              .weather = weather,
                              .tree = glm::vec3(feet.x, 7.0f, 7.0f), // Woods all around.
                              .shore = shore};
        Send(t, WildlifeSounds(place));
        if (m_script.only_surroundings)
            return;
        Send(t, m_drips.Frame(place, dt));
        Steps(t, feet, weather.precipitation * space.openness);
        Thunder(t, dt, ear);
        Animals(t, dt, ear);
        Camp(t, dt, ear);
        if (m_script.listening)
            AlongRoute(t, dt, ear, weather);
        if (m_script.log && std::floor(t / 10.0f) != std::floor((t - dt) / 10.0f))
            *m_script.log << "# " << t << " s openness " << space.openness << '\n';
    }

    [[nodiscard]] const SoundGaps& Gaps() const {
        return m_gaps;
    }

    // Controlled listening stimuli. Repeat the same walk with one change per excerpt.
    // Use the course test for the timing of actual controller contacts.
    void CompareBody(double seconds) {
        namespace body = luminumbra::body;
        const auto block = static_cast<std::uint64_t>(std::llround(seconds * 100));
        const auto example = block / 600;
        const auto offset = block % 600;
        const bool sprint = example == 1;
        const bool crouch = example == 2;
        const GroundSurface support{example == 3 ? "stone" : "soil"};
        const float load = example == 4 ? 30.0f : 0.0f;
        const bool tired = example == 5;
        const glm::vec3 feet(10, 0, 5);
        const auto t = static_cast<float>(seconds);
        m_sounds.SetListener({.position = feet + glm::vec3(0, crouch ? 1.1f : kEyeM, 0)});
        body::BodyState state;
        state.key = {body::BodyKind::Avatar, 1, 1};
        state.stamina = tired ? 1'500 : 10'000;
        state.fatigue = tired ? 3'000 : 0;
        Send(t, m_motion.Frame(state, support, feet));
        const auto period = sprint ? 25u : 50u;
        if (offset < 50 || offset >= 500 || offset % period != 0)
            return;
        body::BodySoundEvent step;
        step.id.key = state.key;
        step.id.tick = block;
        step.id.detail = static_cast<std::uint8_t>((offset / period) % 2);
        step.gait = sprint ? 2 : crouch ? 3 : 1;
        step.posture = crouch ? 1 : 0;
        step.speed_mm_s = sprint ? 6'000 : 3'600;
        Send(t, BodyEventSounds(step, support, feet, load));
    }

private:
    void Look(float t, const glm::vec3& feet, float dt) {
        const glm::vec3 ahead = m_script.walker(t + 0.6f) - feet;
        glm::vec3 wish = m_forward;
        if (glm::length(ahead) > 0.1f)
            wish = glm::normalize(ahead);
        else if (t > 147.0f)
            wish = glm::normalize(glm::vec3(kFire.x - feet.x, 0.0f, kFire.z - feet.z));
        const glm::vec3 turned = m_forward + (wish - m_forward) * std::min(1.0f, 3.0f * dt);
        if (glm::length(turned) > 0.1f)
            m_forward = glm::normalize(turned);
    }

    void Send(float t, const std::vector<WorldSound>& sounds) {
        for (const WorldSound& sound : sounds) {
            const std::string name = sound.event.empty() ? sound.material : sound.event;
            const bool lasting = sound.sustain != 0;
            const auto heard = m_heard.find(name);
            if (m_script.log && (!lasting || heard == m_heard.end() || t - heard->second > 1.0f))
                *m_script.log << t << '\t' << name << '\t' << sound.state.parameters[0] << '\n';
            m_heard[name] = t;
            SendWorldSound(&m_sounds, &m_materials, sound, m_gaps);
        }
    }

    [[nodiscard]] static GroundSurface Ground(const glm::vec3& feet, float rain) {
        if (feet.x > 93.5f)
            return {"stone", 0.25f};
        if (feet.x < 18.0f)
            return {"grass", 0.6f}; // Dew.
        if (feet.x < 30.0f)
            return {"soil", std::max(rain, 0.85f)}; // The muddy bank.
        if (feet.x < 44.0f || feet.x > 66.0f)
            return {"soil", rain};
        return {"grass", rain};
    }

    void Steps(float t, const glm::vec3& feet, float rain) {
        m_walked += glm::distance(feet, m_last);
        const float speed = glm::distance(feet, m_last) * 100.0f;
        m_last = feet;
        if (m_walked < kStepM)
            return;
        m_walked -= kStepM;
        luminumbra::body::BodySoundEvent step;
        step.id.tick = ++m_tick;
        step.id.detail = static_cast<std::uint8_t>(m_tick % 2);
        step.gait = 1;
        step.speed_mm_s = static_cast<std::uint32_t>(speed * 1'000.0f);
        if (feet.z < -3.0f && feet.x < 40.0f)
            step.medium = static_cast<std::uint8_t>(luminumbra::body::SurfaceMode::Wade);
        auto support = Ground(feet, rain);
        if (m_script.listening)
            if (const auto* floor = StructureAt(kStructures, feet, true))
                support = {floor->material, rain, true};
        const auto requests = BodyEventSounds(step, support, feet);
        Send(t, requests);
        if (support.structure && !requests.empty())
            Send(t, {StructureSounds::Load(requests.front())});
    }

    void Thunder(float t, float dt, const glm::vec3& ear) {
        for (const Strike& strike : kStrikes) {
            const float distance = glm::distance(strike.at, ear);
            const float due = strike.flash_s + distance / 343.0f;
            if (t >= due && t - dt < due)
                Send(t,
                     {ThunderSound({static_cast<std::uint64_t>(strike.flash_s * 60.0f),
                                    strike.at,
                                    strike.magnitude,
                                    distance})});
        }
    }

    // A grovestrider feeds among the trees, notices the walker and leaves.
    void Animals(float t, float dt, const glm::vec3& ear) {
        std::vector<AnimalHeard> animals;
        if (t > 40.0f && t < 76.0f) {
            const float away = std::max(0.0f, t - 61.0f) * 2.2f;
            AnimalHeard strider{.key = 1,
                                .species = "grovestrider",
                                .position = {58.0f + away, 0.5f, 13.0f + away},
                                .hip_height_m = 1.4f};
            if (t > 46.0f)
                strider.doing = t < 61.0f ? AnimalDoing::Eating : AnimalDoing::Fleeing;
            animals.push_back(strider);
        }
        if (t > 10.0f && t < 30.0f)
            animals.push_back({.key = 2,
                               .species = "dusk_heron",
                               .position = {20.0f + std::max(0.0f, t - 17.0f) * 3.0f,
                                            1.0f + std::max(0.0f, t - 17.0f),
                                            -9.0f - std::max(0.0f, t - 17.0f) * 3.0f},
                               .hip_height_m = 0.6f,
                               .movement = AnimalMovement::Wings,
                               .doing = t > 17.0f ? AnimalDoing::Fleeing : AnimalDoing::Quiet});
        const auto frame = m_animals.Frame(animals, ear, dt);
        Send(t, frame.sounds);
        for (const glm::vec3& at : frame.steps)
            Send(t, {AnimalStep({"soil", 0.0f}, false, at)});
    }

    void AlongRoute(float t, float dt, const glm::vec3& ear, const WeatherHeard& weather) {
        std::vector<FireSource> lights;
        if (t >= 96 && t < 138)
            lights.push_back({.key = 10,
                              .position = ear + glm::vec3(0.5f, -0.2f, 0.3f),
                              .phase = t < 98 ? FirePhase::Unburnt : FirePhase::Burning,
                              .fuel = 0.3f,
                              .heat = 0.4f});
        if (t >= 174) {
            const float wind = glm::length(weather.wind_mps);
            lights.push_back({.key = 11,
                              .position = {83, 0.5f, 26},
                              .phase = FirePhase::Burning,
                              .fuel = 0.7f,
                              .heat = 0.6f,
                              .wind_mps = wind});
            lights.push_back({.key = 12,
                              .position = {89, 0.5f, 35},
                              .phase = FirePhase::Burning,
                              .fuel = 0.4f,
                              .heat = 0.4f,
                              .wind_mps = wind});
            Send(t,
                 m_structures.Wind(kStructures, ear, weather, static_cast<std::uint64_t>(t * 30)));
            for (const float at : {191.2f, 191.8f, 193.3f, 197.6f, 198.4f, 201.1f}) {
                if (t < at || t - dt >= at)
                    continue;
                WorldSound work;
                work.material = "steel";
                work.contact = SurfaceContact::Impact;
                work.state.position = {89, 1, 35};
                work.state.parameters[0] = 0.5f;
                work.event_id = static_cast<std::uint64_t>(at * 1000);
                Send(t, {work});
            }
        }
        Send(t, m_lights.Frame(lights, ear, 0.0f, dt));
    }

    // Two logs on the pile, then the fire takes.
    void Camp(float t, float dt, const glm::vec3& ear) {
        for (const float at : {148.6f, 149.5f}) {
            if (t < at || t - dt >= at)
                continue;
            WorldSound log;
            log.material = "wood_dry";
            log.contact = SurfaceContact::Impact;
            log.state.position = kFire;
            log.state.parameters[0] = 0.35f;
            log.event_id = static_cast<std::uint64_t>(at * 1'000.0f);
            Send(t, {log});
        }
        if (t < 140.0f)
            return;
        const float burning = std::clamp((t - 151.0f) / 8.0f, 0.0f, 1.0f);
        const FireSource fire{.key = 9,
                              .position = kFire,
                              .phase = t < 151.0f ? FirePhase::Unburnt : FirePhase::Burning,
                              .fuel = 0.5f,
                              .moisture = 0.1f,
                              .embers = 0.4f * burning,
                              .heat = 0.2f + 0.5f * burning};
        Send(t, m_fire.Frame(std::span(&fire, 1), ear, 0.0f, dt));
    }

    SoundMixer& m_sounds;
    const Luminumbra::Materials::PhysicalMaterialRegistry& m_materials;
    WalkScript m_script;
    BlockWorld m_world;
    AcousticEnvironmentEstimator m_estimator;
    SoundGaps m_gaps;
    CaveDrips m_drips;
    AnimalSounds m_animals;
    FireSounds m_fire;
    FireSounds m_lights;
    StructureSounds m_structures;
    BodyMotionSounds m_motion;
    ShelterGlide m_shelter;
    glm::vec3 m_forward{1.0f, 0.0f, 0.0f};
    glm::vec3 m_last{0.0f};
    float m_walked = 0.0f;
    std::uint64_t m_tick = 0;
    std::map<std::string, float> m_heard;
};

} // namespace Luminumbra::Client::Audio::Soundscape
