#include "../support/UniqueTempPath.h"
#include "../support/WorldgenTestData.h"
#include "luminumbra_client/app/RenderMeasurement.h"
#include "luminumbra_client/world/WorldgenOverride.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/core/SystemConfig.h"
#include "luminumbra_common/net/LockstepSession.h"
#include "luminumbra_common/persistence/SavedInputLimits.h"
#include "luminumbra_common/persistence/SavedWorldCatalog.h"
#include "luminumbra_common/persistence/WorldPersistenceRoundtrip.h"
#include "luminumbra_common/replay/ReplayStream.h"
#include "luminumbra_common/world/FarLodStore.h"
#include "luminumbra_common/world/GameSession.h"
#include "luminumbra_common/world/KnobLayer.h"
#include "luminumbra_common/world/TerrainPresetLoader.h"
#include "luminumbra_server/ServerCliOptions.h"
#include "luminumbra_server/ServerWorldRunner.h"
#include "luminumbra_server/modes/ModeHelpers.h"
#include "luminumbra_server/modes/Modes.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <limits>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace {
namespace fs = std::filesystem;
using Luminumbra::world::GameSession;
using Luminumbra::world::LoadTerrainPresetFromJson;
using Luminumbra::world::ResolveEffectivePreset;
using Luminumbra::world::TerrainPresetUse;

struct PresetIdentityData {
    fs::path root;
    Luminumbra::JobSystem jobs;
    nlohmann::json shipping;
    ServerCliOptions options;
};

class EffectivePresetIdentity : public ::testing::Test, protected PresetIdentityData {
protected:
    void SetUp() override {
        root = Luminumbra::TestSupport::CreateUniqueTempDirectory("effective_preset_");
        Luminumbra::TestSupport::CopyWorldgenTestData(LUMINUMBRA_SOURCE_ROOT, root);
        fs::create_directories(root / "worlds/atlas/presets");
        std::ifstream input(fs::path(LUMINUMBRA_SOURCE_ROOT) / "worlds/atlas/presets/default.json");
        ASSERT_TRUE(input);
        input >> shipping;
        WriteCatalog(shipping);
        options.root = root.string();
        options.systems_config_override = luminumbra::core::SystemConfig{};
        jobs.startup(1);
    }
    void TearDown() override {
        jobs.shutdown();
        std::error_code error;
        fs::remove_all(root, error);
    }
    void Configure(GameSession& session) {
        session.SetRootPath(root.string() + static_cast<char>(fs::path::preferred_separator));
        session.SetJobSystem(&jobs);
        ASSERT_TRUE(options.systems_config_override.has_value());
        if (!options.systems_config_override.has_value())
            return;
        session.ApplySystemConfig(*options.systems_config_override);
        session.SetFiniteHydrologyEnabled(RunnerConfigFrom(options).finite_hydrology);
    }
    void WriteCatalog(const nlohmann::json& preset) {
        std::ofstream output(root / "worlds/atlas/presets/default.json");
        output << preset.dump() << '\n';
        ASSERT_TRUE(output.good());
    }
    void ExpectInvalidClientPresetsRefused() {
        const auto host = RuntimeHelloFrom(options);
        ASSERT_FALSE(host.preset_content_hash.empty());
        const auto complete = shipping.dump();
        const std::vector<std::string> invalid_presets{"not JSON",
                                                       complete.substr(0, complete.size() / 2),
                                                       complete + "\ntrailing data",
                                                       R"({"schema_rev":1e1000})",
                                                       R"({"schema_rev":"eight"})",
                                                       "null"};
        for (const auto& invalid : invalid_presets) {
            SCOPED_TRACE(invalid);
            for (const bool override_preset : {false, true}) {
                SCOPED_TRACE(override_preset);
                // Both clients use RuntimeHelloFrom immediately before sending
                // their Hello, without loading or validating a world first.
                {
                    std::ofstream output(root / "worlds/atlas/presets/default.json");
                    output << (override_preset ? complete : invalid);
                    ASSERT_TRUE(output.good());
                }
                options.preset_json_override =
                    override_preset ? std::optional<std::string>(invalid) : std::nullopt;
                Luminumbra::Net::HelloMsg client;
                ASSERT_NO_THROW(client = RuntimeHelloFrom(options));
                EXPECT_TRUE(client.preset_content_hash.empty());
                EXPECT_EQ(client.system_config_identity, host.system_config_identity);
                Luminumbra::Net::HelloMsg decoded;
                ASSERT_TRUE(
                    Luminumbra::Net::DecodeHello(Luminumbra::Net::EncodeHello(client), decoded));
                EXPECT_FALSE(Luminumbra::Net::HelloMatches(host, decoded));
                EXPECT_FALSE(Luminumbra::Net::HelloMatches(decoded, host));
                EXPECT_FALSE(Luminumbra::Net::HelloMatches(decoded, decoded));
            }
        }
    }
};

TEST_F(EffectivePresetIdentity, TcpJoinRefusesMalformedAndTruncatedPresets) {
    options.net_join = true;
    ExpectInvalidClientPresetsRefused();
}

