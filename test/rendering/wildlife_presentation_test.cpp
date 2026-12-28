// How animals and ants look in normal play: clip choice, facing, newborns, the
// dead and the ant trail, plus the promise that none of it writes simulation state.

#include "../support/OptionalValue.h"
#include "../support/UniqueTempPath.h"
#include "game/AntColony.h"
#include "game/WildlifeFlight.h"
#include "game/WildlifePresentation.h"
#include "luminumbra_common/ai/CreatureReproductionSystem.h"
#include "luminumbra_common/ai/CreatureSpeciesRegistry.h"
#include "luminumbra_common/animation/SkinLod.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/components/CreatureComponents.h"
#include "luminumbra_common/components/DecayComponents.h"
#include "luminumbra_common/components/ForagingComponents.h"
#include "luminumbra_common/components/ThirstComponents.h"
#include "rendering/ScentFieldRenderMirror.h"

#include <glm/gtc/type_ptr.hpp>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace {
namespace C = Luminumbra::Components;
using namespace Luminumbra::Client;
using Luminumbra::Vec2;
using Luminumbra::Vec3;
using luminumbra::animation::AnimationPlayerComponent;

constexpr float kFrame = 1.0f / 60.0f;

const std::filesystem::path& SourceRoot() {
    static const std::filesystem::path root = LUMINUMBRA_SOURCE_ROOT;
    return root;
}

class WildlifePresentation : public ::testing::Test {
protected:
    void SetUp() override {
        std::vector<std::string> errors;
        species.LoadFromDirectory(SourceRoot() / "data/common/creatures/species", errors);
        ASSERT_GT(species.size(), 0u);
        ASSERT_TRUE(LoadWildlife(SourceRoot(), species, library, errors));
        ASSERT_TRUE(errors.empty()) << errors.front();
    }

    // The species drawn at the model's own size.
    const luminumbra::ai::CreatureSpecies& Plain() const {
        return *species.FindByName("grovestrider");
    }
    const WildlifeLook& Look(const char* id) const {
        return *library.Find(species.FindByName(id)->species_id());
    }

    entt::entity AddCreature() {
        const auto entity = registry.create();
        registry.emplace<C::CreatureComponent>(entity).species_id = Plain().species_id();
        registry.emplace<C::TransformComponent>(entity).position = Vec3(4.0f, 2.0f, 6.0f);
        return entity;
    }

    entt::entity AddDressed() {
        const auto entity = AddCreature();
        AttachWildlifeModel(registry, entity, Plain(), library, 0.25f);
        return entity;
    }

    // The simulation moves an animal at 30 Hz while frames arrive at 60 Hz.
    template<typename Each>
    void Walk(entt::entity entity, Vec2 velocity, int frames, Each each) {
        for (int frame = 0; frame < frames; ++frame) {
            if (frame % 2 == 0) {
                auto& position = registry.get<C::TransformComponent>(entity).position;
                position.x += velocity.x / 30.0f;
                position.z += velocity.y / 30.0f;
            }
            UpdateWildlifePresentation(registry, kFrame);
            each();
        }
    }
    void Walk(entt::entity entity, Vec2 velocity, int frames) {
        Walk(entity, velocity, frames, [] {});
    }

    WildlifeLibrary library;
    luminumbra::ai::CreatureSpeciesRegistry species;
    entt::registry registry;
};

// Where a model-space point is drawn in the world.
Vec3 DrawnPoint(const entt::registry& registry, entt::entity entity, Vec3 local) {
    const auto& transform = registry.get<C::TransformComponent>(entity);
    const auto& offset = registry.get<C::SkinnedMeshComponent>(entity).drawOffset;
    return transform.position +
           transform.rotation * Vec3(offset * glm::vec4(local * transform.scale, 1.0f));
}
} // namespace

namespace {
std::string TableText() {
    std::ifstream input(SourceRoot() / kWildlifeTablePath);
    return {std::istreambuf_iterator<char>(input), {}};
}

std::string Joined(const std::vector<std::string>& errors) {
    std::string all;
    for (const auto& error : errors)
        all += error + "\n";
    return all;
}

// A runtime root whose table is `text`, with the real models behind it.
class TableRoot {
public:
    explicit TableRoot(const std::string& text)
        : m_dir("wildlife-", ".root") {
        namespace fs = std::filesystem;
        const auto table = m_dir.Path() / kWildlifeTablePath;
        fs::create_directories(table.parent_path());
        fs::create_directories(m_dir.Path() / "data/models");
        fs::copy(SourceRoot() / "data/models/creatures",
                 m_dir.Path() / "data/models/creatures",
                 fs::copy_options::recursive);
        std::ofstream(table) << text;
    }
    const std::filesystem::path& Path() const {
        return m_dir.Path();
    }

private:
    Luminumbra::TestSupport::ScopedTempFile m_dir;
};
} // namespace

TEST(WildlifeTableText, NamesEveryProblem) {
    const auto valid = nlohmann::json::parse(TableText());
    WildlifeTable table;
    std::vector<std::string> errors;
    ASSERT_TRUE(ParseWildlifeTable(valid.dump(), table, errors)) << Joined(errors);
    EXPECT_EQ(table.species.size(), valid["species"].size());

    const auto refuses = [&](auto change, const std::string& where, const std::string& what) {
        auto broken = valid;
        change(broken);
        errors.clear();
        EXPECT_FALSE(ParseWildlifeTable(broken.dump(), table, errors)) << what;
        EXPECT_TRUE(table.models.empty());
        EXPECT_NE(Joined(errors).find(where), std::string::npos) << Joined(errors);
        EXPECT_NE(Joined(errors).find(what), std::string::npos) << Joined(errors);
    };
    const std::string heron = "species 'dusk_heron'";
    refuses([](auto& t) { t["schema"] = "v0"; }, "file", "'schema'");
    refuses([](auto& t) { t.erase("models"); }, "file", "'models'");
    refuses([](auto& t) { t["models"]["grovestrider"].erase("walk_clip"); },
            "model 'grovestrider'",
            "'walk_clip'");
    refuses([](auto& t) { t["models"]["grovestrider"]["mesh"] = "data/../x"; },
            "model 'grovestrider'",
            "'mesh'");
    refuses([](auto& t) { t["species"]["dusk_heron"]["model"] = "none"; }, heron, "'model'");
    refuses([](auto& t) { t["species"]["dusk_heron"]["scale"] = {1, 0, 1}; }, heron, "'scale'");
    refuses([](auto& t) { t["species"]["dusk_heron"].erase("tint"); }, heron, "'tint'");
    refuses([](auto& t) { t["species"]["dusk_heron"]["gait_speed"] = 0; }, heron, "'gait_speed'");
    refuses([](auto& t) { t["species"]["dusk_heron"].erase("coat"); }, heron, "'coat'");
    refuses([](auto& t) { t["species"]["dusk_heron"]["coat"] = "scales"; }, heron, "'coat'");
    refuses([](auto& t) { t["species"]["dusk_heron"]["colour"] = 1; }, heron, "'colour'");
    errors.clear();
    EXPECT_FALSE(ParseWildlifeTable("{", table, errors));
    EXPECT_NE(Joined(errors).find("not valid JSON"), std::string::npos);
}

TEST(WildlifeNormalPlay, IsPopulatedWithoutAnyTimelapse) {
    EXPECT_TRUE(WantsAmbientWildlife({}));
    EXPECT_TRUE(WantsAmbientWildlife({.timelapse_frames = 8, .timelapse_living = true}));
    EXPECT_FALSE(WantsAmbientWildlife({.timelapse_frames = 8}));
    EXPECT_FALSE(WantsAmbientWildlife({.scenario = true}));
    EXPECT_FALSE(WantsAmbientWildlife({.timelapse_creatures = true}));
    EXPECT_TRUE(WantsAmbientWildlife(
        {.timelapse_creatures = true, .regional_wildlife = true, .timelapse_frames = 8}));
    EXPECT_FALSE(WantsAmbientWildlife({.regional_wildlife = true, .timelapse_frames = 8}));
}

TEST_F(WildlifePresentation, AMissingEntryIsNamedAndStillDrawn) {
    auto text = nlohmann::json::parse(TableText());
    text["species"].erase("tide_grazer");
    text["species"]["dusk_heron"]["joints"]["wing"] = {{"scale", {1, 1, 1}}};
    const TableRoot root(text.dump());
    WildlifeLibrary partial;
    std::vector<std::string> errors;
    EXPECT_TRUE(LoadWildlife(root.Path(), species, partial, errors));
    EXPECT_NE(Joined(errors).find("species 'tide_grazer' has no entry"), std::string::npos);
    EXPECT_NE(Joined(errors).find("no joint 'wing'"), std::string::npos);
    EXPECT_EQ(errors.size(), 2u);
    const auto& kind = *species.FindByName("tide_grazer");
    const auto* look = partial.Find(kind.species_id());
    ASSERT_NE(look, nullptr);
    EXPECT_FLOAT_EQ(look->tint.b, kind.base_color[2]);
}

TEST_F(WildlifePresentation, TheTableDecidesTheCoatWhateverTheSpeciesIsCalled) {
    auto text = nlohmann::json::parse(TableText());
    text["species"]["dusk_heron"]["coat"] = "none";
    text["species"]["ember_skink"]["coat"] = "fur";
    const TableRoot root(text.dump());
    WildlifeLibrary changed;
    std::vector<std::string> errors;
    ASSERT_TRUE(LoadWildlife(root.Path(), species, changed, errors)) << Joined(errors);
    const auto strength = [&](const WildlifeLibrary& from, const char* id) {
        const auto entity = registry.create();
        AttachWildlifeModel(registry, entity, *species.FindByName(id), from, 0.0f);
        return registry.get<C::SkinnedMeshComponent>(entity).coatStrength;
    };
    EXPECT_GT(strength(library, "dusk_heron"), 0.0f);
    EXPECT_EQ(strength(changed, "dusk_heron"), 0.0f);
    EXPECT_EQ(strength(library, "ember_skink"), 0.0f);
    EXPECT_GT(strength(changed, "ember_skink"), 0.0f);
    EXPECT_GT(WildlifeCoat(root.Path(), "ember_skink").strength, 0.0f);
    EXPECT_EQ(WildlifeCoat(root.Path(), "unknown").strength, 0.0f);
}

