//  GPU particle framework determinism unit tests.
//
// These exercise the SIM-DETERMINISTIC emitter-descriptor surface WITHOUT a GL
// context (no buffers/shaders are created): the descriptor schedule is a pure
// function of world state, and per-particle MOTION is render-only and never
// snapshotted (regression review). The byte-equal and seed-derivation guarantees
// asserted here are exactly what the ParticleEmitterDeterminism gate relies on.

#include "../support/UniqueTempPath.h"
#include "luminumbra_common/core/IntegerPrimitives.h"
#include "rendering/EffectHost.h"
#include "rendering/ImpactSurface.h"
#include "rendering/passes/ParticlePass.h"

#include <glad/glad.h>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <fstream>
#include <limits>
#include <string>

namespace {

using Luminumbra::Rendering::ParticlePass;
namespace fs = std::filesystem;

fs::path SourceRoot() {
#ifdef LUMINUMBRA_SOURCE_ROOT
    return fs::path(LUMINUMBRA_SOURCE_ROOT);
#else
    return fs::current_path();
#endif
}

fs::path FixtureEmitter() {
    return SourceRoot() / "data/common/particles/fixture_sparkle.json";
}

// Replace only the GL boundary used by init_buffers/destroy_buffers. CPU storage,
// emission, integration and ownership all run through the public production API.
template<typename Result, typename... Args>
Result GLAPIENTRY IgnoreParticleGlCall(Args...) {
    return Result();
}

template<typename Function>
class ScopedParticleGlCall {
public:
    explicit ScopedParticleGlCall(Function& entry, Function replacement = IgnoreParticleGlCall)
        : m_entry(entry)
        , m_original(entry) {
        m_entry = replacement;
    }
    ~ScopedParticleGlCall() {
        m_entry = m_original;
    }
    ScopedParticleGlCall(const ScopedParticleGlCall&) = delete;
    ScopedParticleGlCall& operator=(const ScopedParticleGlCall&) = delete;

private:
    Function& m_entry;
    Function m_original;
};

class ParticleLiveTest : public testing::Test {
protected:
    void SetUp() override {
        pass.init_buffers();
        EXPECT_EQ(pass.live_particle_count(), 0u);
        EXPECT_TRUE(pass.live_particle_states().empty());
    }
    void TearDown() override {
        pass.destroy_buffers();
        EXPECT_EQ(pass.live_particle_count(), 0u);
        EXPECT_TRUE(pass.live_particle_states().empty());
    }
    static void GLAPIENTRY GenerateNames(GLsizei count, GLuint* names) {
        std::fill_n(names, count, 0u); // No GPU objects; labels/deletion are no-ops.
    }
    struct MappedStorage {
        std::array<ParticlePass::InstanceRecord, ParticlePass::kMaxInstances> records{};
        std::array<ParticlePass::HistoryRecord, ParticlePass::kMaxInstances> history{};
    };
    static MappedStorage& Mapping() {
        // One bounded CPU mapping suffices: update writes only one ring per call.
        static MappedStorage storage;
        return storage;
    }
    static void* GLAPIENTRY MapInstances(GLenum, GLintptr offset, GLsizeiptr bytes, GLbitfield) {
        EXPECT_EQ(offset, 0);
        constexpr auto kInstanceBytes = static_cast<GLsizeiptr>(sizeof(MappedStorage::records));
        constexpr auto kHistoryBytes = static_cast<GLsizeiptr>(sizeof(MappedStorage::history));
        if (bytes == kInstanceBytes) {
            return Mapping().records.data();
        }
        if (bytes == kHistoryBytes) {
            return Mapping().history.data();
        }
        ADD_FAILURE() << "unexpected particle mapping size: " << bytes;
        return nullptr;
    }

    ParticlePass pass;
    const fs::path particle_root = SourceRoot() / "data/common/particles";
    const fs::path spray_file = particle_root / "waterfall_spray.json";

private:
    ScopedParticleGlCall<PFNGLGENVERTEXARRAYSPROC> gen_arrays{glad_glGenVertexArrays,
                                                              GenerateNames};
    ScopedParticleGlCall<PFNGLGENBUFFERSPROC> gen_buffers{glad_glGenBuffers, GenerateNames};
    ScopedParticleGlCall<PFNGLBINDVERTEXARRAYPROC> bind_array{glad_glBindVertexArray};
    ScopedParticleGlCall<PFNGLBINDBUFFERPROC> bind_buffer{glad_glBindBuffer};
    ScopedParticleGlCall<PFNGLBUFFERSTORAGEPROC> storage{glad_glBufferStorage};
    ScopedParticleGlCall<PFNGLMAPBUFFERRANGEPROC> mapping{glad_glMapBufferRange, MapInstances};
    ScopedParticleGlCall<PFNGLVERTEXBINDINGDIVISORPROC> divisor{glad_glVertexBindingDivisor};
    ScopedParticleGlCall<PFNGLENABLEVERTEXATTRIBARRAYPROC> enable_attribute{
        glad_glEnableVertexAttribArray};
    ScopedParticleGlCall<PFNGLVERTEXATTRIBFORMATPROC> attribute_format{glad_glVertexAttribFormat};
    ScopedParticleGlCall<PFNGLVERTEXATTRIBBINDINGPROC> attribute_binding{
        glad_glVertexAttribBinding};
    ScopedParticleGlCall<PFNGLVERTEXATTRIBIFORMATPROC> integer_format{glad_glVertexAttribIFormat};
    ScopedParticleGlCall<PFNGLBINDVERTEXBUFFERPROC> vertex_buffer{glad_glBindVertexBuffer};
};

void ExpectParticleStates(const ParticlePass& pass,
                          const std::vector<ParticlePass::LiveParticleState>& expected) {
    const auto actual = pass.live_particle_states();
    ASSERT_EQ(actual.size(), expected.size());
    EXPECT_EQ(pass.live_particle_count(), expected.size());
    for (std::size_t i = 0; i < expected.size(); ++i) {
        SCOPED_TRACE(i);
        EXPECT_EQ(actual[i].pos, expected[i].pos);
        EXPECT_EQ(actual[i].vel, expected[i].vel);
        EXPECT_EQ(actual[i].age, expected[i].age);
        EXPECT_EQ(actual[i].lifetime, expected[i].lifetime);
        EXPECT_EQ(actual[i].emitter_index, expected[i].emitter_index);
    }
}

// Independent full-pool oracle: holes are visited and rejected in slot order.
// Both the pool and every per-frame output are bounded by kMaxInstances.
class FullPoolReference {
public:
    struct Emitter {
        ParticlePass::EmitterData data;
        uint64_t rng = 0;
        double credit = 0.0;
    };
    struct Slot {
        ParticlePass::LiveParticleState state;
        bool alive = false;
    };
    std::vector<Emitter> emitters;
    std::vector<Slot> slots = std::vector<Slot>(ParticlePass::kMaxInstances);
    std::vector<ParticlePass::InstanceRecord> records;
    std::size_t head = 0;
    std::size_t visits = 0;
    std::size_t participating = 0;
    std::size_t impact_count = 0;
    std::size_t splash_count = 0;
    glm::vec3 wind{0.0f};