TEST_F(EffectivePresetIdentity, SoakClientRefusesMalformedAndTruncatedPresets) {
    options.net_soak_client = true;
    ExpectInvalidClientPresetsRefused();
}

TEST_F(EffectivePresetIdentity, FileLoaderRefusesMalformedTruncatedAndOverflowingJson) {
    const auto complete = shipping.dump();
    for (const auto& invalid : {std::string("not JSON"),
                                complete.substr(0, complete.size() / 2),
                                std::string(R"({"schema_rev":1e1000})")}) {
        SCOPED_TRACE(invalid);
        {
            std::ofstream output(root / "worlds/atlas/presets/default.json");
            output << invalid;
            ASSERT_TRUE(output.good());
        }
        Luminumbra::world::TerrainPresetLoadResult loaded;
        ASSERT_NO_THROW(loaded = Luminumbra::world::LoadTerrainPreset(
                            root / "worlds/atlas/presets/default.json"));
        EXPECT_FALSE(loaded.ok);
        EXPECT_TRUE(loaded.preset_content_hash.empty());
        ASSERT_EQ(loaded.errors.size(), 1u);
        EXPECT_NE(loaded.errors.front().find("failed to parse world preset JSON"),
                  std::string::npos);
    }
}

TEST_F(EffectivePresetIdentity, HelloAndReplayRefusePresetLimitsBeforeIdentityAdmission) {
    using namespace Luminumbra::Persistence;
    nlohmann::json extension = 0;
    for (std::size_t depth = 1; depth < SavedInputLimits::kJsonNestingDepth; ++depth)
        extension = nlohmann::json::array({std::move(extension)});
    auto preset = shipping;
    preset["extension"] = extension;
    const auto accepted = preset.dump();
    preset["extension"] = nlohmann::json::array({std::move(extension)});
    auto padded = shipping.dump();
    padded.resize(SavedInputLimits::kPresetBytes + 1, ' ');
    for (const bool override_preset : {false, true}) {
        const auto admit = [&](const std::string& bytes) {
            {
                std::ofstream output(root / "worlds/atlas/presets/default.json");
                output << bytes;
                EXPECT_TRUE(output.good());
            }
            options.preset_json_override = override_preset ? std::optional(bytes) : std::nullopt;
            return RuntimeHelloFrom(options);
        };
        const auto hello = admit(accepted);
        ASSERT_FALSE(hello.preset_content_hash.empty());
        Luminumbra::Replay::ReplayHeader header;
        header.seed_string = options.seed;
        header.preset = options.preset;
        header.system_config_identity = hello.system_config_identity;
        header.preset_content_hash = hello.preset_content_hash;
        ASSERT_TRUE(ReplayRunnerConfigFrom(options, header).has_value());
        for (const auto& bytes : {preset.dump(), padded}) {
            EXPECT_TRUE(admit(bytes).preset_content_hash.empty());
            EXPECT_FALSE(ReplayRunnerConfigFrom(options, header).has_value());
        }
    }
}

TEST_F(EffectivePresetIdentity, TcpHostAndDefaultJoinAgreeIncludingUnstampedOverrides) {
    for (const bool unstamped : {false, true}) {
        SCOPED_TRACE(unstamped);
        auto source = shipping;
        if (unstamped) {
            source["schema_rev"] = 7;
            source["generation_params"]["terrain"].erase("surface_sampling_revision");
        }
        WriteCatalog(source);
        for (const bool override_preset : {false, true}) {
            SCOPED_TRACE(override_preset);
            options.preset_json_override =
                override_preset ? std::optional<std::string>(source.dump()) : std::nullopt;
            GameSession host;
            Configure(host);
            ASSERT_TRUE(host.CreateWorld(
                "Host",
                options.seed,
                options.preset,
                options.preset_json_override ? &*options.preset_json_override : nullptr));
            auto advertised = RuntimeHelloFrom(options);
            // Same admission identity fields as NetTcp, NetRuntime and NetSoak.
            advertised.system_config_identity = host.SystemConfigIdentity();
            advertised.preset_content_hash = host.PresetContentHash();
            const auto join = RuntimeHelloFrom(options);
            Luminumbra::Net::HelloMsg decoded;
            ASSERT_TRUE(Luminumbra::Net::DecodeHello(Luminumbra::Net::EncodeHello(join), decoded));
            EXPECT_TRUE(Luminumbra::Net::HelloMatches(advertised, decoded));
            const auto saved =
                Luminumbra::Persistence::InspectSavedWorld(root, host.GetMetadata().worldId);
            ASSERT_TRUE(saved.error.empty()) << saved.error;
            const auto catalog =
                LoadTerrainPresetFromJson(nlohmann::json::parse(saved.preset_json), root / "data");
            ASSERT_TRUE(catalog.ok);
            EXPECT_EQ(catalog.preset_content_hash, join.preset_content_hash);
            EXPECT_EQ(catalog.params.surface_sampling_revision, unstamped ? 3 : 4);
            // The previous binary's enforced maximum is 8: it refuses this
            // embedded preset before accepting its identity or generating data.
            EXPECT_EQ(nlohmann::json::parse(saved.preset_json).at("schema_rev"), 9);
            EXPECT_GT(nlohmann::json::parse(saved.preset_json).at("schema_rev").get<int>(), 8);
        }
    }
}

