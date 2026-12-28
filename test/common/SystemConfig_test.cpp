//  SystemConfig substrate — contract tests derived from spec
// Acceptance Criteria ..005.
// These reference luminumbra::core::SystemConfig, which does not exist yet:
// the test keeps the generated schema and runtime registry aligned.
#include "../support/SystemConfigVariants.h"
#include "../support/UniqueTempPath.h"
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>

#include <array>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <limits>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <glm/ext/vector_float3.hpp>
#include <iomanip>

#include "luminumbra_client/rendering/FarWorldCaveSelection.h"
#include "luminumbra_client/rendering/FarWorldRenderer.h"
#include "luminumbra_client/rendering/FarWorldSelection.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/components/CreatureComponents.h"
#include "luminumbra_common/components/MortalComponents.h"
#include "luminumbra_common/core/FilesystemPath.h"
#include "luminumbra_common/core/FramePacing.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/core/SystemConfig.h"
#include "luminumbra_common/core/SystemConfigRegistry.gen.h"
#include "luminumbra_common/persistence/WorldPersistenceRoundtrip.h" // StableChecksum
#include "luminumbra_common/persistence/WorldSaveService.h"
#include "luminumbra_common/world/FarVolume.h"
#include "luminumbra_common/world/GameSession.h"

using luminumbra::core::SysKey;
using luminumbra::core::SysParam;
using luminumbra::core::SystemConfig;

namespace {

class RuntimeSystemConfig : public testing::Test {
protected:
    const std::filesystem::path& Directory() const {
        return directory;
    }
    const std::filesystem::path& Runtime() const {
        return runtime;
    }
    void SetUp() override {
        previous_cwd = std::filesystem::current_path();
        directory = Luminumbra::TestSupport::CreateUniqueTempDirectory("runtime-config-");
        runtime = directory / std::filesystem::path(u8"runtime-\u4e16\u754c-\u03a9");
        std::filesystem::create_directories(runtime / "data/common");
        const auto unrelated = directory / "launch";
        std::filesystem::create_directories(unrelated / "data/common");
        Write(unrelated / "data/common/systems.json",
              R"({"sim":{"erosion":{"enabled":false}},"user":{"video":{"fov":60}}})");
        std::filesystem::current_path(unrelated);
    }
    void TearDown() override {
        std::error_code error;
        std::filesystem::current_path(previous_cwd, error);
        std::filesystem::remove_all(directory, error);
    }
    static void Write(const std::filesystem::path& path, const std::string& bytes) {
        std::ofstream output(path, std::ios::binary | std::ios::trunc);
        output << bytes;
        ASSERT_TRUE(output.good());
    }

private:
    std::filesystem::path directory;
    std::filesystem::path runtime;
    std::filesystem::path previous_cwd;
};

TEST_F(RuntimeSystemConfig, OverlayReplacementFailurePreservesBytesAndRetryOverwrites) {
    const auto path = Directory() / "settings.json";
    auto config = SystemConfig::FromJsonString(R"({"user":{"video":{"fov":80}}})");
    ASSERT_TRUE(config.SaveUserOverlay(path));
    std::string before;
    {
        const std::ifstream input(path, std::ios::binary);
        std::ostringstream bytes;
        bytes << input.rdbuf();
        before = bytes.str();
    }
    config.user().fov = 100.0f;
    Luminumbra::Persistence::WorldSaveService::set_interrupt_before_region_replace_for_testing(
        true);
    const bool saved = config.SaveUserOverlay(path);
    Luminumbra::Persistence::WorldSaveService::set_interrupt_before_region_replace_for_testing(
        false);
    EXPECT_FALSE(saved);
    {
        const std::ifstream input(path, std::ios::binary);
        std::ostringstream bytes;
        bytes << input.rdbuf();
        EXPECT_EQ(bytes.str(), before);
    }
    for (const auto& entry : std::filesystem::directory_iterator(Directory()))
        EXPECT_EQ(
            Luminumbra::Filesystem::GenericUtf8PathString(entry.path().filename()).find(".tmp."),
            std::string::npos);
    ASSERT_TRUE(config.SaveUserOverlay(path));
    EXPECT_FLOAT_EQ(SystemConfig::LoadFromFile(path).user().fov, 100.0f);
    config.user().fov = 110.0f;
    ASSERT_TRUE(config.SaveUserOverlay(path));
    EXPECT_FLOAT_EQ(SystemConfig::LoadFromFile(path).user().fov, 110.0f);
}

TEST_F(RuntimeSystemConfig, GamePackageChangesOnlyWhatItNames) {
    Write(Runtime() / "data/common/systems.json",
          R"({"sim":{"erosion":{"enabled":false},
                     "plant_growth":{"enabled":true,"params":{"mutation_rate":0.25}}},
              "user":{"video":{"fov":80}}})");
    auto config = SystemConfig::LoadFromRuntimeRoot(Runtime());
    const auto engine_hash = config.ComputeConfigSubHash();
    const auto package = Directory() / "game.json";
    std::string error = "stale";

    Write(package, R"({"_comment":"nothing named","sim":{"_note":1}})");
    ASSERT_TRUE(config.ApplyGamePackage(package, error)) << error;
    EXPECT_TRUE(error.empty());
    EXPECT_EQ(config.ComputeConfigSubHash(), engine_hash);

    Write(package, R"({"sim":{"plant_growth":{"enabled":false}}})");
    ASSERT_TRUE(config.ApplyGamePackage(package, error)) << error;
    EXPECT_FALSE(config.enabled(SysKey::SimPlantGrowth));
    EXPECT_FALSE(config.enabled(SysKey::SimErosion));
    EXPECT_FLOAT_EQ(config.param(luminumbra::core::SysParam::PlantMutationRate, 0.0f), 0.25f);
    EXPECT_FLOAT_EQ(config.user().fov, 80.0f);
    EXPECT_NE(config.ComputeConfigSubHash(), engine_hash);
}

TEST_F(RuntimeSystemConfig, SessionRegistersTheGamePackageAsOneStep) {
    const auto package = Directory() / "game.json";
    std::string error;
    Luminumbra::world::GameSession session;
    const auto before = session.AppliedSystemConfig().ComputeConfigSubHash();
    ASSERT_TRUE(session.SetGamePackage({}, error)) << error;
    EXPECT_EQ(session.AppliedSystemConfig().ComputeConfigSubHash(), before);
    EXPECT_EQ(session.ContentRoots(), Luminumbra::world::WorldgenContentRoots{});

    const Luminumbra::world::WorldgenContentRoots roots{.structures = "mygame/buildings",
                                                        .species = "mygame/animals"};
    Write(package, R"({"sim":{"no_such_system":{"enabled":true}}})");
    EXPECT_FALSE(session.SetGamePackage({.config = package, .content_roots = roots}, error));
    EXPECT_FALSE(error.empty());
    EXPECT_EQ(session.AppliedSystemConfig().ComputeConfigSubHash(), before);
    EXPECT_EQ(session.ContentRoots(), Luminumbra::world::WorldgenContentRoots{});

    Write(package, R"({"sim":{"plant_growth":{"params":{"mutation_rate":0.25}}}})");
    ASSERT_TRUE(session.SetGamePackage({.config = package, .content_roots = roots}, error))
        << error;
    EXPECT_NE(session.AppliedSystemConfig().ComputeConfigSubHash(), before);
    EXPECT_EQ(session.ContentRoots(), roots);
    EXPECT_EQ(session.CaptureWorldPreparationOptions().content_roots, roots);
}

TEST_F(RuntimeSystemConfig, ComposedGameLayerReachesTheSessionAndOptOutsStayEffective) {
    const auto game = Runtime() / "data/common/game/systems.json";
    std::string error;
    Luminumbra::world::GameSession engine_only;
    ASSERT_TRUE(engine_only.RegisterComposedGame(Runtime(), nullptr, error)) << error;
    const auto engine_identity = engine_only.SystemConfigIdentity();
    EXPECT_EQ(engine_identity, Luminumbra::world::GameSession{}.SystemConfigIdentity());

    std::filesystem::create_directories(game.parent_path());
    Write(game, R"({"sim":{"thirst":{"params":{"seek_threshold":0.5}}}})");
    Luminumbra::world::GameSession composed;
    ASSERT_TRUE(composed.RegisterComposedGame(Runtime(), nullptr, error)) << error;
    EXPECT_NE(composed.SystemConfigIdentity(), engine_identity);
    EXPECT_FLOAT_EQ(composed.AppliedSystemConfig().param(SysParam::ThirstSeekThreshold, 0.0f),
                    0.5f);

    // An explicit configuration is complete: the game's layer does not go over it.
    const auto defaults = SystemConfig::Defaults();
    Luminumbra::world::GameSession explicit_config;
    ASSERT_TRUE(explicit_config.RegisterComposedGame(Runtime(), &defaults, error)) << error;
    EXPECT_EQ(explicit_config.SystemConfigIdentity(), engine_identity);

    // Turning the system off in the engine's file still selects the compiled tuning.
    Write(Runtime() / "data/common/systems.json", R"({"sim":{"thirst":{"enabled":false}}})");
    Luminumbra::world::GameSession opted_out;
    ASSERT_TRUE(opted_out.RegisterComposedGame(Runtime(), nullptr, error)) << error;
    EXPECT_EQ(opted_out.SystemConfigIdentity(), engine_identity);

    Write(game, R"({"sim":{"no_such_system":{}}})");
    Luminumbra::world::GameSession refused;
    EXPECT_FALSE(refused.RegisterComposedGame(Runtime(), nullptr, error));
    EXPECT_FALSE(error.empty());
}

TEST_F(RuntimeSystemConfig, InvalidGamePackageIsRefusedWithoutChanges) {
    auto config = SystemConfig::Defaults();
    const auto before = config.ComputeConfigSubHash();
    const auto package = Directory() / "game.json";
    std::string error;
    EXPECT_FALSE(config.ApplyGamePackage(Directory() / "absent.json", error));
    EXPECT_FALSE(error.empty());
    for (const char* text : {
             "",
             "[]",
             R"({"user":{"video":{"fov":60}}})",
             R"({"sim":[]})",
             R"({"sim":{"erosion":{"enabled":false},"no_such_system":{"enabled":true}}})",
             R"({"sim":{"erosion":{"enabled":false},"plant_growth":{"enabled":1}}})",
             R"({"sim":{"erosion":{"enabled":false},"plant_growth":{"params":{"typo":1}}}})",
             R"({"sim":{"erosion":{"enabled":false},
                        "plant_growth":{"params":{"mutation_rate":"high"}}}})",
         }) {
        SCOPED_TRACE(text);
        Write(package, text);
        error.clear();
        EXPECT_FALSE(config.ApplyGamePackage(package, error));
        EXPECT_FALSE(error.empty());
        EXPECT_EQ(config.ComputeConfigSubHash(), before);
        EXPECT_TRUE(config.enabled(SysKey::SimErosion));
    }
}

TEST_F(RuntimeSystemConfig, DefaultsAndUserOverlayComeFromRuntimeRoot) {
    Write(Runtime() / "data/common/systems.json",
          R"({"sim":{"plant_growth":{"enabled":false}},"user":{"video":{"fov":80}}})");
    const auto defaults = SystemConfig::LoadFromRuntimeRoot(Runtime());
    EXPECT_TRUE(defaults.enabled(SysKey::SimErosion));
    EXPECT_FALSE(defaults.enabled(SysKey::SimPlantGrowth));
    EXPECT_FLOAT_EQ(defaults.user().fov, 80.0f);

    const auto overlay = Directory() / "settings.json";
    Write(overlay, R"({"sim":{"plant_growth":{"enabled":true}},"user":{"video":{"fov":100}}})");
    const auto layered = SystemConfig::LoadFromRuntimeRoot(Runtime(), overlay);
    EXPECT_TRUE(layered.enabled(SysKey::SimErosion));
    EXPECT_FALSE(layered.enabled(SysKey::SimPlantGrowth));
    EXPECT_FLOAT_EQ(layered.user().fov, 100.0f);
}