    static float Unit(uint64_t& rng) {
        rng ^= rng << 13;
        rng ^= rng >> 7;
        rng ^= rng << 17;
        return static_cast<float>(rng >> 40) / 16777216.0f;
    }
    static float Signed(uint64_t& rng) {
        return Unit(rng) * 2.0f - 1.0f;
    }
    void Spawn(std::size_t index, const glm::vec3* impact = nullptr) {
        auto& emitter = emitters[index];
        auto& slot = slots[head];
        slot.alive = true;
        slot.state.age = 0.0f;
        slot.state.lifetime = emitter.data.lifetime;
        slot.state.emitter_index = static_cast<uint32_t>(index);
        if (impact) {
            slot.state.pos =
                *impact +
                glm::vec3(Signed(emitter.rng) * 0.15f, 0.02f, Signed(emitter.rng) * 0.15f);
            slot.state.vel =
                emitter.data.base_velocity +
                glm::vec3(Signed(emitter.rng), Unit(emitter.rng), Signed(emitter.rng)) *
                    emitter.data.velocity_jitter;
            ++splash_count;
        } else {
            slot.state.pos =
                emitter.data.origin + glm::vec3(Signed(emitter.rng) * emitter.data.origin_extent.x,
                                                Signed(emitter.rng) * emitter.data.origin_extent.y,
                                                Signed(emitter.rng) * emitter.data.origin_extent.z);
            slot.state.vel =
                emitter.data.base_velocity +
                glm::vec3(Signed(emitter.rng), Signed(emitter.rng), Signed(emitter.rng)) *
                    emitter.data.velocity_jitter;
        }
        head = (head + 1) % slots.size();
    }
    void Update(float dt) {
        for (std::size_t index = 0; index < emitters.size(); ++index) {
            auto& emitter = emitters[index];
            emitter.credit +=
                static_cast<double>(emitter.data.spawn_rate) * static_cast<double>(dt);
            const auto count = static_cast<std::size_t>(emitter.credit);
            emitter.credit -= static_cast<double>(count);
            for (std::size_t spawn = 0; spawn < std::min(count, slots.size()); ++spawn) {
                Spawn(index);
            }
        }
        records.clear();
        visits = 0;
        participating = 0;
        std::vector<glm::vec3> impacts;
        for (auto& slot : slots) {
            ++visits;
            if (!slot.alive) {
                continue;
            }
            ++participating;
            auto& particle = slot.state;
            particle.age += dt;
            if (particle.age >= particle.lifetime) {
                slot.alive = false;
                continue;
            }
            const auto& data = emitters[particle.emitter_index].data;
            const auto velocity = particle.vel + wind * data.wind_response;
            particle.pos += velocity * dt;
            if (data.impact_splash && velocity.y < 0.0f && particle.pos.y <= data.impact_plane_y) {
                impacts.emplace_back(particle.pos.x, data.impact_plane_y, particle.pos.z);
                slot.alive = false;
                ++impact_count;
                continue;
            }
            const float t = particle.age / particle.lifetime;
            float rotation = t * 6.2831853f;
            if (data.streak_aspect > 1.0f) {
                rotation = std::atan2(-velocity.x, velocity.y);
            }
            ParticlePass::InstanceRecord record{};
            record.pos[0] = particle.pos.x;
            record.pos[1] = particle.pos.y;
            record.pos[2] = particle.pos.z;
            record.size = data.size_curve.sample(t);
            record.color[0] = Unorm(data.r_curve.sample(t));
            record.color[1] = Unorm(data.g_curve.sample(t));
            record.color[2] = Unorm(data.b_curve.sample(t));
            record.color[3] = Unorm(data.a_curve.sample(t));
            record.atlas_layer = data.atlas_layer;
            const float angle =
                std::clamp(rotation * (1.0f / 3.14159265358979323846f), -1.0f, 1.0f);
            record.rotation = static_cast<int8_t>(std::lround(angle * 127.0f));
            record.streak = Unorm(data.streak_aspect / ParticlePass::kMaxStreakAspect);
            records.push_back(record);
        }
        for (std::size_t index = 0; index < impacts.size(); index += 4) {
            for (int crown = 0; crown < 3; ++crown) {
                Spawn(2, &impacts[index]);
            }
        }
    }
    std::vector<ParticlePass::LiveParticleState> States() const {
        std::vector<ParticlePass::LiveParticleState> states;
        for (const auto& slot : slots) {
            if (slot.alive) {
                states.push_back(slot.state);
            }
        }
        return states;
    }

private:
    static uint8_t Unorm(float value) {
        return static_cast<uint8_t>(std::lround(std::clamp(value, 0.0f, 1.0f) * 255.0f));
    }
};

void WriteEmitter(const fs::path& path, const ParticlePass::EmitterData& data) {
    const nlohmann::json doc{
        {"spawn_rate", data.spawn_rate},
        {"lifetime", data.lifetime},
        {"origin", {data.origin.x, data.origin.y, data.origin.z}},
        {"origin_extent", {data.origin_extent.x, data.origin_extent.y, data.origin_extent.z}},
        {"base_velocity", {data.base_velocity.x, data.base_velocity.y, data.base_velocity.z}},
        {"velocity_jitter", data.velocity_jitter},
        {"wind_response", data.wind_response},
        {"streak_aspect", data.streak_aspect},
        {"impact_splash", data.impact_splash},
        {"impact_plane_y", data.impact_plane_y},
        {"atlas_layer", data.atlas_layer},
        {"size_curve", data.size_curve.points},
        {"color_r_curve", data.r_curve.points},
        {"color_g_curve", data.g_curve.points},
        {"color_b_curve", data.b_curve.points},
        {"color_a_curve", data.a_curve.points}};
    std::ofstream output(path);
    output << doc.dump();
    output.close();
    ASSERT_TRUE(output);
}

void ExpectStateBits(const ParticlePass& pass, const FullPoolReference& reference) {
    const auto actual = pass.live_particle_states();
    const auto expected = reference.States();
    ASSERT_EQ(actual.size(), expected.size());
    EXPECT_EQ(pass.live_particle_count(), expected.size());
    for (std::size_t index = 0; index < actual.size(); ++index) {
        SCOPED_TRACE(index);
        for (int axis = 0; axis < 3; ++axis) {
            EXPECT_EQ(std::bit_cast<uint32_t>(actual[index].pos[axis]),
                      std::bit_cast<uint32_t>(expected[index].pos[axis]));
            EXPECT_EQ(std::bit_cast<uint32_t>(actual[index].vel[axis]),
                      std::bit_cast<uint32_t>(expected[index].vel[axis]));
        }
        EXPECT_EQ(std::bit_cast<uint32_t>(actual[index].age),
                  std::bit_cast<uint32_t>(expected[index].age));
        EXPECT_EQ(std::bit_cast<uint32_t>(actual[index].lifetime),
                  std::bit_cast<uint32_t>(expected[index].lifetime));
        EXPECT_EQ(actual[index].emitter_index, expected[index].emitter_index);
    }
}

} // namespace

TEST_F(ParticleLiveTest, AmbientFlagPreservesEveryAuthoredLayer) {
    constexpr std::array<uint16_t, 6> layers{0, 1, 2, 3, 4, 65535};
    const Luminumbra::TestSupport::ScopedTempFile fixture("particle-layers-", ".json");
    std::ifstream input(FixtureEmitter());
    ASSERT_TRUE(input);
    nlohmann::json authored;
    input >> authored;
    for (const auto layer : layers) {
        authored["atlas_layer"] = layer;
        std::ofstream output(fixture.Path());
        output << authored.dump();
        output.close();
        ASSERT_TRUE(output);
        ASSERT_NE(pass.add_emitter(fixture.Path(), glm::vec3(0.0f)), ParticlePass::kInvalidEmitter);
    }
    pass.update_ambient_motes(SourceRoot(), glm::vec3(0.0f));
    pass.rebuild_emitter_descriptors(777u, 10u);
    for (int frame = 0; frame < 4; ++frame) {
        pass.update(0.125f); // Exercise every ring and its reuse with mixed emitters.
        const auto states = pass.live_particle_states();
        ASSERT_EQ(states.size(), pass.frame_instance_count());
        std::array<std::size_t, layers.size() + 1> seen{};
        for (std::size_t index = 0; index < states.size(); ++index) {
            const auto emitter = states[index].emitter_index;
            ASSERT_LT(emitter, seen.size());
            ++seen[emitter];
            const bool ambient = emitter == layers.size();
            EXPECT_EQ(Mapping().records[index].atlas_layer, ambient ? 0 : layers[emitter]);
            EXPECT_EQ(Mapping().records[index].rotation == -128, ambient);
        }
        for (const auto count : seen) {
            EXPECT_GT(count, 0u);
        }
    }
}

// Instance record stays a fixed 24-byte POD (pinned stride, documented design).
TEST(ParticleDeterminism, InstanceRecordIs24Bytes) {
    EXPECT_EQ(sizeof(ParticlePass::InstanceRecord), 24u);
    EXPECT_EQ(ParticlePass::kInstanceStride, 24u);
}

// The emitter descriptor stays a fixed-size POD so the snapshot is byte-stable.
TEST(ParticleDeterminism, EmitterDescriptorIsFixedSizePod) {
    EXPECT_EQ(sizeof(ParticlePass::EmitterDescriptor), 36u);
    static_assert(std::is_trivially_copyable<ParticlePass::EmitterDescriptor>::value,
                  "descriptor must be trivially copyable for byte-equal snapshots");
}

// Pinned capacities (documented design).
TEST(ParticleDeterminism, PinnedCapacities) {
    EXPECT_EQ(ParticlePass::kMaxInstances, 65536u);
    EXPECT_EQ(ParticlePass::kMaxEmitters, 256u);
}

// RNG seed is a PURE function of world state + emitter id: identical inputs ->
// identical seed; any input change -> different seed.
TEST(ParticleDeterminism, SeedDerivationIsPureAndSensitive) {
    const uint64_t seed_a = ParticlePass::derive_emitter_seed(1234u, 50u, 7u);
    const uint64_t seed_a2 = ParticlePass::derive_emitter_seed(1234u, 50u, 7u);
    EXPECT_EQ(seed_a, seed_a2); // pure

    EXPECT_NE(seed_a, ParticlePass::derive_emitter_seed(1235u, 50u, 7u)); // seed
    EXPECT_NE(seed_a, ParticlePass::derive_emitter_seed(1234u, 51u, 7u)); // tick
    EXPECT_NE(seed_a, ParticlePass::derive_emitter_seed(1234u, 50u, 8u)); // id
}

// The emitter DESCRIPTOR SET rebuilt twice from identical world state is
// byte-equal (the load-bearing determinism guarantee for the gate). Requires
// the fixture emitter on disk; add_emitter is GL-free (only parses JSON).
TEST(ParticleDeterminism, DescriptorSetIsByteEqualAcrossRuns) {
    ASSERT_TRUE(fs::exists(FixtureEmitter())) << FixtureEmitter().string();

    ParticlePass pass;
    const uint32_t id = pass.add_emitter(FixtureEmitter(), glm::vec3(3.0f, 2.0f, -5.0f));
    ASSERT_NE(id, ParticlePass::kInvalidEmitter);

    const uint64_t world_seed = 0xABCDEF12u;
    const uint64_t world_tick = 4242u;

    pass.rebuild_emitter_descriptors(world_seed, world_tick);
    const std::vector<ParticlePass::EmitterDescriptor> run_a = pass.emitter_descriptors();
    const uint64_t hash_a = pass.emitter_descriptor_hash();

    pass.rebuild_emitter_descriptors(world_seed, world_tick);
    const std::vector<ParticlePass::EmitterDescriptor> run_b = pass.emitter_descriptors();
    const uint64_t hash_b = pass.emitter_descriptor_hash();

    ASSERT_EQ(run_a.size(), run_b.size());
    ASSERT_EQ(run_a.size(), 1u);
    EXPECT_EQ(hash_a, hash_b);
    EXPECT_EQ(0,
              std::memcmp(run_a.data(),
                          run_b.data(),
                          run_a.size() * sizeof(ParticlePass::EmitterDescriptor)));

    // The descriptor's rng_seed must match the documented derivation.
    EXPECT_EQ(run_a[0].rng_seed,
              ParticlePass::derive_emitter_seed(world_seed, world_tick, run_a[0].id));
    EXPECT_EQ(run_a[0].enable, 1u); // fixture has spawn_rate > 0
}

