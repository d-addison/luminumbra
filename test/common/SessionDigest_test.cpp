// The multiplayer session check is a binary digest. These tests lock what it covers, that it
// is stable and exact, and that the per-check path never formats state as text again.
#include "../support/DeterministicWorkBudget.h"
#include "../support/SessionBodyWorld.h"
#include "../support/SessionFrozenWork.h"
#include "../support/WaterSchedulerFixture.h"

#include "luminumbra_common/core/AuthorityContributor.h"
#include "luminumbra_common/core/SessionDigest.h"
#include "luminumbra_common/game/RuntimeCheckpoint.h"
#include "luminumbra_common/persistence/WorldPersistenceRoundtrip.h"
#include "luminumbra_common/persistence/WorldSaveService.h"
#include "luminumbra_common/world/AuthorityHashState.h"
#include "luminumbra_common/world/Chunk.h"
#include "luminumbra_common/world/WorldStreamingState.h"

#include <gtest/gtest.h>

#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using Luminumbra::Core::SessionDigest;
namespace P = Luminumbra::Persistence;
namespace Support = Luminumbra::TestSupport;
using Luminumbra::Chunk;
using Luminumbra::ChunkState;
using Luminumbra::IVec3;
using Luminumbra::WorldStreamingState;

// ---------------------------------------------------------------------------------------
// The hasher itself
// ---------------------------------------------------------------------------------------

std::uint64_t OfBytes(std::string_view bytes, std::uint64_t seed = 0) {
    SessionDigest digest(seed);
    digest.Bytes(bytes.data(), bytes.size());
    return digest.Finish();
}

TEST(SessionDigestHasher, MatchesPublishedXxh64Vectors) {
    // Reference values of XXH64 (Yann Collet, BSD-2-Clause) for short and long inputs.
    EXPECT_EQ(OfBytes(""), 0xEF46DB3751D8E999ull);
    EXPECT_EQ(OfBytes("a"), 0xD24EC4F1A98C6E5Bull);
    EXPECT_EQ(OfBytes("abc"), 0x44BC2CF5AD770999ull);
    // Inputs of 32 bytes and longer take the four-lane path.
    EXPECT_EQ(OfBytes("Nobody inspects the spammish repetition"), 0xFBCEA83C8A378BF1ull);
}

TEST(SessionDigestHasher, SplittingWritesNeverChangesTheValue) {
    std::string text;
    for (int i = 0; i < 301; ++i)
        text.push_back(static_cast<char>('a' + (i * 7) % 26));
    const auto whole = OfBytes(text);
    for (std::size_t cut = 0; cut <= text.size(); cut += 7) {
        SessionDigest digest;
        digest.Bytes(text.data(), cut);
        digest.Bytes(text.data() + cut, text.size() - cut);
        EXPECT_EQ(digest.Finish(), whole) << cut;
    }
    SessionDigest bytewise;
    for (const char c : text)
        bytewise.Bytes(&c, 1);
    EXPECT_EQ(bytewise.Finish(), whole);
}

TEST(SessionDigestHasher, FinishDoesNotConsumeAndSeedChangesTheValue) {
    SessionDigest digest;
    digest.U64(7);
    const auto first = digest.Finish();
    EXPECT_EQ(digest.Finish(), first);
    digest.U64(8);
    EXPECT_NE(digest.Finish(), first);
    EXPECT_NE(OfBytes("abc", 1), OfBytes("abc", 0));
}

TEST(SessionDigestHasher, IntegersAreLittleEndianBytesOfTheirOwnWidth) {
    SessionDigest typed;
    typed.U8(0x01);
    typed.U32(0x04030201u);
    typed.I32(-2);
    typed.U64(0x0807060504030201ull);
    typed.Bool(true);
    const auto bytes = std::to_array<unsigned char>({0x01,
                                                     0x01,
                                                     0x02,
                                                     0x03,
                                                     0x04,
                                                     0xFE,
                                                     0xFF,
                                                     0xFF,
                                                     0xFF,
                                                     0x01,
                                                     0x02,
                                                     0x03,
                                                     0x04,
                                                     0x05,
                                                     0x06,
                                                     0x07,
                                                     0x08,
                                                     0x01});
    SessionDigest raw;
    raw.Bytes(bytes.data(), bytes.size());
    EXPECT_EQ(typed.Finish(), raw.Finish());
}