TEST_F(RuntimeSystemConfig, NativePathsPreserveLayeringAndExplicitFailure) {
    const auto defaults = Runtime() / "data/common/systems.json";
    const auto overlay = Runtime() / std::filesystem::path(u8"settings-\u4e16\u754c.json");
    const auto explicit_path = Runtime() / std::filesystem::path(u8"override-\u03a9.json");
    Write(defaults, R"({"sim":{"plant_growth":{"enabled":false}},"user":{"video":{"fov":80}}})");
    Write(overlay, R"({"sim":{"plant_growth":{"enabled":true}},"user":{"video":{"fov":100}}})");
    Write(explicit_path, R"({"sim":{"erosion":{"enabled":false}},"user":{"video":{"fov":60}}})");
    EXPECT_FALSE(SystemConfig::LoadFromFile(defaults).enabled(SysKey::SimPlantGrowth));
    auto config = SystemConfig::LoadLayered(defaults, overlay);
    EXPECT_FALSE(config.enabled(SysKey::SimPlantGrowth));
    EXPECT_TRUE(config.enabled(SysKey::SimErosion));
    EXPECT_FLOAT_EQ(config.user().fov, 100.0f);
    EXPECT_EQ(config.ComputeConfigSubHash(),
              SystemConfig::LoadFromRuntimeRoot(Runtime(), overlay).ComputeConfigSubHash());
    std::string error;
    ASSERT_TRUE(SystemConfig::TryLoadFromFile(explicit_path, config, error)) << error;
    EXPECT_FALSE(config.enabled(SysKey::SimErosion));
    EXPECT_FLOAT_EQ(config.user().fov, 100.0f);
    const auto hash = config.ComputeConfigSubHash();
    for (const auto* invalid : {"", "{", "[]", "null", "{} trailing"}) {
        Write(explicit_path, invalid);
        EXPECT_FALSE(SystemConfig::TryLoadFromFile(explicit_path, config, error));
        EXPECT_EQ(config.ComputeConfigSubHash(), hash);
        EXPECT_FLOAT_EQ(config.user().fov, 100.0f);
    }
    std::filesystem::remove(explicit_path);
    EXPECT_FALSE(SystemConfig::TryLoadFromFile(explicit_path, config, error));
    EXPECT_EQ(config.ComputeConfigSubHash(), hash);
    ASSERT_TRUE(config.SaveUserOverlay(overlay));
    EXPECT_FLOAT_EQ(SystemConfig::LoadLayered(defaults, overlay).user().fov, 100.0f);
    std::filesystem::remove(overlay);
    EXPECT_TRUE(SystemConfig::LoadLayered(defaults, overlay)
                    .settings_load_report()
                    .needs_first_launch_detection);
    std::filesystem::create_directory(overlay);
    EXPECT_EQ(SystemConfig::LoadLayered(defaults, overlay).settings_load_report().state,
              luminumbra::core::SettingsLoadState::Recovery);
    const auto blocked_parent = Runtime() / std::filesystem::path(u8"blocked-\u4e16\u754c");
    Write(blocked_parent, "unchanged blocker bytes");
    EXPECT_FALSE(config.SaveUserOverlay(blocked_parent / "settings.json"));
    const std::ifstream blocker(blocked_parent, std::ios::binary);
    std::ostringstream blocker_bytes;
    blocker_bytes << blocker.rdbuf();
    EXPECT_EQ(blocker_bytes.str(), "unchanged blocker bytes");
}

TEST_F(RuntimeSystemConfig, UnavailableOrPartialRuntimeDefaultsNeverUseLaunchDirectory) {
    const auto file = Runtime() / "data/common/systems.json";
    const auto expect_defaults = [&] {
        const auto config = SystemConfig::LoadFromRuntimeRoot(Runtime());
        EXPECT_TRUE(config.enabled(SysKey::SimErosion));
        EXPECT_EQ(config.ComputeConfigSubHash(), SystemConfig::Defaults().ComputeConfigSubHash());
        EXPECT_FLOAT_EQ(config.user().fov, SystemConfig::Defaults().user().fov);
    };
    expect_defaults(); // Missing defaults.
    std::filesystem::create_directory(file);
    expect_defaults(); // A directory cannot supply a configuration document.
    std::filesystem::remove(file);
    for (const auto* bytes : {"", " ", "{\"sim\":"}) {
        Write(file, bytes);
        expect_defaults();
    }
}

constexpr const char* kSimulationGateNames[]{
#define SIM_GATE_Sim(NAME) NAME,
#define SIM_GATE_Render(NAME)
#define SIM_GATE_NAME(ENUM, SECTION, JSON_SECTION, NAME, RESIDENCY) SIM_GATE_##SECTION(NAME)
    LUMIN_CONFIG_KEY_TABLE(SIM_GATE_NAME)
#undef SIM_GATE_NAME
#undef SIM_GATE_Render
#undef SIM_GATE_Sim
};

TEST(SystemConfig, SimulationArtifactReportsEveryRegistryGate) {
    const auto gates = SystemConfig::Defaults().SimulationGates();
    std::size_t count = 0;
    for (const char* name : kSimulationGateNames) {
        SCOPED_TRACE(name);
        ++count;
        ASSERT_TRUE(gates.contains(name));
        EXPECT_TRUE(gates.at(name));
    }
    EXPECT_EQ(gates.size(), count);
}

TEST(SystemConfig, SimulationArtifactReportsEveryExplicitOptOut) {
    const auto gates = SystemConfig::Defaults().SimulationGates();
    for (const char* name : kSimulationGateNames) {
        SCOPED_TRACE(name);
        nlohmann::json document;
        document["sim"][name]["enabled"] = false;
        Luminumbra::world::GameSession session;
        session.ApplySystemConfig(SystemConfig::FromJsonString(document.dump()));
        const auto effective = session.EffectiveSimulationGates();
        EXPECT_EQ(effective.size(), gates.size());
        EXPECT_FALSE(effective.at(name));
    }
}

std::string ConfigIdentity(const SystemConfig& config) {
    Luminumbra::world::GameSession session;
    session.ApplySystemConfig(config);
    return session.SystemConfigIdentity();
}

TEST(SystemConfig, SimulationIdentityPinsShippingDefaults) {
    // Exact little-endian scalar serialization, independently computed with stdlib Python.
    // See docs/development/system-config-identity.md for the complete computation.
    EXPECT_EQ(Luminumbra::world::GameSession{}.LegacyRevision3SystemConfigIdentity(),
              "60ab3c242d54ce89");
    EXPECT_EQ(ConfigIdentity(SystemConfig::Defaults()), "bf6db63ff12b73ff");
    const auto path = std::filesystem::path(__FILE__).parent_path().parent_path().parent_path() /
                      "data/common/systems.json";
    ASSERT_TRUE(std::filesystem::exists(path));
    Luminumbra::world::GameSession legacy;
    legacy.ApplySystemConfig(SystemConfig::LoadFromFile(path));
    EXPECT_EQ(legacy.LegacyRevision3SystemConfigIdentity(), "60ab3c242d54ce89");
    EXPECT_EQ(ConfigIdentity(SystemConfig::LoadFromFile(path)), "bf6db63ff12b73ff");
    EXPECT_EQ(luminumbra::core::SimulationIdentityValues{}.ComputeIdentity(),
              ConfigIdentity(SystemConfig::Defaults()));
    // The previously admitted revision-4 shipping identity must no longer match.
    EXPECT_NE(ConfigIdentity(SystemConfig::Defaults()), "2f2a9405252345a8");
    // The revision-5 shipping identity must no longer match either.
    EXPECT_NE(ConfigIdentity(SystemConfig::Defaults()), "35e233a89e8c87b1");
    // Nor the revision-7 identity from before reproduction-born creatures could die.
    EXPECT_NE(ConfigIdentity(SystemConfig::Defaults()), "bf3da613768a50cb");
    // Nor the revision-18 identity from before large-coordinate storm drift.
    EXPECT_NE(ConfigIdentity(SystemConfig::Defaults()), "c77b015c7d1db61a");
}

// The document as it was before the game's rules moved to their own file, with the values
// spelled out and the animal lives that the game has set since. The composed root must still
// resolve to exactly this configuration.
constexpr const char* kUnsplitGameRules = R"({
  "sim": {
    "plant_growth": {"enabled": true, "params": {"mutation_rate": 0.05}},
    "ecology": {"enabled": true, "params": {
      "energy_drain_per_second": 0.006, "energy_rest_recover": 0.080,
      "energy_sleep_recover": 0.160, "hunger_growth_per_second": 0.02,
      "predator_hunger_growth_per_second": 0.0003,
      "hunger_graze_sate": 0.5, "stamina_rest_recover": 0.3, "stamina_move_drain": 0.10,
      "herd_weight": 0.8, "alignment_weight": 0.5, "catch_radius": 2.2, "catch_satiation": 0.8,
      "flock_neighbor_radius": 12.0, "flock_separation_radius": 3.0,
      "flock_cohesion_weight": 0.6, "flock_separation_weight": 1.4}},
    "wildlife_foliage": {"enabled": true, "params": {
      "graze_radius": 3.0, "graze_per_creature": 0.05, "regrow_per_tick": 0.01,
      "feed_per_graze": 0.02}},
    "thirst": {"enabled": true, "params": {
      "rise_rate_per_second": 0.04, "drink_rate_per_second": 0.5, "seek_threshold": 0.3}},
    "scavenging": {"enabled": true, "params": {
      "hunger_threshold": 0.3, "feed_radius": 1.5, "feed_rate_per_tick": 0.05}},
    "reproduction": {"enabled": true, "params": {
      "maturity_ticks": 108000, "cooldown_ticks": 54000, "lifespan_min_ticks": 324000,
      "lifespan_max_ticks": 432000, "old_age_percent": 75, "healthy_stamina": 0.5,
      "mate_seek_radius": 45.0, "courtship_radius": 2.6, "courtship_ticks": 90,
      "spawn_radius": 1.2}},
    "foraging": {"enabled": true, "params": {
      "deposit": 1.0, "trail_weight": 8.0, "goal_weight": 1.0}}
  },
  "render": {
    "moonlight": {"enabled": true, "params": {"color": [0.6, 0.7, 1.0]}},
    "circadian": {"enabled": true, "params": {"amplitude": 1.0}},
    "creature_spawn": {"enabled": true, "params": {
      "herd_count": 12, "predator_speed": 4.0, "prey_speed": 2.6, "initial_hunger": 0.2}},
    "foraging_colony": {"enabled": true, "params": {"ant_count": 24, "food_amount": 1000000}},
    "far_world_ladder": {"enabled": true, "params": {"cave_field": 0}}
  }
})";

TEST(SystemConfig, SplitGameFileKeepsTheEffectiveConfigurationAndIdentity) {
    const auto root = std::filesystem::path(__FILE__).parent_path().parent_path().parent_path();
    ASSERT_TRUE(std::filesystem::exists(root / "data/common/game/systems.json"));
    Luminumbra::world::GameSession session;
    std::string error;
    ASSERT_TRUE(session.RegisterComposedGame(root, nullptr, error)) << error;
    const auto& composed = session.AppliedSystemConfig();
    const auto before = SystemConfig::FromJsonString(kUnsplitGameRules);
    for (unsigned key = 0; key < static_cast<unsigned>(SysKey::Count); ++key)
        EXPECT_EQ(composed.enabled(static_cast<SysKey>(key)),
                  before.enabled(static_cast<SysKey>(key)))
            << key;
    struct Param {
        SysParam id;
        std::string_view name;
        bool vector;
    };
#define PARAM_ROW(ENUM, OWNER, NAME, VEC, DEFAULT, X, Y, Z) Param{SysParam::ENUM, NAME, VEC},
    constexpr auto params = std::to_array<Param>({LUMIN_CONFIG_PARAM_TABLE(PARAM_ROW)});
#undef PARAM_ROW
    // Two different fallbacks: a value that only one side states cannot pass by accident.
    for (const float fallback : {-7.0f, -11.0f}) {
        for (const auto& [param, name, vector] : params) {
            if (!vector) {
                EXPECT_EQ(composed.param(param, fallback), before.param(param, fallback)) << name;
            }
        }
        const glm::vec3 color(fallback);
        EXPECT_EQ(composed.param3(SysParam::MoonlightColor, color),
                  before.param3(SysParam::MoonlightColor, color));
    }
    EXPECT_EQ(composed.ComputeConfigSubHash(), before.ComputeConfigSubHash());
    Luminumbra::world::GameSession unsplit;
    unsplit.ApplySystemConfig(before);
    EXPECT_EQ(session.SystemConfigIdentity(), unsplit.SystemConfigIdentity());
    EXPECT_EQ(session.SystemConfigIdentity(), "6afa26bda775db78");
    EXPECT_EQ(session.ContentRoots(), Luminumbra::world::WorldgenContentRoots{});
}