// A different world tick changes the descriptor set hash (the schedule tracks
// world state).
TEST(ParticleDeterminism, DescriptorSetTracksWorldState) {
    ASSERT_TRUE(fs::exists(FixtureEmitter()));
    ParticlePass pass;
    ASSERT_NE(pass.add_emitter(FixtureEmitter(), glm::vec3(0.0f)), ParticlePass::kInvalidEmitter);

    pass.rebuild_emitter_descriptors(99u, 1u);
    const uint64_t hash_tick_1 = pass.emitter_descriptor_hash();
    pass.rebuild_emitter_descriptors(99u, 2u);
    const uint64_t hash_tick_2 = pass.emitter_descriptor_hash();

    EXPECT_NE(hash_tick_1, hash_tick_2);
}

TEST(ParticleDeterminism, WaterfallReplacementPreservesOtherEmitterHandles) {
    ParticlePass pass;
    pass.clear_waterfall_spray();
    EXPECT_FALSE(pass.has_emitters());
    const auto spray_file = SourceRoot() / "data/common/particles/waterfall_spray.json";
    EXPECT_EQ(pass.add_waterfall_spray(spray_file / "missing.json", glm::vec3(0.0f), 8.0f, 4.0f),
              ParticlePass::kInvalidEmitter);
    pass.clear_waterfall_spray();
    EXPECT_FALSE(pass.has_emitters());
    const auto first = pass.add_emitter(FixtureEmitter(), glm::vec3(1.0f));
    ASSERT_NE(first, ParticlePass::kInvalidEmitter);
    ASSERT_NE(pass.add_waterfall_spray(spray_file, glm::vec3(20.0f), 8.0f, 4.0f),
              ParticlePass::kInvalidEmitter);
    const auto middle = pass.add_splash_emitter(FixtureEmitter());
    ASSERT_NE(middle, ParticlePass::kInvalidEmitter);
    ASSERT_NE(pass.add_waterfall_spray(spray_file, glm::vec3(40.0f), 8.0f, 4.0f),
              ParticlePass::kInvalidEmitter);
    const auto last = pass.add_emitter(FixtureEmitter(), glm::vec3(3.0f));
    ASSERT_NE(last, ParticlePass::kInvalidEmitter);
    pass.set_precipitation(SourceRoot() / "data/common/particles", glm::vec3(5.0f), 1.0f, 1.0f);
    pass.rebuild_emitter_descriptors(777u, 10u);
    ASSERT_EQ(pass.emitter_descriptors().size(), 7u);
    std::vector<ParticlePass::EmitterDescriptor> unrelated;
    for (const auto& descriptor : pass.emitter_descriptors()) {
        if (descriptor.id == first || descriptor.id == middle || descriptor.id >= last)
            unrelated.push_back(descriptor);
    }
    ASSERT_EQ(unrelated.size(), 5u);
    for (int replacement = 0; replacement < 3; ++replacement) {
        pass.clear_waterfall_spray();
        pass.clear_waterfall_spray(); // Empty site sets and repeated teardown are harmless.
        pass.rebuild_emitter_descriptors(777u, 10u);
        ASSERT_EQ(pass.emitter_descriptors().size(), unrelated.size());
        EXPECT_EQ(0,
                  std::memcmp(pass.emitter_descriptors().data(),
                              unrelated.data(),
                              unrelated.size() * sizeof(ParticlePass::EmitterDescriptor)));
        for (int site = 0; site < 24; ++site) {
            ASSERT_NE(pass.add_waterfall_spray(spray_file, glm::vec3(60.0f), 8.0f, 4.0f),
                      ParticlePass::kInvalidEmitter);
        }
        pass.rebuild_emitter_descriptors(777u, 10u);
        EXPECT_EQ(pass.emitter_descriptors().size(), unrelated.size() + 24);
    }
    pass.clear_waterfall_spray();
    pass.set_emitter_origin(last, glm::vec3(7.0f));
    pass.set_precipitation(SourceRoot() / "data/common/particles", glm::vec3(9.0f), 1.0f, 1.0f);
    pass.rebuild_emitter_descriptors(777u, 10u);
    ASSERT_EQ(pass.emitter_descriptors().size(), 5u);
    EXPECT_EQ(pass.emitter_descriptors()[2].id, last);
    EXPECT_EQ(pass.emitter_descriptors()[2].origin_region[0], 7000);
    EXPECT_EQ(pass.emitter_descriptors()[3].origin_region[0], 9000);
    EXPECT_EQ(pass.emitter_descriptors()[4].origin_region[0], 9000);
    pass.clear_emitters();
    pass.clear_waterfall_spray();
    EXPECT_FALSE(pass.has_emitters());
    ASSERT_EQ(pass.add_waterfall_spray(spray_file, glm::vec3(0.0f), 8.0f, 4.0f), 0u);
    pass.clear_waterfall_spray();
    EXPECT_FALSE(pass.has_emitters());
}

TEST_F(ParticleLiveTest, WaterfallRemovalPreservesAndRemapsEveryUnrelatedParticle) {
    ASSERT_EQ(pass.add_emitter(FixtureEmitter(), glm::vec3(1.0f)), 0u);
    ASSERT_EQ(pass.add_waterfall_spray(spray_file, glm::vec3(20.0f), 8.0f, 4.0f), 1u);
    ASSERT_EQ(pass.add_splash_emitter(particle_root / "precip_splash.json"), 2u);
    ASSERT_EQ(pass.add_waterfall_spray(spray_file, glm::vec3(40.0f), 8.0f, 4.0f), 3u);
    ASSERT_EQ(pass.add_emitter(FixtureEmitter(), glm::vec3(3.0f)), 4u);
    pass.set_precipitation(particle_root, glm::vec3(0.0f, -100.0f, 0.0f), 1.0f, 1.0f);
    pass.rebuild_emitter_descriptors(777u, 10u);
    // Low rain makes live splash particles; high rain then leaves live drops too.
    pass.update(0.125f);
    pass.set_precipitation(particle_root, glm::vec3(0.0f, 100.0f, 0.0f), 1.0f, 1.0f);
    pass.update(0.125f);
    pass.update(0.0f); // Pack the previous frame's impact bursts into draw records.
    const auto before = pass.live_particle_states();
    ASSERT_EQ(pass.live_particle_count(), before.size());
    std::array<std::size_t, 7> owned{};
    std::vector<ParticlePass::LiveParticleState> survivors;
    constexpr std::array<uint32_t, 7> remap{
        0, ParticlePass::kInvalidEmitter, 1, ParticlePass::kInvalidEmitter, 2, 3, 4};
    for (auto particle : before) {
        ASSERT_LT(particle.emitter_index, owned.size());
        ++owned[particle.emitter_index];
        const auto mapped = remap[particle.emitter_index];
        if (mapped != ParticlePass::kInvalidEmitter) {
            particle.emitter_index = mapped;
            survivors.push_back(particle);
        }
    }
    for (const auto count : owned) {
        ASSERT_GT(count, 0u); // Every emitter, including both falls, rain, snow and splash.
    }
    ASSERT_LT(survivors.size(), before.size());

    pass.clear_waterfall_spray();
    ASSERT_NO_FATAL_FAILURE(ExpectParticleStates(pass, survivors));
    pass.clear_waterfall_spray();
    ASSERT_NO_FATAL_FAILURE(ExpectParticleStates(pass, survivors));

    // Precipitation handles still address the compacted rain/snow emitters.
    pass.set_precipitation(particle_root, glm::vec3(9.0f, 100.0f, 9.0f), 0.0f, 0.0f);
    pass.rebuild_emitter_descriptors(777u, 10u);
    ASSERT_EQ(pass.emitter_descriptors().size(), 5u);
    EXPECT_EQ(pass.emitter_descriptors()[3].id, 5u);
    EXPECT_EQ(pass.emitter_descriptors()[4].id, 6u);
    EXPECT_EQ(pass.emitter_descriptors()[3].origin_region[0], 9000);
    EXPECT_EQ(pass.emitter_descriptors()[4].origin_region[0], 9000);
    pass.update(0.03125f);
    const auto disabled_weather = pass.live_particle_states();
    EXPECT_EQ(pass.live_particle_count(), disabled_weather.size());
    for (uint32_t index = 3; index < 5; ++index) {
        EXPECT_EQ(static_cast<std::size_t>(std::count_if(
                      disabled_weather.begin(),
                      disabled_weather.end(),
                      [index](const auto& particle) { return particle.emitter_index == index; })),
                  owned[index + 2]); // Both weather spawn scales are zero; old drops survive.
    }

    // A new impact must use the remapped splash template, now emitter index 1.
    pass.set_precipitation(particle_root, glm::vec3(0.0f, -100.0f, 0.0f), 1.0f, 0.0f);
    pass.update(0.03125f);
    pass.update(0.0f);
    const auto after_impact = pass.live_particle_states();
    EXPECT_EQ(pass.live_particle_count(), after_impact.size());
    EXPECT_GT(std::count_if(after_impact.begin(),
                            after_impact.end(),
                            [](const auto& particle) {
                                return particle.emitter_index == 1u && particle.age == 0.0f;
                            }),
              0);

    pass.clear_emitters();
    ExpectParticleStates(pass, {});
    EXPECT_FALSE(pass.has_emitters());
    pass.set_precipitation(particle_root, glm::vec3(100.0f), 1.0f, 1.0f);
    pass.rebuild_emitter_descriptors(777u, 10u);
    ASSERT_EQ(pass.emitter_descriptors().size(), 2u); // Cached handles/load flags reset.
    EXPECT_EQ(pass.emitter_descriptors()[0].id, 0u);
    EXPECT_EQ(pass.emitter_descriptors()[1].id, 1u);
    pass.update(0.125f); // Teardown also checks destroy_buffers with live particles.
    EXPECT_GT(pass.live_particle_count(), 0u);
}