TEST_F(EffectivePresetIdentity, ReplayBootRetainsHistoricalAndCurrentPresetIdentities) {
    // Each selector form is a distinct recorded identity. Playback must preserve
    // omission and every explicit revision, for both named and custom presets.
    for (const auto& [schema, revision] : {std::pair{0, 0},
                                           std::pair{6, 0},
                                           std::pair{7, 0},
                                           std::pair{7, 1},
                                           std::pair{8, 2},
                                           std::pair{9, 3},
                                           std::pair{9, 4}}) {
        auto source = shipping;
        if (schema == 0)
            source.erase("schema_rev");
        else
            source["schema_rev"] = schema;
        auto& terrain = source["generation_params"]["terrain"];
        if (revision == 0)
            terrain.erase("surface_sampling_revision");
        else
            terrain["surface_sampling_revision"] = revision;
        // Keep the boot regression small without removing any identity checks.
        terrain["hydro"]["enabled"] = false;
        WriteCatalog(source);
        const auto original = LoadTerrainPresetFromJson(source, root / "data");
        ASSERT_TRUE(original.ok);
        for (const bool custom : {false, true}) {
            SCOPED_TRACE(::testing::Message() << revision << " custom=" << custom);
            options.preset_json_override = custom ? std::optional(source.dump()) : std::nullopt;
            options.test_streaming_radius_cap = 1;
            Luminumbra::Replay::ReplayHeader header;
            header.seed_string = options.seed;
            header.preset = options.preset;
            header.surface_radius = 0;
            header.collision_radius = 0;
            header.preset_content_hash = original.preset_content_hash;
            GameSession configured;
            Configure(configured);
            header.system_config_identity = configured.SystemConfigIdentity();
            const auto config = ReplayRunnerConfigFrom(options, header);
            ASSERT_TRUE(config.has_value());
            ASSERT_EQ(config->preset_use, TerrainPresetUse::Historical);
            Luminumbra::Server::ServerWorldRunner runner(*config);
            ASSERT_TRUE(runner.Boot());
            auto* session = runner.Session();
            EXPECT_EQ(session->PresetContentHash(), original.preset_content_hash);
            EXPECT_EQ(session->GetWorldSystem()->get_params().surface_sampling_revision,
                      revision == 0 ? 1 : revision);
            EXPECT_TRUE(Luminumbra::Replay::ConfigurationMatches(
                header, session->SystemConfigIdentity(), session->PresetContentHash()));
            auto different = source;
            different["generation_params"]["terrain"]["surface_sampling_revision"] =
                revision == 2 ? 1 : 2;
            const auto mismatch =
                LoadTerrainPresetFromJson(ResolveEffectivePreset(different), root / "data");
            ASSERT_TRUE(mismatch.ok);
            EXPECT_FALSE(Luminumbra::Replay::ConfigurationMatches(
                header, session->SystemConfigIdentity(), mismatch.preset_content_hash));
            auto mismatch_options = options;
            mismatch_options.preset_json_override = different.dump();
            EXPECT_FALSE(ReplayRunnerConfigFrom(mismatch_options, header).has_value());
            const auto saved =
                Luminumbra::Persistence::InspectSavedWorld(root, session->GetMetadata().worldId);
            ASSERT_TRUE(saved.error.empty()) << saved.error;
            const auto saved_json = nlohmann::json::parse(saved.preset_json);
            EXPECT_EQ(saved_json.at("generation_params")
                          .at("terrain")
                          .contains("surface_sampling_revision"),
                      revision != 0);
            EXPECT_EQ(LoadTerrainPresetFromJson(saved_json, root / "data").preset_content_hash,
                      original.preset_content_hash);
            runner.Shutdown();
        }
    }
}

TEST_F(EffectivePresetIdentity, JoinAndReplayResolveTheSameDistantPolicyAsTheHost) {
    const auto sim = root / "data/common/sim";
    fs::create_directories(sim);
    const auto file = sim / "distant_policy.json";
    const auto write = [&](int limit) {
        std::ofstream(file) << R"({"schema":"luminumbra.distant_policy.v1","creature_species":{},
            "population":{"max_creatures":4,"max_per_species":4,"max_per_region":)"
                            << limit << "}}";
    };
    write(3);
    GameSession host;
    Configure(host);
    ASSERT_TRUE(host.CreateWorld("Host", options.seed, options.preset)) << host.GetWorldOpenError();
    const auto hello = RuntimeHelloFrom(options);
    ASSERT_EQ(hello.preset_content_hash, host.PresetContentHash());
    Luminumbra::Replay::ReplayHeader header;
    header.seed_string = options.seed;
    header.preset = options.preset;
    header.surface_radius = 0;
    header.collision_radius = 0;
    header.system_config_identity = host.SystemConfigIdentity();
    header.preset_content_hash = host.PresetContentHash();
    ASSERT_TRUE(ReplayRunnerConfigFrom(options, header));
    for (const int limit : {2, 0}) {
        write(limit);
        const auto client = RuntimeHelloFrom(options);
        EXPECT_EQ(client.preset_content_hash.empty(), limit == 0);
        EXPECT_FALSE(Luminumbra::Net::HelloMatches(hello, client));
        EXPECT_FALSE(ReplayRunnerConfigFrom(options, header));
        EXPECT_EQ(host.PresetContentHash(), hello.preset_content_hash);
    }
    fs::remove(file);
    EXPECT_FALSE(Luminumbra::Net::HelloMatches(hello, RuntimeHelloFrom(options)));
}