// `registry` is the visited world here. Its animals are drawn from copies in `scene`.
TEST_F(WildlifePresentation, AVisitedWorldKeepsItsAnimalsAndShowsCopies) {
    entt::registry scene;
    VisitedAnimals visited;
    const auto animal = AddCreature();
    const auto draw = [&] {
        UpdateVisitedWildlife(visited, scene, registry, &species, library, kFrame, Vec3(0.0f));
    };
    draw();
    ASSERT_EQ(visited.copies.size(), 1u);
    auto shown = scene.view<C::SkinnedMeshComponent, C::TransformComponent>();
    ASSERT_NE(shown.begin(), shown.end());
    const auto copy = *shown.begin();
    EXPECT_EQ(scene.get<C::TransformComponent>(copy).position, Vec3(4.0f, 2.0f, 6.0f));

    registry.get<C::TransformComponent>(animal).position = Vec3(5.0f, 2.0f, 6.0f);
    draw();
    EXPECT_EQ(scene.get<C::TransformComponent>(copy).position, Vec3(5.0f, 2.0f, 6.0f));

    registry.emplace<C::CreatureCoarseComponent>(animal).tier = C::CreatureTier::Coarse;
    draw();
    EXPECT_FALSE(scene.all_of<C::SkinnedMeshComponent>(copy)) << "too far away to be drawn";
    registry.remove<C::CreatureCoarseComponent>(animal);
    draw();
    EXPECT_TRUE(scene.all_of<C::SkinnedMeshComponent>(copy));

    // The world got nothing from being drawn.
    EXPECT_TRUE(registry.view<C::SkinnedMeshComponent>().empty());
    EXPECT_TRUE(registry.view<AnimationPlayerComponent>().empty());
    EXPECT_TRUE(registry.view<C::CreatureRegionComponent>().empty());
    EXPECT_EQ(registry.view<C::CreatureComponent>().size(), 1u);

    registry.destroy(animal);
    draw();
    EXPECT_EQ(visited.copies.size(), 0u);
    EXPECT_FALSE(scene.valid(copy));
}

TEST_F(WildlifePresentation, AVisitedHunterShowsAndSoundsItsWarningUntilItLetsGo) {
    entt::registry scene;
    VisitedAnimals visited;
    const auto hunter = AddCreature();
    registry.get<C::CreatureComponent>(hunter).species_id =
        species.FindByName("gloomstalker")->species_id();
    registry.emplace<C::CreatureThreatComponent>(hunter).aim_x_mm = 1000;
    const auto draw = [&] {
        UpdateVisitedWildlife(visited, scene, registry, &species, library, kFrame, Vec3(0.0f));
        return AnimalsHeard(scene, species, library, Vec3(0.0f));
    };
    const auto heard = draw();
    ASSERT_EQ(heard.size(), 1u);
    EXPECT_EQ(heard.front().doing, Audio::AnimalDoing::Threatening);
    const auto copy = visited.copies.at(hunter);
    ASSERT_TRUE(scene.all_of<WildlifeMotion>(copy));
    EXPECT_GT(scene.get<WildlifeMotion>(copy).threat, 0.0f);
    registry.get<C::CreatureThreatComponent>(hunter).stage = C::CreatureThreatStage::WindUp;
    draw();
    ASSERT_TRUE(scene.all_of<C::CreatureThreatComponent>(copy));
    EXPECT_EQ(scene.get<C::CreatureThreatComponent>(copy).stage, C::CreatureThreatStage::WindUp);
    registry.remove<C::CreatureThreatComponent>(hunter);
    const auto quiet = draw();
    ASSERT_EQ(quiet.size(), 1u);
    EXPECT_NE(quiet.front().doing, Audio::AnimalDoing::Threatening);
    EXPECT_FALSE(scene.all_of<C::CreatureThreatComponent>(copy));
}

TEST_F(WildlifePresentation, ARepeatWarningAfterRecoveryGrowlsAgain) {
    entt::registry scene;
    VisitedAnimals visited;
    Audio::AnimalSounds sounds;
    const auto hunter = AddCreature();
    registry.get<C::CreatureComponent>(hunter).species_id =
        species.FindByName("gloomstalker")->species_id();
    const std::string call = "creature_gloomstalker_call";
    const auto step = [&] {
        UpdateVisitedWildlife(visited, scene, registry, &species, library, kFrame, Vec3(0.0f));
        const auto heard = AnimalsHeard(scene, species, library, Vec3(0.0f));
        return std::pair{heard, sounds.Frame(heard, Vec3(0.0f), kFrame)};
    };

    // Baseline calm frame.
    const auto [calm_heard, calm_audio] = step();
    ASSERT_EQ(calm_heard.size(), 1u);
    EXPECT_FALSE(calm_heard.front().warning_tick.has_value());
    EXPECT_TRUE(calm_audio.sounds.empty());

    // First warning at tick 10: growls once.
    auto& threat = registry.emplace<C::CreatureThreatComponent>(hunter);
    threat.stage = C::CreatureThreatStage::Warn;
    threat.since = 10;
    threat.aim_x_mm = 1000;
    const auto [warn1_heard, warn1_audio] = step();
    ASSERT_EQ(warn1_heard.size(), 1u);
    EXPECT_EQ(warn1_heard.front().doing, Audio::AnimalDoing::Threatening);
    EXPECT_EQ(warn1_heard.front().warning_tick, std::optional<std::uint64_t>{10});
    ASSERT_EQ(warn1_audio.sounds.size(), 1u);
    EXPECT_EQ(warn1_audio.sounds.front().event, call);
    EXPECT_EQ(warn1_audio.silenced, std::vector<std::string>{call});

    // Repeated frame in the same warning: no duplicate growl.
    EXPECT_TRUE(step().second.sounds.empty());

    // Close, wind-up and recover keep Threatening without a new warning tick or extra growl.
    for (const auto [stage, since] :
         std::array<std::pair<C::CreatureThreatStage, std::uint64_t>, 3>{
             {{C::CreatureThreatStage::Close, 70},
              {C::CreatureThreatStage::WindUp, 85},
              {C::CreatureThreatStage::Recover, 100}}}) {
        threat.stage = stage;
        threat.since = since;
        const auto [heard, audio] = step();
        ASSERT_EQ(heard.size(), 1u);
        EXPECT_EQ(heard.front().doing, Audio::AnimalDoing::Threatening);
        EXPECT_FALSE(heard.front().warning_tick.has_value());
        EXPECT_TRUE(audio.sounds.empty());
        EXPECT_EQ(audio.silenced, std::vector<std::string>{call});
    }

    // Second warning after recovery at tick 145: growls once again.
    threat.stage = C::CreatureThreatStage::Warn;
    threat.since = 145;
    const auto [warn2_heard, warn2_audio] = step();
    ASSERT_EQ(warn2_heard.size(), 1u);
    EXPECT_EQ(warn2_heard.front().doing, Audio::AnimalDoing::Threatening);
    EXPECT_EQ(warn2_heard.front().warning_tick, std::optional<std::uint64_t>{145});
    ASSERT_EQ(warn2_audio.sounds.size(), 1u);
    EXPECT_EQ(warn2_audio.sounds.front().event, call);
    EXPECT_EQ(warn2_audio.silenced, std::vector<std::string>{call});

    EXPECT_TRUE(step().second.sounds.empty());

    // Leaving ends Threatening and clears ambient suppression.
    threat.stage = C::CreatureThreatStage::Leave;
    threat.since = 205;
    const auto [leave_heard, leave_audio] = step();
    ASSERT_EQ(leave_heard.size(), 1u);
    EXPECT_NE(leave_heard.front().doing, Audio::AnimalDoing::Threatening);
    EXPECT_FALSE(leave_heard.front().warning_tick.has_value());
    EXPECT_TRUE(leave_audio.sounds.empty());
    EXPECT_TRUE(leave_audio.silenced.empty());
}

TEST_F(WildlifePresentation, VisitorsSeeTheSameBuildAndTheCarcassKeepsIt) {
    namespace A = luminumbra::ai;
    const auto& growth = Plain().growth;
    if (!growth)
        FAIL() << "Expected a growth profile";
    const auto& profile = *growth;
    entt::registry scene;
    VisitedAnimals shown;
    const auto animal = AddDressed();
    auto& life = registry.emplace<C::MortalComponent>(animal);
    life.lifespan_ticks = 10000;
    const auto draw = [&] {
        UpdateWildlifePresentation(registry, kFrame);
        UpdateVisitedWildlife(shown, scene, registry, &species, library, kFrame, Vec3(0));
        const auto copy = shown.copies.at(animal);
        const auto& guest = scene.get<WildlifeMotion>(copy);
        const auto& local = registry.get<WildlifeMotion>(animal);
        EXPECT_EQ(guest.stage, local.stage);
        EXPECT_EQ(guest.build, local.build);
        EXPECT_EQ(guest.stage, profile.Stage(life.age_ticks, life.lifespan_ticks));
        EXPECT_EQ(guest.build, profile.At(life.age_ticks, life.lifespan_ticks));
    };
    for (auto age : {0u, 1500u, 4000u, 9500u}) {
        life.age_ticks = age;
        draw();
    }
    life.dead = 1;
    for (int frame = 0; frame < 60; ++frame)
        draw();
    EXPECT_EQ(registry.get<WildlifeMotion>(animal).stage, A::LifeStage::Old);
    EXPECT_EQ(registry.get<WildlifeMotion>(animal).build, profile.old);
}