TEST(SessionDigestHasher, ArraysAreCountedAndPackedAndElementsAreExact) {
    const std::vector<std::int32_t> ints{1, -1, 70000};
    SessionDigest typed;
    typed.Array(ints.data(), ints.size());
    SessionDigest raw;
    raw.U64(3);
    raw.I32(1);
    raw.I32(-1);
    raw.I32(70000);
    EXPECT_EQ(typed.Finish(), raw.Finish());

    // A count prefix keeps neighbours apart: [1,2][3] differs from [1][2,3].
    const std::array<std::int32_t, 3> v{1, 2, 3};
    SessionDigest a;
    a.Array(v.data(), 2);
    a.Array(v.data() + 2, 1);
    SessionDigest b;
    b.Array(v.data(), 1);
    b.Array(v.data() + 1, 2);
    EXPECT_NE(a.Finish(), b.Finish());

    // A long float array takes the blocked path and must match element-wise writes.
    std::vector<float> floats(5000);
    for (std::size_t i = 0; i < floats.size(); ++i)
        floats[i] = static_cast<float>(i) * 0.37f - 11.0f;
    SessionDigest blocked;
    blocked.Array(floats.data(), floats.size());
    SessionDigest each;
    each.U64(floats.size());
    for (const float f : floats)
        each.F32(f);
    EXPECT_EQ(blocked.Finish(), each.Finish());
}

TEST(SessionDigestHasher, FloatPolicyIsExactBitsWithOneNan) {
    const auto of = [](float value) {
        SessionDigest digest;
        digest.F32(value);
        return digest.Finish();
    };
    // Signed zero stays distinct, as in the canonical text ("-0.0" versus "0.0").
    EXPECT_NE(of(0.0f), of(-0.0f));
    // Every NaN is one value, whatever its payload or sign.
    const float quiet = std::numeric_limits<float>::quiet_NaN();
    const float payload = std::bit_cast<float>(0x7FC01234u);
    const float negative = std::bit_cast<float>(0xFFC00000u);
    EXPECT_EQ(of(quiet), of(payload));
    EXPECT_EQ(of(quiet), of(negative));
    EXPECT_NE(of(quiet), of(std::numeric_limits<float>::infinity()));
    EXPECT_NE(of(std::numeric_limits<float>::infinity()),
              of(-std::numeric_limits<float>::infinity()));
    // One ulp is a different world.
    EXPECT_NE(of(1.0f), of(std::nextafter(1.0f, 2.0f)));
    // The array path applies the same policy.
    const std::array<float, 2> a{quiet, 1.0f};
    const std::array<float, 2> b{payload, 1.0f};
    SessionDigest da;
    da.Array(a.data(), a.size());
    SessionDigest db;
    db.Array(b.data(), b.size());
    EXPECT_EQ(da.Finish(), db.Finish());
}

TEST(SessionDigestHasher, StringsAndLabelsKeepTheirBoundaries) {
    SessionDigest ab;
    ab.String("ab");
    ab.String("c");
    SessionDigest a_bc;
    a_bc.String("a");
    a_bc.String("bc");
    EXPECT_NE(ab.Finish(), a_bc.Finish());
    SessionDigest x;
    x.Label("wind");
    x.String("q");
    SessionDigest y;
    y.Label("weather");
    y.String("q");
    EXPECT_NE(x.Finish(), y.Finish());
}

// ---------------------------------------------------------------------------------------
// What the world projection covers
// ---------------------------------------------------------------------------------------

std::shared_ptr<Chunk> MakeChunk(int x, int z = 0) {
    auto chunk = std::make_shared<Chunk>(IVec3(x, 0, z));
    chunk->set_state(ChunkState::Idle);
    chunk->sdf_data.assign(16, 1.5f);
    chunk->heightmap_data.assign(8, 2.5f);
    chunk->material_data.assign(8, 3);
    chunk->water_depth_mm.assign(8, 10);
    chunk->water_bed_mm.assign(8, 20);
    chunk->water_edge_flux.assign(8, 30);
    chunk->mark_voxel_data_dirty(); // terrain authority
    chunk->set_water_authority();   // water authority, so the water_state member is present
    return chunk;
}

// A world whose first chunk is the subject of each mutation; a second chunk stays untouched.
struct World {
    WorldStreamingState state;
    std::shared_ptr<Chunk> subject;
    std::shared_ptr<Chunk> other;
    explicit World(std::shared_ptr<Chunk> elsewhere = nullptr) {
        subject = elsewhere ? std::move(elsewhere) : MakeChunk(0);
        other = MakeChunk(1);
        state.insert_chunk(subject);
        state.insert_chunk(other);
    }
    std::uint64_t Digest(std::uint64_t cursor = 5) const {
        return P::ComputeWorldStreamingStateSessionDigest(state, cursor);
    }
};