TEST_F(ParticleLiveTest, AmbientMotesTickAfterPreviewFullReset) {
    for (const bool reuse_id : {false, true}) {
        SCOPED_TRACE(reuse_id);
        pass.clear_emitters();
        pass.update_ambient_motes(SourceRoot(), glm::vec3(0.0f));
        pass.rebuild_emitter_descriptors(777u, 10u);
        ASSERT_EQ(pass.emitter_descriptors().size(), 1u);
        const auto old_id = pass.emitter_descriptors().front().id;
        pass.update(0.125f);
        ASSERT_GT(pass.live_particle_count(), 0u);

        // Preview weather changes and cancellation both fully clear the shared pass.
        pass.clear_emitters();
        pass.clear_emitters(); // Empty cancellation must also invalidate the cache.
        ExpectParticleStates(pass, {});
        if (reuse_id) {
            ASSERT_EQ(pass.add_waterfall_spray(spray_file, glm::vec3(10.0f), 8.0f, 4.0f), old_id);
        }
        pass.update_ambient_motes(SourceRoot(), glm::vec3(100.0f, 0.0f, 0.0f));
        pass.update_ambient_motes(SourceRoot(), glm::vec3(200.0f, 0.0f, 0.0f));
        pass.rebuild_emitter_descriptors(777u, 10u);
        ASSERT_EQ(pass.emitter_descriptors().size(), reuse_id ? 2u : 1u);
        const auto ambient_index = reuse_id ? 1u : 0u;
        const auto& ambient = pass.emitter_descriptors().back();
        EXPECT_EQ(ambient.origin_region[0], 200000);
        EXPECT_EQ(ambient.origin_region[1], 5000);
        if (reuse_id) {
            EXPECT_NE(ambient.id, old_id);
            EXPECT_EQ(pass.emitter_descriptors().front().id, old_id);
            EXPECT_EQ(pass.emitter_descriptors().front().origin_region[0], 10000);
        }

        pass.update(0.125f);
        const auto first_tick = pass.live_particle_states();
        ASSERT_EQ(std::count_if(
                      first_tick.begin(),
                      first_tick.end(),
                      [ambient_index](const auto& p) { return p.emitter_index == ambient_index; }),
                  4); // 38 motes per second, with the fractional spawn credit retained.
        pass.update(0.125f);
        const auto second_tick = pass.live_particle_states();
        EXPECT_EQ(pass.frame_instance_count(), second_tick.size());
        EXPECT_EQ(std::count_if(
                      second_tick.begin(),
                      second_tick.end(),
                      [ambient_index](const auto& p) { return p.emitter_index == ambient_index; }),
                  9);
        EXPECT_EQ(std::count_if(second_tick.begin(),
                                second_tick.end(),
                                [ambient_index](const auto& p) {
                                    return p.emitter_index == ambient_index && p.age == 0.25f;
                                }),
                  4); // Existing motes keep ticking while new ones spawn.
    }
}

TEST_F(ParticleLiveTest, WaterfallOnlyLiveSetBecomesEmpty) {
    for (int site = 0; site < 2; ++site) {
        ASSERT_NE(pass.add_waterfall_spray(spray_file, glm::vec3(20.0f), 8.0f, 4.0f),
                  ParticlePass::kInvalidEmitter);
    }
    pass.rebuild_emitter_descriptors(777u, 10u);
    pass.update(0.125f);
    ASSERT_GT(pass.live_particle_count(), 0u);
    const auto before = pass.live_particle_states();
    for (uint32_t index = 0; index < 2; ++index) {
        ASSERT_TRUE(std::any_of(before.begin(), before.end(), [index](const auto& particle) {
            return particle.emitter_index == index;
        }));
    }
    pass.clear_waterfall_spray();
    ExpectParticleStates(pass, {});
    EXPECT_FALSE(pass.has_emitters());
    pass.clear_waterfall_spray();
    ExpectParticleStates(pass, {});
    pass.update(0.125f);
    ExpectParticleStates(pass, {});
}

TEST_F(ParticleLiveTest, NoWaterfallParticlesLeavesLiveSetUnchanged) {
    ASSERT_EQ(pass.add_emitter(FixtureEmitter(), glm::vec3(1.0f)), 0u);
    pass.rebuild_emitter_descriptors(777u, 10u);
    pass.update(0.125f);
    const auto before = pass.live_particle_states();
    ASSERT_FALSE(before.empty());
    pass.clear_waterfall_spray(); // No waterfall emitters: early return.
    ExpectParticleStates(pass, before);
    ASSERT_EQ(pass.add_waterfall_spray(spray_file, glm::vec3(20.0f), 8.0f, 4.0f), 1u);
    pass.clear_waterfall_spray(); // A waterfall emitter exists but has never spawned.
    ExpectParticleStates(pass, before);
    pass.clear_waterfall_spray();
    ExpectParticleStates(pass, before);
}

TEST_F(ParticleLiveTest, ActiveTraversalMatchesSeededFullPoolBytesAndWork) {
    const Luminumbra::TestSupport::ScopedTempFile fixture("particle-reference-", ".json");
    for (const bool dense : {false, true}) {
        SCOPED_TRACE(dense);
        pass.clear_emitters();
        FullPoolReference reference;
        reference.wind = glm::vec3(0.75f, 0.0f, -0.5f);
        pass.set_wind(reference.wind);
        for (std::size_t index = 0; index < 3; ++index) {
            ParticlePass::EmitterData data;
            data.spawn_rate = index == 2   ? 0.0f
                              : dense      ? 262144.0f
                              : index == 0 ? 4096.0f
                                           : 3072.0f;
            data.lifetime = index == 0 ? 0.5f : 0.25f;
            data.origin = glm::vec3(1.0f, index == 1 ? 0.125f : 2.0f, -3.0f);
            data.origin_extent = glm::vec3(0.5f, 0.25f, 0.75f);
            data.base_velocity = glm::vec3(0.125f, index == 1 ? -2.0f : 1.0f, -0.25f);
            data.velocity_jitter = 0.5f;
            data.wind_response = 0.75f;
            data.streak_aspect = index == 1 ? 8.0f : 1.0f;
            data.impact_splash = index == 1;
            data.atlas_layer = static_cast<uint16_t>(index + 1);
            data.size_curve.points = {0.125f, 0.25f, 0.5f, 0.25f, 0.0f};
            data.r_curve.points = {0.25f, 0.5f, 0.75f, 1.0f, 0.5f};
            data.g_curve.points = {0.5f, 1.0f, 0.75f, 0.5f, 0.25f};
            data.b_curve.points = {1.0f, 0.75f, 0.5f, 0.25f, 0.0f};
            data.a_curve.points = {0.0f, 0.5f, 1.0f, 0.5f, 0.0f};
            ASSERT_NO_FATAL_FAILURE(WriteEmitter(fixture.Path(), data));
            const auto id = index == 2 ? pass.add_splash_emitter(fixture.Path())
                                       : pass.add_emitter(fixture.Path(), glm::vec3(0.0f));
            ASSERT_EQ(id, index);
            reference.emitters.push_back({.data = data,
                                          .rng = ParticlePass::derive_emitter_seed(777u, 10u, id),
                                          .credit = 0.0});
        }
        pass.rebuild_emitter_descriptors(777u, 10u);
        const int frames = dense ? 4 : 160;
        for (int frame = 0; frame < frames; ++frame) {
            SCOPED_TRACE(frame);
            // Zero dt also packs deferred splash draw records without advancing RNG.
            const float dt = frame % 7 == 6 ? 0.0f : 0.125f;
            reference.Update(dt);
            pass.update(dt);
            ASSERT_EQ(pass.frame_instance_count(), reference.records.size());
            // Records precede splash emission; States accounts for the new live
            // slots and any particles evicted from the ring.
            if (!reference.records.empty()) {
                EXPECT_EQ(
                    std::memcmp(Mapping().records.data(),
                                reference.records.data(),
                                reference.records.size() * sizeof(ParticlePass::InstanceRecord)),
                    0);
            }
            ASSERT_NO_FATAL_FAILURE(ExpectStateBits(pass, reference));
            EXPECT_EQ(reference.visits, ParticlePass::kMaxInstances);
            EXPECT_EQ(pass.update_slot_visits(), reference.participating);
            if (!dense) {
                EXPECT_LT(pass.update_slot_visits(), ParticlePass::kMaxInstances / 16);
            }
        }
        EXPECT_GT(reference.impact_count, 0u);
        EXPECT_GT(reference.splash_count, 0u);

        const auto states = pass.live_particle_states();
        ASSERT_TRUE(std::any_of(states.begin(), states.end(), [](const auto& particle) {
            return particle.emitter_index == 2u && particle.age == 0.0f;
        }));
        const auto live = pass.live_particle_count();
        // Zero time spawns and expires nothing here: every active slot, including
        // this frame's splashes, must be visited exactly once by m_active_slots.
        pass.update(0.0f);
        EXPECT_EQ(pass.update_slot_visits(), live);
        EXPECT_EQ(pass.live_particle_count(), live);
        ASSERT_NO_FATAL_FAILURE(ExpectStateBits(pass, reference));
    }
}

