#include "../support/GameSessionTestWorld.h"
#include "../support/SystemConfigVariants.h"
#include "ai/DistantPolicy.h"
#include "core/JobSystem.h"
#include "net/ReplicationAdmission.h"
#include "replay/ReplayStream.h"

namespace {
using namespace Luminumbra;
namespace C = Components;
namespace net = Net;
using world::GameSession;

class DistantAdmission : public testing::Test {
protected:
    TestSupport::SpeciesIdentityFixture fixture;
    JobSystem jobs;

    void SetUp() override {
        jobs.startup(1);
    }

    void TearDown() override {
        jobs.shutdown();
    }

    void WritePolicy(unsigned rate = 12, unsigned limit = 2) {
        const auto path = fixture.Root() / "data/common/sim/distant_policy.json";
        std::filesystem::create_directories(path.parent_path());
        std::ofstream file(path, std::ios::binary);
        file << R"({"schema":"luminumbra.distant_policy.v1","creature_species":{"deer":{
            "coarse_need_rate_ppm":)"
             << rate << R"(,"coarse_travel_m_per_cadence":1,
            "promote_distance_m":512,"lifespan_cadences":40,"reproduce_cadences":5}},
            "population":{"max_creatures":4,"max_per_species":3,"max_per_region":)"
             << limit << "}}";
        ASSERT_TRUE(file.good());
    }

    void Configure(GameSession& session) {
        session.SetRootPath(fixture.Root().string());
        session.SetJobSystem(&jobs);
        session.SetActiveRegionsEnabled(true);
    }

    static entt::entity Candidate(GameSession& session, float x = 0) {
        auto& registry = session.GetRegistry();
        const auto entity = registry.create();
        registry.emplace<C::TransformComponent>(entity).position = {x, 0, 0};
        registry.emplace<C::CreatureComponent>(entity).species_id = C::CreatureSpeciesId16("deer");
        return entity;
    }

    static net::LockstepConfig Config(const GameSession& session) {
        net::LockstepConfig config;
        config.system_config_identity = session.SystemConfigIdentity();
        config.preset_content_hash = session.PresetContentHash();
        return config;
    }
};

TEST_F(DistantAdmission, PeerAndReplayRequireCapturedPolicySpeciesAndPopulationBeforeStepping) {
    WritePolicy();
    GameSession host;
    Configure(host);
    ASSERT_TRUE(host.CreateWorld("Host", "777", "default")) << host.GetWorldOpenError();
    const auto identity = Config(host);
    const auto authority = TestSupport::SessionWorldHash(host);
    const auto expected = net::MakeLockstepHello(identity);
    Replay::ReplayHeader recording;
    recording.system_config_identity = identity.system_config_identity;
    recording.preset_content_hash = identity.preset_content_hash;

    for (const std::string change : {"same", "policy", "population", "species"}) {
        SCOPED_TRACE(change);
        WritePolicy(change == "policy" ? 13 : 12, change == "population" ? 1 : 2);
        if (change == "species")
            fixture.Write("deer.json", R"({"id":"deer","brain":{"wander_weight":0.9}})");
        GameSession peer;
        Configure(peer);
        ASSERT_TRUE(peer.CreateWorld("Peer", "777", "default")) << peer.GetWorldOpenError();
        auto client = Config(peer);
        client.local_client_id = identity.peer_client_id;
        client.peer_client_id = identity.local_client_id;
        const auto frame = net::EncodeHello(net::MakeLockstepHello(client));
        net::HelloMsg decoded;
        ASSERT_TRUE(net::DecodeHello(frame, decoded));
        const bool match = change == "same";
        ASSERT_EQ(expected.system_config_identity, decoded.system_config_identity);
        ASSERT_NE(host.GetDistantPolicy(), nullptr);
        ASSERT_NE(peer.GetDistantPolicy(), nullptr);
        EXPECT_EQ(host.GetDistantPolicy()->Identity() == peer.GetDistantPolicy()->Identity(),
                  match);
        // Isolate the new digest even when a species edit also changes the base preset.
        auto same_preset = decoded;
        same_preset.preset_content_hash.replace(0, 16, expected.preset_content_hash.substr(0, 16));
        EXPECT_EQ(net::HelloMatches(expected, same_preset), match);
        EXPECT_EQ(net::HelloMatches(expected, decoded), match);
        EXPECT_EQ(net::HelloMatches(decoded, expected), match);
        EXPECT_EQ(Replay::ConfigurationMatches(
                      recording, client.system_config_identity, client.preset_content_hash),
                  match);
        EXPECT_EQ(TestSupport::SessionWorldHash(peer) == authority, match);

        auto [local, remote] = net::MakeLoopbackPair();
        ASSERT_TRUE(remote->SendFrame(frame));
        net::LockstepSession lockstep(identity, local.get(), {});
        EXPECT_EQ(lockstep.Handshake(), match);
        EXPECT_EQ(lockstep.AgreedTick(), 0u);
        if (!match) {
            EXPECT_NE(lockstep.Status().handshake_error.find(change), std::string::npos);
        }
        net::ReplicationAdmissionState admission(
            net::ReplicationAdmissionRole::Host, expected, client.local_client_id);
        admission.Begin(0);
        admission.OnFrame(frame, net::FrameDelivery::Reliable);
        EXPECT_EQ(admission.failed(), !match);
        if (!match) {
            EXPECT_NE(admission.reason().find(change), std::string::npos) << admission.reason();
        }
        EXPECT_EQ(host.GetSimulationTickCount(), 0u);
        EXPECT_EQ(TestSupport::SessionWorldHash(host), authority);
    }
}