// One mutator per name the world projection digests. A name with no entry fails the test,
// so a field added to the projection cannot be added without a mutation proving it counts.
using Mutator = std::function<void(Chunk&)>;
const std::map<std::string, Mutator>& WorldMutators() {
    static const std::map<std::string, Mutator> mutators{
        {"state",
         [](Chunk& c) {
             c.set_state(ChunkState::Ready);
         }},
        {"state_value",
         [](Chunk& c) {
             c.set_state(ChunkState::Unloading);
         }},
        {"current_water_resolution",
         [](Chunk& c) {
             c.current_water_resolution.store(16);
         }},
        {"has_collision",
         [](Chunk& c) {
             c.has_collision.store(true);
         }},
        {"has_water_sim",
         [](Chunk& c) {
             c.has_water_sim.store(true);
         }},
        {"heightmap_data",
         [](Chunk& c) {
             c.heightmap_data[3] = 2.75f;
         }},
        {"is_water_sleeping",
         [](Chunk& c) {
             c.is_water_sleeping.store(true);
         }},
        {"material_data",
         [](Chunk& c) {
             c.material_data[7] = 4;
         }},
        {"max_water_delta_last_tick",
         [](Chunk& c) {
             c.max_water_delta_last_tick = 0.125f;
         }},
        {"sdf_data",
         [](Chunk& c) {
             c.sdf_data[15] = 1.5000001f;
         }},
        {"ticks_below_threshold",
         [](Chunk& c) {
             c.ticks_below_threshold = 9;
         }},
        {"water_bed_mm",
         [](Chunk& c) {
             c.water_bed_mm[0] = 21;
         }},
        {"water_depth_mm",
         [](Chunk& c) {
             c.water_depth_mm[4] = 11;
         }},
        {"water_edge_flux",
         [](Chunk& c) {
             c.water_edge_flux[7] = -30;
         }},
        // The one member the nested water state adds: terrain authority of a water chunk.
        {"water_state",
         [](Chunk&) {
         }},
    };
    return mutators;
}

TEST(SessionDigestWorld, EveryDigestedFieldChangesTheDigest) {
    const auto names = P::SessionDigestWorldFields_for_testing();
    ASSERT_FALSE(names.empty());
    const auto& mutators = WorldMutators();
    std::set<std::string> seen;
    for (const auto& name : names) {
        SCOPED_TRACE(name);
        seen.insert(name);
        if (name == "chunk_id" || name == "coords") {
            // Identity: a chunk elsewhere is a different world.
            World base;
            World moved(MakeChunk(0, 5));
            EXPECT_NE(moved.Digest(), base.Digest());
            continue;
        }
        const auto found = mutators.find(name);
        ASSERT_NE(found, mutators.end()) << "no mutation for digested field " << name;
        World world;
        const auto before = world.Digest();
        if (name == "water_state") {
            // Water-authoritative chunks without terrain authority differ from edited ones.
            auto chunk = std::make_shared<Chunk>(IVec3(9, 0, 0));
            chunk->set_state(ChunkState::Idle);
            chunk->water_depth_mm.assign(4, 1);
            chunk->set_water_authority();
            ASSERT_FALSE(chunk->has_terrain_authority());
            WorldStreamingState a;
            a.insert_chunk(chunk);
            const auto without = P::ComputeWorldStreamingStateSessionDigest(a, 1);
            chunk->mark_sdf_loaded_or_edited();
            ASSERT_TRUE(chunk->has_terrain_authority());
            EXPECT_NE(P::ComputeWorldStreamingStateSessionDigest(a, 1), without);
            continue;
        }
        found->second(*world.subject);
        EXPECT_NE(world.Digest(), before);
    }
    // No stale entries: every mutator names a digested field.
    for (const auto& [name, mutator] : mutators)
        EXPECT_TRUE(seen.contains(name)) << name << " is no longer digested";
}

TEST(SessionDigestWorld, RenderOnlyStateIsNotPartOfTheCheck) {
    World world;
    const auto before = world.Digest();
    // Meshes and mesher bookkeeping belong to the render world, which peers need not share.
    world.subject->mesh_version.fetch_add(3);
    world.subject->water_mesh_version.fetch_add(1);
    EXPECT_EQ(world.Digest(), before);
}

TEST(SessionDigestWorld, EqualWorldsAgreeAndTheCursorAndChunkCountMatter) {
    World a;
    World b;
    EXPECT_EQ(a.Digest(), b.Digest());
    EXPECT_NE(a.Digest(6), a.Digest(5));
    WorldStreamingState fewer;
    fewer.insert_chunk(MakeChunk(0));
    EXPECT_NE(P::ComputeWorldStreamingStateSessionDigest(fewer, 5), a.Digest());
}

TEST(SessionDigestWorld, SignedZeroAndNanFollowTheStatedPolicy) {
    World base;
    World negative;
    negative.subject->max_water_delta_last_tick = -0.0f;
    EXPECT_NE(negative.Digest(), base.Digest());
    World nan_a;
    nan_a.subject->sdf_data[2] = std::numeric_limits<float>::quiet_NaN();
    World nan_b;
    nan_b.subject->sdf_data[2] = std::bit_cast<float>(0x7FC0ABCDu);
    EXPECT_EQ(nan_a.Digest(), nan_b.Digest());
    EXPECT_NE(nan_a.Digest(), base.Digest());
}