TEST_F(EffectivePresetIdentity, ReplayAdmissionUsesTheCreatedCalendarWithActiveRegionsOnAndOff) {
    auto source = shipping;
    source["generation_params"]["terrain"]["hydro"]["enabled"] = false;
    WriteCatalog(source);
    const auto effective = LoadTerrainPresetFromJson(
        ResolveEffectivePreset(source, TerrainPresetUse::NewWorld), root / "data");
    ASSERT_TRUE(effective.ok);
    for (const bool active : {false, true}) {
        SCOPED_TRACE(active);
        const auto systems = luminumbra::core::SystemConfig::FromJsonString(
            active ? R"({"sim":{"active_regions":{"enabled":true}}})"
                   : R"({"sim":{"active_regions":{"enabled":false}}})");
        options.systems_config_override = systems;
        for (const bool custom : {false, true}) {
            SCOPED_TRACE(custom);
            options.preset_json_override = custom ? std::optional(source.dump()) : std::nullopt;
            GameSession session;
            Configure(session);
            ASSERT_TRUE(session.CreateTransientWorld("Calendar", options.seed, options.preset));
            Luminumbra::Replay::ReplayHeader header;
            header.seed_string = options.seed;
            header.preset = options.preset;
            header.preset_content_hash = effective.preset_content_hash;
            header.system_config_identity = session.SystemConfigIdentity();
            const auto admitted = ReplayRunnerConfigFrom(options, header);
            ASSERT_TRUE(admitted.has_value());
            if (!admitted.has_value())
                return;
            EXPECT_EQ(admitted->required_preset_content_hash, session.PresetContentHash());
            EXPECT_EQ(RuntimeHelloFrom(options).system_config_identity,
                      header.system_config_identity);
            const auto retained_world = session.GetWorldSystem();
            header.system_config_identity = "mismatched";
            EXPECT_FALSE(ReplayRunnerConfigFrom(options, header).has_value());
            EXPECT_EQ(session.GetWorldSystem(), retained_world);
            EXPECT_FALSE(fs::exists(root / "worlds/saves"));
        }
    }
}

TEST_F(EffectivePresetIdentity, TransientSnapshotsRetainTheEffectivePresetAndRenderCalendar) {
    options.systems_config_override = luminumbra::core::SystemConfig::FromJsonString(
        R"({"sim":{"active_regions":{"enabled":false}}})");
    for (const int revision : {1, 2}) {
        SCOPED_TRACE(revision);
        auto source = shipping;
        source["generation_params"]["terrain"]["surface_sampling_revision"] = revision;
        source["generation_params"]["terrain"]["hydro"]["enabled"] = false;
        WriteCatalog(source);
        GameSession session;
        Configure(session);
        ASSERT_TRUE(session.CreateTransientWorld("Snapshot", options.seed, options.preset));
        const auto destination = root / ("snapshot-" + std::to_string(revision));
        ASSERT_TRUE(session.SaveWorldStateTo(destination));
        std::ifstream input(destination / "preset.json");
        ASSERT_TRUE(input);
        const auto saved = nlohmann::json::parse(input);
        const auto preset = LoadTerrainPresetFromJson(saved, root / "data");
        ASSERT_TRUE(preset.ok);
        EXPECT_EQ(preset.params.surface_sampling_revision, revision);
        EXPECT_EQ(preset.preset_content_hash, session.PresetContentHash());
        std::ifstream metadata(destination / "world_info.json");
        ASSERT_TRUE(metadata);
        EXPECT_EQ(nlohmann::json::parse(metadata).at("renderCalendar"),
                  Luminumbra::world::WorldClock{}.calendar_metadata());
        EXPECT_FALSE(fs::exists(root / "worlds/saves"));
    }
}

