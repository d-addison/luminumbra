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
    EXPECT_EQ(ConfigIdentity(SystemConfig::Defaults()), "0c3955965e43924f");
    const auto path = std::filesystem::path(__FILE__).parent_path().parent_path().parent_path() /
                      "data/common/systems.json";
    ASSERT_TRUE(std::filesystem::exists(path));
    Luminumbra::world::GameSession legacy;
    legacy.ApplySystemConfig(SystemConfig::LoadFromFile(path));
    EXPECT_EQ(legacy.LegacyRevision3SystemConfigIdentity(), "60ab3c242d54ce89");
    EXPECT_EQ(ConfigIdentity(SystemConfig::LoadFromFile(path)), "0c3955965e43924f");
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

TEST(SystemConfig, RegionalCadenceAuthorityIdentity) {
    using Values = luminumbra::core::SimulationIdentityValues;
    namespace C = Luminumbra::Components;
    Luminumbra::world::GameSession session;
    EXPECT_EQ(Values::kAuthorityRulesRevision, 21u);
    EXPECT_EQ(Values::kNonRegionalAuthorityRulesRevision, 21u);
    EXPECT_EQ(session.EffectiveIdentityValues().EffectiveAuthorityRulesRevision(), 21u);
    EXPECT_EQ(session.SystemConfigIdentity(), "0c3955965e43924f");
    // Revision 18 distant creature admission and revision 19 storm drift applied only
    // with active regions.
    EXPECT_NE(session.SystemConfigIdentity(), "c77b015c7d1db61a");
    EXPECT_NE(session.SystemConfigIdentity(), "817f21186553d7c7");
    EXPECT_NE(session.SystemConfigIdentity(), "bf48b15682a969bd");
    EXPECT_TRUE(session.SimulationHostIntegrationEnabled());
    session.SetActiveRegionsEnabled(false);
    EXPECT_EQ(session.EffectiveIdentityValues().EffectiveAuthorityRulesRevision(), 21u);
    EXPECT_NE(session.SystemConfigIdentity(), "bafe22eabc5fc385");
    // Plant persistence moves the nonregional profile from revision 17 to 18.
    EXPECT_NE(session.SystemConfigIdentity(), "55226f4e073e8f0c");
    EXPECT_EQ(session.SystemConfigIdentity(), "7d1a28a882f331fe");
    EXPECT_FALSE(session.SimulationHostIntegrationEnabled());
    session.SetActiveRegionsEnabled(true);
    EXPECT_EQ(session.SystemConfigIdentity(), "0c3955965e43924f");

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
    // independent encoding: pre-body (339/359 bytes) and current (619/639 bytes).
    struct Vector {
        const char* name;
        std::array<const char*, 6> hashes;
    };
    constexpr Vector vectors[]{
        {"hydrology_weather",
         {"b1975c398a0d70f1",
          "a27428f827b08a5c",
          "99e95f36d4fc9f31",
          "23be26e2546a0e7a",
          "d1cda2abdb9ad30b",
          "b28334bf05b0ab18"}},
        {"weather_events",
         {"979cacb197b79b45",
          "2292f3ccaff24418",
          "67076e7b3ca17d45",
          "455e323c2d5080de",
          "0983eb84b2482937",
          "136c73fe14197b24"}},
        {"aether_state",
         {"4da37f266978b979",
          "8e6a7a84d629a094",
          "d1fe3577d38e9929",
          "a9f11c36b15d4702",
          "cbab00e5d3ca5903",
          "7d69173a9f0ca110"}},
        {"water_high_res",
         {"f19ddc19ff363221",
          "7348092b30f1914c",
          "204f4463e5f184a1",
          "77bc1aa8d3d992aa",
          "510f199542d4709b",
          "65c33012092c69a8"}},
        {"active_regions",
         {"0820e02bb23ece12",
          "da1805258fa4487b",
          "7d1a28a882f331fe",
          "60ab3c242d54ce89",
          "85ad75eb0241b724",
          "0c3955965e43924f"}},
        {"mutation_rate",
         {"685d3dd6e3bacd77",
          "a62bdbafc4601ffe",
          "099463d074b7194b",
          "87c6f0914eb60e88",
          "58927357f2c84361",
          "8da62ea6218ffd92"}},
        {"energy_drain_per_second",
         {"f308a2a1a5d112a9",
          "18735f98f65c0fa0",
          "6d6543f558195b0d",
          "2049da7218c8c4b2",
          "7da9d9b99644bc9f",
          "81dc0bf53f20bd0c"}},
        {"energy_rest_recover",
         {"f316851aa23f4334",
          "2f95058289a5ad41",
          "07f6b12ca15cf3dc",
          "5c667288b978f003",
          "0e93e4d52229c05e",
          "fba084ba8c32b7b5"}},
        {"energy_sleep_recover",
         {"07d7dc3b1cb8e286",
          "64cf3a3876a63c6f",
          "bb5368c6e4eae71a",
          "10afe978edc705ad",
          "f15aac9ccd2645e8",
          "ffa6c5376881bdc3"}},
        {"hunger_growth_per_second",
         {"789f49bc80b89f48",
          "5f41ddee12f96469",
          "0387f2ce34bd0b84",
          "fcded29c6381fc37",
          "1cb2b480a1e17066",
          "d2a18f7ae4c2ea7d"}},
        {"hunger_graze_sate",
         {"e0c54945f81bebd2",
          "c58f61438283acbb",
          "0b1e8e2af833bebe",
          "bfa151bde98c6f49",
          "8dc7dfa4b5a5cd64",
          "daaecf565318d30f"}},
        {"stamina_rest_recover",
         {"1d8582c805590483",
          "95cf8dda33f6129e",
          "8f829f4dc9b157eb",
          "7fbbf8d5d02193b4",
          "0c3830d37c0fb941",
          "db5d2c16946a0cf2"}},
        {"stamina_move_drain",
         {"32e3f58cad39f794",
          "112c0bbb3b564bb5",
          "8ba245e164f04198",
          "3670057f1b14c3e3",
          "50496332fc0704c2",
          "2cf1cf3603a863e9"}},
        {"herd_weight",
         {"01da4d6dacc5ce11",
          "8a0bbebc4f23dca8",
          "c8d370a7fb665695",
          "0cd5ce25eea4171a",
          "fff82456644efb27",
          "ef88a913cab65d94"}},
        {"alignment_weight",
         {"8548338bfa873dd2",
          "744e628d28ea8d3b",
          "5b9b713c84d0313e",
          "64243c03ebf7c149",
          "aa9db9628d3f0be4",
          "6ec67a78c77a7f8f"}},
        {"catch_radius",
         {"9c9a064a0d815352",
          "6059fabd1d4d6d3b",
          "50f883291a87113e",
          "77592945e93dc0c9",
          "78d227558af7ebe4",
          "72738016dac75f8f"}},
        {"catch_satiation",
         {"ff92cc970fa81e81",
          "e8651d0cf0481fd0",
          "c429cd950075787d",
          "f4b51fb6cf0e578a",
          "45906dd10c6ed12f",
          "81fc7a45654a679c"}},
        {"flock_neighbor_radius",
         {"66d35a8ed48e9382",
          "46917eced8c41fcb",
          "f21115326be5a14e",
          "57846f6b4646eff9",
          "7f615b807b88da54",
          "9cec4da2bab8dcff"}},
        {"flock_separation_radius",
         {"f36052321e998752",
          "35924e24de9ba1bb",
          "ac87c8b9448d93be",
          "ce1f752dfa55f4c9",
          "6320b839c30cd264",
          "676fcbe18747b80f"}},
        {"flock_cohesion_weight",
         {"35799529611c3ef7",
          "ddf4b8dc6677d216",
          "b03919413208b703",
          "6419052d9ac49008",
          "5829a0d507b85c39",
          "a94343e3a287d4ca"}},
        {"flock_separation_weight",
         {"fc70e688455b7206",
          "273ecb89b161b07f",
          "adfdf495d5760f2a",
          "7b895025fac53f2d",
          "0d41a3839e304218",
          "634db0cfe235b3b3"}},
        {"graze_radius",
         {"43327ef3839a8cd2",
          "14c2b315c22d7ebb",
          "e07f5aa427c850be",
          "220e876b750b1049",
          "0b77d46e67ba3f64",
          "ebd5e04f2dd4050f"}},
        {"graze_per_creature",
         {"fc072684a572ed4b",
          "b645de3ab15dccea",
          "5bb5982de3c1325f",
          "4821155bbaf8af5c",
          "f80e3f95531b4c3d",
          "7e60aa5945f0021e"}},
        {"regrow_per_tick",
         {"8829887f8c91cf3d",
          "0c6616102fb38e04",
          "092c4489596d02d9",
          "a26425a9c07e3cd6",
          "93e53f894bb25293",
          "00ac978ce9e44a20"}},
        {"feed_per_graze",
         {"6a01bedb4fea3e78",
          "e51b17daf0237e31",
          "09479ad8a593174c",
          "4b8920bf3f9be767",
          "dc558581dcc7a72e",
          "53e8c778b98f9b85"}},
        {"rise_rate_per_second",
         {"d58e9289ead43be3",
          "e332a454d1534df6",
          "cb20f1f643ae7f63",
          "d20282977cf96f94",
          "e4f67c7fc6d2fbd9",
          "1f2a6369ea4aefea"}},
        {"drink_rate_per_second",
         {"23959a73c2d11e52",
          "191db6c63cb211bb",
          "3b693006cf2e03be",
          "fe54bd6f9e8d8bc9",
          "e5fa606427de4264",
          "d8a63522f8c3280f"}},
        {"seek_threshold",
         {"a4818c84cd83cc33",
          "e835b61ede798d46",
          "3a41156f462bfc73",
          "77c086e95acb7d64",
          "a9b5f50d6cb71c09",
          "03e5a8f5959c375a"}},
        {"hunger_threshold",
         {"187dca69ca9a513b",
          "85c847e687f4a5a6",
          "24e6cd72751cd5d3",
          "0e2a413a6b9f490c",
          "7d687f937f1377a9",
          "a2217ea57b08d17a"}},
        {"feed_radius",
         {"23cb6d3f5fd7e78b",
          "fd99893e4690866e",
          "cde02b6fe9d0373b",
          "3262959885cf209c",
          "213c7e674500fff1",
          "e7adf8fff94992a2"}},
        {"feed_rate_per_tick",
         {"2634683024d49a3b",
          "794d059552e2de62",
          "73dfba1033be8a97",
          "1be0df00c5d9920c",
          "5ffcc1807391fb55",
          "f8fbfd88fe86c7b6"}},
        {"maturity_ticks",
         {"aa5addef1bd017a3",
          "a58343c2a697cb9a",
          "516e200f1b58930f",
          "8da2c96e50024954",
          "0fe79999ed58b1cd",
          "b0df079bef7aaf2e"}},
        {"cooldown_ticks",
         {"9855901802c6298b",
          "a48754555c4d6fba",
          "41a44b087da2edaf",
          "a6ecb87128bd629c",
          "68e04996fddf64ad",
          "f42b757bc473388e"}},
        {"healthy_stamina",
         {"6f47172c8a7d2fd2",
          "6c8b94a8e0aa0d3b",
          "5b56c29b6d5fb13e",
          "4e231fa47bedb349",
          "364a0649d4968be4",
          "75c1c8cc68a1ff8f"}},
        {"mate_seek_radius",
         {"f2dc3640d6074196",
          "dff4c37ba109673f",
          "b68419878abc886a",
          "ea4ca76611a910fd",
          "7491c4a80f0fadd8",
          "fc47955d3db3d5f3"}},
        {"courtship_radius",
         {"75bdd1c6e3c940d2",
          "e9a8f4a18c6387bb",
          "8261c0aa8a1fb9be",
          "5499da3ed539c449",
          "3f14b35bc10f9864",
          "d718a4cdff68be0f"}},
        {"courtship_ticks",
         {"bdf689fe074c9c27",
          "35135ba4b936ad3e",
          "ecf10bba84ded50b",
          "1c0427bf58fe8038",
          "4b7284ad6421ada1",
          "b54a293eb7ed5a52"}},
        {"spawn_radius",
         {"9d31f8449f67230e",
          "f032d4d9330b575b",
          "54865419c66c83de",
          "cfe1b76e5757ddb5",
          "003d3c31bd9931c4",
          "7692bba458c7a6ef"}},
        {"deposit",
         {"7568296522c4fe1b",
          "19cbb15616c88f3e",
          "ba83179a8041770b",
          "2857e1634040ad6c",
          "90b507feb82b2fa1",
          "5ce64871fd639c52"}},
        {"trail_weight",
         {"5f470b8621134834",
          "3dd16aa2d936bf71",
          "522f88cff2a5120c",
          "c896f8f4384cf503",
          "3ba7bf16d9d35e6e",
          "088dd9c3a6285e45"}},
        {"goal_weight",
         {"39b325ecef65bad3",
          "521197e9e2202a96",
          "dbf0594798d93f83",
          "05629935822ec304",
          "a9f0c588df5616b9",
          "0faf9352fcf8814a"}},
        {"amplitude",
         {"a01007e699175c93",
          "ffb23717440b9906",
          "39281aa9647904b3",
          "fdcc2987aac02fdc",
          "3b779badee5e7541",
          "f8ebc7ba090748f2"}},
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
            const std::size_t offset = regions ? 3u : 0u;
            EXPECT_EQ(session.LegacyRevision3SystemConfigIdentity(), vectors[i].hashes[offset]);
            EXPECT_NE(session.SystemConfigIdentity(), vectors[i].hashes[offset + 1]);
            EXPECT_EQ(session.SystemConfigIdentity(), vectors[i].hashes[offset + 2]);
        }
    }
}