TEST(SessionDigestWorld, InsertionOrderDoesNotMatter) {
    WorldStreamingState forward;
    forward.insert_chunk(MakeChunk(0));
    forward.insert_chunk(MakeChunk(1));
    forward.insert_chunk(MakeChunk(2));
    WorldStreamingState backward;
    backward.insert_chunk(MakeChunk(2));
    backward.insert_chunk(MakeChunk(1));
    backward.insert_chunk(MakeChunk(0));
    EXPECT_EQ(P::ComputeWorldStreamingStateSessionDigest(forward, 3),
              P::ComputeWorldStreamingStateSessionDigest(backward, 3));
}

// ---------------------------------------------------------------------------------------
// Regions
// ---------------------------------------------------------------------------------------

TEST(SessionDigestRegion, EveryDigestedFieldAndSideChannelChangesTheDigest) {
    const auto names = P::SessionDigestRegionFields_for_testing();
    ASSERT_FALSE(names.empty());
    const auto build = [] {
        std::vector<std::shared_ptr<Chunk>> chunks{MakeChunk(0), MakeChunk(1)};
        return chunks;
    };
    const auto digest = [](const std::vector<std::shared_ptr<Chunk>>& chunks,
                           std::string_view ground = "",
                           std::string_view pages = "") {
        return P::ComputeRegionSessionDigest(chunks, ground, pages);
    };
    const auto base = digest(build());
    EXPECT_EQ(digest(build()), base);
    const auto& mutators = WorldMutators();
    for (const auto& name : names) {
        SCOPED_TRACE(name);
        if (name == "chunk_id" || name == "coords") {
            std::vector<std::shared_ptr<Chunk>> moved{MakeChunk(0), MakeChunk(1, 5)};
            EXPECT_NE(digest(moved), base);
            continue;
        }
        if (name == "water_state")
            continue; // covered by the world projection test above
        const auto found = mutators.find(name);
        ASSERT_NE(found, mutators.end()) << "no mutation for digested field " << name;
        auto chunks = build();
        found->second(*chunks[0]);
        EXPECT_NE(digest(chunks), base);
    }
    EXPECT_NE(digest(build(), "ground"), base);
    EXPECT_NE(digest(build(), "", "pages"), base);
    EXPECT_NE(digest(build(), "ground", ""), digest(build(), "", "ground"));
    // A chunk without simulation authority is not part of the region.
    auto plain = build();
    plain.push_back(std::make_shared<Chunk>(IVec3(2, 0, 0)));
    EXPECT_EQ(digest(plain), base);
}

// ---------------------------------------------------------------------------------------
// The composition of runtime slots
// ---------------------------------------------------------------------------------------

class FixedContributor final : public Luminumbra::IAuthorityStateContributor {
public:
    FixedContributor(std::string id, std::string state)
        : m_id(std::move(id))
        , m_state(std::move(state)) {}
    std::string_view contributor_id() const noexcept override {
        return m_id;
    }
    std::string_view canonical_state() const noexcept override {
        return m_state;
    }

private:
    std::string m_id;
    std::string m_state;
};