TEST_F(WildlifePresentation, GaitAndCallChangeWithTheSameWalkingAnimal) {
    const auto& growth = Plain().growth;
    if (!growth)
        FAIL() << "Expected a growth profile";
    const auto& profile = *growth;
    const auto animal = AddDressed();
    auto& life = registry.emplace<C::MortalComponent>(animal);
    life.lifespan_ticks = 10000;
    auto& motion = registry.get<WildlifeMotion>(animal);
    Walk(animal, Vec2(1.3f, 0.0f), 120);
    ASSERT_TRUE(motion.walking);
    const auto stride = [&](unsigned age) {
        life.age_ticks = age;
        motion.walk_time = 0;
        Walk(animal, Vec2(1.3f, 0.0f), 2);
        const auto build = profile.At(age, life.lifespan_ticks);
        const auto heard = AnimalsHeard(registry, species, library, Vec3(0.0f));
        EXPECT_EQ(heard.size(), 1u);
        if (!heard.empty()) {
            EXPECT_FLOAT_EQ(heard.front().voice, build.voice * 0.001f);
        }
        const auto& mesh = registry.get<C::SkinnedMeshComponent>(animal);
        EXPECT_NEAR(glm::length(Vec3(mesh.drawOffset[1])), build.size * 0.001f, 1e-5f);
        EXPECT_FALSE(registry.get<AnimationPlayerComponent>(animal).palette.empty());
        return motion.walk_time;
    };
    const auto young = stride(0);
    const auto adult = stride(4000);
    const auto old = stride(9500);
    EXPECT_GT(young, adult);
    EXPECT_GT(adult, old);
    EXPECT_GT(old, 0.0);
}

TEST_F(WildlifePresentation, DustFollowsOneWalkerAndRetiresWithItsParent) {
    namespace R = Luminumbra::Rendering;
    R::EffectAnchorSet anchors;
    const auto animal = AddDressed();
    registry.emplace<C::CreatureRegionComponent>(animal).persistent_id = 42;
    const auto offer = [&] {
        OfferWildlifeDust(registry, Vec3(0.0f), anchors);
        return anchors.select(Vec3(0.0f));
    };
    EXPECT_TRUE(offer().empty());
    Walk(animal, Vec2(1.5f, 0.0f), 30);
    const auto live = offer();
    ASSERT_EQ(live.size(), 1u);
    EXPECT_EQ(live.front().parent, 42u);
    EXPECT_EQ(live.front().source, R::EffectSource::Wildlife);
    EXPECT_EQ(live.front().position, registry.get<WildlifeMotion>(animal).drawn_position);
    registry.get<C::CreatureComponent>(animal).eaten = true;
    EXPECT_TRUE(offer().empty());
}

TEST_F(WildlifePresentation, AVisitedWorldWithoutSpeciesOrModelsShowsNoAnimals) {
    entt::registry scene;
    VisitedAnimals visited;
    AddCreature();
    UpdateVisitedWildlife(visited, scene, registry, nullptr, library, kFrame, Vec3(0.0f));
    UpdateVisitedWildlife(
        visited, scene, registry, &species, WildlifeLibrary{}, kFrame, Vec3(0.0f));
    EXPECT_EQ(visited.copies.size(), 0u);
    EXPECT_TRUE(scene.view<C::CreatureComponent>().empty());
}

// The host's world has no ants, so a visitor's own colony walks and lays the trails.
TEST(VisitedAnts, SubmergedNestRefusesTheWholeColonyAtItsActualCell) {
    const AntGround ground{16, 2.0f, -4.0f, -4.0f};
    for (const float level : {0.0f, 1.0f, 2.0f}) {
        entt::registry registry;
        SpawnAntColony(registry, ground, Vec3(0.0f), {}, [level](float x, float z) {
            EXPECT_EQ(x, 0.0f);
            EXPECT_EQ(z, 12.0f);
            return 1.0f > level;
        });
        EXPECT_EQ(registry.view<C::ForagerComponent>().size(), level < 1 ? 24u : 0u);
        EXPECT_EQ(registry.view<C::FoodSourceComponent>().size(), level < 1 ? 2u : 0u);
    }
}

TEST(VisitedAnts, ForageAroundTheSpawnOfTheVisitedWorld) {
    const Vec3 spawn(1200.4f, 30.0f, -845.7f);
    const auto deliveries = [](const VisitedAnts& ants) {
        std::uint32_t total = 0;
        for (const auto [entity, ant] : ants.registry().view<const C::ForagerComponent>().each())
            total += ant.deliveries;
        return total;
    };
    VisitedAnts ants;
    VisitedAnts other;
    EXPECT_FALSE(ants.settled());
    for (std::uint64_t tick = 500; tick <= 800; ++tick) {
        ants.Follow(tick, spawn, spawn, {}, {});
        other.Follow(tick, spawn, spawn, {}, {});
    }
    ASSERT_TRUE(ants.settled());
    EXPECT_EQ(ants.registry().view<const C::ForagerComponent>().size(), 24u);
    EXPECT_GT(deliveries(ants), 0u);
    EXPECT_EQ(deliveries(ants), deliveries(other));
    for (const auto [entity, ant] : ants.registry().view<const C::ForagerComponent>().each()) {
        const Vec2 nest = ants.ground().World(ant.home_x, ant.home_z);
        EXPECT_NEAR(nest.x, spawn.x, 1.0f);
        EXPECT_NEAR(nest.y, spawn.z + 6.0f, 1.0f);
    }

    Luminumbra::Rendering::ScentFieldRenderMirror mirror;
    EXPECT_GT(ShowScentTrails(mirror, ants.field(), ants.ground()), 0.0f);
    EXPECT_TRUE(mirror.valid);
    EXPECT_TRUE(mirror.any_scent);
    EXPECT_EQ(mirror.origin_x, ants.ground().origin_x);

    // Nobody sees them from far away, so they wait, and do not hurry when somebody returns.
    const auto before = deliveries(ants);
    ants.Follow(100000, spawn, spawn + Vec3(500.0f, 0.0f, 0.0f), {}, {});
    EXPECT_EQ(deliveries(ants), before);

    ants.Leave();
    EXPECT_FALSE(ants.settled());
    EXPECT_TRUE(ants.registry().view<const C::ForagerComponent>().empty());
}

TEST_F(WildlifePresentation, AMissingModelFileLeavesTheLibraryEmpty) {
    auto text = nlohmann::json::parse(TableText());
    text["models"]["grovestrider"]["walk_clip"] = "data/models/creatures/missing.lanim";
    const TableRoot root(text.dump());
    std::vector<std::string> errors;
    EXPECT_FALSE(LoadWildlife(root.Path(), species, library, errors));
    EXPECT_TRUE(library.empty());
    EXPECT_NE(Joined(errors).find("missing.lanim"), std::string::npos);
    errors.clear();
    EXPECT_FALSE(LoadWildlife(SourceRoot() / "no-such-root", species, library, errors));
    EXPECT_NE(Joined(errors).find(kWildlifeTablePath), std::string::npos);
}

TEST_F(WildlifePresentation, AnimalsLiveWithoutTheirModels) {
    const WildlifeLibrary none;
    const auto entity = AddCreature();
    AttachWildlifeModel(registry, entity, Plain(), none, 0.0f);
    registry.emplace<luminumbra::ai::ReproductionBorn>(AddCreature());
    EXPECT_EQ(DressNewbornWildlife(registry, species, none), 0u);
    registry.emplace<C::CreatureRegionComponent>(AddCreature());
    std::size_t cursor = 0;
    DressRegionalWildlife(registry, species, none, cursor);
    UpdateWildlifePresentation(registry, kFrame);
    EXPECT_EQ(registry.view<C::CreatureComponent>().size(), 3u);
    EXPECT_TRUE(registry.view<C::SkinnedMeshComponent>().empty());
    EXPECT_TRUE(registry.view<WildlifeMotion>().empty());
}

TEST_F(WildlifePresentation, EverySpeciesStandsOnTheGroundWithItsOwnBuild) {
    WildlifeTable table;
    std::vector<std::string> errors;
    ASSERT_TRUE(ReadWildlifeTable(SourceRoot(), table, errors));
    for (const auto& model : table.models) {
        luminumbra::animation::SkinnedMeshAsset mesh;
        ASSERT_TRUE(luminumbra::animation::LoadSkinnedMeshAsset(
            (SourceRoot() / model.mesh).string(), mesh));
        EXPECT_LE(mesh.indices.size() / 3, luminumbra::animation::SkinTriangleCap("creature"))
            << model.id;
    }

    // Height, length and leg share of the drawn animal, from a joint-tracked corner.
    struct Build {
        std::string id;
        Vec3 size;
        Vec3 tint;
    };
    std::vector<Build> builds;
    for (const auto& kind : species.all()) {
        SCOPED_TRACE(kind.id);
        const auto entity = registry.create();
        registry.emplace<C::TransformComponent>(entity);
        AttachWildlifeModel(registry, entity, kind, library, 0.0f);
        UpdateWildlifePresentation(registry, kFrame);
        const auto& look = Look(kind.id.c_str());
        luminumbra::animation::SkinnedMeshAsset mesh;
        ASSERT_TRUE(
            luminumbra::animation::LoadSkinnedMeshAsset((SourceRoot() / look.mesh).string(), mesh));
        const auto& palette = registry.get<AnimationPlayerComponent>(entity).palette;
        Vec3 low(1e9f);
        Vec3 high(-1e9f);
        for (const auto& vertex : mesh.vertices) {
            const auto joint = static_cast<std::size_t>(vertex.joints[0]) * 16; // rigid boxes
            const Vec3 at = DrawnPoint(registry,
                                       entity,
                                       Vec3(glm::make_mat4(&palette[joint]) *
                                            glm::vec4(glm::make_vec3(vertex.pos), 1.0f)));
            low = glm::min(low, at);
            high = glm::max(high, at);
        }
        EXPECT_NEAR(low.y, 0.0f, 0.05f);
        builds.push_back({kind.id, high - low, look.tint});
        EXPECT_EQ(registry.get<C::SkinnedMeshComponent>(entity).textureSet, look.texture_set);
    }
    for (std::size_t a = 0; a < builds.size(); ++a)
        for (std::size_t b = a + 1; b < builds.size(); ++b) {
            const Vec3 ratio = glm::abs(glm::log(builds[a].size / builds[b].size));
            EXPECT_GT(std::max({ratio.x, ratio.y, ratio.z}), 0.15f)
                << builds[a].id << " and " << builds[b].id << " have the same build";
            EXPECT_GT(glm::distance(builds[a].tint, builds[b].tint), 0.08f)
                << builds[a].id << " and " << builds[b].id << " have the same colour";
        }
}