TEST_F(ParticleLiveTest, ActiveTraversalEmptyExpiryRemovalAndBufferReset) {
    pass.update(0.125f);
    EXPECT_EQ(pass.update_slot_visits(), 0u);
    ASSERT_NE(pass.add_splash_emitter(FixtureEmitter()), ParticlePass::kInvalidEmitter);
    pass.update(0.125f); // An emitter with no live slots must do no slot work.
    EXPECT_EQ(pass.update_slot_visits(), 0u);
    pass.clear_emitters();
    ASSERT_NE(pass.add_emitter(FixtureEmitter(), glm::vec3(0.0f)), ParticlePass::kInvalidEmitter);
    pass.rebuild_emitter_descriptors(777u, 10u);
    pass.update(0.125f);
    EXPECT_EQ(pass.update_slot_visits(), 15u);
    pass.update(3.0f); // Every existing and newly spawned particle expires.
    EXPECT_EQ(pass.frame_instance_count(), 0u);
    EXPECT_EQ(pass.live_particle_count(), 0u);
    pass.update(0.0f);
    EXPECT_EQ(pass.update_slot_visits(), 0u);
    pass.clear_emitters();
    ASSERT_NE(pass.add_waterfall_spray(spray_file, glm::vec3(0.0f), 8.0f, 4.0f),
              ParticlePass::kInvalidEmitter);
    pass.rebuild_emitter_descriptors(777u, 10u);
    pass.update(0.125f);
    ASSERT_GT(pass.update_slot_visits(), 0u);
    pass.clear_waterfall_spray();
    ASSERT_NE(pass.add_splash_emitter(FixtureEmitter()), ParticlePass::kInvalidEmitter);
    pass.update(0.0f);
    EXPECT_EQ(pass.update_slot_visits(), 0u);
    pass.clear_emitters();
    ASSERT_NE(pass.add_emitter(FixtureEmitter(), glm::vec3(0.0f)), ParticlePass::kInvalidEmitter);
    pass.update(0.125f);
    ASSERT_GT(pass.update_slot_visits(), 0u);
    pass.destroy_buffers();
    pass.update(0.125f);
    EXPECT_EQ(pass.update_slot_visits(), 0u);
    pass.init_buffers();
    pass.update(0.0f);
    EXPECT_EQ(pass.update_slot_visits(), 0u);
    pass.update(0.125f);
    EXPECT_EQ(pass.update_slot_visits(), 15u);
    pass.clear_emitters();
    ASSERT_NE(pass.add_splash_emitter(FixtureEmitter()), ParticlePass::kInvalidEmitter);
    pass.update(0.0f);
    EXPECT_EQ(pass.update_slot_visits(), 0u);
    pass.clear_emitters();
    const Luminumbra::TestSupport::ScopedTempFile fixture("particle-capacity-", ".json");
    ParticlePass::EmitterData data;
    data.spawn_rate = static_cast<float>(ParticlePass::kMaxInstances) * 8.0f;
    ASSERT_NO_FATAL_FAILURE(WriteEmitter(fixture.Path(), data));
    ASSERT_NE(pass.add_emitter(fixture.Path(), glm::vec3(0.0f)), ParticlePass::kInvalidEmitter);
    pass.update(0.125f);
    EXPECT_EQ(pass.update_slot_visits(), ParticlePass::kMaxInstances);
    EXPECT_EQ(pass.frame_instance_count(), ParticlePass::kMaxInstances);
    pass.update(0.0f); // Includes the highest slot and the capacity sentinel.
    EXPECT_EQ(pass.update_slot_visits(), ParticlePass::kMaxInstances);
    pass.destroy_buffers();
    {
        ScopedParticleGlCall<PFNGLMAPBUFFERRANGEPROC> unmapped{glad_glMapBufferRange};
        pass.init_buffers();
    }
    pass.update(0.125f); // Spawns remain live when the mapping is unavailable.
    EXPECT_EQ(pass.update_slot_visits(), 0u);
    EXPECT_EQ(pass.frame_instance_count(), 0u);
    EXPECT_EQ(pass.live_particle_count(), ParticlePass::kMaxInstances);
    pass.destroy_buffers();
    pass.init_buffers();
    pass.update(0.0f);
    EXPECT_EQ(pass.update_slot_visits(), 0u);
}

TEST_F(ParticleLiveTest, LayeredSnowOverrideKeepsFlakesAcrossLiveRainSetter) {
    const glm::vec3 camera(0.0f, 100.0f, 0.0f);
    constexpr uint32_t kRainType = 1u;
    constexpr uint32_t kSnowType = 2u;
    float oldest_snow_age = 0.0f;
    std::size_t snow_seen = 0;
    for (int frame = 0; frame < 30; ++frame) {
        // Live weather reports rain, then the scene override layers snow over it.
        pass.set_precipitation(particle_root, camera, 1.0f, 0.0f);
        pass.set_precipitation(particle_root, camera, 0.0f, 1.0f);
        pass.update(0.1f);
        pass.rebuild_emitter_descriptors(777u, 10u);
        for (const auto& particle : pass.live_particle_states()) {
            const uint32_t type = pass.emitter_descriptors().at(particle.emitter_index).type;
            EXPECT_NE(type, kRainType) << "the overridden rain must never emit";
            if (type == kSnowType) {
                ++snow_seen;
                oldest_snow_age = std::max(oldest_snow_age, particle.age);
            }
        }
    }
    EXPECT_GT(snow_seen, 0u);
    EXPECT_GT(oldest_snow_age, 1.0f) << "snow must survive successive frames";
}

TEST_F(ParticleLiveTest, PrecipitationSwitchRetiresDisabledTypeAtNextUpdate) {
    const glm::vec3 camera(0.0f, 100.0f, 0.0f);
    ASSERT_NE(pass.add_emitter(FixtureEmitter(), camera), ParticlePass::kInvalidEmitter);
    pass.set_precipitation(particle_root, camera, 1.0f, 0.0f);
    pass.rebuild_emitter_descriptors(777u, 10u);
    const auto count_type = [&](uint32_t type) {
        const auto states = pass.live_particle_states();
        return std::count_if(states.begin(), states.end(), [&](const auto& particle) {
            return pass.emitter_descriptors().at(particle.emitter_index).type == type;
        });
    };
    for (int frame = 0; frame < 3; ++frame) {
        pass.update(0.1f);
    }
    ASSERT_GT(count_type(1u), 0);
    const auto ambient = count_type(0u);
    ASSERT_GT(ambient, 0);
    // Clearing the weather keeps the natural fade-out.
    const auto drops = count_type(1u);
    pass.set_precipitation(particle_root, camera, 0.0f, 0.0f);
    pass.update(0.0f);
    EXPECT_EQ(count_type(1u), drops);
    // A genuine switch retires the old type at the next update only.
    pass.set_precipitation(particle_root, camera, 0.0f, 1.0f);
    pass.rebuild_emitter_descriptors(777u, 10u);
    EXPECT_EQ(count_type(1u), drops);
    pass.update(0.0f);
    EXPECT_EQ(count_type(1u), 0);
    EXPECT_EQ(count_type(0u), ambient);
    EXPECT_EQ(pass.frame_instance_count(), static_cast<std::size_t>(ambient));
    pass.update(0.1f);
    EXPECT_GT(count_type(2u), 0);
    const auto snow = count_type(2u);
    pass.set_precipitation(particle_root, camera, 0.0f, 1.0f);
    pass.update(0.0f);
    EXPECT_EQ(count_type(2u), snow) << "retire once per switch";
}

namespace {

using Luminumbra::Rendering::EffectRefusalReason;
using Luminumbra::Rendering::ParticleCategory;
namespace Falls = Luminumbra::Rendering::Falls;

// Emitters that ask for far more than any reserve in one update and never die.
struct FloodContent {
    const Luminumbra::TestSupport::ScopedTempFile temp{"particle-flood-", ""};
    fs::path root = temp.Path();
    fs::path particles = root / "data/common/particles";

    FloodContent() {
        fs::create_directories(particles);
        ParticlePass::EmitterData data;
        data.spawn_rate = 1.0e6f;
        data.lifetime = 1.0e4f;
        for (const char* file : {"precip_rain.json",
                                 "waterfall_spray.json",
                                 "ambient_motes.json",
                                 "fixture_sparkle.json"}) {
            WriteEmitter(particles / file, data);
        }
    }
};

ParticlePass::EffectInstance TestEffectInstance(float x) {
    ParticlePass::EffectInstance instance;
    instance.record.pos[0] = x;
    instance.record.size = 0.5f;
    instance.record.color[3] = 255u;
    return instance;
}

TEST_F(ParticleLiveTest, EffectHostInstancesReachTheDrawAndStopWithTheEffect) {
    Luminumbra::Rendering::EffectHost host;
    Luminumbra::Rendering::EffectHostFrame frame;
    frame.world_seed = 9u;
    frame.ground_warmth = 1.0f;
    const auto flat = [](float, float) {
        return 10.0f;
    };

    frame.heat_shimmer = true;
    host.update(pass, frame, flat);
    pass.update(1.0f / 30.0f);
    ASSERT_GT(host.stats().instances, 0u);
    EXPECT_EQ(pass.frame_instance_count(), host.stats().instances);
    EXPECT_GE(Mapping().records[0].pos[1], 10.0f);
    EXPECT_EQ(Mapping().records[0].rotation, -128);
    EXPECT_EQ(pass.quota_telemetry().of(ParticleCategory::Effect).live, host.stats().instances);

    frame.heat_shimmer = false;
    host.update(pass, frame, flat);
    pass.update(1.0f / 30.0f);
    EXPECT_EQ(pass.frame_instance_count(), 0u);
}

} // namespace