TEST(SessionDigestRuntime, EveryRuntimeSlotChangesTheDigest) {
    const WorldStreamingState state;
    const auto digest = [&](const P::AuthorityRuntimeHashes& runtime,
                            const std::optional<P::SessionRegionDigests>& regions = std::nullopt) {
        return P::ComputeSessionDigest(state, 3, regions, runtime);
    };
    const P::AuthorityRuntimeHashes empty;
    const auto base = digest(empty);
    EXPECT_EQ(digest(P::AuthorityRuntimeHashes{}), base);

    // Counting the members keeps this test honest: a member added to the struct changes the
    // number below and must be given a mutation here (ComputeSessionDigest also fails to
    // compile until it decides how the member is covered).
    [[maybe_unused]] const auto& [m0, m1, m2, m3, m4, m5, m6, m7, m8, m9, m10, m11] = empty;

    const std::map<std::string, std::function<void(P::AuthorityRuntimeHashes&)>> mutations{
        {"wind",
         [](auto& r) {
             r.wind = "w";
         }},
        {"weather",
         [](auto& r) {
             r.weather = "w";
         }},
        {"aether",
         [](auto& r) {
             r.aether = "a";
         }},
        {"scent",
         [](auto& r) {
             r.scent = "s";
         }},
        {"ecology",
         [](auto& r) {
             r.ecology = "e";
         }},
        {"plant",
         [](auto& r) {
             r.plant = "p";
         }},
        {"containers",
         [](auto& r) {
             r.containers = "c";
         }},
        {"trace_fields",
         [](auto& r) {
             r.trace_fields = "t";
         }},
        {"destruction",
         [](auto& r) {
             r.destruction = "d";
         }},
        {"components",
         [](auto& r) {
             r.components = "k";
         }},
    };
    std::set<std::uint64_t> distinct{base};
    for (const auto& [name, mutate] : mutations) {
        SCOPED_TRACE(name);
        P::AuthorityRuntimeHashes runtime;
        mutate(runtime);
        const auto value = digest(runtime);
        EXPECT_NE(value, base);
        EXPECT_TRUE(distinct.insert(value).second) << "two slots fold identically";
    }
    // aether_state reaches the check through aether, as in the composite.
    P::AuthorityRuntimeHashes with_aether;
    with_aether.aether = "a|state:x";
    EXPECT_NE(digest(with_aether), base);
    // A registered contributor is covered.
    const FixedContributor contributor("test.extra", "state");
    P::AuthorityRuntimeHashes registered;
    ASSERT_TRUE(registered.contributors.Register(contributor));
    EXPECT_NE(digest(registered), base);
    const FixedContributor changed("test.extra", "state2");
    P::AuthorityRuntimeHashes registered2;
    ASSERT_TRUE(registered2.contributors.Register(changed));
    EXPECT_NE(digest(registered), digest(registered2));
    // Regions: key, frozen flag and digest each count; order must be canonical.
    const auto with = [&](P::SessionRegionDigests regions) {
        return digest(empty, std::move(regions));
    };
    const P::SessionRegionDigests one{{{0, 0}, false, 11}};
    const auto region_base = with(one);
    EXPECT_NE(region_base, base);
    EXPECT_NE(with({{{1, 0}, false, 11}}), region_base);
    EXPECT_NE(with({{{0, 1}, false, 11}}), region_base);
    EXPECT_NE(with({{{0, 0}, true, 11}}), region_base);
    EXPECT_NE(with({{{0, 0}, false, 12}}), region_base);
    EXPECT_NE(with({{{0, 0}, false, 11}, {{0, 1}, false, 12}}), region_base);
    EXPECT_THROW(with({{{0, 1}, false, 1}, {{0, 0}, false, 1}}), std::invalid_argument);
}

// ---------------------------------------------------------------------------------------
// The whole session check on a live world
// ---------------------------------------------------------------------------------------

using Luminumbra::world::GameSession;
using Luminumbra::World::PlayerAvatar;
using Luminumbra::world::SessionPlayers;

constexpr std::uint64_t kPlayer = 1;

class SessionDigestSession : public testing::Test {
protected:
    Support::HeadlessRoot root;
    Luminumbra::JobSystem jobs;

    void SetUp() override {
        jobs.startup(1);
    }

    // A pond chunk, a ground object and (optionally) one arrived player: the same world
    // every time, which is the point of the equality checks.
    struct Built {
        SessionPlayers players;
        std::vector<PlayerAvatar> avatars;
        std::unique_ptr<GameSession> session;
    };
    std::unique_ptr<Built> Build(bool arrive = true,
                                 Luminumbra::JobSystem* pool = nullptr,
                                 const std::function<void(GameSession&)>& before_open = {}) {
        auto built = std::make_unique<Built>();
        built->session = Support::SessionBodyWorld(
            root.root_string(), pool ? *pool : jobs, built->players, {}, before_open);
        auto& session = *built->session;
        session.SetReplicatedSimulationAnchors({});
        auto chunk = Support::SchedulerChunk(0, 32);
        chunk->sdf_data.front() = 2.5f;
        chunk->mark_voxel_data_dirty();
        EXPECT_TRUE(session.GetWorldSystem()->adopt_streamed_chunk(chunk));
        EXPECT_NE(session.SpawnGroundObject(7, Luminumbra::Vec3{320, 160, 320}, 0, 0), 0u);
        if (arrive) {
            Luminumbra::Net::SessionTickRecord record;
            record.tick = session.GetSimulationTickCount() + 1;
            record.events.push_back(
                Support::Arrival(kPlayer, Support::StandingEye(session, 100.0f, 100.0f)));
            EXPECT_TRUE(built->players.Apply(session, built->avatars, record));
        }
        return built;
    }
    static std::uint64_t Hash(Built& built, P::AuthorityHashWork* work = nullptr) {
        const auto hash = built.players.Hash(*built.session, work);
        if (!hash)
            throw std::runtime_error("Session hash failed");
        return *hash;
    }
    static void Tick(Built& built, std::uint64_t ticks = 1) {
        for (std::uint64_t i = 0; i < ticks; ++i) {
            Luminumbra::Net::SessionTickRecord record;
            record.tick = built.session->GetSimulationTickCount() + 1;
            ASSERT_TRUE(
                Support::AdvanceSession(*built.session, built.avatars, built.players, record));
        }
    }
};