TEST_F(DistantAdmission, PreparationCapturesOnceAndRefusalPreservesTheLiveWorld) {
    WritePolicy(7, 1);
    GameSession session;
    Configure(session);
    auto prepared = GameSession::PrepareWorldCreation(
        session.CaptureWorldPreparationOptions(), "Captured", "777", "default", nullptr);
    ASSERT_NE(prepared, nullptr);
    WritePolicy(8, 0);
    ASSERT_TRUE(session.AdoptPreparedWorld(prepared)) << session.GetWorldOpenError();
    const auto* policy = session.GetDistantPolicy();
    ASSERT_NE(policy, nullptr);
    const auto* rules = policy->Find(C::CreatureSpeciesId16("deer"));
    ASSERT_NE(rules, nullptr);
    EXPECT_EQ(rules->coarse_need_rate_ppm, 7u);
    const auto identity = session.PresetContentHash();
    const auto authority = TestSupport::SessionWorldHash(session);
    EXPECT_FALSE(session.CreateWorld("Invalid", "888", "default"));
    EXPECT_EQ(session.GetDistantPolicy(), policy);
    EXPECT_EQ(session.PresetContentHash(), identity);
    EXPECT_EQ(TestSupport::SessionWorldHash(session), authority);
    EXPECT_FALSE(session.GetActiveRegionLedger().creature_content().empty());
    ASSERT_TRUE(session.SaveWorldState());
    WritePolicy(7, 2);
    EXPECT_FALSE(session.LoadWorld(session.GetMetadata().worldId));
    EXPECT_EQ(TestSupport::SessionWorldHash(session), authority);
}

TEST_F(DistantAdmission, EmptyInventoryCannotAdmitAnArbitrarySpecies) {
    std::filesystem::remove(fixture.Directory() / "deer.json");
    GameSession session;
    Configure(session);
    ASSERT_TRUE(session.CreateWorld("Empty", "777", "default"));
    const auto cursor = session.GetActiveRegionLedger().next_persistent_id();
    EXPECT_FALSE(session.AdmitCreature(Candidate(session)));
    EXPECT_EQ(session.GetActiveRegionLedger().next_persistent_id(), cursor);
}

TEST_F(DistantAdmission, AdmissionLimitsAndSaveBindingSurviveFileChanges) {
    WritePolicy(12, 1);
    GameSession session;
    Configure(session);
    ASSERT_TRUE(session.CreateWorld("Bound", "777", "default"));
    const auto id = session.GetMetadata().worldId;
    ASSERT_TRUE(session.AdmitCreature(Candidate(session)));
    WritePolicy(13, 2);
    const auto cursor = session.GetActiveRegionLedger().next_persistent_id();
    const auto extra = Candidate(session);
    EXPECT_FALSE(session.AdmitCreature(extra));
    EXPECT_EQ(session.GetActiveRegionLedger().next_persistent_id(), cursor);
    session.GetRegistry().destroy(extra);
    ASSERT_TRUE(session.SaveWorldState());
    GameSession reopened;
    Configure(reopened);
    EXPECT_FALSE(reopened.LoadWorld(id));
    EXPECT_NE(reopened.GetWorldOpenError().find("policy"), std::string::npos);
    WritePolicy(12, 1);
    ASSERT_TRUE(reopened.LoadWorld(id)) << reopened.GetWorldOpenError();
    EXPECT_EQ(TestSupport::SessionWorldHash(session), TestSupport::SessionWorldHash(reopened));
}
} // namespace