TEST(SystemConfig, FrozenIdentitySessionOptionsCoverBothRegionProfiles) {
    constexpr std::array<const char*, 3> expected[]{
        {"6940021d07bb62cf", "e72bcb33b7c6855e", "7be6b3c4b7110b2b"},
        {"dc39d8a56618c7ff", "439fdcf4f5853f92", "648942d9aace8647"},
        {"0017f78957d1631d", "8654020ced62b8f0", "ee73c2b3c875d91d"},
        {"c66b76418c25cab5", "0b8d5cf15d9d0cc8", "8b38f12cc255c6b5"},
        {"fb71ff0134ef6715", "a9860ac054990fe8", "66067360d54f1455"},
        {"0820df2bb23ecc5f", "2709eb5940b0e232", "500f088ccf358ee7"},
        {"973a17daa4bfe1cc", "51639b4b2e371945", "aedc375b5d8bbb26"},
        {"e49a4f3da30a6690", "b486491d067c6f75", "a385a87c361e7456"},
        {"8426406d0826954e", "868456b11ab0f327", "592dba179e655594"},
        {"acd293f874d98fe6", "5d1d74e866795eaf", "9bcdfa268a8d031c"},
        {"6d5a1d4eaaa43586", "041f68629fe2794f", "9f5ef2bf633b25bc"},
        {"60ab39242d54c970", "ab363211028beb95", "a2e838bd5a924476"},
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
            EXPECT_NE(session.SystemConfigIdentity(), expected[index][1]);
            EXPECT_EQ(session.SystemConfigIdentity(), expected[index][2]);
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
        "render":{"moonlight":{"enabled":false,"params":{"strength":0.75}}},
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
    EXPECT_FLOAT_EQ(cfg.param(SysParam::MoonlightStrength, 0.5f), 0.5f);
}

TEST(SystemConfig, DefaultsRequestFarWorldLadder) {
    const SystemConfig cfg = SystemConfig::Defaults();
    EXPECT_TRUE(cfg.enabled(SysKey::SimPlantGrowth));
    EXPECT_TRUE(cfg.enabled(SysKey::SimErosion));
    EXPECT_TRUE(cfg.enabled(SysKey::RenderMoonlight));
    EXPECT_TRUE(cfg.enabled(SysKey::RenderTreeWind));
    EXPECT_TRUE(cfg.enabled(SysKey::RenderFarWorldLadder));
    EXPECT_FLOAT_EQ(cfg.param(SysParam::PlantMutationRate, 0.123f), 0.123f);
    EXPECT_FLOAT_EQ(cfg.param(SysParam::MoonlightStrength, 0.5f), 0.5f);
}

TEST(SystemConfig, MissingFileIsDefaults) {
    const SystemConfig cfg = SystemConfig::LoadFromFile("this/path/does/not/exist.json");
    for (unsigned key = 0; key < static_cast<unsigned>(SysKey::Count); ++key)
        EXPECT_TRUE(cfg.enabled(static_cast<SysKey>(key))) << key;
    EXPECT_TRUE(cfg.enabled(SysKey::RenderMoonlight));
    EXPECT_TRUE(cfg.enabled(SysKey::RenderFarWorldLadder));
    EXPECT_FLOAT_EQ(cfg.param(SysParam::MoonlightStrength, 0.7f), 0.7f);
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
        "moonlight": { "enabled": true, "params": { "strength": 0.42, "color": [0.6, 0.7, 1.0] } }
      },
      "sim": {
        "plant_growth": { "enabled": false, "params": { "mutation_rate": 0.08 } }
      }
    })";
    const SystemConfig cfg = SystemConfig::FromJsonString(json);
    EXPECT_TRUE(cfg.enabled(SysKey::RenderMoonlight));
    EXPECT_FALSE(cfg.enabled(SysKey::SimPlantGrowth));
    EXPECT_FLOAT_EQ(cfg.param(SysParam::MoonlightStrength, -1.0f), 0.42f);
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
    on["render"]["moonlight"]["params"]["strength"] = 9.9;
    off["render"]["moonlight"]["params"]["strength"] = 0.1;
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

// Default look sensitivity is 25% of the prior 0.1 (2026-06-18).
// Shipping VSync defaults ON; saved user settings remain authoritative.
TEST(SystemConfig, UserVideoDefaults) {
    const auto config = SystemConfig::Defaults();
    const auto& u = config.user();
    EXPECT_FLOAT_EQ(u.mouse_sensitivity, 0.025f);
    EXPECT_TRUE(u.vsync);
    EXPECT_EQ(u.frame_cap, 0);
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
    const auto document = nlohmann::json::parse(file);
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
            value + R"(}},"moonlight":{"params":{"strength":)" + value + "}}}}");
        const auto requested = ResolveFarWorldCaveField(
            cfg.param(SysParam::FarWorldCaveField, kDefaultFarWorldCaveFieldCode));
        EXPECT_FALSE(requested); // Also selects startup's invalid-code warning.
        EXPECT_FLOAT_EQ(cfg.param(SysParam::MoonlightStrength, .75f), .75f);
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