TEST_F(EffectivePresetIdentity, UnstampedRecordingReplaysItsEffectiveRevision) {
    auto source = shipping;
    source["schema_rev"] = 7;
    source["generation_params"]["terrain"].erase("surface_sampling_revision");
    source["generation_params"]["terrain"]["hydro"]["enabled"] = false;
    WriteCatalog(source);
    options.test_streaming_radius_cap = 1;
    options.surface_radius = 0;
    options.collision_radius = 0;
    options.ticks = 30; // One real checkpoint through the shipping record/replay modes.
    options.record_path = (root / "unstamped.lrec").string();
    options.replay_path = options.record_path;
    options.artifact_path = (root / "playback.json").string();
    const auto effective = LoadTerrainPresetFromJson(
        ResolveEffectivePreset(source, TerrainPresetUse::NewWorld), root / "data");
    ASSERT_TRUE(effective.ok);
    ASSERT_EQ(effective.params.surface_sampling_revision, 3);
    for (const bool custom : {false, true}) {
        SCOPED_TRACE(custom);
        options.preset_json_override = custom ? std::optional(source.dump()) : std::nullopt;
        ASSERT_EQ(RunRecord(options), 0);
        const auto recorded = Luminumbra::Replay::ReadReplay(options.record_path);
        if (recorded) {
            EXPECT_EQ(recorded->header.preset_content_hash, effective.preset_content_hash);
        } else
            FAIL() << "The recorded replay must be readable";
        ASSERT_EQ(RunReplay(options), 0);
        std::ifstream input(options.artifact_path);
        ASSERT_TRUE(input);
        const auto artifact = nlohmann::json::parse(input);
        EXPECT_EQ(artifact.at("passed"), true);
        EXPECT_EQ(artifact.at("start_world_hash_match"), true);
        EXPECT_EQ(artifact.at("end_hash_match"), true);
        EXPECT_EQ(artifact.at("checkpoints_verified"), 1);
    }
}

TEST_F(EffectivePresetIdentity, ReplayRefusesInvalidOrMismatchedIdentityBeforeCreatingDirectories) {
    auto source = shipping;
    source["schema_rev"] = 7;
    source["generation_params"]["terrain"].erase("surface_sampling_revision");
    const auto resolved = LoadTerrainPresetFromJson(
        ResolveEffectivePreset(source, TerrainPresetUse::NewWorld), root / "data");
    ASSERT_TRUE(resolved.ok);
    GameSession retained;
    Configure(retained);
    ASSERT_TRUE(retained.CreateTransientWorld("Retained", options.seed, options.preset));
    const auto* retained_world = retained.GetWorldSystem();
    const auto retained_identity = retained.PresetContentHash();
    Luminumbra::Replay::ReplayHeader header;
    header.seed_string = options.seed;
    header.preset = options.preset;
    header.preset_content_hash = resolved.preset_content_hash;
    header.system_config_identity = retained.SystemConfigIdentity();
    const auto valid = header;
    const auto complete = source.dump();
    for (const bool custom : {false, true}) {
        SCOPED_TRACE(custom);
        for (const auto& invalid :
             {std::string("not JSON"),
              complete.substr(0, complete.size() / 2),
              complete + "\ntrailing data",
              std::string("null"),
              std::string("{}"),
              std::string("[]"),
              std::string(R"({"schema_rev":999})"),
              std::string(
                  R"({"generation_params":{"terrain":{"surface_sampling_revision":99}}})")}) {
            SCOPED_TRACE(invalid);
            WriteCatalog(custom ? shipping : nlohmann::json::object());
            if (custom) {
                options.preset_json_override = invalid;
            } else {
                options.preset_json_override.reset();
                std::ofstream output(root / "worlds/atlas/presets/default.json");
                output << invalid;
                ASSERT_TRUE(output.good());
            }
            EXPECT_FALSE(ReplayRunnerConfigFrom(options, valid).has_value());
            EXPECT_FALSE(fs::exists(root / "worlds/saves"));
        }
        WriteCatalog(source);
        options.preset_json_override = custom ? std::optional(complete) : std::nullopt;
        for (const auto& invalid_hash :
             {std::string{}, std::string("malformed"), std::string(16, '0')}) {
            header = valid;
            header.preset_content_hash = invalid_hash;
            EXPECT_FALSE(ReplayRunnerConfigFrom(options, header).has_value());
            header = valid;
            header.system_config_identity = invalid_hash;
            EXPECT_FALSE(ReplayRunnerConfigFrom(options, header).has_value());
        }
        header = valid;
        header.surface_radius = std::numeric_limits<std::uint32_t>::max();
        EXPECT_FALSE(ReplayRunnerConfigFrom(options, header).has_value());
        header = valid;
        header.collision_radius = std::numeric_limits<std::uint32_t>::max();
        EXPECT_FALSE(ReplayRunnerConfigFrom(options, header).has_value());
        header = valid;
        // Both complete and diagnostic layouts are supported. Keep the refusal
        // fixture beyond both versions without overflowing the wire integer.
        constexpr auto unsupported_version = (std::numeric_limits<std::uint16_t>::max)();
        static_assert(unsupported_version > Luminumbra::Replay::kLrec1Version &&
                      unsupported_version > Luminumbra::Replay::kLrec1ElidedVersion);
        header.version = unsupported_version;
        EXPECT_FALSE(ReplayRunnerConfigFrom(options, header).has_value());
        for (const auto version :
             {Luminumbra::Replay::kLrec1Version, Luminumbra::Replay::kLrec1ElidedVersion}) {
            SCOPED_TRACE(version);
            header = valid;
            header.version = version;
            const auto admitted = ReplayRunnerConfigFrom(options, header);
            ASSERT_TRUE(admitted.has_value());
            if (!admitted.has_value())
                continue;
            EXPECT_EQ(admitted->required_preset_content_hash, resolved.preset_content_hash);
            EXPECT_TRUE(Luminumbra::Replay::ConfigurationMatches(
                header, retained.SystemConfigIdentity(), admitted->required_preset_content_hash));
            EXPECT_EQ(retained.GetWorldSystem(), retained_world);
            EXPECT_EQ(retained.PresetContentHash(), retained_identity);
            EXPECT_FALSE(fs::exists(root / "worlds/saves"));
        }
        const auto matched = ReplayRunnerConfigFrom(options, valid);
        ASSERT_TRUE(matched.has_value());
        // Recheck the snapshot at the last point before CreateWorld writes or
        // replaces a live world, even if a dependency changed after preflight.
        ASSERT_TRUE(matched->preset_json_override.has_value());
        EXPECT_FALSE(retained.CreateWorld("Refused",
                                          options.seed,
                                          options.preset,
                                          &*matched->preset_json_override,
                                          matched->preset_use,
                                          "different content"));
        EXPECT_EQ(retained.GetWorldSystem(), retained_world);
        EXPECT_EQ(retained.PresetContentHash(), retained_identity);
        EXPECT_FALSE(fs::exists(root / "worlds/saves"));
        const auto dependency_path = root / "data/common/atlas_biomes.json";
        std::ifstream dependency(dependency_path, std::ios::binary);
        ASSERT_TRUE(dependency);
        const std::string dependency_bytes((std::istreambuf_iterator<char>(dependency)), {});
        dependency.close();
        {
            std::ofstream changed(dependency_path, std::ios::binary | std::ios::app);
            changed << '\n'; // Still valid JSON, with a different exact-byte identity.
            ASSERT_TRUE(changed.good());
        }
        EXPECT_FALSE(retained.CreateWorld("Changed dependency",
                                          options.seed,
                                          options.preset,
                                          &*matched->preset_json_override,
                                          matched->preset_use,
                                          matched->required_preset_content_hash));
        EXPECT_EQ(retained.GetWorldSystem(), retained_world);
        EXPECT_EQ(retained.PresetContentHash(), retained_identity);
        EXPECT_FALSE(fs::exists(root / "worlds/saves"));
        {
            std::ofstream restored(dependency_path, std::ios::binary | std::ios::trunc);
            restored << dependency_bytes;
            ASSERT_TRUE(restored.good());
        }
        auto changed_source = source;
        changed_source["generation_params"]["terrain"]["height_offset"] = 123.0f;
        if (custom)
            options.preset_json_override = changed_source.dump();
        else
            WriteCatalog(changed_source);
        EXPECT_FALSE(ReplayRunnerConfigFrom(options, valid).has_value());
        EXPECT_FALSE(fs::exists(root / "worlds/saves"));
    }
    options.preset_json_override.reset();
    fs::remove(root / "worlds/atlas/presets/default.json");
    EXPECT_FALSE(ReplayRunnerConfigFrom(options, valid).has_value());
    EXPECT_FALSE(fs::exists(root / "worlds/saves"));
}