TEST_F(WildlifePresentation, AnAttachedModelKeepsItsRigAndClipsAcrossLibraryReplacement) {
    const auto entity = AddDressed();
    const auto& player = registry.get<AnimationPlayerComponent>(entity);
    std::weak_ptr<const luminumbra::animation::Skeleton> bound = player.skeleton_owner;
    library = WildlifeLibrary{};
    ASSERT_FALSE(bound.expired());
    EXPECT_EQ(UpdateWildlifePresentation(registry, kFrame), 1u);
    ASSERT_EQ(player.skeleton, bound.lock().get());
    EXPECT_FALSE(player.palette.empty());
    EXPECT_EQ(player.palette.size(), 16u * player.skeleton->joints.size());
    registry.destroy(entity);
    EXPECT_TRUE(bound.expired());
}

TEST_F(WildlifePresentation, PicksTheClipFromSpeedAndBlendsBetweenThem) {
    const auto entity = AddDressed();
    const auto& motion = registry.get<WildlifeMotion>(entity);
    Walk(entity, Vec2(0.0f), 30);
    EXPECT_FALSE(motion.walking);
    EXPECT_EQ(motion.walk_weight, 0.0f);

    float previous = 0.0f;
    float largest_step = 0.0f;
    Walk(entity, Vec2(1.3f, 0.0f), 90, [&] {
        largest_step = std::max(largest_step, std::abs(motion.walk_weight - previous));
        previous = motion.walk_weight;
    });
    EXPECT_TRUE(motion.walking);
    EXPECT_EQ(motion.walk_weight, 1.0f);
    EXPECT_LE(largest_step, kFrame / kClipBlendSeconds + 1e-4f);

    Walk(entity, Vec2(0.0f), 120);
    EXPECT_FALSE(motion.walking);
    EXPECT_EQ(motion.walk_weight, 0.0f);
}

TEST_F(WildlifePresentation, HoveringAtTheThresholdDoesNotFlickerBetweenClips) {
    const auto entity = AddDressed();
    const auto& motion = registry.get<WildlifeMotion>(entity);
    Walk(entity, Vec2(0.6f, 0.0f), 90);
    ASSERT_TRUE(motion.walking);
    int switches = 0;
    bool previous = motion.walking;
    for (int repeat = 0; repeat < 20; ++repeat) {
        const float speed = kWalkStartSpeed + (repeat % 2 == 0 ? 0.1f : -0.1f);
        Walk(entity, Vec2(speed, 0.0f), 30, [&] {
            switches += motion.walking != previous;
            previous = motion.walking;
        });
    }
    EXPECT_EQ(switches, 0);
}

TEST_F(WildlifePresentation, WalkingAnimatesTheLegsAndFacesThePath) {
    const auto entity = AddDressed();
    Walk(entity, Vec2(1.0f, 0.0f), 90);
    const auto before = registry.get<AnimationPlayerComponent>(entity).palette;
    ASSERT_EQ(before.size(), Look("grovestrider").rig->skeleton.joints.size() * 16);
    Walk(entity, Vec2(1.0f, 0.0f), 12);
    const auto& after = registry.get<AnimationPlayerComponent>(entity).palette;
    float moved = 0.0f;
    for (std::size_t value = 0; value < after.size(); ++value)
        moved = std::max(moved, std::abs(after[value] - before[value]));
    EXPECT_GT(moved, 0.05f);

    const Vec3 nose =
        DrawnPoint(registry, entity, Vec3(0, 0, 1)) - DrawnPoint(registry, entity, Vec3(0));
    EXPECT_NEAR(nose.x, 1.0f, 0.02f);
    EXPECT_NEAR(nose.z, 0.0f, 0.05f);
}

TEST_F(WildlifePresentation, PosesAtMostThirtyTwoAnimalsAndLeavesNoneBehind) {
    constexpr std::size_t kCount = 100;
    // The nearest are created last, so storage order cannot pass for distance.
    std::vector<entt::entity> herd;
    for (std::size_t i = 0; i < kCount; ++i) {
        herd.push_back(AddDressed());
        registry.get<C::TransformComponent>(herd.back()).position =
            Vec3(static_cast<float>(kCount - i) * 5.0f, 0.0f, 0.0f);
    }
    const auto age = [&](std::size_t i) {
        return registry.get<WildlifeMotion>(herd[i]).pose_age;
    };
    const std::size_t near = kDetailedWildlife - kRotatingWildlife;
    const std::size_t round = (kCount - near + kRotatingWildlife - 1) / kRotatingWildlife;
    for (std::size_t frame = 0; frame < 3 * round; ++frame) {
        EXPECT_EQ(UpdateWildlifePresentation(registry, kFrame), kDetailedWildlife);
        for (std::size_t i = kCount - near; i < kCount; ++i)
            EXPECT_EQ(age(i), 0u) << "frame " << frame;
        if (frame + 1 < round)
            continue;
        for (std::size_t i = 0; i < kCount; ++i) {
            EXPECT_LT(age(i), round) << i;
            EXPECT_FALSE(registry.get<AnimationPlayerComponent>(herd[i]).palette.empty()) << i;
        }
    }

    // Those that are not posed still move with the simulation.
    std::size_t resting = 0;
    while (age(resting) == 0u)
        ++resting;
    const float before = registry.get<WildlifeMotion>(herd[resting]).drawn_position.x;
    registry.get<C::TransformComponent>(herd[resting]).position.x += 0.5f;
    UpdateWildlifePresentation(registry, kFrame);
    EXPECT_GT(registry.get<WildlifeMotion>(herd[resting]).drawn_position.x, before);

    // The viewer decides who is near.
    UpdateWildlifePresentation(
        registry, kFrame, Vec3(static_cast<float>(kCount) * 5.0f, 0.0f, 0.0f));
    for (std::size_t i = 0; i < near; ++i)
        EXPECT_EQ(age(i), 0u) << i;
}

TEST_F(WildlifePresentation, EqualDistancesArePosedInAStableOrder) {
    std::vector<entt::entity> herd;
    for (std::size_t i = 0; i < 2 * kDetailedWildlife; ++i)
        herd.push_back(AddDressed()); // all in one place
    std::ranges::sort(herd);
    UpdateWildlifePresentation(registry, kFrame);
    for (std::size_t i = 0; i < herd.size(); ++i)
        EXPECT_EQ(registry.get<AnimationPlayerComponent>(herd[i]).palette.empty(),
                  i >= kDetailedWildlife)
            << i;
}

TEST_F(WildlifePresentation, EveryStepOfTheWalkIsReportedOnce) {
    const auto entity = AddDressed();
    const auto& feet = Look("grovestrider").feet;
    ASSERT_EQ(feet.size(), 4u);
    std::vector<WildlifeContact> contacts;
    std::vector<int> landed(feet.size());
    const auto run = [&](float speed, int frames) {
        auto& position = registry.get<C::TransformComponent>(entity).position;
        for (int frame = 0; frame < frames; ++frame) {
            position.x += speed * kFrame;
            UpdateWildlifePresentation(registry, kFrame, position, &contacts);
            for (const auto& contact : contacts) {
                EXPECT_EQ(contact.animal, entity);
                EXPECT_LT(glm::distance(contact.position, position), 1.5f);
                ++landed[static_cast<std::size_t>(contact.foot - feet.data())];
            }
        }
    };
    run(0.0f, 120);
    EXPECT_EQ(landed, std::vector<int>(4, 0)) << "standing makes no steps";

    run(1.0f, 60);
    std::ranges::fill(landed, 0);
    const auto& motion = registry.get<WildlifeMotion>(entity);
    const float duration = motion.look->rig->walk.duration;
    const float rate = std::clamp(1.0f / motion.look->gait_speed, 0.6f, 2.5f);
    run(1.0f, 600);
    for (const int count : landed)
        EXPECT_NEAR(static_cast<float>(count), 10.0f * rate / duration, 1.1f);

    UpdateWildlifePresentation(registry, 0.0f, Vec3(0.0f), &contacts);
    EXPECT_TRUE(contacts.empty()) << "a paused game makes no steps";
}

TEST_F(WildlifePresentation, FeetLandWhereTheClipPutsThemDown) {
    const auto& look = Look("grovestrider");
    const auto& rig = *look.rig;
    for (const auto& foot : look.feet) {
        // The sole hangs straight below its joint, which `rest` locates.
        const auto reach = [&](const std::string& joint, float phase) {
            std::vector<float> palette;
            luminumbra::animation::ComputeJointPalette(
                rig.skeleton,
                luminumbra::animation::SamplePose(
                    rig.skeleton, rig.walk, phase * rig.walk.duration),
                palette);
            const auto index = std::ranges::find(rig.skeleton.joints,
                                                 luminumbra::animation::HashJointName(joint),
                                                 &luminumbra::animation::SkeletonJoint::nameHash) -
                               rig.skeleton.joints.begin();
            return (glm::make_mat4(&palette[static_cast<std::size_t>(index) * 16]) *
                    glm::vec4(foot.rest, 1.0f))
                .z;
        };
        const std::string joint = std::string("leg_") + (foot.rest.z > 0.0f ? "f" : "b") +
                                  (foot.rest.x > 0.0f ? "l" : "r");
        ASSERT_EQ(foot.events.size(), 1u);
        const float landing = reach(joint, foot.events.front());
        for (float phase = 0.0f; phase < 1.0f; phase += 0.05f)
            EXPECT_LE(reach(joint, phase), landing + 1e-3f) << joint << " at " << phase;
    }
}