TEST(SystemConfig, RegionalCadenceAuthorityIdentity) {
    using Values = luminumbra::core::SimulationIdentityValues;
    namespace C = Luminumbra::Components;
    Luminumbra::world::GameSession session;
    EXPECT_EQ(Values::kAuthorityRulesRevision, 27u);
    EXPECT_EQ(Values::kNonRegionalAuthorityRulesRevision, 22u);
    EXPECT_EQ(session.EffectiveIdentityValues().EffectiveAuthorityRulesRevision(), 27u);
    EXPECT_EQ(session.SystemConfigIdentity(), "bf6db63ff12b73ff");
    // Revision 18 distant creature admission and revision 19 storm drift applied only
    // with active regions.
    EXPECT_NE(session.SystemConfigIdentity(), "c77b015c7d1db61a");
    EXPECT_NE(session.SystemConfigIdentity(), "817f21186553d7c7");
    EXPECT_NE(session.SystemConfigIdentity(), "85ad75eb0241b724");
    EXPECT_NE(session.SystemConfigIdentity(), "150e44861315f399");
    EXPECT_NE(session.SystemConfigIdentity(), "20d5aab174fec48e");
    EXPECT_NE(session.SystemConfigIdentity(), "0a43814eb2168d0b");
    EXPECT_NE(session.SystemConfigIdentity(), "8beb22a82a91d65d");
    EXPECT_NE(session.SystemConfigIdentity(), "e036440a9367a6d2");
    EXPECT_NE(session.SystemConfigIdentity(), "bf48b15682a969bd");
    EXPECT_TRUE(session.SimulationHostIntegrationEnabled());
    session.SetActiveRegionsEnabled(false);
    EXPECT_EQ(session.EffectiveIdentityValues().EffectiveAuthorityRulesRevision(), 22u);
    EXPECT_NE(session.SystemConfigIdentity(), "bafe22eabc5fc385");
    // Plant persistence moves the nonregional profile from revision 17 to 18.
    EXPECT_NE(session.SystemConfigIdentity(), "55226f4e073e8f0c");
    // Layered cave contacts move it from revision 19 to 20.
    EXPECT_NE(session.SystemConfigIdentity(), "b796dfbcb733780a");
    // Floored water source cells and player bodies move it from revision 20 to 21.
    EXPECT_NE(session.SystemConfigIdentity(), "777187cfc7a26889");
    // Belongings, body needs, fire and solid scenery move it from revision 21 to 22.
    EXPECT_NE(session.SystemConfigIdentity(), "d1a78ca3525730e8");
    EXPECT_EQ(session.SystemConfigIdentity(), "9efc075f55a44727");
    EXPECT_FALSE(session.SimulationHostIntegrationEnabled());
    session.SetActiveRegionsEnabled(true);
    EXPECT_EQ(session.SystemConfigIdentity(), "bf6db63ff12b73ff");

    // Public production construction must dispatch elapsed consumers, including
    // reduced owners. Twelve ticks and one inert creature keep this bounded.
    session.SetReplicatedSimulationAnchors({});
    session.SetRegionSchedulerConfig({.work_limit = 1000000, .hold_ticks = 2, .reduced_shift = 1});
    session.PinActiveRegion({0, 0}, true);
    auto& registry = session.GetRegistry();
    const auto mortal = registry.create();
    registry.emplace<C::TransformComponent>(mortal).position = {8, 0, 8};
    registry.emplace<C::MortalComponent>(mortal).lifespan_ticks = 100000;
    registry.emplace<C::CreatureComponent>(mortal).eaten = true;
    std::uint32_t serviced = 0;
    bool saw_reduced = false;
    for (std::uint32_t tick = 1; tick <= 12; ++tick) {
        if (tick == 2 || tick == 3 || (tick > 3 && tick % 2 == 1))
            session.RecordActiveRegionWork({{0, 0}, 2000000, 0, 0, 0});
        ASSERT_EQ(session.TickSimulation(session.GetSimulationClock().fixed_dt()), 1u);
        ASSERT_FALSE(session.GetRegionSchedulerFault());
        saw_reduced = saw_reduced || session.GetActiveRegionLedger().records().at({0, 0}).state ==
                                         Luminumbra::world::RegionState::Reduced;
        if (!session.GetRegionSchedule().due.empty()) {
            ++serviced;
            EXPECT_EQ(registry.get<C::MortalComponent>(mortal).age_ticks, tick);
        }
    }
    EXPECT_TRUE(saw_reduced);
    EXPECT_LT(serviced, 12u);
}

TEST(SystemConfig, FrozenHistoricalIdentityVectorsCoverEveryAppliedSetting) {
    // Fixed reference digests from the frozen 297-byte revision-3 projection and
    // independent encoding: 339 bytes with regions off, 359 with regions on.
    struct Vector {
        const char* name;
        std::array<const char*, 4> hashes;
    };
    constexpr Vector vectors[]{
        {"hydrology_weather",
         {"b1975c398a0d70f1", "a742e7a46e3e1378", "23be26e2546a0e7a", "193656c32f903fa8"}},
        {"weather_events",
         {"979cacb197b79b45", "97d4ef22b84bfefc", "455e323c2d5080de", "2bd2b2908aeb63ac"}},
        {"aether_state",
         {"4da37f266978b979", "0505c841095eec50", "a9f11c36b15d4702", "922b94ba80975fb0"}},
        {"water_high_res",
         {"f19ddc19ff363221", "8d9bf836108e7a28", "77bc1aa8d3d992aa", "d92809af784f64b8"}},
        {"active_regions",
         {"0820e02bb23ece12", "9efc075f55a44727", "60ab3c242d54ce89", "bf6db63ff12b73ff"}},
        {"mutation_rate",
         {"685d3dd6e3bacd77", "cde5a4d961457562", "87c6f0914eb60e88", "3c7ae16d046928aa"}},
        {"energy_drain_per_second",
         {"f308a2a1a5d112a9", "b19c337f63821824", "2049da7218c8c4b2", "3fdd42d263c7f7c4"}},
        {"energy_rest_recover",
         {"f316851aa23f4334", "8f38b9709648b4c5", "5c667288b978f003", "8f6d3da493493bed"}},
        {"energy_sleep_recover",
         {"07d7dc3b1cb8e286", "865a9b629a3b6fe3", "10afe978edc705ad", "073b48e3b982804b"}},
        {"hunger_growth_per_second",
         {"789f49bc80b89f48", "0e65b6af49e4368d", "fcded29c6381fc37", "7e654072917496c5"}},
        {"hunger_graze_sate",
         {"e0c54945f81bebd2", "70aa772e62403667", "bfa151bde98c6f49", "15709742b29a6f3f"}},
        {"stamina_rest_recover",
         {"1d8582c805590483", "03cf1f5e140c2c82", "7fbbf8d5d02193b4", "c642a987349aee0a"}},
        {"stamina_move_drain",
         {"32e3f58cad39f794", "57fbc8bd11292b71", "3670057f1b14c3e3", "532065d72f511dc9"}},
        {"herd_weight",
         {"01da4d6dacc5ce11", "16400b61009551cc", "0cd5ce25eea4171a", "2d4c0acd3ff8055c"}},
        {"alignment_weight",
         {"8548338bfa873dd2", "1f69787808a716e7", "64243c03ebf7c149", "324671008a33adbf"}},
        {"catch_radius",
         {"9c9a064a0d815352", "0b7510a7fd09f6e7", "77592945e93dc0c9", "007adef387ec8dbf"}},
        {"catch_satiation",
         {"ff92cc970fa81e81", "18520b004e213214", "f4b51fb6cf0e578a", "180db520a80b5d94"}},
        {"flock_neighbor_radius",
         {"66d35a8ed48e9382", "a16979c5c40c8ef7", "57846f6b4646eff9", "cb24ad55ea6498ef"}},
        {"flock_separation_radius",
         {"f36052321e998752", "e0ad640fbe582b67", "ce1f752dfa55f4c9", "eac96fd7c001743f"}},
        {"flock_cohesion_weight",
         {"35799529611c3ef7", "691a94a78a55b27a", "6419052d9ac49008", "54d6d3888c8b2bf2"}},
        {"flock_separation_weight",
         {"fc70e688455b7206", "c33a27c95e19d9b3", "7b895025fac53f2d", "f9560e22b28b687b"}},
        {"graze_radius",
         {"43327ef3839a8cd2", "bfddc900a1ea0867", "220e876b750b1049", "93208c0c64aee13f"}},
        {"graze_per_creature",
         {"fc072684a572ed4b", "0408a910ac7e8006", "4821155bbaf8af5c", "1dd3a1df9868c9ee"}},
        {"regrow_per_tick",
         {"8829887f8c91cf3d", "907f4d4b3f95be80", "a26425a9c07e3cd6", "679d82d08b05f6c0"}},
        {"feed_per_graze",
         {"6a01bedb4fea3e78", "d675aa1dc8a54275", "4b8920bf3f9be767", "034a75a7d9aa1f7d"}},
        {"rise_rate_per_second",
         {"d58e9289ead43be3", "e67447d104c5d1da", "d20282977cf96f94", "437eeb78ef166812"}},
        {"drink_rate_per_second",
         {"23959a73c2d11e52", "c438ccb11c6e9b67", "fe54bd6f9e8d8bc9", "6da3180224d2e43f"}},
        {"seek_threshold",
         {"a4818c84cd83cc33", "6a223afe7f560b2a", "77c086e95acb7d64", "43184459e7878102"}},
        {"hunger_threshold",
         {"187dca69ca9a513b", "76440236b858ee0a", "0e2a413a6b9f490c", "617a56b10e8860a2"}},
        {"feed_radius",
         {"23cb6d3f5fd7e78b", "0cab03b43881a1d2", "3262959885cf209c", "5d35131d4390acba"}},
        {"feed_rate_per_tick",
         {"2634683024d49a3b", "51933c6bb5fd88fe", "1be0df00c5d9920c", "6312efa5851fc3f6"}},
        {"maturity_ticks",
         {"aa5addef1bd017a3", "9581dc0fa419b4b6", "8da2c96e50024954", "a746758aeff19d3e"}},
        {"cooldown_ticks",
         {"9855901802c6298b", "bf59a1578a6ae956", "a6ecb87128bd629c", "83f55842764cb51e"}},
        {"healthy_stamina",
         {"6f47172c8a7d2fd2", "17a6aa93c06696e7", "4e231fa47bedb349", "bdf2bde7d18b2dbf"}},
        {"mate_seek_radius",
         {"f2dc3640d6074196", "a6e765bce0a65e73", "ea4ca76611a910fd", "c6c8c0b3e557ef3b"}},
        {"courtship_radius",
         {"75bdd1c6e3c940d2", "94c40a8c6c201167", "5499da3ed539c449", "c6bd6af9be043a3f"}},
        {"courtship_ticks",
         {"bdf689fe074c9c27", "56228ef4a383e4a2", "1c0427bf58fe8038", "312a4462f8d92aea"}},
        {"spawn_radius",
         {"9d31f8449f67230e", "21367fd6f18b5407", "cfe1b76e5757ddb5", "3e09d318f015f69f"}},
        {"deposit",
         {"7568296522c4fe1b", "3adae4a60115c6a2", "2857e1634040ad6c", "766cc7b44ce2acea"}},
        {"trail_weight",
         {"5f470b8621134834", "f701ada10363dfb5", "c896f8f4384cf503", "4df3f1b239bb22bd"}},
        {"goal_weight",
         {"39b325ecef65bad3", "dd3773b505fe0afa", "05629935822ec304", "a69df83c6428e672"}},
        {"amplitude",
         {"a01007e699175c93", "b1ef6c4148eae5ea", "fdcc2987aac02fdc", "f5821461a6e9aa0a"}},
        {"lifespan_min_ticks",
         {"0820e02bb23ece12", "8f1b474480f00799", "60ab3c242d54ce89", "12be4b95d3f39ec1"}},
        {"lifespan_max_ticks",
         {"0820e02bb23ece12", "5bd4d25e51d3f8da", "60ab3c242d54ce89", "4fa100b106f360ae"}},
        {"old_age_percent",
         {"0820e02bb23ece12", "8be9b08dd83a829e", "60ab3c242d54ce89", "54f41923616b82da"}},
        {"predator_hunger_growth_per_second",
         {"0820e02bb23ece12", "19365669d9e57f18", "60ab3c242d54ce89", "9a2fa13b0654fb74"}},
    };
    const auto variants = Luminumbra::TestSupport::SimulationConfigVariants();
    ASSERT_EQ(variants.size(), std::size(vectors));
    for (std::size_t i = 0; i < variants.size(); ++i) {
        ASSERT_EQ(variants[i].first, vectors[i].name);
        for (const bool regions : {false, true}) {
            SCOPED_TRACE(variants[i].first + (regions ? " regions on" : " regions off"));
            Luminumbra::world::GameSession session;
            session.ApplySystemConfig(variants[i].second);
            session.SetActiveRegionsEnabled(regions);
            const std::size_t offset = regions ? 2u : 0u;
            EXPECT_EQ(session.LegacyRevision3SystemConfigIdentity(), vectors[i].hashes[offset]);
            EXPECT_EQ(session.SystemConfigIdentity(), vectors[i].hashes[offset + 1]);
        }
    }
}