TEST_F(ParticleLiveTest, LiveRainSplashesOnTheGroundItReaches) {
    constexpr uint32_t kSplashType = 3u;
    const glm::vec3 camera(5.0f, 48.0f, -3.0f);
    float raised = 0.0f;
    const auto slope = [&](float x) {
        return 40.0f + raised + 0.25f * x;
    };
    const auto rain = [&](bool followed) {
        for (int frame = 0; frame < 90; ++frame) {
            pass.set_precipitation(particle_root, camera, 1.0f, 0.0f);
            if (followed) {
                pass.follow_rain_ground(camera,
                                        [&](int x, int) { return slope(static_cast<float>(x)); });
            }
            pass.update(1.0f / 60.0f);
        }
    };
    const auto splashes = [&] {
        pass.rebuild_emitter_descriptors(1u, 1u);
        std::vector<ParticlePass::LiveParticleState> found;
        for (const auto& particle : pass.live_particle_states()) {
            if (pass.emitter_descriptors().at(particle.emitter_index).type == kSplashType) {
                found.push_back(particle);
            }
        }
        EXPECT_EQ(found.size(), pass.quota_telemetry().of(ParticleCategory::Contact).live);
        return found;
    };

    rain(false);
    EXPECT_TRUE(splashes().empty());
    for (const float height : {0.0f, 3.0f}) { // Then the ground is filled in by 3 m.
        raised = height;
        rain(true);
        const auto found = splashes();
        ASSERT_GT(found.size(), 100u);
        for (const auto& splash : found) {
            // Crowns stay within a hand of the surface for their short life.
            EXPECT_NEAR(splash.pos.y, slope(splash.pos.x), 1.0f);
        }
    }

    // Clearing the pass, as a world change does, registers the splash afresh.
    pass.clear_emitters();
    rain(true);
    EXPECT_GT(splashes().size(), 100u);

    // Snow, and rain over unknown ground, never splash.
    pass.clear_emitters();
    for (int frame = 0; frame < 90; ++frame) {
        pass.set_precipitation(particle_root, camera, 1.0f, 0.0f);
        pass.follow_rain_ground(camera,
                                [](int, int) { return std::numeric_limits<float>::quiet_NaN(); });
        pass.update(1.0f / 60.0f);
    }
    EXPECT_TRUE(splashes().empty());
}

TEST(ImpactSurface, FillsWithinItsBudgetAndForgetsWhatTheCameraLeft) {
    Luminumbra::Rendering::ImpactSurface surface;
    std::size_t samples = 0;
    const auto plane = [&](int x, int z) {
        ++samples;
        return static_cast<float>(x) + 2.0f * static_cast<float>(z);
    };
    EXPECT_TRUE(std::isnan(surface.height(0.0f, 0.0f)));
    constexpr std::size_t kUpdates = surface.kSide * surface.kSide / surface.kSamplesPerUpdate;
    for (std::size_t i = 0; i < kUpdates; ++i) {
        samples = 0;
        surface.follow(glm::vec3(-7.0f, 0.0f, 9.0f), plane);
        EXPECT_EQ(samples, surface.kSamplesPerUpdate);
    }
    EXPECT_NEAR(surface.height(-20.3f, 21.7f), 23.1f, 1.0e-4f);
    EXPECT_TRUE(std::isnan(surface.height(200.0f, 9.0f)));
    // One slot per cell: the far window evicts the old one instead of aliasing it.
    for (std::size_t i = 0; i < kUpdates; ++i) {
        surface.follow(glm::vec3(505.0f, 0.0f, 9.0f), plane);
    }
    EXPECT_NEAR(surface.height(500.5f, 9.0f), 518.5f, 1.0e-3f);
    EXPECT_TRUE(std::isnan(surface.height(-7.0f, 9.0f)));
}

TEST_F(ParticleLiveTest, FloodedCategoriesStopAtTheirReserveWithAReason) {
    const FloodContent flood;
    pass.set_precipitation(flood.particles, glm::vec3(0.0f), 1.0f, 0.0f);
    ASSERT_NE(pass.add_waterfall_spray(flood.particles / "waterfall_spray.json", {}, 8.0f, 4.0f),
              ParticlePass::kInvalidEmitter);
    pass.update_ambient_motes(flood.root, glm::vec3(0.0f));
    for (int frame = 0; frame < 2; ++frame) {
        SCOPED_TRACE(frame);
        pass.update(0.1f);
        const auto& quota = pass.quota_telemetry();
        EXPECT_TRUE(quota.consistent());
        EXPECT_EQ(quota.of(ParticleCategory::Weather).live, 32768u);
        EXPECT_EQ(quota.of(ParticleCategory::Contact).live, 8192u);
        EXPECT_EQ(quota.of(ParticleCategory::Ambient).live, 4096u);
        for (const auto category :
             {ParticleCategory::Weather, ParticleCategory::Contact, ParticleCategory::Ambient}) {
            EXPECT_GT(quota.of(category).refused, 0u);
            EXPECT_EQ(quota.of(category).reason, EffectRefusalReason::EffectParticleQuotaExceeded);
        }
        EXPECT_EQ(pass.live_particle_count(), 32768u + 8192u + 4096u);
        EXPECT_EQ(pass.frame_instance_count(), pass.live_particle_count());
    }
}

TEST_F(ParticleLiveTest, AuthoredFloodNeverTakesAReservedSlot) {
    const FloodContent flood;
    ASSERT_NE(pass.add_emitter(flood.particles / "fixture_sparkle.json", glm::vec3(0.0f)),
              ParticlePass::kInvalidEmitter);
    pass.update(0.1f);
    ASSERT_EQ(pass.live_particle_count(), ParticlePass::kMaxInstances);
    // The reserves are honoured even when authored particles already fill the pool.
    pass.set_precipitation(flood.particles, glm::vec3(0.0f), 1.0f, 0.0f);
    ASSERT_NE(pass.add_waterfall_spray(flood.particles / "waterfall_spray.json", {}, 8.0f, 4.0f),
              ParticlePass::kInvalidEmitter);
    for (int frame = 0; frame < 3; ++frame) {
        SCOPED_TRACE(frame);
        pass.update(0.1f);
        const auto& quota = pass.quota_telemetry();
        EXPECT_TRUE(quota.consistent());
        EXPECT_EQ(quota.of(ParticleCategory::Weather).live, 32768u);
        EXPECT_EQ(quota.of(ParticleCategory::Contact).live, 8192u);
        EXPECT_EQ(quota.of(ParticleCategory::Authored).live, 65536u - 32768u - 8192u);
        EXPECT_EQ(pass.live_particle_count(), ParticlePass::kMaxInstances);
    }
}

TEST_F(ParticleLiveTest, EmitterCapRefusalIsCounted) {
    for (std::size_t i = 0; i < ParticlePass::kMaxEmitters; ++i) {
        ASSERT_NE(pass.add_emitter(FixtureEmitter(), glm::vec3(0.0f)),
                  ParticlePass::kInvalidEmitter);
    }
    EXPECT_EQ(pass.quota_telemetry().refused_emitters, 0u);
    EXPECT_EQ(pass.add_emitter(FixtureEmitter(), glm::vec3(0.0f)), ParticlePass::kInvalidEmitter);
    EXPECT_EQ(pass.quota_telemetry().refused_emitters, 1u);
}

TEST_F(ParticleLiveTest, EffectInstancesAreDrawnOnceAndClampedToTheirQuota) {
    // No emitter is needed, and nothing outlives the update that drew it.
    const std::array few{TestEffectInstance(1.0f), TestEffectInstance(2.0f)};
    pass.set_effect_instances(few);
    pass.update(0.1f);
    ASSERT_EQ(pass.frame_instance_count(), 2u);
    EXPECT_EQ(Mapping().records[0].pos[0], 1.0f);
    EXPECT_EQ(Mapping().records[1].pos[0], 2.0f);
    pass.update(0.1f);
    EXPECT_EQ(pass.frame_instance_count(), 0u);

    const FloodContent flood;
    pass.update_ambient_motes(flood.root, glm::vec3(0.0f));
    const std::vector many(30000u, TestEffectInstance(3.0f));
    pass.set_effect_instances(many);
    pass.update(0.1f);
    const auto& quota = pass.quota_telemetry();
    EXPECT_TRUE(quota.consistent());
    EXPECT_EQ(quota.of(ParticleCategory::Effect).accepted, 24576u - 4096u);
    EXPECT_EQ(quota.of(ParticleCategory::Effect).refused, 30000u - (24576u - 4096u));
    EXPECT_EQ(quota.of(ParticleCategory::Effect).reason,
              EffectRefusalReason::EffectParticleQuotaExceeded);
    EXPECT_EQ(pass.frame_instance_count(), 24576u);
}