TEST_F(WildlifePresentation, EverySpeciesHasFeetAndABrokenGaitOnlySilencesIt) {
    for (const auto& kind : species.all())
        EXPECT_FALSE(library.Find(kind.species_id())->feet.empty()) << kind.id;

    const TableRoot root(TableText());
    const auto file = root.Path() / "data/models/creatures/grovestrider/grovestrider.gait.json";
    std::ifstream input(file);
    auto gait = nlohmann::json::parse(input);
    input.close();
    auto& rows = gait["species"];
    rows.erase("gloomstalker");
    rows["dusk_heron"] = {{"profile", "flight"}};
    rows["tide_grazer"]["feet"]["fin"] = {{"events", {0.0}}};
    rows["grovestrider"]["feet"]["leg_fl"]["events"] = {1.5};
    std::ofstream(file) << gait.dump();
    WildlifeLibrary partial;
    std::vector<std::string> errors;
    EXPECT_TRUE(LoadWildlife(root.Path(), species, partial, errors));
    EXPECT_EQ(errors.size(), 3u) << Joined(errors);
    for (const char* problem : {"'gloomstalker': has no gait", "no joint 'fin'", "foot 'leg_fl'"})
        EXPECT_NE(Joined(errors).find(problem), std::string::npos) << problem;
    EXPECT_TRUE(partial.Find(species.FindByName("dusk_heron")->species_id())->feet.empty());
    EXPECT_EQ(partial.Find(Plain().species_id())->feet.size(), 3u);
}

TEST_F(WildlifePresentation, EachAnimalHasOneSourceOfSteps) {
    using Luminumbra::Client::Audio::AnimalMovement;
    // A model without a gait, one that flies, one with feet, and an undrawn animal.
    const TableRoot root(TableText());
    const auto file = root.Path() / "data/models/creatures/grovestrider/grovestrider.gait.json";
    std::ifstream input(file);
    auto gait = nlohmann::json::parse(input);
    input.close();
    gait["species"].erase("gloomstalker");
    gait["species"]["dusk_heron"] = {{"profile", "flight"}};
    std::ofstream(file) << gait.dump();
    WildlifeLibrary partial;
    std::vector<std::string> errors;
    ASSERT_TRUE(LoadWildlife(root.Path(), species, partial, errors));

    const auto add = [&](const char* id, bool drawn) {
        const auto& kind = *species.FindByName(id);
        const auto entity = AddCreature();
        registry.get<C::CreatureComponent>(entity).species_id = kind.species_id();
        if (drawn)
            AttachWildlifeModel(registry, entity, kind, partial, 0.0f);
        return entity;
    };
    const std::map<entt::entity, AnimalMovement> expected{
        {add("gloomstalker", true), AnimalMovement::Derived},
        {add("dusk_heron", true), AnimalMovement::Wings},
        {add("grovestrider", true), AnimalMovement::DrawnFeet},
        {add("grovestrider", false), AnimalMovement::Derived}};

    std::map<entt::entity, int> contacts;
    std::map<entt::entity, std::size_t> derived;
    std::map<entt::entity, Luminumbra::Client::Audio::AnimalSounds> sounds;
    std::vector<WildlifeContact> landed;
    for (int frame = 0; frame < 300; ++frame) {
        for (const auto& [entity, movement] : expected)
            registry.get<C::TransformComponent>(entity).position.x += 1.5f * kFrame;
        UpdateWildlifePresentation(registry, kFrame, Vec3(0.0f), &landed);
        for (const auto& contact : landed)
            ++contacts[contact.animal];
        const auto heard = AnimalsHeard(registry, species, partial, Vec3(0.0f));
        ASSERT_EQ(heard.size(), expected.size());
        for (const auto& animal : heard) {
            const auto entity = static_cast<entt::entity>(animal.key - 1);
            EXPECT_EQ(animal.movement, expected.at(entity));
            EXPECT_GT(animal.hip_height_m, 0.0f);
            // One history each, to tell whose step it was.
            derived[entity] += sounds[entity].Frame({&animal, 1}, Vec3(0.0f), kFrame).steps.size();
        }
    }
    for (const auto& [entity, movement] : expected) {
        EXPECT_EQ(contacts[entity] > 0, movement == AnimalMovement::DrawnFeet);
        EXPECT_EQ(derived[entity] > 0u, movement == AnimalMovement::Derived);
    }

    registry.get<C::CreatureComponent>(expected.begin()->first).eaten = true;
    EXPECT_EQ(AnimalsHeard(registry, species, partial, Vec3(0.0f)).size(), expected.size() - 1);
    EXPECT_TRUE(AnimalsHeard(registry, species, partial, Vec3(500.0f, 0.0f, 0.0f)).empty());
}

TEST_F(WildlifePresentation, FlightWithoutAModelBeatsWingsAndLandsWithoutAnExtraStep) {
    using namespace Luminumbra::Client::Audio;
    const auto entity = AddCreature();
    WildlifeLibrary empty;
    auto& flight = registry.get_or_emplace<C::CreatureFlightComponent>(entity);
    auto& at = registry.get<C::TransformComponent>(entity).position;
    at = Vec3(0.0f);
    AnimalSounds history;
    const auto advance = [&] {
        const auto heard = AnimalsHeard(registry, species, empty, Vec3(0.0f));
        return history.Frame(heard, Vec3(0.0f), 0.1f);
    };
    EXPECT_TRUE(advance().sounds.empty());
    flight.mode = C::CreatureFlightMode::TakingOff;
    at.y += 3.1f;
    const auto up = advance();
    EXPECT_TRUE(up.steps.empty());
    ASSERT_EQ(up.sounds.size(), 1u);
    EXPECT_EQ(up.sounds.front().event, "creature_wingbeat");
    EXPECT_EQ(up.sounds.front().state.position, at);
    flight.mode = C::CreatureFlightMode::Grounded;
    at.y = 0.0f;
    const auto down = advance();
    EXPECT_TRUE(down.sounds.empty());
    EXPECT_TRUE(down.steps.empty());
}

TEST_F(WildlifePresentation, AnAnimalSoundsLikeDrinkingOnlyAtTheWater) {
    using Doing = Luminumbra::Client::Audio::AnimalDoing;
    const TableRoot root(TableText());
    WildlifeLibrary shown;
    std::vector<std::string> errors;
    ASSERT_TRUE(LoadWildlife(root.Path(), species, shown, errors));
    const auto entity = AddCreature();
    registry.get<C::CreatureComponent>(entity).species_id =
        species.FindByName("tide_grazer")->species_id();
    registry.get<C::CreatureComponent>(entity).last_action =
        static_cast<int>(luminumbra::ai::CreatureAction::Drink);
    auto& thirst = registry.get_or_emplace<C::ThirstComponent>(entity);
    thirst.drinking = 0;
    const auto doing = [&] {
        const auto heard = AnimalsHeard(registry, species, shown, Vec3(0.0f));
        return heard.size() == 1 ? heard[0].doing : Doing::Sleeping;
    };
    EXPECT_EQ(doing(), Doing::Quiet) << "still walking to the water";
    thirst.drinking = 1;
    EXPECT_EQ(doing(), Doing::Drinking);
}

TEST_F(WildlifePresentation, AnAnimalThatWarnsCrouchesTurnsToThePersonAndSoundsLikeIt) {
    using Doing = Luminumbra::Client::Audio::AnimalDoing;
    using Stage = C::CreatureThreatStage;
    const auto entity = AddDressed();
    Walk(entity, Vec2(0.0f), 30);
    const auto height = [&] {
        return registry.get<C::SkinnedMeshComponent>(entity).drawOffset[1][1];
    };
    const auto& motion = registry.get<WildlifeMotion>(entity);
    const float stands = height();
    registry.emplace<C::CreatureThreatComponent>(entity).aim_x_mm = 5000;
    Walk(entity, Vec2(0.0f), 120);
    EXPECT_GT(motion.threat, 0.4f);
    EXPECT_LT(height(), stands * 0.95f);
    // To +x, where the person is.
    const auto& offset = registry.get<C::SkinnedMeshComponent>(entity).drawOffset;
    const Vec3 forward = glm::normalize(Vec3(offset[2]));
    EXPECT_GT(std::abs(forward.x), 0.95f);
    const float warns = motion.threat;
    registry.get<C::CreatureThreatComponent>(entity).stage = Stage::WindUp;
    Walk(entity, Vec2(0.0f), 60);
    EXPECT_GE(motion.threat, warns);
    registry.remove<C::CreatureThreatComponent>(entity);
    Walk(entity, Vec2(0.0f), 120);
    EXPECT_EQ(motion.threat, 0.0f);
    EXPECT_NEAR(height(), stands, 1e-4f);

    const TableRoot root(TableText());
    WildlifeLibrary shown;
    std::vector<std::string> errors;
    ASSERT_TRUE(LoadWildlife(root.Path(), species, shown, errors));
    const auto hunter = AddCreature();
    registry.get<C::CreatureComponent>(hunter).species_id =
        species.FindByName("tide_grazer")->species_id();
    registry.get<C::TransformComponent>(hunter).position = Vec3(400.0f, 0.0f, 400.0f);
    const auto doing = [&] {
        const auto heard = AnimalsHeard(registry, species, shown, Vec3(400.0f, 0.0f, 400.0f));
        return heard.size() == 1 ? heard[0].doing : Doing::Sleeping;
    };
    EXPECT_EQ(doing(), Doing::Quiet);
    auto& threat = registry.emplace<C::CreatureThreatComponent>(hunter);
    EXPECT_EQ(doing(), Doing::Threatening);
    threat.stage = Stage::Leave;
    EXPECT_NE(doing(), Doing::Threatening);
}

TEST(WildlifeFootfalls, NameTheSoundAndDropTheDistant) {
    const WildlifeFoot hoof{.sound = "creature_grovestrider_footstep", .events = {0.0f}};
    const WildlifeFoot paw{.sound = std::string(kSurfaceSound), .events = {0.0f}};
    const std::vector<WildlifeContact> contacts{
        {entt::null, Vec3(1.0f, 0.0f, 0.0f), &hoof},
        {entt::null, Vec3(2.0f, 0.0f, 0.0f), &paw},
        {entt::null, Vec3(kAudibleFootfallDistance + 1.0f, 0.0f, 0.0f), &hoof}};
    const auto heard = HeardFootfalls(contacts, Vec3(0.0f), [](const Vec3& at) {
        return "at_" + std::to_string(static_cast<int>(at.x));
    });
    ASSERT_EQ(heard.size(), 2u);
    EXPECT_EQ(heard[0].event, "creature_grovestrider_footstep");
    EXPECT_EQ(heard[1].event, "at_2");
    EXPECT_EQ(heard[1].position, contacts[1].position);
}