TEST(SystemConfig, FrozenIdentitySessionOptionsCoverBothRegionProfiles) {
    constexpr std::array<const char*, 2> expected[]{
        {"6940021d07bb62cf", "6177e08f20e04442"},
        {"dc39d8a56618c7ff", "5eedc4fa7edf462e"},
        {"0017f78957d1631d", "3bd4319ff2536bb4"},
        {"c66b76418c25cab5", "a22d249aaa78db6c"},
        {"fb71ff0134ef6715", "2d00ed6b09806e0c"},
        {"0820df2bb23ecc5f", "c2e4f51d6dcadb4e"},
        {"973a17daa4bfe1cc", "efb10f593ea3f2e6"},
        {"e49a4f3da30a6690", "fba36d2e879a6d96"},
        {"8426406d0826954e", "b3d83d27f659fd5c"},
        {"acd293f874d98fe6", "2f9abc380215eb14"},
        {"6d5a1d4eaaa43586", "04acd6b37779f0b4"},
        {"60ab39242d54c970", "491894a3adb77636"},
    };
    std::size_t index = 0;
    for (const bool regions : {false, true}) {
        for (int option = 0; option < 6; ++option) {
            SCOPED_TRACE(::testing::Message() << "regions=" << regions << " option=" << option);
            Luminumbra::world::GameSession session;
            session.SetActiveRegionsEnabled(regions);
            auto scheduler = Luminumbra::world::RegionSchedulerConfig{};
            switch (option) {
                case 0:
                    session.SetFiniteHydrologyEnabled(false);
                    break;
                case 1:
                    session.SetWeatherRainEnabled(true, 26);
                    break;
                case 2:
                    session.SetWeatherRainEnabled(true, std::numeric_limits<std::int32_t>::min());
                    break;
                case 3:
                    --scheduler.work_limit;
                    session.SetRegionSchedulerConfig(scheduler);
                    break;
                case 4:
                    ++scheduler.hold_ticks;
                    session.SetRegionSchedulerConfig(scheduler);
                    break;
                case 5:
                    ++scheduler.reduced_shift;
                    session.SetRegionSchedulerConfig(scheduler);
                    break;
            }
            EXPECT_EQ(session.LegacyRevision3SystemConfigIdentity(), expected[index][0]);
            EXPECT_EQ(session.SystemConfigIdentity(), expected[index][1]);
            ++index;
        }
    }
    EXPECT_EQ(index, std::size(expected));
}

TEST(SystemConfig, HistoricalInspectionDoesNotReplaceResolvedCalendarIdentity) {
    luminumbra::core::SimulationIdentityValues values;
    const auto historical = values.ComputeLegacyRevision3Identity();
    const auto current = values.ComputeIdentity();
    ++values.day_length_ticks;
    EXPECT_EQ(values.ComputeLegacyRevision3Identity(), historical);
    EXPECT_NE(values.ComputeIdentity(), current);

    Luminumbra::world::GameSession session;
    const auto selected_calendar = Luminumbra::world::WorldCalendar::Legacy();
    const auto selected_identity = session.SystemConfigIdentity(selected_calendar);
    EXPECT_NE(selected_identity, session.SystemConfigIdentity());
    EXPECT_EQ(session.LegacyRevision3SystemConfigIdentity(), historical);
    session.SetActiveRegionsEnabled(false);
    EXPECT_EQ(session.SystemConfigIdentity(), session.SystemConfigIdentity(selected_calendar));
    EXPECT_NE(session.LegacyRevision3SystemConfigIdentity(), session.SystemConfigIdentity());
}

TEST(SystemConfig, SimulationIdentityCoversEveryAppliedInput) {
    const auto baseline = ConfigIdentity(SystemConfig::Defaults());
    for (const auto& [name, identity] : Luminumbra::TestSupport::EffectiveIdentityMismatches()) {
        SCOPED_TRACE(name);
        EXPECT_NE(identity, baseline);
    }
}

TEST(SystemConfig, SimulationIdentityUsesResolvedValuesAndIgnoresPresentation) {
    const auto baseline = ConfigIdentity(SystemConfig::Defaults());
    const auto explicit_defaults = SystemConfig::FromJsonString(R"({
        "user":{"video":{"fov":90}},
        "render":{"moonlight":{"enabled":false,"params":{"color":[0.1,0.2,0.3]}}},
        "sim":{"ecology":{"params":{"herd_weight":0.8,"energy_drain_per_second":0.006}},
               "plant_growth":{"params":{"mutation_rate":0.05}}}})");
    EXPECT_EQ(ConfigIdentity(explicit_defaults), baseline);
    const auto first = SystemConfig::FromJsonString(R"({"sim":{
        "ecology":{"params":{"herd_weight":0.9,"catch_radius":2.5}},
        "plant_growth":{"params":{"mutation_rate":0.2}}}})");
    const auto reordered = SystemConfig::FromJsonString(R"({"sim":{
        "plant_growth":{"params":{"mutation_rate":0.2}},
        "ecology":{"params":{"catch_radius":2.5,"herd_weight":0.9}}}})");
    EXPECT_EQ(ConfigIdentity(first), ConfigIdentity(reordered));
    const auto disabled = SystemConfig::FromJsonString(R"({"sim":{"ecology":{"enabled":false}}})");
    const auto ignored = SystemConfig::FromJsonString(
        R"({"sim":{"ecology":{"enabled":false,"params":{"herd_weight":0.9}}}})");
    EXPECT_EQ(ConfigIdentity(disabled), ConfigIdentity(ignored));
    const auto positive_zero = SystemConfig::FromJsonString(
        R"({"sim":{"plant_growth":{"params":{"mutation_rate":0.0}}}})");
    const auto negative_zero = SystemConfig::FromJsonString(
        R"({"sim":{"plant_growth":{"params":{"mutation_rate":-0.0}}}})");
    EXPECT_NE(ConfigIdentity(positive_zero), ConfigIdentity(negative_zero));
}

// missing/empty config yields all-defaults, no crash.
TEST(SystemConfig, ShippingDefaultsAllOn) {
    const SystemConfig cfg = SystemConfig::Defaults();
    for (unsigned key = 0; key < static_cast<unsigned>(SysKey::Count); ++key) {
        const auto id = static_cast<SysKey>(key);
        EXPECT_TRUE(cfg.enabled(id)) << key;
    }
    EXPECT_TRUE(cfg.enabled(SysKey::SimPlantGrowth));
    EXPECT_TRUE(cfg.enabled(SysKey::SimErosion));
    EXPECT_TRUE(cfg.enabled(SysKey::RenderMoonlight));
    EXPECT_TRUE(cfg.enabled(SysKey::RenderTreeWind));
    EXPECT_FLOAT_EQ(cfg.param(SysParam::PlantMutationRate, 0.123f), 0.123f);
    EXPECT_FLOAT_EQ(cfg.param(SysParam::CircadianAmplitude, 0.5f), 0.5f);
}

TEST(SystemConfig, DefaultsRequestFarWorldLadder) {
    const SystemConfig cfg = SystemConfig::Defaults();
    EXPECT_TRUE(cfg.enabled(SysKey::SimPlantGrowth));
    EXPECT_TRUE(cfg.enabled(SysKey::SimErosion));
    EXPECT_TRUE(cfg.enabled(SysKey::RenderMoonlight));
    EXPECT_TRUE(cfg.enabled(SysKey::RenderTreeWind));
    EXPECT_TRUE(cfg.enabled(SysKey::RenderFarWorldLadder));
    EXPECT_FLOAT_EQ(cfg.param(SysParam::PlantMutationRate, 0.123f), 0.123f);
    EXPECT_FLOAT_EQ(cfg.param(SysParam::CircadianAmplitude, 0.5f), 0.5f);
}

TEST(SystemConfig, MissingFileIsDefaults) {
    const SystemConfig cfg = SystemConfig::LoadFromFile("this/path/does/not/exist.json");
    for (unsigned key = 0; key < static_cast<unsigned>(SysKey::Count); ++key)
        EXPECT_TRUE(cfg.enabled(static_cast<SysKey>(key))) << key;
    EXPECT_TRUE(cfg.enabled(SysKey::RenderMoonlight));
    EXPECT_TRUE(cfg.enabled(SysKey::RenderFarWorldLadder));
    EXPECT_FLOAT_EQ(cfg.param(SysParam::CircadianAmplitude, 0.7f), 0.7f);
}

TEST(SystemConfig, ExplicitOverrideLoadsHistoricalConfiguration) {
    const auto path = std::filesystem::path(__FILE__).parent_path().parent_path() /
                      "fixtures/historical-defaults-off.json";
    SystemConfig config;
    std::string error = "previous error";
    ASSERT_TRUE(SystemConfig::TryLoadFromFile(path, config, error)) << error;
    EXPECT_TRUE(error.empty());
#define EXPECT_HISTORICAL_KEY(ENUM, SECTION, JSON_SECTION, JSON_NAME, RESIDENCY)                   \
    if (std::string(JSON_SECTION) == "sim") {                                                      \
        EXPECT_FALSE(config.enabled(SysKey::ENUM)) << (JSON_NAME);                                 \
    }
    LUMIN_CONFIG_KEY_TABLE(EXPECT_HISTORICAL_KEY)
#undef EXPECT_HISTORICAL_KEY
    EXPECT_TRUE(config.ComputeConfigSubHash().empty());
    EXPECT_TRUE(config.enabled(SysKey::RenderFarWorldLadder));
    EXPECT_FALSE(config.enabled(SysKey::RenderCircadian));
    EXPECT_NE(ConfigIdentity(config), ConfigIdentity(SystemConfig::Defaults()));
    EXPECT_EQ(ConfigIdentity(config), ConfigIdentity(SystemConfig::LoadFromFile(path)));
}

