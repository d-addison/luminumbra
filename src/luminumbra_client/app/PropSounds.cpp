#include "app/PropSounds.h"

#include "audio/BodyActionSounds.h"
#include "audio/PropAudioDrive.h"
#include "luminumbra_common/materials/PhysicalMaterial.h"

#include <algorithm>
#include <array>
#include <utility>

namespace Luminumbra::Client::App {
namespace {

using Materials::AcousticClass;
using PropAudio::Layer;
using PropAudio::Recipe;

// An island steps every tick while it exists. Frames can be much shorter than ticks.
constexpr unsigned kIdleFrames = 30;
constexpr std::size_t kMaxWaiting = 64;

struct BreakSound {
    Recipe crack, release;
};

// Placeholders made of noise and one resonance, until kits bring recordings of their own.
BreakSound BreakOf(AcousticClass kind) {
    const auto pair = [](Recipe crack, Recipe release) {
        return BreakSound{std::move(crack), std::move(release)};
    };
    switch (kind) {
        case AcousticClass::Wood:
            return pair({9600, 1800, 0.5f, 0.8f, 0.5f, 420}, {24000, 6000, 0.8f, 0.8f, 0.7f, 260});
        case AcousticClass::Ceramic:
        case AcousticClass::Glass:
            return pair({7200, 1200, 0.4f, 0.9f, 0.4f, 1900},
                        {28800, 5200, 0.75f, 0.9f, 0.75f, 2400});
        case AcousticClass::Metal:
            return pair({19200, 5200, 0.45f, 0.8f, 0.2f, 900},
                        {38400, 10000, 0.7f, 0.8f, 0.35f, 640});
        case AcousticClass::Stone:
        case AcousticClass::HardOrganic:
            return pair({8000, 1400, 0.5f, 0.8f, 0.6f, 700}, {28800, 7000, 0.8f, 0.7f, 0.8f, 300});
        default:
            return pair({6400, 1600, 0.3f, 0.4f, 0.9f, 160}, {16000, 4000, 0.5f, 0.4f, 0.9f, 120});
    }
}

} // namespace

PropSounds::~PropSounds() {
    Attach(nullptr);
}

void PropSounds::Attach(world::LooseProps* props,
                        const Materials::PhysicalMaterialRegistry* materials,
                        GroundMaterial ground) {
    m_materials = materials;
    m_ground = std::move(ground);
    if (props == m_props)
        return;
    if (m_props)
        m_props->SetListener(nullptr);
    m_props = props;
    if (m_props)
        m_props->SetListener(this);
    m_islands.clear();
    m_sounds.clear();
    m_cues.clear();
}

void PropSounds::OnPropStep(const world::PropStepReport& report) {
    if (report.step.contacts.empty() && !m_islands.contains(report.island))
        return;
    // The solver names a material row for each shape. Sounds need the material itself.
    Systems::PropScene scene;
    const auto& kinds = m_props->Kinds();
    for (const auto& body : report.scene.bodies) {
        auto& copy = scene.bodies.emplace_back(body);
        const auto prop = m_props->Find(body.id);
        const auto* kind = prop && kinds ? kinds->Find(prop->kind) : nullptr;
        // The scene holds the starting pose. TakeMotion has just published the
        // current centre and spin, in the same frame as the reported velocity.
        if (prop) {
            const glm::vec3 centre(m_props->CenterOf(*prop) - report.origin);
            copy.position = {centre.x, centre.y, centre.z};
            copy.spin = {prop->spin.x, prop->spin.y, prop->spin.z};
        }
        for (auto& solid : copy.solids)
            solid.material_id = kind ? kind->material_id : std::string{};
    }
    scene.floor_material_id = report.scene.floor_material_id;
    scene.obstacles = report.scene.obstacles;
    for (auto& rock : scene.obstacles)
        rock.material_id = World::kPropRock;
    const auto speeds = [](const std::map<std::uint64_t, glm::vec3>& of) {
        return [&of](std::uint64_t body) {
            const auto found = of.find(body);
            return found != of.end() ? found->second : glm::vec3(0.0f);
        };
    };
    auto& island = m_islands[report.island];
    island.idle = 0;
    auto sounds = island.sounds.Step(scene,
                                     report.step,
                                     glm::vec3(report.origin),
                                     speeds(report.before),
                                     speeds(report.after),
                                     m_ground,
                                     report.island);
    for (auto& sound : sounds)
        if (m_sounds.size() < kMaxWaiting)
            m_sounds.push_back(std::move(sound));
}

void PropSounds::OnPropHands(const world::PropHandsReport& report) {
    ++m_handled;
    if (m_sounds.size() < kMaxWaiting)
        m_sounds.push_back(Audio::PropHandsSound(report, m_handled));
}

void PropSounds::OnPropDamage(const world::PropDamageReport& report) {
    const auto& kinds = m_props->Kinds();
    const auto* kind = kinds ? kinds->Find(report.kind) : nullptr;
    const auto* material = kind && m_materials ? m_materials->Find(kind->material_id) : nullptr;
    if (!material || m_cues.size() >= kMaxWaiting)
        return;
    const auto recipes = BreakOf(material->acousticClass);
    PropAudio::PartSound sound;
    sound.part_id = kind->part;
    sound.material_id = kind->material_id;
    sound.layers = {{Layer::Crack, recipes.crack}, {Layer::Release, recipes.release}};
    const std::array events{PropAudio::DestructionEvent{
        .event = {.site = {.instance = report.id, .generation = report.kind, .role = "prop"},
                  .ordinal = report.tick + 1,
                  .marker = report.broke ? "break" : "crack"},
        .layer = report.broke ? Layer::Release : Layer::Crack,
        .sample = report.tick * PropAudio::kTick,
        .point = glm::vec3(report.point)}};
    for (auto& cue : PropAudio::Destruction(sound, events))
        m_cues.push_back(std::move(cue));
}

void PropSounds::OnPropIslandClosed(std::uint64_t island) {
    m_islands.erase(island);
}

void PropSounds::Play(bool playing,
                      std::vector<Audio::WorldSound>& handed,
                      PropAudio::Queue& queue) {
    const auto sounds = std::exchange(m_sounds, {});
    const auto cues = std::exchange(m_cues, {});
    if (!playing) {
        m_islands.clear();
        return;
    }
    handed.insert(handed.end(), sounds.begin(), sounds.end());
    for (const auto& cue : cues)
        static_cast<void>(queue.Submit(cue));
    const std::size_t open = m_props ? m_props->Islands() : 0;
    std::erase_if(m_islands, [&](auto& entry) {
        auto& [serial, island] = entry;
        if (open == 0 || ++island.idle > kIdleFrames)
            return true;
        const auto& drags = island.sounds.Drags();
        handed.insert(handed.end(), drags.begin(), drags.end());
        return false;
    });
}

} // namespace Luminumbra::Client::App