TEST_F(WildlifePresentation, NeverWritesSimulationState) {
    const auto entity = AddDressed();
    auto& transform = registry.get<C::TransformComponent>(entity);
    transform.rotation = glm::angleAxis(0.7f, Vec3(0.0f, 1.0f, 0.0f));
    const auto rotation = transform.rotation;
    const auto scale = transform.scale;
    Vec3 expected = transform.position;
    for (int frame = 0; frame < 120; ++frame) {
        expected.x += 0.02f;
        transform.position = expected;
        UpdateWildlifePresentation(registry, kFrame);
        ASSERT_EQ(transform.position, expected);
        ASSERT_EQ(transform.rotation, rotation);
        ASSERT_EQ(transform.scale, scale);
    }
    // The tick-driven sampler skips a player without a clip, so it cannot fight the blend.
    EXPECT_EQ(registry.get<AnimationPlayerComponent>(entity).clip, nullptr);
}

TEST_F(WildlifePresentation, ATeleportIsNotAWalk) {
    const auto entity = AddDressed();
    Walk(entity, Vec2(0.0f), 10);
    registry.get<C::TransformComponent>(entity).position += Vec3(40.0f, 0.0f, 0.0f);
    UpdateWildlifePresentation(registry, kFrame);
    const auto& motion = registry.get<WildlifeMotion>(entity);
    EXPECT_FALSE(motion.walking);
    EXPECT_EQ(motion.drawn_position, registry.get<C::TransformComponent>(entity).position);
}

TEST_F(WildlifePresentation, PausingHoldsThePose) {
    const auto entity = AddDressed();
    Walk(entity, Vec2(1.0f, 0.0f), 60);
    const auto motion = registry.get<WildlifeMotion>(entity);
    for (int frame = 0; frame < 30; ++frame)
        UpdateWildlifePresentation(registry, 0.0f);
    const auto& held = registry.get<WildlifeMotion>(entity);
    EXPECT_EQ(held.walk_time, motion.walk_time);
    EXPECT_EQ(held.walk_weight, motion.walk_weight);
    EXPECT_EQ(held.yaw, motion.yaw);
}

TEST_F(WildlifePresentation, DressesOnlyLivingNewborns) {
    const auto newborn = AddCreature();
    registry.emplace<luminumbra::ai::ReproductionBorn>(newborn);
    const auto dead = AddCreature();
    registry.emplace<luminumbra::ai::ReproductionBorn>(dead);
    registry.emplace<C::MortalComponent>(dead).dead = 1;
    const auto other = AddCreature(); // a creature some other system owns
    EXPECT_EQ(DressNewbornWildlife(registry, species, library), 1u);
    ASSERT_TRUE((registry.all_of<C::SkinnedMeshComponent, WildlifeMotion>(newborn)));
    EXPECT_EQ(registry.get<C::SkinnedMeshComponent>(newborn).meshPath, Look("grovestrider").mesh);
    EXPECT_FALSE(registry.all_of<C::SkinnedMeshComponent>(dead));
    EXPECT_FALSE(registry.all_of<C::SkinnedMeshComponent>(other));
    EXPECT_EQ(DressNewbornWildlife(registry, species, library), 0u);
    UpdateWildlifePresentation(registry, kFrame);
    EXPECT_FALSE(registry.get<AnimationPlayerComponent>(newborn).palette.empty());
}

TEST_F(WildlifePresentation, RegionalModelsFollowPromotionAndDemotion) {
    const auto entity = AddCreature();
    registry.emplace<C::CreatureRegionComponent>(entity);
    registry.emplace<C::CreatureCoarseComponent>(entity).tier = C::CreatureTier::Coarse;
    const auto ambient = AddCreature();
    std::size_t cursor = 0;
    DressRegionalWildlife(registry, species, library, cursor);
    EXPECT_FALSE(registry.any_of<C::SkinnedMeshComponent>(entity));

    registry.get<C::CreatureCoarseComponent>(entity).tier = C::CreatureTier::Full;
    DressRegionalWildlife(registry, species, library, cursor);
    ASSERT_TRUE(registry.all_of<WildlifeMotion>(entity));
    EXPECT_FALSE(registry.any_of<C::SkinnedMeshComponent>(ambient));
    UpdateWildlifePresentation(registry, kFrame);
    EXPECT_FALSE(registry.get<AnimationPlayerComponent>(entity).palette.empty());

    registry.get<C::CreatureCoarseComponent>(entity).tier = C::CreatureTier::Coarse;
    DressRegionalWildlife(registry, species, library, cursor);
    EXPECT_FALSE((registry.any_of<WildlifeMotion, C::SkinnedMeshComponent>(entity)));
    EXPECT_FALSE(registry.any_of<AnimationPlayerComponent>(entity));
}

TEST_F(WildlifePresentation, ADistantNewbornIsNotDrawn) {
    const auto entity = AddCreature();
    registry.emplace<luminumbra::ai::ReproductionBorn>(entity);
    registry.emplace<C::CreatureCoarseComponent>(entity).tier = C::CreatureTier::Coarse;
    EXPECT_EQ(DressNewbornWildlife(registry, species, library), 0u);
    registry.get<C::CreatureCoarseComponent>(entity).tier = C::CreatureTier::Full;
    EXPECT_EQ(DressNewbornWildlife(registry, species, library), 1u);
}

TEST_F(WildlifePresentation, AFinishedRegionalCarcassStaysHidden) {
    const auto entity = AddCreature();
    registry.emplace<C::CreatureRegionComponent>(entity);
    registry.emplace<C::DecayComponent>(entity).fully_decomposed = true;
    std::size_t cursor = 0;
    DressRegionalWildlife(registry, species, library, cursor);
    EXPECT_FALSE(registry.any_of<C::SkinnedMeshComponent>(entity));
}

TEST_F(WildlifePresentation, RegionalDressingIsBoundedAndReachesEveryAnimal) {
    const std::size_t count = kRegionalDressBudget + 10;
    for (std::size_t i = 0; i < count; ++i)
        registry.emplace<C::CreatureRegionComponent>(AddCreature());
    std::size_t cursor = 0;
    DressRegionalWildlife(registry, species, library, cursor);
    EXPECT_EQ(registry.storage<WildlifeMotion>().size(), kRegionalDressBudget);
    DressRegionalWildlife(registry, species, library, cursor);
    EXPECT_EQ(registry.storage<WildlifeMotion>().size(), count);
}

TEST_F(WildlifePresentation, TheDeadLieDownSinkAndDisappear) {
    const auto entity = AddDressed();
    Walk(entity, Vec2(0.0f), 5);
    registry.emplace<C::MortalComponent>(entity).dead = 1;
    auto& decay = registry.emplace<C::DecayComponent>(entity);
    decay.decay_duration = 900;
    Walk(entity, Vec2(0.0f), 60);
    const Vec3 up =
        DrawnPoint(registry, entity, Vec3(0, 1, 0)) - DrawnPoint(registry, entity, Vec3(0));
    EXPECT_NEAR(up.y, 0.0f, 0.01f);
    const float lying = DrawnPoint(registry, entity, Vec3(0)).y;
    decay.decay_ticks = 900;
    UpdateWildlifePresentation(registry, kFrame);
    EXPECT_LT(DrawnPoint(registry, entity, Vec3(0)).y, lying - 0.5f);
    decay.fully_decomposed = true;
    UpdateWildlifePresentation(registry, kFrame);
    EXPECT_TRUE(registry.valid(entity));
    EXPECT_FALSE(registry.any_of<C::SkinnedMeshComponent>(entity));
    EXPECT_TRUE(registry.all_of<C::CreatureComponent>(entity));
}

TEST(AntTrail, AntsWalkSmoothlyBothWaysAndSpreadOut) {
    const Vec2 nest(0.0f);
    const Vec2 food(12.0f, 5.0f);
    constexpr std::size_t kCount = 24;
    for (std::size_t ant = 0; ant < kCount; ++ant) {
        bool out = false;
        bool back = false;
        auto previous = AntPoseAt(0.0, ant, kCount, nest, food);
        for (int frame = 1; frame < 60 * 60; ++frame) {
            const auto pose = AntPoseAt(frame / 60.0, ant, kCount, nest, food);
            ASSERT_LT(glm::distance(pose.position, previous.position), 0.03f) << ant;
            ASSERT_NEAR(glm::length(pose.heading), 1.0f, 1e-3f);
            (pose.laden ? back : out) = true;
            previous = pose;
        }
        EXPECT_TRUE(out && back);
        for (std::size_t other = 0; other < ant; ++other)
            EXPECT_GT(glm::distance(AntPoseAt(3.0, ant, kCount, nest, food).position,
                                    AntPoseAt(3.0, other, kCount, nest, food).position),
                      0.05f);
    }
    const auto still = AntPoseAt(1.0, 0, 1, nest, nest); // no food left
    EXPECT_TRUE(std::isfinite(still.position.x) && std::isfinite(still.heading.x));
}