TEST_F(SessionDigestSession, EqualWorldsHaveEqualDigestsAndTheDigestIsRepeatable) {
    auto a = Build();
    auto b = Build();
    EXPECT_EQ(Hash(*a), Hash(*b));
    EXPECT_EQ(Hash(*a), Hash(*a));
    Tick(*a, 3);
    Tick(*b, 3);
    EXPECT_EQ(Hash(*a), Hash(*b));
}

TEST_F(SessionDigestSession, TimeTerrainObjectsAndPlayersAllChangeTheDigest) {
    auto base = Build();
    const auto before = Hash(*base);

    auto advanced = Build();
    Tick(*advanced);
    EXPECT_NE(Hash(*advanced), before);

    auto edited = Build();
    auto chunk = edited->session->GetWorldSystem()->snapshot_streamed_chunks().front();
    ASSERT_TRUE(chunk);
    chunk->sdf_data[1] += 0.25f;
    chunk->mark_voxel_data_dirty();
    EXPECT_NE(Hash(*edited), before);

    auto object = Build();
    ASSERT_NE(object->session->SpawnGroundObject(7, Luminumbra::Vec3{352, 160, 320}, 0, 0), 0u);
    EXPECT_NE(Hash(*object), before);

    auto lonely = Build(false);
    EXPECT_NE(Hash(*lonely), before);
}

TEST_F(SessionDigestSession, ASavedAndRestoredWorldHasTheSameDigest) {
    // Checkpoints are the save and join format: capture, encode, decode into a fresh world,
    // and the restored world must agree with the original, also after both advance together.
    auto host = Build();
    Tick(*host, 4);
    Luminumbra::world::RuntimeCheckpointReport report;
    const auto captured = Luminumbra::world::RuntimeCheckpoint::Capture(*host->session, report);
    ASSERT_TRUE(captured) << report.error;
    std::string bytes;
    ASSERT_TRUE(captured->Encode(bytes, report)) << report.error;

    SessionPlayers joined;
    auto copy = Luminumbra::world::RuntimeCheckpoint::Restore(
        bytes, Support::SessionBodyWorld(root.root_string(), jobs, joined), root.path(), report);
    ASSERT_TRUE(copy) << report.error;
    std::string error;
    ASSERT_TRUE(joined.BindRestored(copy->session(), error)) << error;
    const auto restored = joined.Hash(copy->session());
    EXPECT_EQ(restored, std::optional<std::uint64_t>(Hash(*host)));
}

TEST_F(SessionDigestSession, SessionCheckFormatsNoTextAndFoldsTheWorldDirectly) {
    auto built = Build();
    P::AuthorityHashWork work;
    const auto hash = Hash(*built, &work);
    EXPECT_EQ(hash, Hash(*built));
    // The guard: the per-check path writes no canonical text, so neither text counter moves,
    // and the elements it did fold are counted as digested.
    EXPECT_EQ(work.serialized_terrain_elements, 0u);
    EXPECT_EQ(work.serialized_mesh_elements, 0u);
    std::size_t floor = 0;
    for (const auto& chunk : built->session->GetWorldSystem()->snapshot_streamed_chunks()) {
        if (chunk && chunk->has_simulation_authority())
            floor +=
                chunk->sdf_data.size() + chunk->heightmap_data.size() + chunk->material_data.size();
    }
    ASSERT_GT(floor, 0u);
    EXPECT_GE(work.digested_elements, floor);

    // Control: the text composite of the same world does format terrain, so the zero above
    // means something. If this stops counting, the guard needs a new reference.
    P::AuthorityHashWork text;
    const auto composite = built->session->CaptureAuthorityHashes(
        {}, P::AuthorityCaptureParts::Composite, P::AuthoritySubHashMask::All, &text);
    ASSERT_TRUE(composite.capture.has_value());
    EXPECT_GT(text.serialized_terrain_elements, 0u);
    EXPECT_EQ(text.digested_elements, 0u);
}

TEST_F(SessionDigestSession, SessionCheckStaysInsideTheReviewedWorkBudget) {
    auto built = Build();
    P::AuthorityHashWork work;
    Hash(*built, &work);
    // Calls and bytes folded are counted by the digest itself: no clock, no thread, no text.
    const Support::WorkCounts observed{{"calls", work.digest_calls},
                                       {"bytes_folded", work.digest_bytes}};
    EXPECT_TRUE(Support::CheckWork(observed, "session_digest"));
    EXPECT_EQ(work.digest_calls, 1u);
    EXPECT_GT(work.digest_bytes, 0u);

    // Repeating the check on the same world folds the same bytes: the count is a pure
    // function of the world.
    P::AuthorityHashWork again;
    Hash(*built, &again);
    EXPECT_EQ(again.digest_bytes, work.digest_bytes);
    EXPECT_EQ(again.digest_calls, work.digest_calls);

    // The comparator refuses one byte over the ceiling, so the ceiling is a real guard.
    const auto limits = Support::WorkLimits("session_digest");
    auto over = observed;
    over["bytes_folded"] = limits.at("bytes_folded") + 1;
    std::ostringstream report;
    EXPECT_FALSE(Support::CompareWork(over, limits, report));
    over["bytes_folded"] = limits.at("bytes_folded");
    EXPECT_TRUE(Support::CompareWork(over, limits, report));
}