// Two fixed-step runs of the shipped content agree frame by frame; another world
// seed changes a populated frame, and a deselected fall leaves no stale spray.
TEST_F(ParticleLiveTest, FixedStepFramesRepeatForAWorldSeed) {
    struct Frame {
        uint64_t descriptors = 0;
        uint64_t instances = 0;
        std::size_t count = 0;
        bool operator==(const Frame&) const = default;
    };
    constexpr int kFrames = 120;
    constexpr int kFallRemovedAt = 60;
    const auto run = [&](uint64_t world_seed) {
        ParticlePass live;
        live.init_buffers();
        live.set_world_seed(world_seed);
        EXPECT_NE(live.add_waterfall_spray(spray_file, glm::vec3(20.0f), 8.0f, 4.0f, 0),
                  ParticlePass::kInvalidEmitter);
        const std::array falls{Falls::Spray{
            .index = 0, .foot = glm::vec3(20.0f), .width = 4.0f, .drop = 8.0f, .live = 1.0f}};
        std::vector<Frame> frames;
        for (int i = 0; i < kFrames; ++i) {
            const glm::vec3 camera(static_cast<float>(i) * 0.1f, 10.0f, 0.0f);
            live.set_world_seed(world_seed); // The host repeats this every frame.
            live.update_ambient_motes(SourceRoot(), camera);
            live.set_precipitation(particle_root, camera, 0.5f, 0.0f);
            live.bind_waterfall_frame(i < kFallRemovedAt ? std::span<const Falls::Spray>(falls)
                                                         : std::span<const Falls::Spray>());
            live.rebuild_emitter_descriptors(world_seed, static_cast<uint64_t>(i));
            live.update(1.0f / 60.0f);
            const auto spray = live.quota_telemetry().of(ParticleCategory::Contact).live;
            if (i == kFallRemovedAt - 1) {
                EXPECT_GT(spray, 0u);
            } else if (i >= kFallRemovedAt) {
                EXPECT_EQ(spray, 0u) << "stale spray in frame " << i;
            }
            const auto count = live.frame_instance_count();
            frames.push_back({.descriptors = live.emitter_descriptor_hash(),
                              .instances = Luminumbra::Core::Fnv1a64(
                                  Mapping().records.data(),
                                  count * sizeof(ParticlePass::InstanceRecord),
                                  Luminumbra::Core::kFnv1a64HistoricalBasis),
                              .count = count});
        }
        live.destroy_buffers();
        return frames;
    };
    const auto first = run(1234u);
    const auto second = run(1234u);
    const auto other = run(1235u);
    ASSERT_EQ(first.size(), static_cast<std::size_t>(kFrames));
    for (std::size_t i = 0; i < first.size(); ++i) {
        ASSERT_EQ(first[i], second[i]) << "frame " << i;
    }
    ASSERT_GT(first.back().count, 0u);
    EXPECT_EQ(first.back().count, other.back().count);
    EXPECT_NE(first.back().instances, other.back().instances);
    EXPECT_NE(first.back().descriptors, other.back().descriptors);
}

namespace {

using Luminumbra::Rendering::EffectAnchor;
using Luminumbra::Rendering::EffectAnchorSet;
using Luminumbra::Rendering::EffectSource;

// Synthetic parents allow deliberate floods without a world or a camera.
EffectAnchor FixtureAnchor(EffectSource source, uint64_t parent, float x) {
    EffectAnchor anchor;
    anchor.source = source;
    anchor.parent = parent;
    anchor.emitter = "fixture_sparkle.json";
    anchor.position.x = x;
    return anchor;
}

} // namespace

TEST_F(ParticleLiveTest, EveryBiomeHasItsOwnShareOfTheAmbientQuota) {
    const FloodContent flood;
    std::vector<EffectAnchor> anchors;
    for (uint64_t biome = 0; biome < 7; ++biome) {
        anchors.push_back(FixtureAnchor(EffectSource::Biome, biome, 0.0f));
        anchors.back().index = 0;
        anchors.push_back(anchors.back()); // two places in the same biome
        anchors.back().index = 1;
    }
    const auto& quota = pass.quota_telemetry();
    const auto& ambient = quota.of(ParticleCategory::Ambient);

    // A flooded biome stops at its share and the next one still gets its own.
    pass.bind_effect_anchors(flood.particles, std::span(anchors).first(4));
    pass.update(0.1f);
    EXPECT_EQ(quota.ambient_live[0], 4096u);
    EXPECT_EQ(quota.ambient_live[1], 4096u);
    EXPECT_EQ(ambient.live, 8192u);
    EXPECT_EQ(ambient.reason, EffectRefusalReason::EffectParticleQuotaExceeded);
    EXPECT_TRUE(quota.consistent());

    // Six full biomes use up the total; the seventh gets nothing.
    pass.bind_effect_anchors(flood.particles, anchors);
    pass.update(0.1f);
    EXPECT_EQ(ambient.live, 24576u);
    EXPECT_EQ(quota.ambient_live[5], 4096u);
    EXPECT_EQ(quota.ambient_live[6], 0u);

    // Retired places give their share back.
    pass.bind_effect_anchors(flood.particles, {});
    EXPECT_EQ(ambient.live, 0u);
    EXPECT_EQ(std::ranges::count(quota.ambient_live, 0u), std::ssize(quota.ambient_live));

    // A landmark can stand in any biome, so its particles count against each.
    const std::array lit{FixtureAnchor(EffectSource::Landmark, 1u, 0.0f), anchors.front()};
    pass.bind_effect_anchors(flood.particles, lit);
    pass.update(0.1f);
    EXPECT_EQ(ambient.live, 4096u);
}

TEST_F(ParticleLiveTest, BiomeMotesAreLitDustAndLandmarkMotesGlow) {
    // A record rotation of -128 selects the lit dust path in the shader.
    const auto dust_records = [&](EffectSource source, const char* file) {
        EffectAnchor anchor = FixtureAnchor(source, 3u, 0.0f);
        anchor.emitter = file;
        for (int i = 0; i < 60; ++i) {
            pass.bind_effect_anchors(particle_root, std::span(&anchor, 1));
            pass.update(1.0f / 30.0f);
        }
        const auto count = static_cast<std::ptrdiff_t>(pass.frame_instance_count());
        EXPECT_GT(count, 0) << file;
        const auto* records = &Mapping().records[0];
        const auto dust = std::count_if(
            records, records + count, [](const auto& record) { return record.rotation == -128; });
        return std::pair(dust, count);
    };
    for (const char* file : {"biome_dust.json", "biome_pollen.json", "biome_frost.json"}) {
        const auto [dust, count] = dust_records(EffectSource::Biome, file);
        EXPECT_EQ(dust, count) << file;
    }
    for (const auto source : {EffectSource::CaveDressing, EffectSource::Wildlife}) {
        const auto [dust, count] = dust_records(source, "ground_dust.json");
        EXPECT_EQ(dust, count);
        pass.bind_effect_anchors(particle_root, {});
        EXPECT_EQ(pass.live_particle_count(), 0u);
    }
    EXPECT_EQ(dust_records(EffectSource::Landmark, "landmark_motes.json").first, 0);
}

TEST_F(ParticleLiveTest, AnchorsEmitWhereTheirParentIsAndRetireWithIt) {
    std::array anchors{FixtureAnchor(EffectSource::CaveDressing, 1u, 0.0f),
                       FixtureAnchor(EffectSource::Wildlife, 2u, 100.0f)};
    const auto run = [&](std::span<const EffectAnchor> bound) {
        for (int i = 0; i < 30; ++i) {
            pass.bind_effect_anchors(particle_root, bound);
            pass.update(1.0f / 30.0f);
        }
    };
    const auto count_near = [&](float x) {
        const auto live = pass.live_particle_states();
        return std::ranges::count_if(live,
                                     [&](const auto& p) { return std::abs(p.pos.x - x) < 10.0f; });
    };
    run(anchors);
    EXPECT_EQ(pass.anchor_stats().bound, 2u);
    EXPECT_GT(count_near(0.0f), 50);
    EXPECT_GT(count_near(100.0f), 50);
    EXPECT_EQ(pass.quota_telemetry().of(ParticleCategory::Ambient).live,
              pass.live_particle_count());

    // A moving parent takes its new particles along.
    anchors[1].position.x = 200.0f;
    run(anchors);
    EXPECT_GT(count_near(200.0f), 50);

    // A lost parent leaves nothing behind, and the other one is undisturbed.
    pass.bind_effect_anchors(particle_root, std::span(anchors).first(1));
    EXPECT_EQ(pass.anchor_stats().retired, 1u);
    EXPECT_EQ(count_near(100.0f) + count_near(200.0f), 0);
    EXPECT_GT(count_near(0.0f), 50);

    // The world is cleared: the same anchor registers afresh.
    pass.clear_emitters();
    EXPECT_EQ(pass.live_particle_count(), 0u);
    run(std::span(anchors).first(1));
    EXPECT_GT(count_near(0.0f), 50);
}

