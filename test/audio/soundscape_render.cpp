// Renders a scripted walk through the real sound engine without a device: the world's
// request functions, the mixer with the shipped events, and the acoustic spatializer.
// Usage: soundscape_render <game root> <head filter file> <output.wav>
// Prints every request that starts, for the time list.

#include "acoustic_test_world.h"
#include "audio/AcousticEnvironmentEstimator.h"
#include "audio/AcousticMaterialTable.h"
#include "audio/AcousticPaths.h"
#include "audio/AcousticSpatializer.h"
#include "audio/OfflineSoundRender.h"
#include "audio/SoundFileDecoder.h"
#include "audio/WildSounds.h"
#include "audio/WorldSounds.h"
#include "luminumbra_common/body/BodySoundEvents.h"
#include "luminumbra_common/body/Buoyancy.h"
#include "luminumbra_common/materials/PhysicalMaterial.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <exception>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <glm/geometric.hpp>

namespace {

using namespace Luminumbra::Client::Audio;
using AcousticTest::BlockWorld;
using AcousticTest::BlockWorldView;

constexpr double kSeconds = 174.0;
constexpr float kEyeM = 1.6f;
constexpr float kStepM = 0.74f;
const glm::vec3 kFire(84.0f, 0.2f, 8.0f);

// A value over time: straight lines between the points, flat outside them.
struct Point {
    float t;
    float value;
};
float Along(std::span<const Point> points, float t) {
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

constexpr std::array kPathX{Point{6, 0},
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
constexpr std::array kPathZ{Point{16, 0},
                            Point{18, -4.5f},
                            Point{21, -4.5f},
                            Point{23.5f, 0},
                            Point{30, 1},
                            Point{56, 2},
                            Point{92, 0},
                            Point{140, 0},
                            Point{147, 6}};
constexpr std::array kWind{Point{0, 1.0f},
                           Point{28, 1.8f},
                           Point{52, 6.5f},
                           Point{66, 5.0f},
                           Point{90, 8.0f},
                           Point{126, 3.0f},
                           Point{145, 1.2f}};
constexpr std::array kRain{
    Point{62, 0}, Point{74, 0.3f}, Point{90, 0.85f}, Point{110, 0.85f}, Point{128, 0}};
// The night falls while the walker is in the cave.
constexpr std::array kSun{Point{0, 0.03f}, Point{60, 0.35f}, Point{112, 0.2f}, Point{124, -0.4f}};

glm::vec3 Walker(float t) {
    return {Along(kPathX, t), 0.0f, Along(kPathZ, t)};
}

BlockWorld MakeWorld() {
    BlockWorld world;
    world.Set({{-160, 0, -160}, {300, 90, 160}, 0}); // Sky.
    world.Set({{-160, -3, -160}, {92, 0, 160}, 3});  // Grass and soil on stone.
    world.Set({{-160, -1, -8}, {40, 0, -3}, 7});     // The river.
    world.Set({{95, 0, -40}, {160, 26, 40}, 1});     // The hill,
    world.Set({{95, 0, -2}, {112, 4, 2}, 0});        // a way in,
    world.Set({{106, 0, -7}, {124, 7, 7}, 0});       // and its chamber.
    return world;
}

AcousticProbeFn ProbeOf(const BlockWorld& world) {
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
constexpr std::array kStrikes{Strike{58.0f, {3'600.0f, 600.0f, -4'200.0f}, 0.6f},
                              Strike{79.0f, {1'900.0f, 500.0f, 1'300.0f}, 0.8f},
                              Strike{90.5f, {700.0f, 300.0f, -650.0f}, 0.9f},
                              Strike{103.0f, {-1'500.0f, 500.0f, 1'600.0f}, 0.8f}};

class Walk {
public:
    Walk(SoundMixer& sounds, const Luminumbra::Materials::PhysicalMaterialRegistry& materials)
        : m_sounds(sounds)
        , m_materials(materials)
        , m_world(MakeWorld()) {
        m_estimator.SetMaterialRegistry(&materials);
    }

    void Frame(float t, float dt) {
        const glm::vec3 feet = Walker(t);
        const glm::vec3 ear = feet + glm::vec3(0.0f, t > 150.0f ? 1.1f : kEyeM, 0.0f);
        Look(t, feet, dt);
        m_sounds.SetListener({.position = ear, .forward = m_forward});
        m_estimator.Update(ear, dt, ProbeOf(m_world));
        const auto& space = m_estimator.SmoothedEstimate();
        const WeatherHeard weather{.wind_mps = {Along(kWind, t), 0.3f * Along(kWind, t)},
                                   .precipitation = Along(kRain, t)};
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
                              .sun_height = Along(kSun, t),
                              .weather = weather,
                              .tree = glm::vec3(feet.x, 7.0f, 7.0f), // Woods all around.
                              .shore = shore};
        Send(t, WildlifeSounds(place));
        Send(t, m_drips.Frame(place, dt));
        Steps(t, feet, weather.precipitation * space.openness);
        Thunder(t, dt, ear);
        Animals(t, dt, ear);
        Camp(t, dt, ear);
        if (std::floor(t / 10.0f) != std::floor((t - dt) / 10.0f))
            std::cout << "# " << t << " s openness " << space.openness << '\n';
    }

    [[nodiscard]] const SoundGaps& Gaps() const {
        return m_gaps;
    }

private:
    void Look(float t, const glm::vec3& feet, float dt) {
        const glm::vec3 ahead = Walker(t + 0.6f) - feet;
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
            if (!lasting || heard == m_heard.end() || t - heard->second > 1.0f)
                std::cout << t << '\t' << name << '\t' << sound.state.parameters[0] << '\n';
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
        Send(t, BodyEventSounds(step, Ground(feet, rain), feet));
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
    BlockWorld m_world;
    AcousticEnvironmentEstimator m_estimator;
    SoundGaps m_gaps;
    CaveDrips m_drips;
    AnimalSounds m_animals;
    FireSounds m_fire;
    ShelterGlide m_shelter;
    glm::vec3 m_forward{1.0f, 0.0f, 0.0f};
    glm::vec3 m_last = Walker(0.0f);
    float m_walked = 0.0f;
    std::uint64_t m_tick = 0;
    std::map<std::string, float> m_heard;
};

// 32-bit float stereo.
bool WriteWav(const std::string& path, std::span<const float> samples) {
    static_assert(std::endian::native == std::endian::little);
    std::ofstream file(path, std::ios::binary);
    const auto put = [&](auto value) {
        file.write(reinterpret_cast<const char*>(&value), sizeof(value));
    };
    const auto bytes = static_cast<std::uint32_t>(samples.size_bytes());
    file.write("RIFF", 4);
    put(bytes + 36u);
    file.write("WAVEfmt ", 8);
    put(16u);
    put(std::uint16_t{3}); // Float samples.
    put(std::uint16_t{2});
    put(static_cast<std::uint32_t>(kMixSampleRate));
    put(static_cast<std::uint32_t>(kMixSampleRate) * 8u);
    put(std::uint16_t{8});
    put(std::uint16_t{32});
    file.write("data", 4);
    put(bytes);
    file.write(reinterpret_cast<const char*>(samples.data()), bytes);
    return file.good();
}

int Render(const std::string& root, const std::string& filters, const std::string& output) {
    std::ifstream events(root + "data/audio/sound_events.json");
    SoundMixerConfig config;
    config.library = SoundLibrary::Parse(std::string(std::istreambuf_iterator<char>(events), {}));
    config.decoder = MakeSoundFileDecoder(root);
    config.seed = 20'261'224;
    const auto materials = Luminumbra::Materials::PhysicalMaterialRegistry::LoadFile(
        root + "data/common/physical_materials.json");
    const auto surfaces = MakeAcousticSurfaces(
        AcousticMaterialTable::LoadFile(root + "data/audio/acoustic_materials.json"));

    BlockWorld world = MakeWorld();
    AcousticSpatializerConfig space;
    space.steam.hrtf = filters;
    space.threaded = false;
    auto spatializer = std::make_unique<AcousticSpatializer>(
        std::make_unique<BlockWorldView>(world), surfaces, space);
    if (!spatializer->Prepare() || !spatializer->head_filters()) {
        std::cerr << "The head filters are missing: " << filters << '\n';
        return 1;
    }
    config.spatializer = std::move(spatializer);
    SoundMixer sounds(std::move(config));
    sounds.Clips().Wait();
    sounds.SetHeadphones(true);
    Walk walk(sounds, materials);
    const float dt = static_cast<float>(kMixBlockFrames) / static_cast<float>(kMixSampleRate);
    const auto samples =
        RenderOffline(sounds, kSeconds, [&](double t) { walk.Frame(static_cast<float>(t), dt); });
    for (const auto& name : walk.Gaps().MissingEvents())
        std::cout << "# missing event " << name << '\n';
    for (const auto& name : walk.Gaps().UnknownMaterials())
        std::cout << "# unknown material " << name << '\n';
    for (const auto& name : walk.Gaps().AwaitedRecordings())
        std::cout << "# no recording " << name << '\n';
    return WriteWav(output, samples) ? 0 : 1;
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 4) {
        std::cerr << "usage: soundscape_render <game root> <head filter file> <output.wav>\n";
        return 2;
    }
    try {
        return Render(std::string(argv[1]) + "/", argv[2], argv[3]);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