TEST(AntTrail, MeshIsBoundedCulledAndLeavesTheColonyAlone) {
    entt::registry registry;
    for (int ant = 0; ant < 24; ++ant) {
        const auto entity = registry.create();
        auto& forager = registry.emplace<C::ForagerComponent>(entity);
        forager.home_x = forager.home_z = 10;
        forager.cell_x = 12;
        registry.emplace<C::TransformComponent>(entity).scale = Vec3(0.2f);
    }
    auto& food = registry.emplace<C::FoodSourceComponent>(registry.create());
    food.cell_x = 20;
    food.cell_z = 10;
    const auto to_world = [](int x, int z) {
        return Vec2(static_cast<float>(x), static_cast<float>(z));
    };
    const auto ground = [](Vec2) {
        return 3.0f;
    };
    const auto near = BuildAntMesh(registry, 5.0, Vec3(10, 4, 10), to_world, ground);
    ASSERT_FALSE(near.vertices.empty());
    EXPECT_LE(near.vertices.size(), 24u * 4u * 6u);
    EXPECT_EQ(near.indices.size() % 3, 0u);
    for (const auto index : near.indices)
        ASSERT_LT(index, near.vertices.size());
    for (const auto& vertex : near.vertices) {
        EXPECT_GE(vertex.pos.y, 3.0f);
        EXPECT_LT(vertex.pos.y, 3.5f);
    }
    EXPECT_TRUE(BuildAntMesh(registry, 5.0, Vec3(200, 4, 10), to_world, ground).vertices.empty());
    for (const auto entity : registry.view<C::ForagerComponent>()) {
        EXPECT_EQ(registry.get<C::ForagerComponent>(entity).cell_x, 12);
        EXPECT_EQ(registry.get<C::TransformComponent>(entity).position, Vec3(0.0f));
    }
}

namespace {
namespace anim = luminumbra::animation;
constexpr const char* kOwnSpecies = "dusk_heron";
constexpr std::array<const char*, 6> kOwnClips = {
    "fold", "unfold", "take_off", "fly", "glide", "land"};

// The table with an `own` entry for one species, with or without the flight clips.
nlohmann::json TableWithOwn(bool clips) {
    auto table = nlohmann::json::parse(TableText());
    nlohmann::json own = {{"mesh", "own.lmesh"},
                          {"idle_clip", "own.idle.lanim"},
                          {"walk_clip", "own.walk.lanim"},
                          {"albedo", "own_albedo.ltex"},
                          {"normal", "own_normal.ltex"},
                          {"gait", "own.gait.json"},
                          {"scale", {0.5, 0.5, 0.5}}};
    if (clips)
        for (const auto* name : kOwnClips)
            own["clips"][name] = std::string(name) + ".lanim";
    table["species"][kOwnSpecies]["own"] = own;
    return table;
}

// Installs the shipped grovestrider files as the finished model of kOwnSpecies. Every flight
// clip is the walk clip, so each plays something the idle clip does not.
void InstallOwnFiles(const std::filesystem::path& root, bool clips) {
    namespace fs = std::filesystem;
    const auto dir = root / kInstalledCreaturesDirectory / kOwnSpecies;
    fs::create_directories(dir);
    const auto models = SourceRoot() / "data/models/creatures/grovestrider";
    const auto textures = SourceRoot() / "data/textures/creatures/grovestrider";
    fs::copy_file(models / "grovestrider.lmesh", dir / "own.lmesh");
    fs::copy_file(models / "grovestrider.idle.lanim", dir / "own.idle.lanim");
    fs::copy_file(models / "grovestrider.walk.lanim", dir / "own.walk.lanim");
    fs::copy_file(models / "grovestrider.gait.json", dir / "own.gait.json");
    fs::copy_file(textures / "grovestrider_albedo_256.ltex", dir / "own_albedo.ltex");
    fs::copy_file(textures / "grovestrider_normal_256.ltex", dir / "own_normal.ltex");
    if (clips)
        for (const auto* name : kOwnClips)
            fs::copy_file(models / "grovestrider.walk.lanim", dir / (std::string(name) + ".lanim"));
}

struct OwnWorld {
    OwnWorld(bool installed, bool clips)
        : root(TableWithOwn(clips).dump()) {
        if (installed)
            InstallOwnFiles(root.Path(), clips);
        std::vector<std::string> unused;
        species.LoadFromDirectory(SourceRoot() / "data/common/creatures/species", unused);
        loaded = LoadWildlife(root.Path(), species, library, errors);
    }
    const WildlifeLook& Look(const char* id) const {
        return *library.Find(species.FindByName(id)->species_id());
    }
    TableRoot root;
    luminumbra::ai::CreatureSpeciesRegistry species;
    WildlifeLibrary library;
    std::vector<std::string> errors;
    bool loaded = false;
};

std::size_t SharedModelCount() {
    WildlifeTable table;
    std::vector<std::string> errors;
    EXPECT_TRUE(ParseWildlifeTable(TableText(), table, errors));
    return table.models.size();
}
} // namespace

TEST(WildlifeOwnText, NamesEveryProblem) {
    const auto refuses = [](auto change, const std::string& what) {
        auto table = TableWithOwn(true);
        change(table["species"][kOwnSpecies]["own"]);
        WildlifeTable parsed;
        std::vector<std::string> errors;
        EXPECT_FALSE(ParseWildlifeTable(table.dump(), parsed, errors)) << what;
        EXPECT_NE(Joined(errors).find("species 'dusk_heron' own"), std::string::npos)
            << Joined(errors);
        EXPECT_NE(Joined(errors).find(what), std::string::npos) << Joined(errors);
    };
    WildlifeTable parsed;
    std::vector<std::string> errors;
    ASSERT_TRUE(ParseWildlifeTable(TableWithOwn(true).dump(), parsed, errors)) << Joined(errors);
    const auto row =
        std::ranges::find(parsed.species, std::string(kOwnSpecies), &WildlifeSpecies::id);
    ASSERT_TRUE(row->own);
    EXPECT_EQ(Luminumbra::TestSupport::Value(row->own).clips.size(), 6u);
    EXPECT_EQ(Luminumbra::TestSupport::Value(row->own).scale, Vec3(0.5f));
    EXPECT_EQ(Luminumbra::TestSupport::Value(row->own).orm, "") << "a surface map is optional";
    auto surfaced = TableWithOwn(true);
    surfaced["species"][kOwnSpecies]["own"]["orm"] = "own_orm.ktx2";
    WildlifeTable with_orm;
    ASSERT_TRUE(ParseWildlifeTable(surfaced.dump(), with_orm, errors)) << Joined(errors);
    const auto mapped =
        std::ranges::find(with_orm.species, std::string(kOwnSpecies), &WildlifeSpecies::id);
    EXPECT_EQ(Luminumbra::TestSupport::Value(mapped->own).orm, "own_orm.ktx2");
    EXPECT_EQ(row->own_model, static_cast<std::size_t>(-1)) << "parsing installs nothing";

    refuses([](auto& own) { own["mesh"] = "../own.lmesh"; }, "'mesh' must be a file name");
    refuses([](auto& own) { own["mesh"] = "data/x.lmesh"; }, "'mesh' must be a file name");
    refuses([](auto& own) { own.erase("gait"); }, "'gait' must be a file name");
    refuses([](auto& own) { own["scale"] = {0.0, 1.0, 1.0}; }, "'scale'");
    refuses([](auto& own) { own["clips"]["swim"] = "swim.lanim"; }, "unknown clip 'swim'");
    refuses([](auto& own) { own["clips"]["fly"] = "a/b.lanim"; }, "'fly' must be a file name");
    refuses([](auto& own) { own["wings"] = 2; }, "unknown field 'wings'");
}

TEST(WildlifeOwnModels, AreOnlyUsedWhereTheirFilesAreInstalled) {
    const OwnWorld without(false, true);
    ASSERT_TRUE(without.loaded) << Joined(without.errors);
    EXPECT_TRUE(without.errors.empty()) << Joined(without.errors);
    const auto& shared = without.Look(kOwnSpecies);
    EXPECT_FALSE(shared.own_model);
    EXPECT_EQ(shared.scale, Vec3(0.5f, 0.95f, 0.55f)) << "the shared model keeps its build";
    EXPECT_FALSE(shared.proportions.empty());
    EXPECT_FALSE(shared.rig->flight.any());
    EXPECT_EQ(shared.texture_set, 0);

    const OwnWorld installed(true, true);
    ASSERT_TRUE(installed.loaded) << Joined(installed.errors);
    EXPECT_TRUE(installed.errors.empty()) << Joined(installed.errors);
    const auto& own = installed.Look(kOwnSpecies);
    EXPECT_TRUE(own.own_model);
    EXPECT_EQ(own.scale, Vec3(0.5f)) << "its own scale, not the shared model's";
    EXPECT_TRUE(own.proportions.empty()) << "the shared model's joints do not reshape it";
    EXPECT_EQ(own.texture_set, static_cast<std::int32_t>(SharedModelCount()));
    EXPECT_NE(own.rig, shared.rig);
    EXPECT_TRUE(own.rig->flight.any());
    EXPECT_GT(own.rig->flight.take_off.duration, 0.0f);
    EXPECT_EQ(installed.Look("grovestrider").texture_set, 0) << "other species are untouched";
    EXPECT_FALSE(installed.Look("grovestrider").own_model);

    WildlifeTable table;
    std::vector<std::string> errors;
    ASSERT_TRUE(ReadWildlifeTable(installed.root.Path(), table, errors));
    EXPECT_EQ(table.models.size(), SharedModelCount() + 1) << "the texture sets include it";
    EXPECT_TRUE(table.models.back().installed);
    errors.clear();
    ASSERT_TRUE(ReadWildlifeTable(without.root.Path(), table, errors));
    EXPECT_EQ(table.models.size(), SharedModelCount());
}