TEST_F(EffectivePresetIdentity, HistoricalCreationRefusesInvalidPresetsBeforeWriting) {
    GameSession session;
    Configure(session);
    ASSERT_TRUE(session.CreateTransientWorld("Retained", options.seed, options.preset));
    const auto* retained = session.GetWorldSystem();
    const auto identity = session.PresetContentHash();
    for (const auto& invalid :
         {std::string("not JSON"),
          std::string("{\"schema_rev\":"),
          std::string("null"),
          std::string(R"({"generation_params":{"terrain":{"surface_sampling_revision":99}}})")}) {
        SCOPED_TRACE(invalid);
        EXPECT_FALSE(session.CreateWorld("Refused replay",
                                         options.seed,
                                         options.preset,
                                         &invalid,
                                         TerrainPresetUse::Historical));
        EXPECT_EQ(session.GetWorldSystem(), retained);
        EXPECT_EQ(session.PresetContentHash(), identity);
        EXPECT_FALSE(fs::exists(root / "worlds/saves"));
    }
}

TEST_F(EffectivePresetIdentity, ExplicitRevisionOneIsPreservedAndCannotJoinRevisionTwo) {
    auto historical = shipping;
    historical["description"] = "Historical \xc3\xa9 landscape";
    historical["schema_rev"] = 7;
    historical["generation_params"]["terrain"]["surface_sampling_revision"] = 1;
    options.preset_json_override = historical.dump();
    const auto old_hello = RuntimeHelloFrom(options);
    GameSession historical_world;
    Configure(historical_world);
    ASSERT_TRUE(historical_world.CreateWorld(
        "Historical", options.seed, options.preset, &*options.preset_json_override));
    EXPECT_EQ(historical_world.GetWorldSystem()->get_params().surface_sampling_revision, 1);
    EXPECT_EQ(historical_world.PresetContentHash(), old_hello.preset_content_hash);
    const auto saved =
        Luminumbra::Persistence::InspectSavedWorld(root, historical_world.GetMetadata().worldId);
    ASSERT_TRUE(saved.error.empty()) << saved.error;
    EXPECT_EQ(nlohmann::json::parse(saved.preset_json).at("schema_rev"), 7);
    EXPECT_EQ(nlohmann::json::parse(saved.preset_json).at("description"),
              historical.at("description"));
    EXPECT_EQ(historical_world.PresetContentHash(),
              LoadTerrainPresetFromJson(historical, root / "data").preset_content_hash);
    options.preset_json_override.reset();
    const auto new_hello = RuntimeHelloFrom(options);
    EXPECT_NE(old_hello.preset_content_hash, new_hello.preset_content_hash);
    EXPECT_FALSE(Luminumbra::Net::HelloMatches(new_hello, old_hello));
    EXPECT_FALSE(Luminumbra::Net::HelloMatches(old_hello, new_hello));
}