TEST(SystemConfig, ExplicitOverrideRefusesInvalidFilesWithoutChangingSnapshot) {
    const auto directory =
        Luminumbra::TestSupport::CreateUniqueTempDirectory("lumin-systemconfig-override-");
    const auto path = directory / "override.json";
    std::error_code remove_error;
    SystemConfig config =
        SystemConfig::FromJsonString(R"({"sim":{"water_high_res":{"enabled":false}}})");
    const auto identity = ConfigIdentity(config);
    std::string error;
    EXPECT_FALSE(SystemConfig::TryLoadFromFile(path, config, error));
    EXPECT_FALSE(error.empty());
    EXPECT_EQ(ConfigIdentity(config), identity);
    for (const char* text : {"",
                             "{",
                             "[]",
                             "null",
                             "{} trailing",
                             R"({"render":{"moonlight":{"params":{"color":[1,"bad",3]}}}})"}) {
        SCOPED_TRACE(text);
        {
            std::ofstream file(path);
            ASSERT_TRUE(file.good());
            file << text;
        }
        EXPECT_FALSE(SystemConfig::TryLoadFromFile(path, config, error));
        EXPECT_FALSE(error.empty());
        EXPECT_EQ(ConfigIdentity(config), identity);
    }
    std::filesystem::remove_all(directory, remove_error);
}

// Fault: a settings file written before the moonlight strength was removed still sets it, and
// the removed value is read into its reserved slot or changes the identity of the run.
TEST(SystemConfig, TheRemovedMoonlightStrengthIsNotRead) {
    const auto plain = SystemConfig::FromJsonString(
        R"({"render":{"moonlight":{"params":{"color":[0.1,0.2,0.3]}}}})");
    const auto earlier = SystemConfig::FromJsonString(
        R"({"render":{"moonlight":{"params":{"color":[0.1,0.2,0.3],"strength":0.9}}}})");
    EXPECT_FLOAT_EQ(earlier.param(SysParam::RetiredMoonlightStrength, -1.0f),
                    plain.param(SysParam::RetiredMoonlightStrength, -1.0f));
    EXPECT_EQ(ConfigIdentity(earlier), ConfigIdentity(plain));
    EXPECT_FLOAT_EQ(earlier.param3(SysParam::MoonlightColor, glm::vec3(0.0f)).g, 0.2f);
}

TEST(SystemConfig, FileReadersRefuseRawNulWithoutChangingExplicitSnapshot) {
    const auto directory =
        Luminumbra::TestSupport::CreateUniqueTempDirectory("lumin-systemconfig-nul-");
    const auto path = directory / "override.json";
    SystemConfig config =
        SystemConfig::FromJsonString(R"({"sim":{"water_high_res":{"enabled":false}}})");
    const auto identity = ConfigIdentity(config);
    const std::string valid = R"({"sim":{"plant_growth":{"enabled":false}}})";
    for (const auto position : {std::size_t{0}, valid.size() / 2, valid.size()}) {
        auto bytes = valid;
        bytes.insert(position, 1, '\0');
        bytes += "garbage";
        {
            std::ofstream file(path, std::ios::binary);
            ASSERT_TRUE(file.good());
            file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
            file.close();
            ASSERT_FALSE(file.fail());
        }
        std::string error;
        EXPECT_FALSE(SystemConfig::TryLoadFromFile(path, config, error));
        EXPECT_FALSE(error.empty());
        EXPECT_EQ(ConfigIdentity(config), identity);
        EXPECT_TRUE(SystemConfig::LoadFromFile(path).enabled(SysKey::SimPlantGrowth));
        EXPECT_TRUE(SystemConfig::FromJsonString(bytes).enabled(SysKey::SimPlantGrowth));
        config.user().frame_cap = 60;
        config.OverlayUserFromJsonString(bytes);
        EXPECT_EQ(config.user().frame_cap, 60);
        EXPECT_EQ(config.settings_load_report().state,
                  luminumbra::core::SettingsLoadState::Recovery);
    }
    std::error_code remove_error;
    std::filesystem::remove_all(directory, remove_error);
}

TEST(SystemConfig, EmptyAndBlankJsonAreDefaults) {
    for (const char* text : {"",
                             "{}",
                             "   ",
                             "not json at all",
                             R"({"render":{"far_world_ladder":{}}})",
                             R"({"render":{"far_world_ladder":{"enabled":null}}})",
                             R"({"render":{"far_world_ladder":{"enabled":"false"}}})"}) {
        const SystemConfig cfg = SystemConfig::FromJsonString(text);
        for (unsigned key = 0; key < static_cast<unsigned>(SysKey::Count); ++key)
            EXPECT_TRUE(cfg.enabled(static_cast<SysKey>(key)))
                << "input: " << text << " key: " << key;
        EXPECT_TRUE(cfg.enabled(SysKey::SimPlantGrowth)) << "input: " << text;
        EXPECT_TRUE(cfg.enabled(SysKey::RenderFarWorldLadder)) << "input: " << text;
    }
}

// param parse + defaults round-trip; unknown keys ignored.
TEST(SystemConfig, RoundTripNamedValuesAndFallbacks) {
    const std::string json = R"({
      "render": {
        "moonlight": { "enabled": true, "params": { "color": [0.6, 0.7, 1.0] } },
        "circadian": { "params": { "amplitude": 0.42 } }
      },
      "sim": {
        "plant_growth": { "enabled": false, "params": { "mutation_rate": 0.08 } }
      }
    })";
    const SystemConfig cfg = SystemConfig::FromJsonString(json);
    EXPECT_TRUE(cfg.enabled(SysKey::RenderMoonlight));
    EXPECT_FALSE(cfg.enabled(SysKey::SimPlantGrowth));
    EXPECT_FLOAT_EQ(cfg.param(SysParam::CircadianAmplitude, -1.0f), 0.42f);
    EXPECT_FLOAT_EQ(cfg.param(SysParam::PlantMutationRate, -1.0f), 0.08f);
    const glm::vec3 color = cfg.param3(SysParam::MoonlightColor, glm::vec3(0.0f));
    EXPECT_FLOAT_EQ(color.r, 0.6f);
    EXPECT_FLOAT_EQ(color.g, 0.7f);
    EXPECT_FLOAT_EQ(color.b, 1.0f);
    // unnamed param falls back
    EXPECT_FLOAT_EQ(cfg.param(SysParam::PlantMutationRate, 9.0f), 0.08f);
}

TEST(SystemConfig, UnknownKeysIgnoredNoThrow) {
    const std::string json = R"({
      "render": { "moonlight": { "enabled": true }, "bogus_system": { "enabled": true } },
      "sim": { "not_a_real_key": { "params": { "x": 1.0 } } },
      "weird_top_level": 42
    })";
    SystemConfig cfg = SystemConfig::Defaults();
    ASSERT_NO_THROW({ cfg = SystemConfig::FromJsonString(json); });
    EXPECT_TRUE(cfg.enabled(SysKey::RenderMoonlight));
}

// Shipping simulation defaults contribute to the config sub-hash.
TEST(SystemConfig, ConfigSubHashPresentAtDefaults) {
    EXPECT_FALSE(SystemConfig::Defaults().ComputeConfigSubHash().empty());
}

// sim non-default flag/param moves the sub-hash; render flags never do.
TEST(SystemConfig, RenderFlagDoesNotMoveConfigSubHash) {
    nlohmann::json on, off;
    // Exercise every render gate with opposite values and identical sim settings.
    // Keep render parameters different too, to cover both exclusion contracts.
#define CHECK_RENDER_Sim(ENUM, NAME)
#define CHECK_RENDER_Render(ENUM, NAME)                                                            \
    on["render"][NAME]["enabled"] = true;                                                          \
    off["render"][NAME]["enabled"] = false;
#define CHECK_RENDER_KEY(ENUM, SECTION, JSON_SECTION, NAME, RESIDENCY)                             \
    CHECK_RENDER_##SECTION(ENUM, NAME)
    LUMIN_CONFIG_KEY_TABLE(CHECK_RENDER_KEY)
#undef CHECK_RENDER_KEY
#undef CHECK_RENDER_Render
#undef CHECK_RENDER_Sim
    on["render"]["moonlight"]["params"]["color"] = {0.9, 0.9, 0.9};
    off["render"]["moonlight"]["params"]["color"] = {0.1, 0.1, 0.1};
    const auto enabled = SystemConfig::FromJsonString(on.dump());
    const auto disabled = SystemConfig::FromJsonString(off.dump());
    EXPECT_TRUE(enabled.enabled(SysKey::RenderMoonlight));
    EXPECT_FALSE(disabled.enabled(SysKey::RenderMoonlight));
    EXPECT_TRUE(enabled.enabled(SysKey::RenderTreeWind));
    EXPECT_FALSE(disabled.enabled(SysKey::RenderTreeWind));
    EXPECT_FALSE(enabled.ComputeConfigSubHash().empty());
    EXPECT_EQ(enabled.ComputeConfigSubHash(), disabled.ComputeConfigSubHash());
}

TEST(SystemConfig, SimFlagMovesConfigSubHash) {
    const std::string json = R"({ "sim": { "plant_growth": { "enabled": false } } })";
    const SystemConfig cfg = SystemConfig::FromJsonString(json);
    EXPECT_NE(cfg.ComputeConfigSubHash(), SystemConfig::Defaults().ComputeConfigSubHash());
}

TEST(SystemConfig, SimParamMovesConfigSubHash) {
    const std::string enabled_only = R"({ "sim": { "plant_growth": { "enabled": true } } })";
    const std::string with_param =
        R"({ "sim": { "plant_growth": { "enabled": true, "params": { "mutation_rate": 0.2 } } } })";
    const auto h0 = SystemConfig::FromJsonString(enabled_only).ComputeConfigSubHash();
    const auto h1 = SystemConfig::FromJsonString(with_param).ComputeConfigSubHash();
    EXPECT_NE(h0, std::string{});
    EXPECT_NE(h1, std::string{});
    EXPECT_NE(h0, h1);
}

TEST(SystemConfig, ConfigSubHashIsOrderIndependentAndStable) {
    // Same non-default sim set, different JSON key order -> identical hash.
    const std::string a = R"({ "sim": {
        "plant_growth": { "enabled": true, "params": { "mutation_rate": 0.2 } },
        "erosion": { "enabled": true } } })";
    const std::string b = R"({ "sim": {
        "erosion": { "enabled": true },
        "plant_growth": { "params": { "mutation_rate": 0.2 }, "enabled": true } } })";
    const auto ha = SystemConfig::FromJsonString(a).ComputeConfigSubHash();
    const auto hb = SystemConfig::FromJsonString(b).ComputeConfigSubHash();
    EXPECT_FALSE(ha.empty());
    EXPECT_EQ(ha, hb);
}

//   /  — the SCHEMA-GENERATED kKeys/kParams registries must produce a
// config:v1: serialization that is BYTE-IDENTICAL to the hand-authored contract. We reconstruct
// the canonical serialization independently here (same prefix, same setprecision(17), same float
// literals as the schema defaults) and assert ComputeConfigSubHash ==
// StableChecksum(reconstructed). This pins BOTH the serialization format AND each generated default
// value, so a drift in either (e.g. a regenerated header with a changed default, or a serializer
// edit) fails this test rather than silently moving an enabled-system hash. Defaults are never
// exercised by `--smoke` (which enables no sim system → empty hash), so this is the real guard for
// the schema-codegen migration.
std::string ExpectedSubHash(const std::string& canonical_body) {
    std::ostringstream bytes;
    bytes << "config:v1:" << std::setprecision(17) << canonical_body;
    return Luminumbra::Persistence::StableChecksum(bytes.str());
}