// ---------------------------------------------------------------------------------------
// Regions that really are frozen
// ---------------------------------------------------------------------------------------

class SessionDigestFrozen : public SessionDigestSession {
protected:
    Luminumbra::JobSystem wide;

    void SetUp() override {
        SessionDigestSession::SetUp();
        wide.startup(4);
    }
    // What every peer of a session shares: the scheduler config and the work that a module
    // reports. Budget zero, so a region that no player visits is reduced and then frozen,
    // one transition per tick, and woken again when the work stops.
    static void Register(GameSession& game, bool work) {
        game.SetRegionSchedulerConfig(Support::kFrozenScheduler);
        std::string error;
        if (!game.RegisterPlayModules(error) || !Support::RegisterFrozenWork(game, work))
            throw std::runtime_error("Registration failed: " + error);
    }
    static void Scheduled(GameSession& game) {
        Register(game, true);
    }
    std::unique_ptr<Built> BuildScheduled(Luminumbra::JobSystem* pool = nullptr) {
        return Build(false, pool, Scheduled);
    }
    static bool IsFrozen(const GameSession& session, Luminumbra::world::RegionKey key) {
        return Luminumbra::world::FrozenAuthority::Stamp(session.GetActiveRegionLedger(), key)
            .has_value();
    }
    // Frozen regions that the session digest folds: those with authority chunks. A frozen
    // ledger record without chunks (the work region here) has no entry in the projection.
    static std::size_t FoldedFrozen(GameSession& session) {
        std::size_t count = 0;
        for (const auto& [rx, rz] : session.GetWorldSystem()->authority_region_keys())
            count += IsFrozen(session, Luminumbra::world::RegionKey{rx, rz}) ? 1u : 0u;
        return count;
    }
    static std::size_t Frozen(const GameSession& session) {
        std::size_t count = 0;
        for (const auto& entry : session.GetActiveRegionLedger().records())
            count += IsFrozen(session, entry.first) ? 1u : 0u;
        return count;
    }
};

// Two worlds that are the same but for how many worker threads they have, driven through a
// freeze and a thaw and a second freeze. Every tick compares the checks; the frozen counts
// must be above zero at many of them, or the comparison would pass on an empty world.
TEST_F(SessionDigestFrozen, PeersAgreeThroughAFreezeAndAThaw) {
    auto narrow = BuildScheduled(&jobs);
    auto broad = BuildScheduled(&wide);
    std::size_t frozen_ticks = 0;
    std::size_t thawed_after_frozen = 0;
    std::size_t refrozen = 0;
    bool was_frozen = false;
    bool thawed = false;
    for (std::uint64_t tick = 0; tick < 2 * Support::kFrozenPeriod + 20; ++tick) {
        Tick(*narrow);
        Tick(*broad);
        const auto frozen = Frozen(*narrow->session);
        ASSERT_EQ(frozen, Frozen(*broad->session)) << "tick " << tick;
        const auto folded = FoldedFrozen(*narrow->session);
        ASSERT_EQ(folded, FoldedFrozen(*broad->session)) << "tick " << tick;
        ASSERT_EQ(Hash(*narrow), Hash(*broad)) << "tick " << tick << ", frozen " << frozen;
        if (folded > 0) {
            ++frozen_ticks;
            refrozen += thawed ? 1u : 0u;
            was_frozen = true;
        } else if (was_frozen) {
            ++thawed_after_frozen;
            thawed = true;
        }
    }
    // Frozen for most of the busy half of each period, live in between and again after it.
    EXPECT_GT(frozen_ticks, Support::kFrozenBusy / 2);
    EXPECT_GT(thawed_after_frozen, 0u);
    EXPECT_GT(refrozen, 0u);
}