TEST_F(EffectivePresetIdentity, TransientWorldsHashTheResolvedSelector) {
    auto source = shipping;
    source["schema_rev"] = 7;
    source["generation_params"]["terrain"].erase("surface_sampling_revision");
    std::string current_hash;
    for (const bool explicit_one : {false, true}) {
        SCOPED_TRACE(explicit_one);
        if (explicit_one) {
            source["schema_rev"] = 8;
            source["generation_params"]["terrain"]["surface_sampling_revision"] = 1;
        }
        WriteCatalog(source);
        GameSession transient;
        Configure(transient);
        ASSERT_TRUE(transient.CreateTransientWorld("Transient", options.seed, options.preset));
        const auto expected = LoadTerrainPresetFromJson(
            ResolveEffectivePreset(source, TerrainPresetUse::NewWorld), root / "data");
        ASSERT_TRUE(expected.ok);
        EXPECT_EQ(transient.GetWorldSystem()->get_params().surface_sampling_revision,
                  explicit_one ? 1 : 3);
        EXPECT_EQ(transient.PresetContentHash(), expected.preset_content_hash);
        EXPECT_EQ(transient.PresetContentHash(), RuntimeHelloFrom(options).preset_content_hash);
        if (explicit_one) {
            EXPECT_NE(transient.PresetContentHash(), current_hash);
        } else {
            current_hash = transient.PresetContentHash();
        }
    }
}

TEST_F(EffectivePresetIdentity, UnstampedPreviewCandidatesMatchWorldCreation) {
    auto source = shipping;
    source["schema_rev"] = 7;
    source["generation_params"]["terrain"].erase("surface_sampling_revision");
    WriteCatalog(source);
    GameSession created;
    Configure(created);
    ASSERT_TRUE(created.CreateTransientWorld("Preview agreement", options.seed, options.preset));
    const auto custom = Luminumbra::Client::BuildCustomPreset(source, {});
    const auto knobs = Luminumbra::Client::BuildKnobResolvedPreset(source, {});
    EXPECT_FALSE(custom.changed);
    EXPECT_FALSE(knobs.changed);
    const auto expected = ResolveEffectivePreset(source, TerrainPresetUse::NewWorld);
    // Neutral knobs inherit the entire resolved baseline.
    const auto expected_knobs =
        Luminumbra::world::ApplyKnobLayer(expected, Luminumbra::world::NeutralKnobVector());
    EXPECT_EQ(custom.json, expected);
    for (const auto& [candidate, expected_candidate] :
         {std::pair{&custom.json, &expected}, std::pair{&knobs.json, &expected_knobs}}) {
        SCOPED_TRACE(candidate == &knobs.json ? "knob preview" : "raw preview");
        EXPECT_EQ(candidate->at("schema_rev"), expected.at("schema_rev"));
        EXPECT_EQ(candidate->at("generation_params").at("terrain"),
                  expected_candidate->at("generation_params").at("terrain"));
        auto generation = candidate->at("generation_params");
        generation.erase("knob_layer");
        EXPECT_EQ(generation, expected_candidate->at("generation_params"));
        const auto preview = LoadTerrainPresetFromJson(*candidate, root / "data");
        ASSERT_TRUE(preview.ok);
        EXPECT_EQ(preview.params.surface_sampling_revision, 3);
        EXPECT_EQ(preview.params.surface_sampling_revision,
                  created.GetWorldSystem()->get_params().surface_sampling_revision);
        WriteCatalog(*candidate);
        GameSession candidate_world;
        Configure(candidate_world);
        ASSERT_TRUE(candidate_world.CreateTransientWorld(
            "Preview candidate", options.seed, options.preset));
        EXPECT_EQ(preview.params.surface_sampling_revision,
                  candidate_world.GetWorldSystem()->get_params().surface_sampling_revision);
        EXPECT_EQ(preview.preset_content_hash, candidate_world.PresetContentHash());
    }
    EXPECT_EQ(knobs.json.at("generation_params")
                  .at("knob_layer")
                  .at("baseline")
                  .at("generation_params")
                  .at("terrain"),
              expected.at("generation_params").at("terrain"));
}