// Pin the serialization contract independently of shipping activation defaults.
SystemConfig WithAllOtherSimFlagsOff(const std::string& text) {
    nlohmann::json json;
#define DISABLE_KEY(ENUM, SECTION, JSON_SECTION, JSON_NAME, RESIDENCY)                             \
    if (std::string(JSON_SECTION) == "sim")                                                        \
        json[JSON_SECTION][JSON_NAME]["enabled"] = false;
    LUMIN_CONFIG_KEY_TABLE(DISABLE_KEY)
#undef DISABLE_KEY
    json.merge_patch(nlohmann::json::parse(text));
    return SystemConfig::FromJsonString(json.dump());
}

TEST(SystemConfig, ConfigSubHashEmptyWithAllSimFlagsDisabled) {
    EXPECT_EQ(WithAllOtherSimFlagsOff("{}").ComputeConfigSubHash(), std::string{});
}

TEST(SystemConfig, RegisteredSnapshotReservesGeneratedSlotsAndPreservesLegacyBytes) {
    using Registry = Luminumbra::ConfigRegistry;
    const auto config = WithAllOtherSimFlagsOff(
        R"({"sim":{"foraging":{"enabled":true,"params":{"trail_weight":4.5}}}})");
    auto registry = config.CreateConfigRegistry();
    const std::string body = "foraging:en=1;deposit=1;trail_weight=4.5;goal_weight=1;";
    EXPECT_EQ(registry.SerializeCanonical(), "config:v1:" + body);
    EXPECT_EQ(registry.ComputeSubHash(), ExpectedSubHash(body));
    for (std::size_t i = 0; i < static_cast<std::size_t>(SysKey::Count); ++i) {
        EXPECT_FALSE(registry.RegisterKey({i, "extra", Registry::Residency::Hashed, true}));
    }
    for (std::size_t i = 0; i < static_cast<std::size_t>(SysParam::Count); ++i) {
        EXPECT_FALSE(registry.RegisterParam({i, 0, "extra", 1.0f}));
    }
    ASSERT_TRUE(registry.RegisterKey({31, "extra", Registry::Residency::Hashed, true}));
    ASSERT_TRUE(registry.RegisterParam({63, 31, "gain", 2.0f}));
    EXPECT_EQ(registry.ComputeSubHash(), ExpectedSubHash(body + "extra:en=1;gain=2;"));
    EXPECT_EQ(config.ComputeConfigSubHash(), ExpectedSubHash(body));
}

// Every hashed key and parameter at a distinct non-default value. These bytes are
// session identity: a changed position, name or number format must fail here.
TEST(SystemConfig, PopulatedSimulationConfigPinsEveryPositionAndByte) {
    const std::string text = R"({"sim": {
        "active_regions": {"enabled": true, "params": {}},
        "water_high_res": {"enabled": true, "params": {}},
        "aether_state": {"enabled": true, "params": {}},
        "weather_events": {"enabled": true, "params": {}},
        "hydrology_weather": {"enabled": true, "params": {}},
        "foraging": {"enabled": true, "params": {"deposit": 35.25, "trail_weight": 36.25,
           "goal_weight": 37.25}},
        "reproduction": {"enabled": true, "params": {"maturity_ticks": 28.25,
           "cooldown_ticks": 29.25, "healthy_stamina": 30.25, "mate_seek_radius": 31.25,
           "courtship_radius": 32.25, "courtship_ticks": 33.25, "spawn_radius": 34.25,
           "lifespan_min_ticks": 38.25, "lifespan_max_ticks": 39.25, "old_age_percent": 40.25}},
        "scavenging": {"enabled": true, "params": {"hunger_threshold": 25.25,
           "feed_radius": 26.25, "feed_rate_per_tick": 27.25}},
        "thirst": {"enabled": true, "params": {"rise_rate_per_second": 22.25,
           "drink_rate_per_second": 23.25, "seek_threshold": 24.25}},
        "wildlife_foliage": {"enabled": true, "params": {"graze_radius": 18.25,
           "graze_per_creature": 19.25, "regrow_per_tick": 20.25, "feed_per_graze": 21.25}},
        "ecology": {"enabled": true, "params": {"energy_drain_per_second": 3.25,
           "energy_rest_recover": 4.25, "energy_sleep_recover": 5.25,
           "hunger_growth_per_second": 6.25, "hunger_graze_sate": 7.25,
           "stamina_rest_recover": 8.25, "stamina_move_drain": 9.25, "herd_weight": 10.25,
           "alignment_weight": 11.25, "catch_radius": 12.25, "catch_satiation": 13.25,
           "flock_neighbor_radius": 14.25, "flock_separation_radius": 15.25,
           "flock_cohesion_weight": 16.25, "flock_separation_weight": 17.25,
           "predator_hunger_growth_per_second": 41.25}},
        "erosion": {"enabled": true, "params": {}},
        "plant_growth": {"enabled": true, "params": {"mutation_rate": 0.25}}
    }})";
    const std::string body =
        "plant_growth:en=1;mutation_rate=0.25;"
        "erosion:en=1;"
        "ecology:en=1;energy_drain_per_second=3.25;energy_rest_recover=4.25;"
        "energy_sleep_recover=5.25;hunger_growth_per_second=6.25;"
        "hunger_graze_sate=7.25;stamina_rest_recover=8.25;stamina_move_drain=9.25;"
        "herd_weight=10.25;alignment_weight=11.25;catch_radius=12.25;"
        "catch_satiation=13.25;flock_neighbor_radius=14.25;"
        "flock_separation_radius=15.25;flock_cohesion_weight=16.25;"
        "flock_separation_weight=17.25;predator_hunger_growth_per_second=41.25;"
        "wildlife_foliage:en=1;graze_radius=18.25;graze_per_creature=19.25;"
        "regrow_per_tick=20.25;feed_per_graze=21.25;"
        "thirst:en=1;rise_rate_per_second=22.25;drink_rate_per_second=23.25;"
        "seek_threshold=24.25;"
        "scavenging:en=1;hunger_threshold=25.25;feed_radius=26.25;"
        "feed_rate_per_tick=27.25;"
        "reproduction:en=1;maturity_ticks=28.25;cooldown_ticks=29.25;"
        "healthy_stamina=30.25;mate_seek_radius=31.25;courtship_radius=32.25;"
        "courtship_ticks=33.25;spawn_radius=34.25;"
        "lifespan_min_ticks=38.25;lifespan_max_ticks=39.25;old_age_percent=40.25;"
        "foraging:en=1;deposit=35.25;trail_weight=36.25;goal_weight=37.25;"
        "hydrology_weather:en=1;"
        "weather_events:en=1;"
        "aether_state:en=1;"
        "water_high_res:en=1;"
        "active_regions:en=1;";
    const auto config = SystemConfig::FromJsonString(text);
    EXPECT_EQ(config.CreateConfigRegistry().SerializeCanonical(), "config:v1:" + body);
    EXPECT_EQ(config.ComputeConfigSubHash(), "3ff17b48ee2cc410");

    // A presentation setting leaves the identity alone. A simulation value moves it.
    auto changed = nlohmann::json::parse(text);
    changed["render"]["moonlight"] = {{"enabled", false}, {"params", {{"strength", 9.0}}}};
    EXPECT_EQ(SystemConfig::FromJsonString(changed.dump()).ComputeConfigSubHash(),
              config.ComputeConfigSubHash());
    changed["sim"]["foraging"]["params"]["goal_weight"] = 37.5;
    EXPECT_NE(SystemConfig::FromJsonString(changed.dump()).ComputeConfigSubHash(),
              config.ComputeConfigSubHash());
}

TEST(SystemConfig, ConfigSubHashByteIdenticalSnapshot) {
    // Single sim key with one scalar param at its compiled default.
    {
        std::ostringstream body;
        body << std::setprecision(17) << "plant_growth:en=1;mutation_rate=" << 0.05f << ';';
        const auto cfg =
            WithAllOtherSimFlagsOff(R"({ "sim": { "plant_growth": { "enabled": true } } })");
        EXPECT_EQ(cfg.ComputeConfigSubHash(), ExpectedSubHash(body.str()));
    }
    // Sim key with NO owned params still emits the enabled marker and nothing after it.
    {
        const auto cfg =
            WithAllOtherSimFlagsOff(R"({ "sim": { "erosion": { "enabled": true } } })");
        EXPECT_EQ(cfg.ComputeConfigSubHash(), ExpectedSubHash("erosion:en=1;"));
    }
    // Sim key owning multiple scalar params: every owned default is emitted in kParams order.
    {
        std::ostringstream body;
        body << std::setprecision(17) << "foraging:en=1;deposit=" << 1.0f
             << ";trail_weight=" << 8.0f << ";goal_weight=" << 1.0f << ';';
        const auto cfg =
            WithAllOtherSimFlagsOff(R"({ "sim": { "foraging": { "enabled": true } } })");
        EXPECT_EQ(cfg.ComputeConfigSubHash(), ExpectedSubHash(body.str()));
    }
    // Multiple enabled sim keys serialize in kKeys (schema) order: plant_growth precedes erosion.
    {
        std::ostringstream body;
        body << std::setprecision(17) << "plant_growth:en=1;mutation_rate=" << 0.05f
             << ";erosion:en=1;";
        const auto cfg = WithAllOtherSimFlagsOff(
            R"({ "sim": { "erosion": { "enabled": true },
                          "plant_growth": { "enabled": true } } })");
        EXPECT_EQ(cfg.ComputeConfigSubHash(), ExpectedSubHash(body.str()));
    }
    // An explicitly-set non-default param overrides the generated default in the same format.
    {
        std::ostringstream body;
        body << std::setprecision(17) << "plant_growth:en=1;mutation_rate=" << 0.2f << ';';
        const auto cfg = WithAllOtherSimFlagsOff(
            R"({ "sim": { "plant_growth": { "enabled": true, "params": { "mutation_rate": 0.2 } } } })");
        EXPECT_EQ(cfg.ComputeConfigSubHash(), ExpectedSubHash(body.str()));
    }
    // Explicitly disabling all sim flags retains the empty compatibility baseline.
    EXPECT_EQ(WithAllOtherSimFlagsOff("{}").ComputeConfigSubHash(), std::string{});
}

// enabled is a cheap, deterministic hot-path query (structural O(1);
// functional smoke that it is side-effect-free and stable across many calls).
TEST(SystemConfig, EnabledHotPathStable) {
    const SystemConfig cfg =
        SystemConfig::FromJsonString(R"({ "sim": { "erosion": { "enabled": true } } })");
    bool acc = false;
    for (int i = 0; i < 1'000'000; ++i) {
        acc ^= cfg.enabled(SysKey::SimErosion);
    }
    // 1e6 XORs of `true` -> false; the point is no crash/alloc and a stable answer.
    EXPECT_FALSE(acc);
    EXPECT_TRUE(cfg.enabled(SysKey::SimErosion));
}

// ---- Addendum A: user.* settings extension (-101..105) ----

// -101 — user.video/audio round-trip; unnamed fields keep defaults.
TEST(SystemConfig, UserVideoAudioRoundTrip) {
    const std::string json = R"({
      "user": {
        "video": { "resolution": "3840x1600", "window_mode": "fullscreen", "vsync": false,
                   "fov": 70.0, "render_scale": 0.85, "mouse_sensitivity": 0.22 },
        "audio": { "master": 0.8, "music": 0.5 }
      }
    })";
    const SystemConfig cfg = SystemConfig::FromJsonString(json);
    const auto& u = cfg.user();
    EXPECT_EQ(u.resolution, "3840x1600");
    EXPECT_EQ(u.window_mode, "fullscreen");
    EXPECT_FALSE(u.vsync);
    EXPECT_FLOAT_EQ(u.fov, 70.0f);
    EXPECT_FLOAT_EQ(u.render_scale, 0.85f);
    EXPECT_FLOAT_EQ(u.mouse_sensitivity, 0.22f);
    EXPECT_FLOAT_EQ(u.audio_master, 0.8f);
    EXPECT_FLOAT_EQ(u.audio_music, 0.5f);
    EXPECT_FLOAT_EQ(u.audio_sfx, 1.0f); // unnamed -> default
}