TEST(WildlifeOwnModels, AnUnusableFileOnlyCostsTheSpeciesItsOwnModel) {
    namespace fs = std::filesystem;
    {
        const OwnWorld broken(true, true);
        std::ofstream(broken.root.Path() / kInstalledCreaturesDirectory / kOwnSpecies / "own.lmesh",
                      std::ios::binary | std::ios::trunc)
            << "not a mesh";
        WildlifeLibrary library;
        std::vector<std::string> errors;
        ASSERT_TRUE(LoadWildlife(broken.root.Path(), broken.species, library, errors));
        EXPECT_NE(Joined(errors).find("own.lmesh"), std::string::npos) << Joined(errors);
        const auto& look = *library.Find(broken.species.FindByName(kOwnSpecies)->species_id());
        EXPECT_FALSE(look.own_model);
        EXPECT_EQ(look.scale, Vec3(0.5f, 0.95f, 0.55f));
        EXPECT_EQ(look.texture_set, 0);
        EXPECT_FALSE(look.rig->flight.any());
    }
    {
        const OwnWorld missing(true, true);
        fs::remove(missing.root.Path() / kInstalledCreaturesDirectory / kOwnSpecies /
                   "own.walk.lanim");
        WildlifeLibrary library;
        std::vector<std::string> errors;
        ASSERT_TRUE(LoadWildlife(missing.root.Path(), missing.species, library, errors));
        EXPECT_FALSE(library.Find(missing.species.FindByName(kOwnSpecies)->species_id())->own_model)
            << "a required file that is not there leaves the shared model";
    }
    {
        const OwnWorld loose(true, true);
        fs::remove(loose.root.Path() / kInstalledCreaturesDirectory / kOwnSpecies /
                   "take_off.lanim");
        WildlifeLibrary library;
        std::vector<std::string> errors;
        ASSERT_TRUE(LoadWildlife(loose.root.Path(), loose.species, library, errors));
        EXPECT_NE(Joined(errors).find("'take_off' is missing"), std::string::npos)
            << Joined(errors);
        const auto& look = *library.Find(loose.species.FindByName(kOwnSpecies)->species_id());
        EXPECT_TRUE(look.own_model) << "a missing optional clip is only left out";
        EXPECT_EQ(look.rig->flight.take_off.duration, 0.0f);
        EXPECT_GT(look.rig->flight.fly.duration, 0.0f);
    }
}

namespace {
using Mode = C::CreatureFlightMode;

FlightClips Clips(std::initializer_list<FlightClip> present) {
    FlightClips clips;
    for (const auto which : present) {
        switch (which) {
            case FlightClip::Fold:
                clips.fold.duration = 1.0f;
                break;
            case FlightClip::Unfold:
                clips.unfold.duration = 1.0f;
                break;
            case FlightClip::TakeOff:
                clips.take_off.duration = 1.0f;
                break;
            case FlightClip::Fly:
                clips.fly.duration = 1.0f;
                break;
            case FlightClip::Glide:
                clips.glide.duration = 1.0f;
                break;
            case FlightClip::Land:
                clips.land.duration = 1.0f;
                break;
            case FlightClip::None:
                break;
        }
    }
    return clips;
}

FlightClip RunFlight(FlightPlayback& playback, const FlightClips& clips, Mode mode, float seconds) {
    for (float t = 0.0f; t < seconds - 1e-4f; t += 0.25f)
        StepFlight(playback, clips, mode, 0.25f);
    return playback.clip;
}
} // namespace

TEST(WildlifeFlightClips, OpenTheWingsThenClimbThenFlyThenGlideThenLandThenFold) {
    const auto all = Clips({FlightClip::Fold,
                            FlightClip::Unfold,
                            FlightClip::TakeOff,
                            FlightClip::Fly,
                            FlightClip::Glide,
                            FlightClip::Land});
    FlightPlayback playback;
    EXPECT_EQ(RunFlight(playback, all, Mode::Grounded, 0.5f), FlightClip::None);
    EXPECT_EQ(RunFlight(playback, all, Mode::TakingOff, 0.25f), FlightClip::Unfold);
    EXPECT_EQ(RunFlight(playback, all, Mode::TakingOff, 0.5f), FlightClip::Unfold);
    EXPECT_EQ(RunFlight(playback, all, Mode::TakingOff, 0.5f), FlightClip::TakeOff)
        << "the unfold has run its second";
    EXPECT_EQ(RunFlight(playback, all, Mode::TakingOff, 3.0f), FlightClip::TakeOff);
    EXPECT_FLOAT_EQ(playback.time, 1.0f) << "the climb holds its last frame";
    EXPECT_EQ(RunFlight(playback, all, Mode::Flying, 2.5f), FlightClip::Fly);
    EXPECT_LT(playback.time, 1.0f) << "the flapping loops";
    EXPECT_EQ(RunFlight(playback, all, Mode::Circling, 0.25f), FlightClip::Glide);
    EXPECT_EQ(RunFlight(playback, all, Mode::Landing, 0.25f), FlightClip::Land);
    EXPECT_EQ(RunFlight(playback, all, Mode::Landing, 2.0f), FlightClip::Land);
    EXPECT_EQ(RunFlight(playback, all, Mode::Grounded, 0.25f), FlightClip::Fold);
    EXPECT_EQ(RunFlight(playback, all, Mode::Grounded, 1.0f), FlightClip::None)
        << "the wings are folded, back to idle and walk";
}

TEST(WildlifeFlightClips, FallBackToTheNearestClipTheSpeciesHas) {
    FlightPlayback playback;
    const auto flap = Clips({FlightClip::Fly});
    StepFlight(playback, flap, Mode::Grounded, 0.1f);
    EXPECT_EQ(RunFlight(playback, flap, Mode::TakingOff, 0.25f), FlightClip::Fly);
    EXPECT_EQ(RunFlight(playback, flap, Mode::Circling, 0.25f), FlightClip::Fly);
    EXPECT_EQ(RunFlight(playback, flap, Mode::Landing, 0.25f), FlightClip::Fly);
    EXPECT_EQ(RunFlight(playback, flap, Mode::Grounded, 0.25f), FlightClip::None)
        << "no fold, no wait";

    FlightPlayback sail;
    const auto glide = Clips({FlightClip::Glide, FlightClip::Land});
    StepFlight(sail, glide, Mode::Grounded, 0.1f);
    EXPECT_EQ(RunFlight(sail, glide, Mode::TakingOff, 0.25f), FlightClip::Glide);
    EXPECT_EQ(RunFlight(sail, glide, Mode::Flying, 0.25f), FlightClip::Glide);
    EXPECT_EQ(RunFlight(sail, glide, Mode::Landing, 0.25f), FlightClip::Land);
}

TEST(WildlifeFlightClips, ASpeciesWithoutFlightClipsStaysOnTheGroundClips) {
    FlightPlayback playback;
    const FlightClips none;
    for (const auto mode :
         {Mode::Grounded, Mode::TakingOff, Mode::Flying, Mode::Circling, Mode::Landing})
        EXPECT_EQ(RunFlight(playback, none, mode, 0.5f), FlightClip::None);
}

TEST(WildlifeFlightClips, SomethingAlreadyAloftStartsOnItsSteadyClipWithoutTheTransition) {
    const auto all = Clips({FlightClip::Fold,
                            FlightClip::Unfold,
                            FlightClip::TakeOff,
                            FlightClip::Fly,
                            FlightClip::Glide,
                            FlightClip::Land});
    FlightPlayback aloft;
    EXPECT_EQ(RunFlight(aloft, all, Mode::Flying, 0.25f), FlightClip::Fly);
    FlightPlayback coming_down;
    EXPECT_EQ(RunFlight(coming_down, all, Mode::Landing, 0.25f), FlightClip::Land);
    FlightPlayback grounded;
    EXPECT_EQ(RunFlight(grounded, all, Mode::Grounded, 0.25f), FlightClip::None)
        << "an animal first seen on the ground has its wings folded";
}

TEST(WildlifeFlightPresentation, TheDrawnPoseFollowsTheFlightMode) {
    const OwnWorld world(true, true);
    ASSERT_TRUE(world.loaded) << Joined(world.errors);
    entt::registry registry;
    const auto fly = [&](const char* name) {
        const auto entity = registry.create();
        registry.emplace<C::CreatureComponent>(entity).species_id =
            world.species.FindByName(name)->species_id();
        registry.emplace<C::TransformComponent>(entity).position = Vec3(4.0f, 2.0f, 6.0f);
        registry.emplace<C::CreatureFlightComponent>(entity);
        AttachWildlifeModel(registry, entity, *world.species.FindByName(name), world.library, 0.0f);
        return entity;
    };
    const auto own = fly(kOwnSpecies);
    const auto shared = fly("grovestrider");
    const auto set = [&](entt::entity entity, Mode mode) {
        auto& flight = registry.get<C::CreatureFlightComponent>(entity);
        flight.mode = mode;
        flight.heading_x = 0.0f;
        flight.heading_z = 1.0f;
    };
    const auto clip_of = [&](entt::entity entity) {
        return registry.get<WildlifeMotion>(entity).flight.clip;
    };
    const auto update = [&](int frames) {
        for (int i = 0; i < frames; ++i)
            UpdateWildlifePresentation(registry, kFrame);
    };

    update(2);
    EXPECT_EQ(clip_of(own), FlightClip::None);
    set(own, Mode::TakingOff);
    set(shared, Mode::TakingOff);
    update(2);
    EXPECT_EQ(clip_of(own), FlightClip::Unfold);
    set(own, Mode::Flying);
    set(shared, Mode::Flying);
    update(2);
    EXPECT_EQ(clip_of(own), FlightClip::Fly);
    EXPECT_EQ(clip_of(shared), FlightClip::None) << "the shared model has no flight clips";
    set(own, Mode::Circling);
    update(2);
    EXPECT_EQ(clip_of(own), FlightClip::Glide);
    set(own, Mode::Landing);
    update(2);
    EXPECT_EQ(clip_of(own), FlightClip::Land);
    set(own, Mode::Grounded);
    update(2);
    EXPECT_EQ(clip_of(own), FlightClip::Fold);

    // The pose in the air is the flight clip's, not the idle clip's.
    set(own, Mode::Flying);
    update(10);
    const auto& motion = registry.get<WildlifeMotion>(own);
    const auto& rig = *motion.look->rig;
    ASSERT_EQ(motion.flight.clip, FlightClip::Fly);
    std::vector<float> expected;
    anim::ComputeJointPalette(
        rig.skeleton, anim::SamplePose(rig.skeleton, rig.flight.fly, motion.flight.time), expected);
    std::vector<float> idle;
    anim::ComputeJointPalette(
        rig.skeleton,
        anim::SamplePose(rig.skeleton, rig.idle, static_cast<float>(motion.idle_time)),
        idle);
    const auto& palette = registry.get<anim::AnimationPlayerComponent>(own).palette;
    ASSERT_EQ(palette.size(), expected.size());
    for (std::size_t i = 0; i < palette.size(); ++i)
        EXPECT_NEAR(palette[i], expected[i], 1e-4f);
    EXPECT_NE(expected, idle);
}