TEST_F(EffectivePresetIdentity, MalformedHydroIterationsReturnRefusalsAcrossLoadPaths) {
    auto invalid = shipping;
    invalid["generation_params"]["terrain"]["hydro"]["iterations"] = "bad";
    WriteCatalog(invalid);
    Luminumbra::world::TerrainPresetLoadResult loaded;
    ASSERT_NO_THROW(loaded = LoadTerrainPresetFromJson(invalid, root / "data"));
    EXPECT_FALSE(loaded.ok);
    EXPECT_TRUE(loaded.preset_content_hash.empty());
    ASSERT_EQ(loaded.errors.size(), 1u);
    EXPECT_NE(loaded.errors.front().find("generation_params.terrain.hydro.iterations"),
              std::string::npos);
    ASSERT_NO_THROW(
        loaded = Luminumbra::world::LoadTerrainPreset(root / "worlds/atlas/presets/default.json"));
    EXPECT_FALSE(loaded.ok);
    EXPECT_TRUE(loaded.preset_content_hash.empty());
    ASSERT_EQ(loaded.errors.size(), 1u);
    EXPECT_NE(loaded.errors.front().find("generation_params.terrain.hydro.iterations"),
              std::string::npos);
    GameSession created;
    Configure(created);
    bool created_ok = true;
    ASSERT_NO_THROW(
        created_ok = created.CreateTransientWorld("Invalid hydro", options.seed, options.preset));
    EXPECT_FALSE(created_ok);
    EXPECT_TRUE(created.PresetContentHash().empty());
}

TEST_F(EffectivePresetIdentity, SurfaceFlightCaptureMatchesSavedAndGeneratedIdentity) {
    std::ifstream input(fs::path(LUMINUMBRA_SOURCE_ROOT) /
                        "tools/perf/fixtures/surface-flight.traversal");
    const auto traversal = Luminumbra::Client::Measurement::Traversal::read(input);
    GameSession session;
    Configure(session);
    ASSERT_TRUE(session.CreateWorld("Capture", std::to_string(traversal.seed), traversal.preset));
    const auto saved =
        Luminumbra::Persistence::InspectSavedWorld(root, session.GetMetadata().worldId);
    ASSERT_TRUE(saved.error.empty()) << saved.error;
    const auto preset = nlohmann::json::parse(saved.preset_json);
    const auto* world = session.GetWorldSystem();
    EXPECT_EQ(static_cast<std::uint32_t>(world->get_seed()), traversal.seed);
    EXPECT_EQ(session.GetMetadata().worldType, traversal.preset);
    EXPECT_EQ(preset.at("schema_rev"), traversal.presetRevision);
    EXPECT_EQ(Luminumbra::Persistence::StableChecksum(preset.dump()), traversal.presetIdentity);
    EXPECT_EQ(std::to_string(Luminumbra::World::ComputeTerrainParamsHash(world->get_params(),
                                                                         world->get_seed())),
              traversal.contentIdentity);
}
TEST_F(EffectivePresetIdentity, ReplayRadiusAdmissionPreservesBothIdentitiesAtBoundary) {
    for (const bool historical : {true, false}) {
        auto source = shipping;
        if (historical) {
            source["schema_rev"] = 6;
            source["generation_params"]["terrain"].erase("surface_sampling_revision");
        }
        options.preset_json_override = source.dump();
        const auto original = LoadTerrainPresetFromJson(source, root / "data");
        ASSERT_TRUE(original.ok);
        GameSession configured;
        Configure(configured);
        Luminumbra::Replay::ReplayHeader header;
        header.seed_string = options.seed;
        header.preset = options.preset;
        header.system_config_identity = configured.SystemConfigIdentity();
        header.preset_content_hash = original.preset_content_hash;
        for (const std::uint32_t boundary : {0u, 12u}) {
            header.surface_radius = boundary;
            header.collision_radius = boundary;
            const auto matched = ReplayRunnerConfigFrom(options, header);
            ASSERT_TRUE(matched.has_value());
            if (!matched.has_value())
                return;
            EXPECT_EQ(matched->surface_radius, static_cast<int>(boundary));
            EXPECT_EQ(matched->collision_radius, static_cast<int>(boundary));
            ASSERT_TRUE(matched->preset_json_override.has_value());
            if (!matched->preset_json_override.has_value())
                return;
            EXPECT_EQ(nlohmann::json::parse(*matched->preset_json_override),
                      ResolveEffectivePreset(source, TerrainPresetUse::Historical));
            EXPECT_EQ(matched->required_preset_content_hash, original.preset_content_hash);
            EXPECT_TRUE(Luminumbra::Replay::ConfigurationMatches(
                header, configured.SystemConfigIdentity(), original.preset_content_hash));
        }
        const auto valid = header;
        for (const std::uint32_t radius : {13u, 10000u, 1073741824u, 0xffffffffu}) {
            header = valid;
            header.surface_radius = radius;
            EXPECT_FALSE(ReplayRunnerConfigFrom(options, header).has_value());
            header = valid;
            header.collision_radius = radius;
            EXPECT_FALSE(ReplayRunnerConfigFrom(options, header).has_value());
            EXPECT_FALSE(fs::exists(root / "worlds/saves"));
            EXPECT_EQ(*options.preset_json_override, source.dump());
            EXPECT_EQ(LoadTerrainPresetFromJson(source, root / "data").preset_content_hash,
                      original.preset_content_hash);
        }
    }
}
} // namespace