// Catches an ambient level that is not saved, or that changes today's loudness for players who
// never touched it: a file without the key keeps full level, a set level survives save and load.
TEST(SystemConfig, AmbientLevelDefaultsToFullAndPersists) {
    EXPECT_FLOAT_EQ(SystemConfig::Defaults().user().audio_ambient, 1.0f);
    const auto earlier = SystemConfig::FromJsonString(
        R"({"user": {"audio": {"master": 0.8, "music": 0.5, "sfx": 0.6}}})");
    EXPECT_FLOAT_EQ(earlier.user().audio_ambient, 1.0f);
    EXPECT_FLOAT_EQ(earlier.user().audio_sfx, 0.6f);

    auto config = SystemConfig::FromJsonString(R"({"user": {"audio": {"ambient": 0.35}}})");
    EXPECT_FLOAT_EQ(config.user().audio_ambient, 0.35f);
    EXPECT_FLOAT_EQ(config.user().audio_music, 1.0f); // The other levels are not touched.
    EXPECT_FLOAT_EQ(config.user().audio_sfx, 1.0f);
    const Luminumbra::TestSupport::ScopedTempFile file("ambient_level_", ".json");
    ASSERT_TRUE(config.SaveUserOverlay(file.Path()));
    EXPECT_FLOAT_EQ(SystemConfig::LoadLayered("", file.Path()).user().audio_ambient, 0.35f);

    const auto bad = SystemConfig::FromJsonString(R"({"user": {"audio": {"ambient": "loud"}}})");
    EXPECT_FLOAT_EQ(bad.user().audio_ambient, 1.0f);
}

TEST(SystemConfig, DopplerIsOffUntilAskedForAndPersists) {
    EXPECT_FALSE(SystemConfig::Defaults().user().audio_doppler);
    EXPECT_FALSE(SystemConfig::FromJsonString(R"({"user": {"audio": {"master": 0.8}}})")
                     .user()
                     .audio_doppler);
    auto config = SystemConfig::FromJsonString(R"({"user": {"audio": {"doppler": true}}})");
    EXPECT_TRUE(config.user().audio_doppler);
    const Luminumbra::TestSupport::ScopedTempFile file("doppler_", ".json");
    ASSERT_TRUE(config.SaveUserOverlay(file.Path()));
    EXPECT_TRUE(SystemConfig::LoadLayered("", file.Path()).user().audio_doppler);
    // Only a real boolean counts.
    EXPECT_FALSE(SystemConfig::FromJsonString(R"({"user": {"audio": {"doppler": "yes"}}})")
                     .user()
                     .audio_doppler);
}

TEST(SystemConfig, SoundOutputChoicesPersistAndUnknownPresetsAreIgnored) {
    const auto config = SystemConfig::FromJsonString(
        R"({"user": {"audio": {"listening": "headphones", "preset": "cinematic"}}})");
    EXPECT_EQ(config.user().audio_listening, "headphones");
    EXPECT_EQ(config.user().audio_preset, "cinematic");
    const Luminumbra::TestSupport::ScopedTempFile file("sound_choices_", ".json");
    ASSERT_TRUE(config.SaveUserOverlay(file.Path()));
    const auto reloaded = SystemConfig::LoadLayered("", file.Path());
    EXPECT_EQ(reloaded.user().audio_listening, "headphones");
    EXPECT_EQ(reloaded.user().audio_preset, "cinematic");
    EXPECT_EQ(reloaded.ComputeConfigSubHash(), SystemConfig::Defaults().ComputeConfigSubHash());

    const auto bad = SystemConfig::FromJsonString(
        R"({"user": {"audio": {"listening": "loudest", "preset": "loudest"}}})");
    EXPECT_EQ(bad.user().audio_listening, "automatic");
    EXPECT_EQ(bad.user().audio_preset, "stylised_readable");
}

// Fault: a settings file saved before the named presets keeps a name no list offers, so the
// screen shows nothing chosen and the mixer is never told.
TEST(SystemConfig, EarlierLoudnessNamesMoveToTheNamedPresets) {
    const auto saved = [](const char* name) {
        return SystemConfig::FromJsonString(std::string(R"({"user": {"audio": {"preset": ")") +
                                            name + R"("}}})")
            .user()
            .audio_preset;
    };
    EXPECT_EQ(saved("natural"), "stylised_readable");
    EXPECT_EQ(saved("clear"), "stylised_readable");
    EXPECT_EQ(saved("night"), "cinematic");
    EXPECT_EQ(saved("cinematic"), "cinematic");
    // What is saved afterwards is the new name, so the earlier name is gone for good.
    const auto migrated =
        SystemConfig::FromJsonString(R"({"user": {"audio": {"preset": "night"}}})");
    const Luminumbra::TestSupport::ScopedTempFile file("sound_migrated_", ".json");
    ASSERT_TRUE(migrated.SaveUserOverlay(file.Path()));
    EXPECT_EQ(SystemConfig::LoadLayered("", file.Path()).user().audio_preset, "cinematic");
    EXPECT_EQ(SystemConfig::Defaults().user().audio_preset, "stylised_readable");
}

// Default look sensitivity is 25% of the prior 0.1 (2026-06-18).
// Shipping VSync defaults ON; saved user settings remain authoritative.
TEST(SystemConfig, UserVideoDefaults) {
    const auto config = SystemConfig::Defaults();
    const auto& u = config.user();
    EXPECT_FLOAT_EQ(u.mouse_sensitivity, 0.025f);
    EXPECT_TRUE(u.vsync);
    EXPECT_EQ(u.frame_cap, 0);
}

TEST(SystemConfig, LodCrossfadeIsAnOptInVideoPreference) {
    Luminumbra::TestSupport::ScopedTempFile file("lod_fade_", ".json");
    auto config = SystemConfig::Defaults();
    EXPECT_FALSE(config.user().lod_crossfade_all);
    config.user().lod_crossfade_all = true;
    ASSERT_TRUE(config.SaveUserOverlay(file.Path()));
    const auto loaded = SystemConfig::LoadLayered("", file.Path());
    EXPECT_TRUE(loaded.user().lod_crossfade_all);
    EXPECT_EQ(loaded.ComputeConfigSubHash(), SystemConfig::Defaults().ComputeConfigSubHash());
}

TEST(SystemConfig, FramePacingPersistsEverySupportedChoice) {
    for (const int cap : {0, 30, 60, 120, 144, 165, 240}) {
        for (const bool vsync : {false, true}) {
            SCOPED_TRACE(cap);
            SCOPED_TRACE(vsync);
            const Luminumbra::TestSupport::ScopedTempFile file("frame_pacing_", ".json");
            const nlohmann::json document = {
                {"user", {{"video", {{"vsync", vsync}, {"frame_cap", cap}}}}}};
            const auto config = SystemConfig::FromJsonString(document.dump());
            EXPECT_EQ(config.user().vsync, vsync);
            EXPECT_EQ(config.user().frame_cap, cap);
            ASSERT_TRUE(config.SaveUserOverlay(file.Path()));
            const auto reloaded = SystemConfig::LoadLayered("", file.Path());
            EXPECT_EQ(reloaded.user().vsync, vsync);
            EXPECT_EQ(reloaded.user().frame_cap, cap);
            EXPECT_EQ(reloaded.ComputeConfigSubHash(),
                      SystemConfig::Defaults().ComputeConfigSubHash());
        }
    }
}

TEST(SystemConfig, InvalidFramePacingValuesKeepDefaultsOrPreviousOverlay) {
    const auto invalid_caps = nlohmann::json::parse(
        R"([null,true,false,"30","60","165","unlimited",30.0,60.0,60.5,165.0,
            -1,1,29,31,61,164,166,300,[],{},4294967326,4294967356,4294967461,
            18446744073709551615,-9223372036854775808])");
    for (const auto& cap : invalid_caps) {
        SCOPED_TRACE(cap.dump());
        const nlohmann::json document = {{"user", {{"video", {{"frame_cap", cap}}}}}};
        EXPECT_EQ(SystemConfig::FromJsonString(document.dump()).user().frame_cap, 0);
        auto config = SystemConfig::Defaults();
        config.OverlayUserFromJsonString(R"({"user":{"video":{"frame_cap":144}}})");
        config.OverlayUserFromJsonString(document.dump());
        EXPECT_EQ(config.user().frame_cap, 144);
    }
    const auto invalid_vsync = nlohmann::json::parse(R"([null,0,1,"on","off",[],{}])");
    for (const auto& vsync : invalid_vsync) {
        SCOPED_TRACE(vsync.dump());
        const nlohmann::json document = {{"user", {{"video", {{"vsync", vsync}}}}}};
        EXPECT_TRUE(SystemConfig::FromJsonString(document.dump()).user().vsync);
        auto config = SystemConfig::Defaults();
        config.OverlayUserFromJsonString(R"({"user":{"video":{"vsync":false}}})");
        config.OverlayUserFromJsonString(document.dump());
        EXPECT_FALSE(config.user().vsync);
    }
    auto config = SystemConfig::Defaults();
    config.OverlayUserFromJsonString(R"({"user":{"video":{"vsync":false,"frame_cap":240}}})");
    config.OverlayUserFromJsonString(R"({"user":{"video":{"unknown_setting":120}}})");
    config.OverlayUserFromJsonString(R"({"user":{"video":{}}})");
    EXPECT_FALSE(config.user().vsync);
    EXPECT_EQ(config.user().frame_cap, 240);
}

TEST(SystemConfig, InvalidInMemoryFrameCapSavesAsUnlimited) {
    const Luminumbra::TestSupport::ScopedTempFile file("frame_pacing_", ".json");
    auto config = SystemConfig::Defaults();
    config.user().frame_cap = 61;
    ASSERT_TRUE(config.SaveUserOverlay(file.Path()));
    EXPECT_EQ(SystemConfig::LoadFromFile(file.Path()).user().frame_cap, 0);
}

// -105 — keybind map resolves action->key; missing action -> fallback.
TEST(SystemConfig, UserControlsKeybindRoundTrip) {
    const std::string json = R"({
      "user": { "controls": { "Move_Forward": 87, "Jump": 32 } }
    })";
    const SystemConfig cfg = SystemConfig::FromJsonString(json);
    EXPECT_EQ(cfg.keybind("Move_Forward", -1), 87);
    EXPECT_EQ(cfg.keybind("Jump", -1), 32);
    EXPECT_EQ(cfg.keybind("Crouch", 67), 67); // unbound -> fallback (compiled default)
}

// -102 — user.* never moves the config sub-hash.
TEST(SystemConfig, UserSettingsDoNotHash) {
    const std::string json = R"({
      "user": { "video": { "fov": 120.0, "vsync": false },
                "controls": { "Jump": 32 } }
    })";
    const SystemConfig cfg = SystemConfig::FromJsonString(json);
    EXPECT_EQ(cfg.ComputeConfigSubHash(), SystemConfig::Defaults().ComputeConfigSubHash());
}