TEST_F(ParticleLiveTest, ManyAnchorsRetiringTogetherLeaveTheOthersUntouched) {
    constexpr std::size_t kWalkers = 24;
    std::vector<EffectAnchor> everyone{FixtureAnchor(EffectSource::CaveDressing, 1000u, 0.0f)};
    for (std::size_t i = 0; i < kWalkers; ++i) {
        everyone.push_back(
            FixtureAnchor(EffectSource::Wildlife, i, 200.0f + static_cast<float>(i) * 50.0f));
    }
    for (int i = 0; i < 30; ++i) {
        pass.bind_effect_anchors(particle_root, everyone);
        pass.update(1.0f / 30.0f);
    }
    const auto count_near = [&](float x) {
        const auto live = pass.live_particle_states();
        return std::ranges::count_if(live,
                                     [&](const auto& p) { return std::abs(p.pos.x - x) < 10.0f; });
    };
    ASSERT_EQ(pass.anchor_stats().bound, everyone.size());
    const auto kept = count_near(0.0f);
    ASSERT_GT(kept, 50);
    for (std::size_t i = 0; i < kWalkers; ++i) {
        ASSERT_GT(count_near(200.0f + static_cast<float>(i) * 50.0f), 0) << i;
    }

    // Every walker stops in the same frame.
    pass.bind_effect_anchors(particle_root, std::span(everyone).first(1));
    EXPECT_EQ(pass.anchor_stats().retired, kWalkers);
    EXPECT_EQ(pass.anchor_stats().bound, 1u);
    for (std::size_t i = 0; i < kWalkers; ++i) {
        EXPECT_EQ(count_near(200.0f + static_cast<float>(i) * 50.0f), 0) << i;
    }
    EXPECT_EQ(count_near(0.0f), kept);
    EXPECT_EQ(pass.live_particle_count(), static_cast<std::size_t>(kept));
    EXPECT_EQ(pass.frame_instance_count(), 0u);
    EXPECT_EQ(pass.quota_telemetry().of(ParticleCategory::Ambient).live,
              pass.live_particle_count());
    EXPECT_TRUE(pass.quota_telemetry().consistent());
}

TEST_F(ParticleLiveTest, AnchorOverflowKeepsTheMostImportantAndReusesEmitters) {
    constexpr std::size_t kRoom = ParticlePass::kMaxPlaceEmitters;
    std::vector<EffectAnchor> ranked;
    for (std::size_t i = 0; i < kRoom + 6; ++i) {
        ranked.push_back(FixtureAnchor(EffectSource::Landmark, i, static_cast<float>(i) * 50.0f));
    }
    pass.bind_effect_anchors(particle_root, ranked);
    EXPECT_EQ(pass.anchor_stats().bound, kRoom);
    EXPECT_EQ(pass.anchor_stats().refused_budget, 6u);
    pass.update(1.0f / 30.0f);
    ASSERT_GT(pass.live_particle_count(), 0u);
    for (const auto& particle : pass.live_particle_states()) {
        EXPECT_LT(particle.pos.x, static_cast<float>(kRoom) * 50.0f - 25.0f);
    }

    // Live waterfall spray outranks every anchor.
    ASSERT_NE(pass.add_waterfall_spray(spray_file, glm::vec3(0.0f), 8.0f, 4.0f, 0),
              ParticlePass::kInvalidEmitter);
    const std::array falls{Falls::Spray{
        .index = 0, .foot = glm::vec3(0.0f), .width = 4.0f, .drop = 8.0f, .live = 1.0f}};
    pass.bind_waterfall_frame(falls);
    pass.bind_effect_anchors(particle_root, ranked);
    EXPECT_EQ(pass.anchor_stats().bound, kRoom - 1);
    EXPECT_EQ(pass.anchor_stats().refused_budget, 7u);

    // A stream of new parents never exhausts the emitter pool.
    for (uint64_t i = 0; i < 1000; ++i) {
        const std::array one{FixtureAnchor(EffectSource::Wildlife, i, 0.0f)};
        pass.bind_effect_anchors(particle_root, one);
        ASSERT_EQ(pass.anchor_stats().bound, 1u) << i;
    }
    EXPECT_EQ(pass.quota_telemetry().refused_emitters, 0u);
}

TEST_F(ParticleLiveTest, AnchorWithoutAReadableEmitterIsRefusedAndOthersStillBind) {
    std::array anchors{FixtureAnchor(EffectSource::Landmark, 1u, 0.0f),
                       FixtureAnchor(EffectSource::Landmark, 2u, 0.0f)};
    anchors[0].emitter = "missing.json";
    for (int i = 0; i < 3; ++i) {
        pass.bind_effect_anchors(particle_root, anchors);
        EXPECT_EQ(pass.anchor_stats().bound, 1u);
        EXPECT_EQ(pass.anchor_stats().refused_file, 1u);
    }
}

TEST_F(ParticleLiveTest, AnchorTintMultipliesTheAuthoredColour) {
    const auto colour = [&](const glm::vec3& tint) {
        pass.clear_emitters();
        std::array anchors{FixtureAnchor(EffectSource::Landmark, 1u, 0.0f)};
        anchors[0].tint = tint;
        for (int i = 0; i < 30; ++i) {
            pass.bind_effect_anchors(particle_root, anchors);
            pass.update(1.0f / 30.0f);
        }
        glm::vec3 sum(0.0f);
        for (std::size_t i = 0; i < pass.frame_instance_count(); ++i) {
            const auto& c = Mapping().records[i].color;
            sum += glm::vec3(c[0], c[1], c[2]);
        }
        return sum;
    };
    const glm::vec3 plain = colour(glm::vec3(1.0f));
    const glm::vec3 red = colour(glm::vec3(1.0f, 0.5f, 0.0f));
    ASSERT_GT(plain.b, 0.0f);
    EXPECT_EQ(red.r, plain.r);
    EXPECT_NEAR(red.g / plain.g, 0.5f, 0.02f);
    EXPECT_EQ(red.b, 0.0f);
}

// Every effect that exists, driven as the game drives it: two runs agree frame
// by frame and another seed differs.
TEST_F(ParticleLiveTest, FullCatalogueRepeatsFrameByFrame) {
    struct Frame {
        uint64_t descriptors = 0;
        uint64_t instances = 0;
        std::size_t count = 0;
        bool operator==(const Frame&) const = default;
    };
    constexpr int kFrames = 150;
    constexpr int kSnowFrom = 90;
    constexpr auto kCategories = static_cast<std::size_t>(ParticleCategory::Count);
    std::array<std::size_t, kCategories> peak{};
    const auto run = [&](uint64_t world_seed) {
        ParticlePass live;
        live.init_buffers();
        Luminumbra::Rendering::EffectHost host;
        EffectAnchorSet anchors;
        EXPECT_NE(live.add_waterfall_spray(spray_file, glm::vec3(20.0f), 8.0f, 4.0f, 0),
                  ParticlePass::kInvalidEmitter);
        const std::array falls{Falls::Spray{
            .index = 0, .foot = glm::vec3(20.0f), .width = 4.0f, .drop = 8.0f, .live = 1.0f}};
        std::vector<Frame> frames;
        for (int i = 0; i < kFrames; ++i) {
            const glm::vec3 camera(static_cast<float>(i) * 0.1f, 12.0f, 0.0f);
            const bool rain = i < kSnowFrom;
            live.update_ambient_motes(SourceRoot(), camera);
            live.set_precipitation(particle_root, camera, rain ? 1.0f : 0.0f, rain ? 0.0f : 1.0f);
            Luminumbra::Rendering::EffectHostFrame frame;
            frame.heat_shimmer = true;
            frame.world_seed = world_seed;
            frame.time_s = i / 30.0;
            frame.camera = camera;
            frame.ground_warmth = 1.0f;
            host.update(live, frame, [](float x, float) { return 10.0f + 0.1f * x; });
            live.follow_rain_ground(
                camera, [](int x, int) { return 10.0f + 0.1f * static_cast<float>(x); });
            constexpr std::array kPlaces{
                std::pair{EffectSource::Landmark, "landmark_motes.json"},
                std::pair{EffectSource::CaveDressing, "landmark_motes.json"},
                std::pair{EffectSource::Wildlife, "ground_dust.json"},
                std::pair{EffectSource::Biome, "biome_pollen.json"},
                std::pair{EffectSource::Biome, "biome_dust.json"},
                std::pair{EffectSource::Biome, "biome_frost.json"}};
            for (uint64_t n = 0; n < kPlaces.size(); ++n) {
                if (kPlaces.at(n).first == EffectSource::Wildlife && i > 100) {
                    continue; // It leaves during the run.
                }
                auto anchor = FixtureAnchor(kPlaces.at(n).first, n, static_cast<float>(n) * 3.0f);
                anchor.emitter = kPlaces.at(n).second;
                anchors.offer(anchor);
            }
            live.bind_effect_anchors(particle_root, anchors.select(camera));
            live.bind_waterfall_frame(falls);
            live.rebuild_emitter_descriptors(world_seed, static_cast<uint64_t>(i));
            live.update(1.0f / 30.0f);
            for (std::size_t c = 0; c < kCategories; ++c) {
                peak.at(c) = std::max<std::size_t>(
                    peak.at(c), live.quota_telemetry().of(static_cast<ParticleCategory>(c)).live);
            }
            const auto count = live.frame_instance_count();
            frames.push_back({.descriptors = live.emitter_descriptor_hash(),
                              .instances = Luminumbra::Core::Fnv1a64(
                                  Mapping().records.data(),
                                  count * sizeof(ParticlePass::InstanceRecord),
                                  Luminumbra::Core::kFnv1a64HistoricalBasis),
                              .count = count});
        }
        live.destroy_buffers();
        return frames;
    };
    const auto first = run(1234u);
    const auto second = run(1234u);
    const auto other = run(1235u);
    for (std::size_t i = 0; i < first.size(); ++i) {
        ASSERT_EQ(first[i], second[i]) << "frame " << i;
    }
    EXPECT_NE(first.back().instances, other.back().instances);
    EXPECT_NE(first.back().descriptors, other.back().descriptors);
    for (const auto category : {ParticleCategory::Weather,
                                ParticleCategory::Contact,
                                ParticleCategory::Ambient,
                                ParticleCategory::Effect}) {
        EXPECT_GT(peak.at(static_cast<std::size_t>(category)), 0u) << static_cast<int>(category);
    }
}