// A guest joins from a runtime checkpoint (RuntimeCheckpoint carries the ledger and the
// frozen stamps), and a rejoin is the same restore later. Capture from a host whose far region
// is frozen, restore into a world built the way a guest builds it (same scheduler config, same
// module), and both must hash alike at the join tick and on every tick through the thaw and
// the refreeze that follow. The frozen count is asserted at compared ticks, so the test cannot
// pass on a world without a frozen region.
TEST_F(SessionDigestFrozen, AGuestRestoredFromAFrozenHostStaysInStepThroughTheThaw) {
    auto host = BuildScheduled();
    const Luminumbra::world::RegionKey key{0, 0};
    for (std::uint64_t tick = 0; tick < 20 && !IsFrozen(*host->session, key); ++tick)
        Tick(*host);
    ASSERT_TRUE(IsFrozen(*host->session, key));
    ASSERT_GT(FoldedFrozen(*host->session), 0u);

    Luminumbra::world::RuntimeCheckpointReport report;
    const auto captured = Luminumbra::world::RuntimeCheckpoint::Capture(*host->session, report);
    ASSERT_TRUE(captured) << report.error;
    std::string bytes;
    ASSERT_TRUE(captured->Encode(bytes, report)) << report.error;

    SessionPlayers joined;
    auto copy = Luminumbra::world::RuntimeCheckpoint::Restore(
        bytes,
        Support::SessionBodyWorld(root.root_string(), wide, joined, {}, Scheduled),
        root.path(),
        report);
    ASSERT_TRUE(copy) << report.error;
    std::string error;
    ASSERT_TRUE(joined.BindRestored(copy->session(), error)) << error;
    auto& guest = copy->session();
    ASSERT_EQ(guest.GetSimulationTickCount(), host->session->GetSimulationTickCount());
    EXPECT_TRUE(IsFrozen(guest, key)) << "the restored ledger keeps the region frozen";
    ASSERT_EQ(joined.Hash(guest), std::optional<std::uint64_t>(Hash(*host)));

    std::size_t frozen_ticks = 0;
    std::size_t live_ticks = 0;
    for (std::uint64_t tick = 0; tick < Support::kFrozenPeriod + 30; ++tick) {
        Tick(*host);
        Luminumbra::Net::SessionTickRecord record;
        record.tick = guest.GetSimulationTickCount() + 1;
        std::vector<PlayerAvatar> no_avatars;
        ASSERT_TRUE(Support::AdvanceSession(guest, no_avatars, joined, record));
        ASSERT_EQ(Frozen(guest), Frozen(*host->session)) << "tick " << tick;
        ASSERT_EQ(FoldedFrozen(guest), FoldedFrozen(*host->session)) << "tick " << tick;
        ASSERT_EQ(joined.Hash(guest), std::optional<std::uint64_t>(Hash(*host))) << "tick " << tick;
        (FoldedFrozen(guest) > 0 ? frozen_ticks : live_ticks) += 1;
    }
    EXPECT_GT(frozen_ticks, 0u);
    EXPECT_GT(live_ticks, 0u) << "the wake must be crossed too";
}

// A frozen ledger record without authority chunks has no entry in the regional projection,
// so the regional fold cannot see it. The ledger is also part of the ecology slot, and this
// test pins that: two worlds that differ only in whether the far region is frozen (the same
// record exists in both, and the folded regions behave alike) must hash differently.
TEST_F(SessionDigestFrozen, AFrozenRecordWithoutChunksChangesTheHash) {
    auto worked = BuildScheduled();
    auto idle = Build(false, nullptr, [](GameSession& game) { Register(game, false); });
    const Luminumbra::world::RegionKey far = Support::kFrozenRegion;
    bool differed = false;
    for (std::uint64_t tick = 0; tick < Support::kFrozenBusy; ++tick) {
        Tick(*worked);
        Tick(*idle);
        if (IsFrozen(*worked->session, far) && !IsFrozen(*idle->session, far) &&
            FoldedFrozen(*worked->session) == FoldedFrozen(*idle->session)) {
            differed = true;
            EXPECT_NE(Hash(*worked), Hash(*idle)) << "tick " << tick;
        }
    }
    ASSERT_TRUE(differed) << "the far region froze in one world only";
    EXPECT_TRUE(worked->session->GetActiveRegionLedger().records().contains(far));
    EXPECT_TRUE(idle->session->GetActiveRegionLedger().records().contains(far));
}

// The old text form hashed a frozen region by its ledger stamp and a live one by its live
// digest. For a region that holds only chunk state the two are different numbers all the same
// (the stamp is projected from the ledger at freeze time), so the old check already told a
// frozen peer from a live one; the new form folds the flag as well, and so it cannot do less.
TEST_F(SessionDigestFrozen, AFrozenStampIsNotTheLiveDigestOfTheSameRegion) {
    namespace Wss = Luminumbra::Persistence;
    auto built = BuildScheduled();
    const Luminumbra::world::RegionKey key{0, 0};
    for (std::uint64_t tick = 0; tick < 20 && !IsFrozen(*built->session, key); ++tick)
        Tick(*built);
    ASSERT_TRUE(IsFrozen(*built->session, key));
    const auto stamp =
        Luminumbra::world::FrozenAuthority::Stamp(built->session->GetActiveRegionLedger(), key);
    if (!stamp)
        FAIL() << "a frozen region has a stamp";
    Wss::RegionDigestOperation operation(built->session->GetWorldSaveDir(), false);
    const auto live =
        operation.digest(key, built->session->GetWorldSystem()->region_digest_inputs(0, 0));
    EXPECT_NE(*stamp, live);
}

} // namespace