// -103 — SaveUserOverlay round-trips and writes ONLY user.* (no sim/render leakage).
TEST(SystemConfig, UserOverlaySaveReload) {
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() / "lumin_systemconfig_test";
    std::error_code rm_ec;
    std::filesystem::remove_all(dir, rm_ec); // non-throwing pre-clean
    const std::filesystem::path path = dir / "settings.json";

    const SystemConfig cfg = SystemConfig::FromJsonString(R"({
      "sim": { "erosion": { "enabled": true } },
      "user": { "video": { "fov": 95.0, "window_mode": "windowed" },
                "controls": { "Sprint": 340 } }
    })");
    ASSERT_TRUE(cfg.SaveUserOverlay(path));

    // The written file must contain only user.* — no sim/render keys. Scope the stream so
    // its handle is closed before cleanup (Windows can't delete an open file).
    std::string text;
    {
        const std::ifstream in(path);
        std::ostringstream ss;
        ss << in.rdbuf();
        text = ss.str();
    }
    EXPECT_NE(text.find("\"user\""), std::string::npos);
    EXPECT_EQ(text.find("\"sim\""), std::string::npos);
    EXPECT_EQ(text.find("\"render\""), std::string::npos);

    const SystemConfig reloaded = SystemConfig::LoadFromFile(path);
    EXPECT_FLOAT_EQ(reloaded.user().fov, 95.0f);
    EXPECT_EQ(reloaded.user().window_mode, "windowed");
    EXPECT_EQ(reloaded.keybind("Sprint", -1), 340);
    EXPECT_TRUE(reloaded.enabled(SysKey::SimErosion)); // overlay carries no sim flags

    std::filesystem::remove_all(dir, rm_ec); // non-throwing teardown
}

// -104 — overlay merge precedence: user.* from overlay, sim/render from defaults;
// a sim.* in the overlay is ignored.
TEST(SystemConfig, OverlayMergePrecedence) {
    SystemConfig cfg = SystemConfig::FromJsonString(R"({
      "sim": { "plant_growth": { "enabled": true } },
      "user": { "video": { "fov": 45.0 } }
    })");
    EXPECT_TRUE(cfg.enabled(SysKey::SimPlantGrowth));
    EXPECT_FLOAT_EQ(cfg.user().fov, 45.0f);

    // Overlay only changes user.*; its sim flag must be ignored.
    cfg.OverlayUserFromJsonString(R"({
      "sim": { "plant_growth": { "enabled": false } },
      "user": { "video": { "fov": 100.0 } }
    })");
    EXPECT_TRUE(cfg.enabled(SysKey::SimPlantGrowth)); // unchanged by overlay
    EXPECT_FLOAT_EQ(cfg.user().fov, 100.0f);          // overlay wins for user.*
}

TEST(SystemConfig, MalformedOverlayKeepsSettings) {
    SystemConfig cfg = SystemConfig::FromJsonString(R"({ "user": { "video": { "fov": 60.0 } } })");
    cfg.OverlayUserFromJsonString("}{ not json");
    EXPECT_FLOAT_EQ(cfg.user().fov, 60.0f); // unchanged
}

TEST(SystemConfig, EnabledMissingTrueFalseAndMalformed) {
    for (const auto& entry : {"{}",
                              "{\"enabled\":true}",
                              "{\"enabled\":false}",
                              "{\"enabled\":0}",
                              "{\"enabled\":null}",
                              "false"}) {
        auto json = nlohmann::json::parse(entry);
        const nlohmann::json document = {{"sim", {{"erosion", json}}}};
        const auto cfg = SystemConfig::FromJsonString(document.dump());
        const bool expected = !(json.is_object() && json.contains("enabled") &&
                                json["enabled"].is_boolean() && !json["enabled"].get<bool>());
        EXPECT_EQ(cfg.enabled(SysKey::SimErosion), expected) << entry;
    }
}

TEST(SystemConfig, PackagedFlagsAgreeWithCompiledDefaults) {
    const auto path = std::filesystem::path(__FILE__).parent_path().parent_path().parent_path() /
                      "data/common/systems.json";
    ASSERT_TRUE(std::filesystem::exists(path));
    std::ifstream file(path);
    auto document = nlohmann::json::parse(file);
    // The game's file names the remaining systems. It only tunes them, so its flags stay on.
    std::ifstream game_file(path.parent_path() / "game/systems.json");
    // Named, because items() does not keep a temporary document alive.
    const auto game_document = nlohmann::json::parse(game_file);
    for (const auto& [section, entries] : game_document.items()) {
        if (!entries.is_object())
            continue;
        for (const auto& [name, entry] : entries.items()) {
            if (!entry.is_object())
                continue;
            EXPECT_FALSE(document.at(section).contains(name)) << name;
            document[section][name] = {{"enabled", entry.value("enabled", true)}};
        }
    }
#define CHECK_PACKAGED_FLAG(name, section, json_section, json_name, residency)                     \
    EXPECT_EQ(document.at(json_section).at(json_name).at("enabled").get<bool>(),                   \
              SystemConfig::Defaults().enabled(SysKey::name))                                      \
        << (json_name);
    LUMIN_CONFIG_KEY_TABLE(CHECK_PACKAGED_FLAG)
#undef CHECK_PACKAGED_FLAG
    const auto packaged = SystemConfig::LoadFromFile(path);
    for (unsigned key = 0; key < static_cast<unsigned>(SysKey::Count); ++key)
        EXPECT_EQ(packaged.enabled(static_cast<SysKey>(key)),
                  SystemConfig::Defaults().enabled(static_cast<SysKey>(key)))
            << key;
}

TEST(SystemConfig, SavedFalseVsyncRemainsAuthoritative) {
    auto cfg = SystemConfig::Defaults();
    cfg.OverlayUserFromJsonString(R"({"user":{"video":{"vsync":false}},
        "sim":{"erosion":{"enabled":false}},"render":{"taau":{"enabled":false}}})");
    EXPECT_FALSE(cfg.user().vsync);
    EXPECT_TRUE(cfg.enabled(SysKey::SimErosion));
    EXPECT_TRUE(cfg.enabled(SysKey::RenderTaau));
}

TEST(SystemConfig, FarWorldCaveFieldDefaultsAndExactNumericCodes) {
    using namespace Luminumbra::Rendering;
    using Luminumbra::World::FarCaveMode;
    const auto defaults = SystemConfig::Defaults();
    EXPECT_TRUE(defaults.enabled(SysKey::RenderFarWorldLadder));
    EXPECT_EQ(ResolveFarWorldCaveField(
                  defaults.param(SysParam::FarWorldCaveField, kDefaultFarWorldCaveFieldCode)),
              FarCaveMode::BandLimited);
    // The compiled schema default and the selector fallback must agree.
    constexpr float schema_defaults[]{
#define SCHEMA_SCALAR_DEFAULT(ENUM, OWNER, NAME, VEC, DEFAULT, X, Y, Z) DEFAULT,
        LUMIN_CONFIG_PARAM_TABLE(SCHEMA_SCALAR_DEFAULT)
#undef SCHEMA_SCALAR_DEFAULT
    };
    EXPECT_EQ(schema_defaults[static_cast<std::size_t>(SysParam::FarWorldCaveField)],
              kDefaultFarWorldCaveFieldCode);
    for (const auto& [code, expected] : {std::pair{"0", FarCaveMode::BandLimited},
                                         std::pair{"-0.0", FarCaveMode::BandLimited},
                                         std::pair{"1", FarCaveMode::BoxFiltered},
                                         std::pair{"1.0", FarCaveMode::BoxFiltered}}) {
        const auto cfg = SystemConfig::FromJsonString(
            std::string(
                R"({"render":{"far_world_ladder":{"enabled":true,"params":{"cave_field":)") +
            code + "}}}}");
        EXPECT_TRUE(cfg.enabled(SysKey::RenderFarWorldLadder));
        EXPECT_EQ(ResolveFarWorldCaveField(cfg.param(SysParam::FarWorldCaveField, -1)), expected);
    }
}

TEST(SystemConfig, InvalidCaveCodesCannotRoundOrUnderflowToValidEnumCodes) {
    using namespace Luminumbra::Rendering;
    for (const auto code : {"-1",
                            "2",
                            "255",
                            "0.5",
                            "1.5",
                            "1.00000001",
                            "0.99999999",
                            "1e-46",
                            "-1e-46",
                            "1e39",
                            "-1e39"}) {
        SCOPED_TRACE(code);
        const auto cfg = SystemConfig::FromJsonString(
            std::string(
                R"({"render":{"far_world_ladder":{"enabled":true,"params":{"cave_field":)") +
            code + "}}}}");
        EXPECT_TRUE(cfg.enabled(SysKey::RenderFarWorldLadder));
        EXPECT_FALSE(ResolveFarWorldCaveField(
            cfg.param(SysParam::FarWorldCaveField, kDefaultFarWorldCaveFieldCode)));
    }
}

TEST(SystemConfig, ExplicitNonNumericCaveFieldsRefuseLadderWithoutChangingOtherParameters) {
    using namespace Luminumbra::Rendering;
    for (const auto value : {"true", "false", R"("BoxFiltered")", "null", "[]", "{}"}) {
        SCOPED_TRACE(value);
        const auto cfg = SystemConfig::FromJsonString(
            std::string(
                R"({"render":{"far_world_ladder":{"enabled":true,"params":{"cave_field":)") +
            value + R"(}},"circadian":{"params":{"amplitude":)" + value + "}}}}");
        const auto requested = ResolveFarWorldCaveField(
            cfg.param(SysParam::FarWorldCaveField, kDefaultFarWorldCaveFieldCode));
        EXPECT_FALSE(requested); // Also selects startup's invalid-code warning.
        EXPECT_FLOAT_EQ(cfg.param(SysParam::CircadianAmplitude, .75f), .75f);
        FarWorldRenderer renderer(RequestedFarWorldMode(cfg.enabled(SysKey::RenderFarWorldLadder)));
        renderer.SetRequestedCavePolicy(requested);
        const auto selection = renderer.Selection(FarWorldPurpose::World);
        EXPECT_EQ(selection.refusal, FarWorldRefusal::InvalidCavePolicy);
        EXPECT_EQ(selection.effective, FarWorldMode::Legacy);
        EXPECT_FALSE(renderer.CavePolicy(selection).effective);
        Luminumbra::JobSystem jobs;
        EXPECT_EQ(renderer.BindFixture(jobs, {}, 1, 1, FarWorldDevelopmentLimits()),
                  FarWorldRefusal::InvalidCavePolicy);
    }
    const auto absent = SystemConfig::FromJsonString(
        R"({"render":{"far_world_ladder":{"enabled":true,"params":{}}}})");
    EXPECT_EQ(ResolveFarWorldCaveField(
                  absent.param(SysParam::FarWorldCaveField, kDefaultFarWorldCaveFieldCode)),
              Luminumbra::World::FarCaveMode::BandLimited);
}

TEST(SystemConfig, CaveFieldIsRenderOnlyAndIgnoredByUserOverlay) {
    using namespace Luminumbra::Rendering;
    using Luminumbra::World::FarCaveMode;
    const auto sim = SystemConfig::FromJsonString(R"({"sim":{"erosion":{"enabled":true}}})");
    for (const auto enabled : {"false", "true"}) {
        for (const auto code : {"0", "1", "0.5"}) {
            auto cfg = SystemConfig::FromJsonString(
                std::string(
                    R"({"sim":{"erosion":{"enabled":true}},"render":{"far_world_ladder":{"enabled":)") +
                enabled + R"(,"params":{"cave_field":)" + code + "}}}}");
            EXPECT_EQ(cfg.ComputeConfigSubHash(), sim.ComputeConfigSubHash());
            cfg.OverlayUserFromJsonString(R"({"render":{"far_world_ladder":{
                "enabled":true,"params":{"cave_field":1}}}})");
            if (std::string(code) == "0") {
                EXPECT_EQ(ResolveFarWorldCaveField(cfg.param(SysParam::FarWorldCaveField, -1)),
                          FarCaveMode::BandLimited);
            } else if (std::string(code) == "1") {
                EXPECT_EQ(ResolveFarWorldCaveField(cfg.param(SysParam::FarWorldCaveField, -1)),
                          FarCaveMode::BoxFiltered);
            } else {
                EXPECT_FALSE(ResolveFarWorldCaveField(cfg.param(SysParam::FarWorldCaveField, -1)));
            }
            EXPECT_EQ(cfg.enabled(SysKey::RenderFarWorldLadder), std::string(enabled) == "true");
        }
    }
}

} // namespace
