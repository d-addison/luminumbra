// Destructible props: fracture contract loader, staged break simulation, support
// propagation, deterministic debris, terrain-carve hook, persistence and replication.
// Everything runs headless against the synthetic wall fixture generated at build time
// (test/fixtures/fracture/make_fracture_fixture.py).

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include <entt/entt.hpp>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "../support/GameSessionTestWorld.h"
#include "authoring/PrefabDigest.h"
#include "components/DestructionComponents.h"
#include "core/JobSystem.h"
#include "destruction/FractureSet.h"
#include "net/ReplicationEndpoint.h"
#include "persistence/DestructionPersistence.h"
#include "persistence/WorldSaveService.h"
#include "systems/DestructionSystem.h"

namespace {

using Json = nlohmann::json;
namespace Comp = Luminumbra::Components;
namespace Dest = Luminumbra::Destruction;
namespace Sys = Luminumbra::Systems;
namespace Pers = Luminumbra::Persistence;

std::string read_text(const std::string& name) {
    std::ifstream in(std::string(FRACTURE_FIXTURE_DIR) + "/" + name, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

std::vector<std::uint8_t> read_glb() {
    const std::string text = read_text("synthetic_wall.glb");
    return std::vector<std::uint8_t>(text.begin(), text.end());
}

Dest::FractureLoadResult load_with(const Json& sidecar, const std::vector<std::uint8_t>& glb) {
    return Dest::load_fracture_set(sidecar.dump(), glb);
}

Json fixture_sidecar() {
    return Json::parse(read_text("synthetic_wall.fracture.json"));
}

std::shared_ptr<const Dest::FractureSet> fixture_set() {
    const auto result =
        Dest::load_fracture_set(read_text("synthetic_wall.fracture.json"), read_glb());
    EXPECT_TRUE(result.ok());
    return result.set;
}

bool has_error(const Dest::FractureLoadResult& result, const std::string& rule) {
    return std::find(result.errors.begin(), result.errors.end(), rule) != result.errors.end();
}

// Fragment indices follow sorted ids: r0c0 r0c1 r0c2 r1c0 r1c1 r1c2.
constexpr std::uint32_t kR1C0 = 3;
constexpr std::uint32_t kR1C1 = 4;
constexpr std::uint32_t kR1C2 = 5;

struct Scene {
    entt::registry registry;
    Sys::DestructionSystem system;
    std::shared_ptr<const Dest::FractureSet> set;
    std::uint32_t tick = 0;

    Scene()
        : set(fixture_set()) {
        system.register_fracture(set);
    }

    explicit Scene(std::shared_ptr<const Dest::FractureSet> custom)
        : set(std::move(custom)) {
        system.register_fracture(set);
    }

    entt::entity add_spec(const Sys::DestructibleSpec& spec) {
        const auto entity = registry.create();
        auto& component = registry.emplace<Comp::DestructibleComponent>(entity);
        EXPECT_TRUE(Sys::initialise_destructible(component, *set, spec));
        return entity;
    }

    entt::entity add(std::uint64_t id, std::int32_t x_mm = 0, std::int32_t z_mm = 0) {
        Sys::DestructibleSpec spec;
        spec.stable_id = id;
        spec.origin_mm[0] = x_mm;
        spec.origin_mm[2] = z_mm;
        const auto entity = registry.create();
        auto& component = registry.emplace<Comp::DestructibleComponent>(entity);
        EXPECT_TRUE(Sys::initialise_destructible(component, *set, spec));
        return entity;
    }

    Comp::DestructibleComponent& get(entt::entity entity) {
        return registry.get<Comp::DestructibleComponent>(entity);
    }

    void step(std::uint32_t count = 1) {
        for (std::uint32_t i = 0; i < count; ++i) {
            system.tick(registry, ++tick);
        }
    }

    void hit(std::uint64_t id,
             std::int32_t amount,
             std::int32_t x_mm,
             std::int32_t y_mm,
             std::int32_t z_mm = 0,
             std::int32_t origin_x_mm = 0,
             std::int32_t origin_z_mm = 0) {
        Sys::DamageRequest request;
        request.stable_id = id;
        request.amount = amount;
        request.hit_mm[0] = origin_x_mm + x_mm;
        request.hit_mm[1] = y_mm;
        request.hit_mm[2] = origin_z_mm + z_mm;
        request.dir_milli[0] = 0;
        request.dir_milli[1] = 0;
        request.dir_milli[2] = -1000;
        system.queue_damage(request);
    }

    // Steps until the object settles or `limit` ticks pass; returns ticks used.
    std::uint32_t run_until_settled(entt::entity entity, std::uint32_t limit = 900) {
        std::uint32_t used = 0;
        while (used < limit &&
               get(entity).stage != static_cast<std::uint8_t>(Comp::DestructionStage::Settled)) {
            step();
            ++used;
        }
        return used;
    }

    std::size_t count_events(Sys::DestructionEventType type) const {
        return static_cast<std::size_t>(
            std::count_if(system.events().begin(), system.events().end(), [type](const auto& e) {
                return e.type == type;
            }));
    }
};

std::size_t count_state(const Comp::DestructibleComponent& c, Comp::FragmentState state) {
    std::size_t n = 0;
    for (std::size_t i = 0; i < Comp::kMaxFracturePieces; ++i) {
        n += c.fragments[i].state == static_cast<std::uint8_t>(state) ? 1u : 0u;
    }
    return n;
}

// ---------------------------------------------------------------- contract loader

TEST(FractureContract, LoadsTheSyntheticWall) {
    const auto result =
        Dest::load_fracture_set(read_text("synthetic_wall.fracture.json"), read_glb());
    ASSERT_TRUE(result.ok()) << (result.errors.empty() ? "" : result.errors.front());
    ASSERT_EQ(result.set->fragments.size(), 6u);
    EXPECT_EQ(result.set->fragments[0].id, "r0c0");
    EXPECT_TRUE(result.set->fragments[0].grounded);
    EXPECT_EQ(result.set->fragments[kR1C0].stage, Dest::FragmentStageClass::Crack);
    EXPECT_EQ(result.set->fragments[kR1C1].stage, Dest::FragmentStageClass::Break);
    EXPECT_EQ(result.set->carve.size(), 1u);
    EXPECT_EQ(result.set->carve[0].radius_mm, 600);
    EXPECT_EQ(result.set->link_strength(0, 1), 200u);
    EXPECT_EQ(result.set->link_strength(0, 5), 0u);

    const auto again =
        Dest::load_fracture_set(read_text("synthetic_wall.fracture.json"), read_glb());
    ASSERT_TRUE(again.ok());
    EXPECT_EQ(again.set->digest, result.set->digest);
    EXPECT_NE(result.set->digest, 0u);
}

TEST(FractureContract, DigestChangesWithSimulationRelevantEdits) {
    const auto base = fixture_set();
    Json sidecar = fixture_sidecar();
    sidecar["links"][0]["strength"] = 201;
    const auto changed = load_with(sidecar, read_glb());
    ASSERT_TRUE(changed.ok());
    EXPECT_NE(changed.set->digest, base->digest);
}

TEST(FractureContract, RefusesBadSidecars) {
    const auto glb = read_glb();

    {
        const auto result = Dest::load_fracture_set("{not json", glb);
        EXPECT_FALSE(result.ok());
        EXPECT_TRUE(has_error(result, "sidecar.json"));
    }
    {
        Json s = fixture_sidecar();
        s["schema"] = "luminumbra.fracture.v2";
        EXPECT_TRUE(has_error(load_with(s, glb), "sidecar.schema"));
    }
    {
        Json s = fixture_sidecar();
        s["surprise"] = 1;
        EXPECT_TRUE(has_error(load_with(s, glb), "sidecar.unknown_key"));
    }
    {
        Json s = fixture_sidecar();
        s["glb_sha256"] = std::string(64, '0');
        const auto result = load_with(s, glb);
        EXPECT_FALSE(result.ok());
        EXPECT_EQ(result.set, nullptr);
    }
    {
        Json s = fixture_sidecar();
        for (auto& f : s["fragments"]) {
            f["grounded"] = false;
        }
        EXPECT_TRUE(has_error(load_with(s, glb), "fracture.no_grounded"));
    }
    {
        Json s = fixture_sidecar();
        s["fragments"][0]["id"] = "Bad Id";
        EXPECT_TRUE(has_error(load_with(s, glb), "fracture.fragment_id"));
    }
    {
        Json s = fixture_sidecar();
        s["links"][0]["a"] = "nowhere";
        EXPECT_TRUE(has_error(load_with(s, glb), "fracture.link_endpoint"));
    }
    {
        Json s = fixture_sidecar();
        s["fragments"][0]["collider"]["half_extents"] = Json::array({0.0, 0.25, 0.1});
        EXPECT_TRUE(has_error(load_with(s, glb), "fracture.collider"));
    }
    {
        Json s = fixture_sidecar();
        Json extra = s["fragments"][5];
        extra["id"] = "zz_extra_without_a_node";
        s["fragments"].push_back(extra);
        EXPECT_FALSE(load_with(s, glb).ok());
    }
    {
        Json s = fixture_sidecar();
        Json big = Json::array();
        for (int i = 0; i < static_cast<int>(Comp::kMaxFracturePieces) + 1; ++i) {
            Json f = s["fragments"][0];
            char id[16];
            std::snprintf(id, sizeof(id), "p%03d", i);
            f["id"] = id;
            big.push_back(f);
        }
        s["fragments"] = big;
        EXPECT_TRUE(has_error(load_with(s, glb), "fracture.too_many_fragments"));
    }
}

TEST(FractureContract, RefusesBadGlb) {
    EXPECT_FALSE(Dest::load_fracture_set(read_text("synthetic_wall.fracture.json"), {}).ok());
    std::vector<std::uint8_t> junk(64, 0x41);
    EXPECT_FALSE(Dest::load_fracture_set(read_text("synthetic_wall.fracture.json"), junk).ok());
    auto truncated = read_glb();
    truncated.resize(truncated.size() / 2);
    EXPECT_FALSE(
        Dest::load_fracture_set(read_text("synthetic_wall.fracture.json"), truncated).ok());
}

// ---------------------------------------------------------------- opt-in gating

TEST(DestructionGating, ZeroInstancesDoNoWorkAndKeepHashes) {
    Scene scene;
    EXPECT_EQ(scene.system.state_hash(scene.registry, 0x1234ABCDull), 0x1234ABCDull);
    scene.hit(1, 500, 0, 750);
    scene.step(30);
    EXPECT_EQ(scene.system.state_hash(scene.registry, 0x1234ABCDull), 0x1234ABCDull);
    EXPECT_TRUE(scene.system.events().empty());
    const auto stats = scene.system.stats(scene.registry);
    EXPECT_EQ(stats.objects, 0u);
    EXPECT_FALSE(stats.debris_world_created);
}

TEST(DestructionGating, IntactObjectsNeverCreateTheWorld) {
    Scene scene;
    scene.add(1);
    scene.step(30);
    EXPECT_FALSE(scene.system.stats(scene.registry).debris_world_created);
    EXPECT_NE(scene.system.state_hash(scene.registry, 7), 7u);
}

// ---------------------------------------------------------------- break model

TEST(DestructionBreak, BelowCrackThresholdNothingHappens) {
    Scene scene;
    const auto entity = scene.add(1);
    const auto before = Sys::destructible_hash(scene.get(entity));
    scene.hit(1, 99, -600, 750);
    scene.step(5);
    EXPECT_EQ(scene.get(entity).stage, static_cast<std::uint8_t>(Comp::DestructionStage::Intact));
    EXPECT_EQ(scene.get(entity).damage, 99);
    EXPECT_TRUE(scene.system.events().empty());
    EXPECT_NE(Sys::destructible_hash(scene.get(entity)), before);
    EXPECT_FALSE(scene.system.stats(scene.registry).debris_world_created);
}

TEST(DestructionBreak, NonPositiveDamageIsIgnored) {
    Scene scene;
    const auto entity = scene.add(1);
    scene.hit(1, 0, 0, 750);
    scene.hit(1, -50, 0, 750);
    scene.step(2);
    EXPECT_EQ(scene.get(entity).damage, 0);
}

TEST(DestructionBreak, CrackReleasesOnlyCrackStageChips) {
    Scene scene;
    const auto entity = scene.add(1);
    scene.hit(1, 100, -600, 750);
    scene.step(1);
    const auto& c = scene.get(entity);
    EXPECT_EQ(c.stage, static_cast<std::uint8_t>(Comp::DestructionStage::Cracked));
    EXPECT_NE(c.fragments[kR1C0].state, static_cast<std::uint8_t>(Comp::FragmentState::Attached));
    EXPECT_EQ(c.fragments[kR1C1].state, static_cast<std::uint8_t>(Comp::FragmentState::Attached));
    for (std::uint32_t i = 0; i < 3; ++i) {
        EXPECT_EQ(c.fragments[i].state, static_cast<std::uint8_t>(Comp::FragmentState::Attached))
            << i;
    }
    EXPECT_EQ(scene.count_events(Sys::DestructionEventType::Cracked), 1u);
    EXPECT_EQ(scene.count_events(Sys::DestructionEventType::Broken), 0u);

    scene.step(120);
    EXPECT_EQ(scene.get(entity).stage, static_cast<std::uint8_t>(Comp::DestructionStage::Cracked));
    EXPECT_GE(count_state(scene.get(entity), Comp::FragmentState::Rubble), 1u);
}

TEST(DestructionBreak, BreakCascadesThroughSupportAndSettles) {
    Scene scene;
    const auto entity = scene.add(1);
    scene.hit(1, 100, -600, 750);
    scene.step(2);
    scene.hit(1, 100, 0, 750);
    scene.step(1);
    EXPECT_EQ(scene.get(entity).stage, static_cast<std::uint8_t>(Comp::DestructionStage::Broken));
    EXPECT_EQ(scene.get(entity).break_tick, scene.tick);

    const std::uint32_t used = scene.run_until_settled(entity);
    ASSERT_LT(used, 900u) << "wall never settled";
    const auto& c = scene.get(entity);
    EXPECT_EQ(c.stage, static_cast<std::uint8_t>(Comp::DestructionStage::Settled));
    // The grounded course stays standing; every upper piece ends as rubble or culled.
    for (std::uint32_t i = 0; i < 3; ++i) {
        EXPECT_EQ(c.fragments[i].state, static_cast<std::uint8_t>(Comp::FragmentState::Attached))
            << i;
    }
    for (std::uint32_t i = kR1C0; i <= kR1C2; ++i) {
        const auto state = c.fragments[i].state;
        EXPECT_TRUE(state == static_cast<std::uint8_t>(Comp::FragmentState::Rubble) ||
                    state == static_cast<std::uint8_t>(Comp::FragmentState::Culled))
            << i;
    }
    EXPECT_EQ(scene.count_events(Sys::DestructionEventType::ObjectSettled), 1u);
}

// The chain r0c0 - r1c0 - r1c1 - r1c2 hangs from a single grounded piece. A hit on the
// r1c0/r1c1 link cuts only that link (nothing is inside the cut radius), so r1c1 and r1c2
// lose support purely through propagation, one release wave per hop.
TEST(DestructionBreak, SupportLossReleasesDownstreamPiecesInHopWaves) {
    Json sidecar = fixture_sidecar();
    Json kept = Json::array();
    for (const auto& link : sidecar["links"]) {
        const std::string a = link["a"];
        const std::string b = link["b"];
        if ((a == "r0c1" && b == "r1c1") || (a == "r0c2" && b == "r1c2")) {
            continue;
        }
        kept.push_back(link);
    }
    sidecar["links"] = kept;
    const auto loaded = load_with(sidecar, read_glb());
    ASSERT_TRUE(loaded.ok());

    Scene scene(loaded.set);
    Sys::DestructibleSpec spec;
    spec.stable_id = 1;
    spec.cut_radius_mm = 100;
    const auto entity = scene.add_spec(spec);
    scene.hit(1, 500, -300, 750);
    scene.step(1);

    const auto& c = scene.get(entity);
    const auto pending = static_cast<std::uint8_t>(Comp::FragmentState::Pending);
    EXPECT_EQ(c.fragments[kR1C0].state, static_cast<std::uint8_t>(Comp::FragmentState::Attached));
    // The first wave is released on the same tick; the second waits one wave interval.
    EXPECT_EQ(c.fragments[kR1C1].state, static_cast<std::uint8_t>(Comp::FragmentState::Free));
    EXPECT_EQ(c.fragments[kR1C1].release_tick, scene.tick);
    ASSERT_EQ(c.fragments[kR1C2].state, pending);
    EXPECT_EQ(c.fragments[kR1C2].release_tick, scene.tick + Comp::kReleaseWaveTicks);
    scene.step(Comp::kReleaseWaveTicks);
    EXPECT_EQ(scene.get(entity).fragments[kR1C2].state,
              static_cast<std::uint8_t>(Comp::FragmentState::Free));
    for (std::uint32_t i = 0; i < 3; ++i) {
        EXPECT_EQ(c.fragments[i].state, static_cast<std::uint8_t>(Comp::FragmentState::Attached))
            << i;
    }
    EXPECT_EQ(scene.count_events(Sys::DestructionEventType::SupportLost), 2u);
}

TEST(DestructionBreak, SingleBigHitCracksThenBreaksInOneTick) {
    Scene scene;
    const auto entity = scene.add(1);
    scene.hit(1, 500, 0, 750);
    scene.step(1);
    EXPECT_EQ(scene.get(entity).stage, static_cast<std::uint8_t>(Comp::DestructionStage::Broken));
    EXPECT_EQ(scene.count_events(Sys::DestructionEventType::Cracked), 1u);
    EXPECT_EQ(scene.count_events(Sys::DestructionEventType::Broken), 1u);
}

TEST(DestructionBreak, EventsArriveInTheStagedOrder) {
    Scene scene;
    const auto entity = scene.add(1);
    scene.hit(1, 500, 0, 750);
    scene.run_until_settled(entity);
    ASSERT_EQ(scene.get(entity).stage, static_cast<std::uint8_t>(Comp::DestructionStage::Settled));

    auto first_of = [&](Sys::DestructionEventType type, std::size_t from = 0) -> std::size_t {
        const auto& events = scene.system.events();
        for (std::size_t i = from; i < events.size(); ++i) {
            if (events[i].type == type) {
                return i;
            }
        }
        return events.size();
    };
    const auto n = scene.system.events().size();
    const auto cracked = first_of(Sys::DestructionEventType::Cracked);
    const auto broken = first_of(Sys::DestructionEventType::Broken);
    // The crack sheds its chips (support lost) before the break; the break's own
    // cascade comes after the Broken event.
    const auto chip_lost = first_of(Sys::DestructionEventType::SupportLost);
    const auto lost = first_of(Sys::DestructionEventType::SupportLost, broken);
    const auto released = first_of(Sys::DestructionEventType::FragmentReleased, lost);
    const auto settled = first_of(Sys::DestructionEventType::FragmentSettled, released);
    const auto done = first_of(Sys::DestructionEventType::ObjectSettled);
    ASSERT_LT(done, n);
    EXPECT_LT(cracked, chip_lost);
    EXPECT_LT(cracked, broken);
    EXPECT_LT(broken, lost);
    ASSERT_LT(lost, n);
    EXPECT_LT(lost, released);
    EXPECT_LT(released, settled);
    EXPECT_LT(settled, done);
    // Ticks never run backwards.
    std::uint32_t last = 0;
    for (const auto& e : scene.system.events()) {
        EXPECT_GE(e.tick, last);
        last = e.tick;
    }
}

TEST(DestructionBreak, DamageAfterSettledIsIgnored) {
    Scene scene;
    const auto entity = scene.add(1);
    scene.hit(1, 500, 0, 750);
    scene.run_until_settled(entity);
    const auto h = Sys::destructible_hash(scene.get(entity));
    scene.hit(1, 900, 0, 750);
    scene.step(3);
    EXPECT_EQ(Sys::destructible_hash(scene.get(entity)), h);
}

TEST(DestructionBreak, DamageToUnknownObjectIsDropped) {
    Scene scene;
    const auto entity = scene.add(1);
    scene.hit(99, 500, 0, 750);
    scene.step(2);
    EXPECT_EQ(scene.get(entity).damage, 0);
}

// ---------------------------------------------------------------- determinism

std::vector<std::uint64_t> hash_trace(std::uint32_t ticks) {
    Scene scene;
    scene.add(2, 5000, 0);
    scene.add(1);
    std::vector<std::uint64_t> trace;
    for (std::uint32_t t = 0; t < ticks; ++t) {
        if (t == 3) {
            scene.hit(1, 120, -600, 750);
        }
        if (t == 20) {
            scene.hit(1, 200, 0, 750);
            scene.hit(2, 400, 5000, 750);
        }
        scene.step();
        trace.push_back(scene.system.state_hash(scene.registry, 0xC0FFEEull));
    }
    return trace;
}

TEST(DestructionDeterminism, ReplayProducesTheSameHashEveryTick) {
    const auto a = hash_trace(260);
    const auto b = hash_trace(260);
    ASSERT_EQ(a.size(), b.size());
    EXPECT_EQ(a, b);
    // The trace actually moves: spawn and settle change the state.
    EXPECT_NE(a.front(), a.back());
    EXPECT_NE(a[40], a[41]);
}

TEST(DestructionDeterminism, ObjectOrderDoesNotMatter) {
    Scene forward;
    forward.add(1);
    forward.add(2, 5000, 0);
    Scene reverse;
    reverse.add(2, 5000, 0);
    reverse.add(1);
    for (Scene* scene : {&forward, &reverse}) {
        scene->hit(2, 400, 5000, 750);
        scene->hit(1, 400, 0, 750);
        scene->step(150);
    }
    EXPECT_EQ(forward.system.state_hash(forward.registry, 1),
              reverse.system.state_hash(reverse.registry, 1));
}

// Restore one wall block in flight with no spin. The rest of the source wall
// stands four metres away so the only support under the block is the test subject.
constexpr std::int32_t kDropX = 6000;
constexpr std::int32_t kDropZ = 8000;

entt::entity drop_block(Scene& scene, std::int32_t x = kDropX, std::uint64_t id = 1) {
    const auto entity = scene.add(id, x + 4000, kDropZ);
    auto& c = scene.get(entity);
    c.stage = static_cast<std::uint8_t>(Comp::DestructionStage::Broken);
    c.damage = c.break_threshold;
    auto& block = c.fragments[kR1C1];
    block.state = static_cast<std::uint8_t>(Comp::FragmentState::Free);
    block.pos_mm[0] = x;
    block.pos_mm[1] = 4000;
    block.pos_mm[2] = kDropZ;
    block.rot_q[3] = 32767;
    return entity;
}

// Project the box onto world Y so a block that tips onto a different face
// still has to put its lowest corner on the sampled surface.
double bottom_mm(const Scene& scene, const Comp::FragmentRecord& block) {
    const auto& half = scene.set->fragments[kR1C1].collider_half_mm;
    const double x = block.rot_q[0] / 32767.0;
    const double y = block.rot_q[1] / 32767.0;
    const double z = block.rot_q[2] / 32767.0;
    const double w = block.rot_q[3] / 32767.0;
    return block.pos_mm[1] - half[0] * std::abs(2 * (x * y + w * z)) -
           half[1] * std::abs(1 - 2 * (x * x + z * z)) - half[2] * std::abs(2 * (y * z - w * x));
}

TEST(DestructionTerrain, SharedRampSupportsBlocksAtDifferentWorldHeights) {
    Scene scene;
    scene.system.set_terrain_height_sampler(
        [](std::int32_t x, std::int32_t) { return (x - kDropX) / 12 - 2000; });
    const auto lower = drop_block(scene);
    const auto upper = drop_block(scene, kDropX + 12000, 2);
    scene.step(300);
    const auto& low = scene.get(lower).fragments[kR1C1];
    const auto& high = scene.get(upper).fragments[kR1C1];
    ASSERT_EQ(scene.get(lower).fragment_state(kR1C1), Comp::FragmentState::Rubble);
    ASSERT_EQ(scene.get(upper).fragment_state(kR1C1), Comp::FragmentState::Rubble);
    EXPECT_NEAR(bottom_mm(scene, low), (low.pos_mm[0] - kDropX) / 12 - 2000, 65);
    EXPECT_NEAR(bottom_mm(scene, high), (high.pos_mm[0] - kDropX) / 12 - 2000, 65);
    EXPECT_GT(bottom_mm(scene, high) - bottom_mm(scene, low), 650);
}

TEST(DestructionTerrain, DelayedCarveReplacesCachedSurfaceAndDeepDebrisSurvives) {
    Scene flat;
    const auto control = drop_block(flat);
    flat.run_until_settled(control);
    ASSERT_EQ(flat.get(control).fragment_state(kR1C1), Comp::FragmentState::Rubble);
    EXPECT_NEAR(bottom_mm(flat, flat.get(control).fragments[kR1C1]), 0, 40);

    Scene scene;
    const auto entity = drop_block(scene);
    scene.get(entity).carve_state = static_cast<std::uint8_t>(Comp::CarveState::Pending);
    bool carved = false;
    scene.system.set_terrain_height_sampler([&](std::int32_t x, std::int32_t z) {
        return carved && std::abs(x - kDropX) <= 1500 && std::abs(z - kDropZ) <= 1500 ? -6500 : 0;
    });
    scene.system.set_carve_hook([&](const Sys::CarveRequest&) {
        carved = scene.tick >= 3;
        return carved;
    });
    scene.run_until_settled(entity);
    ASSERT_TRUE(carved);
    ASSERT_EQ(scene.get(entity).fragment_state(kR1C1), Comp::FragmentState::Rubble);
    EXPECT_NEAR(bottom_mm(scene, scene.get(entity).fragments[kR1C1]), -6500, 40);
    EXPECT_EQ(scene.count_events(Sys::DestructionEventType::FragmentLost), 0u);
}

Dest::AvatarProxy avatar_at(std::int32_t x) {
    return {77, {x + 460, 1000, kDropZ}, 400, 500};
}

TEST(DestructionImpact, SyncedCapsuleDeflectsDebrisAndReportsPushAndHurt) {
    Scene scene;
    const auto entity = drop_block(scene);
    std::array proxies{avatar_at(kDropX + 1500)};
    scene.system.set_avatar_proxies(proxies);
    scene.step(2);
    proxies.front() = avatar_at(kDropX);
    scene.system.set_avatar_proxies(proxies);
    for (int i = 0; i < 45 && scene.system.impacts().empty(); ++i) {
        scene.step();
    }
    ASSERT_FALSE(scene.system.impacts().empty());
    const auto& hit = scene.system.impacts().front();
    EXPECT_EQ(hit.tick, scene.tick);
    EXPECT_EQ(hit.source.stable_id, 1u);
    EXPECT_EQ(hit.source.fragment, kR1C1);
    EXPECT_EQ(hit.target.kind, Dest::ContactKind::Avatar);
    EXPECT_EQ(hit.target.stable_id, 77u);
    EXPECT_GT(hit.position_mm[1], 1500);
    EXPECT_GT(hit.normal_milli[0], 0);
    EXPECT_LT(hit.normal_milli[1], 0);
    EXPECT_GE(hit.impulse_milli_ns, Dest::kAvatarDamageMilliNs);
    EXPECT_GT(hit.damage, 0);
    EXPECT_LT(scene.get(entity).fragments[kR1C1].lin_vel_mm_s[0], -100);
}

TEST(DestructionImpact, RemovedCapsuleLeavesAnUnobstructedDrop) {
    Scene scene;
    const auto entity = drop_block(scene);
    scene.system.set_avatar_proxies(std::array{avatar_at(kDropX)});
    scene.step(2);
    scene.system.set_avatar_proxies({});
    scene.run_until_settled(entity);
    ASSERT_FALSE(scene.system.impacts().empty());
    EXPECT_EQ(scene.system.impacts().front().target.kind, Dest::ContactKind::Terrain);
    EXPECT_NEAR(scene.get(entity).fragments[kR1C1].pos_mm[0], kDropX, 40);
}

TEST(DestructionImpact, HeavyBlockDamagesIntactWallOnlyOnTheNextTick) {
    Scene scene;
    const auto source = drop_block(scene);
    const auto target = scene.add(2, kDropX, kDropZ);
    for (int i = 0; i < 45 && scene.system.impacts().empty(); ++i) {
        scene.step();
    }
    const auto& hits = scene.system.impacts();
    const auto it = std::find_if(hits.begin(), hits.end(), [](const auto& hit) {
        return hit.target.kind == Dest::ContactKind::Destructible && hit.damage > 0;
    });
    ASSERT_NE(it, hits.end());
    const auto hit = *it;
    EXPECT_EQ(hit.source.stable_id, 1u);
    EXPECT_EQ(hit.source.fragment, kR1C1);
    EXPECT_EQ(hit.target.stable_id, 2u);
    EXPECT_EQ(hit.target.fragment, kR1C1);
    EXPECT_NEAR(hit.position_mm[0], kDropX, 300);
    EXPECT_NEAR(hit.position_mm[1], 1000, 50);
    EXPECT_NEAR(hit.position_mm[2], kDropZ, 100);
    EXPECT_LT(hit.normal_milli[1], -900);
    EXPECT_GT(hit.impulse_milli_ns, Dest::kStructureDamageMilliNs);
    EXPECT_EQ(scene.get(target).damage, 0);
    scene.system.clear_events();
    EXPECT_TRUE(scene.system.impacts().empty());
    scene.step();
    EXPECT_EQ(scene.get(target).damage, hit.damage);
    EXPECT_GE(scene.get(target).stage_value(), Comp::DestructionStage::Broken);
    EXPECT_EQ(scene.get(target).break_tick, hit.tick + 1);
    scene.step(120);
    EXPECT_EQ(scene.get(source).damage, scene.get(source).break_threshold);
    EXPECT_EQ(scene.get(target).damage, hit.damage);
}

TEST(DestructionImpact, LightImpactReportsContactWithoutDamage) {
    Json sidecar = fixture_sidecar();
    sidecar["fragments"][kR1C1]["mass_g"] = 2000;
    const auto loaded = load_with(sidecar, read_glb());
    ASSERT_TRUE(loaded.ok());
    Scene scene(loaded.set);
    drop_block(scene);
    const auto target = scene.add(2, kDropX, kDropZ);
    scene.step(180);
    ASSERT_FALSE(scene.system.impacts().empty());
    const auto& hit = scene.system.impacts().front();
    EXPECT_EQ(hit.target.kind, Dest::ContactKind::Destructible);
    EXPECT_LT(hit.impulse_milli_ns, Dest::kStructureDamageMilliNs);
    EXPECT_EQ(hit.damage, 0);
    EXPECT_EQ(scene.get(target).damage, 0);
}

TEST(DestructionImpact, HeavyRestingContactCannotAccumulateDamage) {
    Json sidecar = fixture_sidecar();
    sidecar["fragments"][kR1C1]["mass_g"] = 2000000;
    const auto loaded = load_with(sidecar, read_glb());
    ASSERT_TRUE(loaded.ok());
    Scene scene(loaded.set);
    const auto source = drop_block(scene);
    scene.get(source).fragments[kR1C1].pos_mm[1] = 1250;
    const auto target = scene.add(2, kDropX, kDropZ);
    scene.step(180);
    ASSERT_EQ(scene.get(source).fragment_state(kR1C1), Comp::FragmentState::Rubble);
    EXPECT_NEAR(scene.get(source).fragments[kR1C1].pos_mm[1], 1250, 40);
    EXPECT_TRUE(scene.system.impacts().empty());
    EXPECT_EQ(scene.get(target).damage, 0);
}

TEST(DestructionDeterminism, ReplayMatchesRubbleAndOrderedImpacts) {
    Scene first;
    Scene second;
    const auto replay = [](Scene& scene) {
        const auto source = drop_block(scene);
        scene.system.set_terrain_height_sampler([](std::int32_t, std::int32_t) { return -1200; });
        scene.system.set_avatar_proxies(std::array{avatar_at(kDropX)});
        drop_block(scene, -kDropX, 3);
        scene.add(2, -kDropX, kDropZ);
        scene.step(700);
        EXPECT_EQ(scene.get(source).fragment_state(kR1C1), Comp::FragmentState::Rubble);
        EXPECT_GT(scene.system.impacts().size(), 1u);
        return scene.get(source).fragments[kR1C1];
    };
    const auto a = replay(first);
    const auto b = replay(second);
    EXPECT_EQ(std::to_array(a.pos_mm), std::to_array(b.pos_mm));
    EXPECT_EQ(std::to_array(a.rot_q), std::to_array(b.rot_q));
    EXPECT_EQ(first.system.impacts(), second.system.impacts());
    EXPECT_EQ(first.system.state_hash(first.registry, 1),
              second.system.state_hash(second.registry, 1));
}

// ---------------------------------------------------------------- terrain carve

TEST(DestructionCarve, HookRunsOncePerSphereAndNeverAgain) {
    Scene scene;
    const auto entity = scene.add(1, 4000, 2000);
    std::vector<Sys::CarveRequest> seen;
    scene.system.set_carve_hook([&](const Sys::CarveRequest& request) {
        seen.push_back(request);
        return true;
    });
    scene.hit(1, 500, 0, 750, 0, 4000, 2000);
    scene.step(3);
    ASSERT_EQ(seen.size(), 1u);
    EXPECT_EQ(seen[0].stable_id, 1u);
    EXPECT_EQ(seen[0].radius_mm, 600);
    EXPECT_EQ(seen[0].center_mm[0], 4000);
    EXPECT_EQ(seen[0].center_mm[2], 2000);
    EXPECT_EQ(scene.get(entity).carve_state, static_cast<std::uint8_t>(Comp::CarveState::Applied));
    EXPECT_EQ(scene.count_events(Sys::DestructionEventType::CarveApplied), 1u);

    scene.step(60);
    scene.hit(1, 500, 0, 750, 0, 4000, 2000);
    scene.step(5);
    EXPECT_EQ(seen.size(), 1u);
}

TEST(DestructionCarve, RefusedWithoutAHook) {
    Scene scene;
    const auto entity = scene.add(1);
    scene.hit(1, 500, 0, 750);
    scene.step(3);
    EXPECT_EQ(scene.get(entity).carve_state, static_cast<std::uint8_t>(Comp::CarveState::Refused));
    EXPECT_EQ(scene.count_events(Sys::DestructionEventType::CarveRefused), 1u);
}

TEST(DestructionCarve, RetriesThenRefuses) {
    Scene scene;
    const auto entity = scene.add(1);
    std::uint32_t calls = 0;
    scene.system.set_carve_hook([&](const Sys::CarveRequest&) {
        ++calls;
        return false;
    });
    scene.hit(1, 500, 0, 750);
    scene.step(static_cast<std::uint32_t>(Comp::kCarveRetryLimit) + 6);
    EXPECT_EQ(scene.get(entity).carve_state, static_cast<std::uint8_t>(Comp::CarveState::Refused));
    EXPECT_LE(calls, Comp::kCarveRetryLimit + 1);
    EXPECT_GE(calls, 2u);
}

TEST(DestructionCarve, RetrySucceedsLater) {
    Scene scene;
    const auto entity = scene.add(1);
    std::uint32_t calls = 0;
    scene.system.set_carve_hook([&](const Sys::CarveRequest&) { return ++calls >= 3; });
    scene.hit(1, 500, 0, 750);
    scene.step(10);
    EXPECT_EQ(scene.get(entity).carve_state, static_cast<std::uint8_t>(Comp::CarveState::Applied));
    EXPECT_EQ(calls, 3u);
}

TEST(DestructionCarve, PartialCarveNeverReappliesAnAppliedSphere) {
    Json sidecar = fixture_sidecar();
    sidecar["carve"]["spheres"].push_back(
        Json{{"center", Json::array({0.5, 0.0, 0.0})}, {"radius", 0.4}});
    const auto loaded = load_with(sidecar, read_glb());
    ASSERT_TRUE(loaded.ok());

    Scene scene(loaded.set);
    Sys::DestructibleSpec spec;
    spec.stable_id = 1;
    const auto entity = scene.add_spec(spec);
    std::uint32_t calls[2] = {0, 0};
    scene.system.set_carve_hook([&](const Sys::CarveRequest& request) {
        ++calls[request.sphere_index];
        // The second sphere fails twice before the terrain accepts it.
        return request.sphere_index == 0 || calls[1] >= 3;
    });
    scene.hit(1, 500, 0, 750);
    scene.step(10);
    EXPECT_EQ(scene.get(entity).carve_state, static_cast<std::uint8_t>(Comp::CarveState::Applied));
    EXPECT_EQ(calls[0], 1u) << "an applied sphere must never be carved twice";
    EXPECT_EQ(calls[1], 3u);
}

TEST(DestructionCarve, AppliedCarveSurvivesPersistenceWithoutReapplying) {
    Scene scene;
    const auto entity = scene.add(1);
    std::uint32_t calls = 0;
    scene.system.set_carve_hook([&](const Sys::CarveRequest&) {
        ++calls;
        return true;
    });
    scene.hit(1, 500, 0, 750);
    scene.run_until_settled(entity);
    ASSERT_EQ(calls, 1u);

    const Json saved = Pers::encode_destructible(scene.get(entity));

    Scene reloaded;
    std::uint32_t reloaded_calls = 0;
    reloaded.system.set_carve_hook([&](const Sys::CarveRequest&) {
        ++reloaded_calls;
        return true;
    });
    const auto restored = reloaded.registry.create();
    auto& component = reloaded.registry.emplace<Comp::DestructibleComponent>(restored);
    std::string error;
    ASSERT_TRUE(Pers::decode_destructible(saved, *reloaded.set, component, &error)) << error;
    EXPECT_EQ(component.carve_state, static_cast<std::uint8_t>(Comp::CarveState::Applied));
    reloaded.hit(1, 900, 0, 750);
    reloaded.step(20);
    EXPECT_EQ(reloaded_calls, 0u);
}

// ---------------------------------------------------------------- caps

TEST(DestructionCaps, ActiveDebrisAndRubbleStayUnderTheirBudgets) {
    Scene scene;
    constexpr int kSide = 19;
    constexpr int kObjects = 350; // 3 loose pieces each = 1050 > kMaxRubbleRecords
    for (int i = 0; i < kObjects; ++i) {
        const std::int32_t x = (i % kSide) * 4000;
        const std::int32_t z = (i / kSide) * 4000;
        scene.add(static_cast<std::uint64_t>(i + 1), x, z);
        scene.hit(static_cast<std::uint64_t>(i + 1), 500, 0, 750, 0, x, z);
    }
    scene.system.set_carve_hook([](const Sys::CarveRequest&) { return true; });

    std::uint32_t peak_free = 0;
    for (int t = 0; t < 140; ++t) {
        scene.step();
        const auto stats = scene.system.stats(scene.registry);
        peak_free = std::max(peak_free, stats.free_fragments);
        ASSERT_LE(stats.free_fragments, Comp::kMaxActiveDebrisBodies) << "tick " << t;
        ASSERT_LE(stats.rubble_fragments, Comp::kMaxRubbleRecords) << "tick " << t;
        // Every budget is asserted on every tick up to the point where the cull has
        // demonstrably happened; running further only costs debug-physics time.
        if (stats.rubble_fragments == Comp::kMaxRubbleRecords &&
            scene.count_events(Sys::DestructionEventType::RubbleCulled) >= 1u) {
            break;
        }
    }
    EXPECT_GT(peak_free, 0u);
    const auto stats = scene.system.stats(scene.registry);
    EXPECT_EQ(stats.rubble_fragments, Comp::kMaxRubbleRecords);
    EXPECT_GE(scene.count_events(Sys::DestructionEventType::RubbleCulled), 1u);
    const bool early =
        std::any_of(scene.system.events().begin(), scene.system.events().end(), [](const auto& e) {
            return e.type == Sys::DestructionEventType::FragmentSettled && e.param == 1;
        });
    EXPECT_TRUE(early) << "active cap should collapse overflow pieces in place";
}

// ---------------------------------------------------------------- persistence

TEST(DestructionPersistence, SettledObjectRoundTripsExactly) {
    Scene scene;
    const auto entity = scene.add(1, 1000, -2000);
    scene.system.set_carve_hook([](const Sys::CarveRequest&) { return true; });
    scene.hit(1, 500, 0, 750, 0, 1000, -2000);
    scene.run_until_settled(entity);

    const Json saved = Pers::encode_destructible(scene.get(entity));
    Comp::DestructibleComponent loaded;
    std::string error;
    ASSERT_TRUE(Pers::decode_destructible(Json::parse(saved.dump()), *scene.set, loaded, &error))
        << error;
    EXPECT_EQ(Sys::destructible_hash(loaded), Sys::destructible_hash(scene.get(entity)));
    EXPECT_EQ(Pers::encode_destructible(loaded), saved);
}

TEST(DestructionPersistence, InFlightObjectRestoresAndStillSettles) {
    Scene scene;
    const auto entity = scene.add(1);
    scene.hit(1, 500, 0, 750);
    scene.step(6);
    ASSERT_GT(count_state(scene.get(entity), Comp::FragmentState::Free) +
                  count_state(scene.get(entity), Comp::FragmentState::Pending),
              0u);
    const Json saved = Pers::encode_destructible(scene.get(entity));

    Scene reloaded;
    const auto restored = reloaded.registry.create();
    auto& component = reloaded.registry.emplace<Comp::DestructibleComponent>(restored);
    std::string error;
    ASSERT_TRUE(Pers::decode_destructible(saved, *reloaded.set, component, &error)) << error;
    reloaded.tick = scene.tick;
    reloaded.run_until_settled(restored);
    EXPECT_EQ(reloaded.get(restored).stage,
              static_cast<std::uint8_t>(Comp::DestructionStage::Settled));
}

TEST(DestructionPersistence, RefusesCorruptRecordsWithoutTouchingOutput) {
    Scene scene;
    const auto entity = scene.add(1);
    scene.hit(1, 500, 0, 750);
    scene.run_until_settled(entity);
    const Json good = Pers::encode_destructible(scene.get(entity));

    auto refuses = [&](auto&& mutate) {
        Json bad = good;
        mutate(bad);
        Comp::DestructibleComponent out;
        out.damage = 4242;
        std::string error;
        const bool ok = Pers::decode_destructible(bad, *scene.set, out, &error);
        EXPECT_FALSE(ok);
        EXPECT_FALSE(error.empty());
        EXPECT_EQ(out.damage, 4242);
    };
    refuses([](Json& j) { j["version"] = 2; });
    refuses([](Json& j) { j["digest"] = std::uint64_t{12345}; });
    refuses([](Json& j) { j["yaw"] = 9; });
    refuses([](Json& j) { j["stage"] = 7; });
    refuses([](Json& j) { j["origin"][0] = 2000000000; });
    refuses([](Json& j) {
        j["break"] = 5;
        j["crack"] = 50;
    });
    refuses([](Json& j) { j.erase("frags"); });
    refuses([](Json& j) { j["frags"].erase(j["frags"].begin()); });
    // Intact but fragments are rubble; the carve record is zeroed so only the
    // stage/fragment cross-check can refuse it.
    refuses([](Json& j) {
        j["stage"] = 0;
        j["carve"] = Json::array({0, 0, 0});
    });
}

class DestructionWorld : public testing::Test {
protected:
    Luminumbra::TestSupport::HeadlessRoot root;
    Luminumbra::JobSystem jobs;

    void SetUp() override {
        jobs.startup(1);
    }
    void TearDown() override {
        jobs.shutdown();
    }
    void configure(Luminumbra::world::GameSession& session) {
        session.SetRootPath(root.root_string());
        session.SetJobSystem(&jobs);
        session.SetAetherStateEnabled(false);
    }
};

TEST_F(DestructionWorld, SaveAndRestoreDamagedAndSettledPropsWithAuthorityParity) {
    Scene scene;
    scene.system.set_carve_hook([](const Sys::CarveRequest&) { return true; });
    const auto wall = scene.add(42);
    scene.hit(42, 500, 0, 750);
    scene.run_until_settled(wall);
    ASSERT_EQ(scene.get(wall).stage_value(), Comp::DestructionStage::Settled);
    ASSERT_GT(scene.system.stats(scene.registry).rubble_fragments, 0u);

    Luminumbra::world::GameSession session;
    configure(session);
    ASSERT_TRUE(session.CreateWorld("Rubble", "1337", "default"));
    session.GetDestructionSystem().register_fracture(scene.set);
    auto& registry = session.GetRegistry();
    const auto pristine = session.CaptureAuthorityHashes();
    ASSERT_TRUE(pristine.capture);
    if (!pristine.capture) {
        return;
    }
    auto& settled = registry.emplace<Comp::DestructibleComponent>(registry.create());
    const auto saved_wall = Pers::encode_destructible(scene.get(wall));
    ASSERT_TRUE(Pers::decode_destructible(saved_wall, *scene.set, settled, nullptr));
    auto& chipped = registry.emplace<Comp::DestructibleComponent>(registry.create());
    ASSERT_TRUE(Sys::initialise_destructible(chipped, *scene.set, {.stable_id = 7}));
    chipped.damage = 32;
    const auto saved_chip = Pers::encode_destructible(chipped);
    ASSERT_TRUE(session.SaveWorldState());
    const auto before = session.CaptureAuthorityHashes();
    ASSERT_TRUE(before.capture);
    if (!before.capture) {
        return;
    }
    EXPECT_NE(pristine.capture->composite, before.capture->composite);

    Luminumbra::world::GameSession loaded;
    configure(loaded);
    const auto id = session.GetMetadata().worldId;
    EXPECT_FALSE(loaded.LoadWorld(id));
    EXPECT_TRUE(loaded.GetRegistry().view<Comp::DestructibleComponent>().empty());
    // Cold start with a pinned kit. A byte change invalidates the sidecar even
    // when the parsed JSON and its fracture identity are unchanged.
    const auto library = root.path() / "parts-library";
    const std::string key = "wall-v1";
    const std::string bundle(64, 'a');
    const auto installed = root.path() / "build" / "parts-library" / key / bundle;
    std::filesystem::create_directories(library);
    std::filesystem::create_directories(installed);
    Json members;
    const auto install = [&](const std::string& name, const std::string& bytes) {
        std::ofstream(installed / name, std::ios::binary) << bytes;
        members[name]["size"] = bytes.size();
        members[name]["sha256"] = Luminumbra::Authoring::Detail::Sha256(
            {reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()});
    };
    const std::string sidecar = "synthetic_wall.fracture.json";
    install("synthetic_wall.glb", read_text("synthetic_wall.glb"));
    install(sidecar, read_text(sidecar));
    install(
        "manifest.json",
        Luminumbra::TestSupport::ReadClockTestFile(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) /
                                                   "test/fixtures/world_content/prop_kit.json"));
    std::ofstream(library / "pins.json") << Json{{key, {{"members", members}}}};
    std::ofstream(library / "bundles.json") << Json{{key, {{"sha256", bundle}}}};
    std::ofstream(installed / sidecar, std::ios::app) << ' ';
    EXPECT_FALSE(loaded.LoadWorld(id));
    EXPECT_FALSE(loaded.GetDestructionSystem().find_fracture(scene.set->digest));
    install(sidecar, read_text(sidecar));
    ASSERT_TRUE(loaded.LoadWorld(id)) << loaded.GetWorldOpenError();
    const auto objects = Pers::sorted_destructibles(loaded.GetRegistry());
    ASSERT_EQ(objects.size(), 2u);
    EXPECT_EQ(Pers::encode_destructible(*objects.front()), saved_chip);
    EXPECT_EQ(Pers::encode_destructible(*objects.back()), saved_wall);
    EXPECT_FALSE(objects.back()->bodies_ready);
    const auto after = loaded.CaptureAuthorityHashes();
    ASSERT_TRUE(after.capture);
    if (!after.capture) {
        return;
    }
    EXPECT_EQ(after.capture->composite, before.capture->composite);

    const auto duplicate = registry.create();
    registry.emplace<Comp::DestructibleComponent>(duplicate, chipped);
    EXPECT_FALSE(session.SaveWorldState());
    registry.destroy(duplicate);
    ASSERT_TRUE(loaded.LoadWorldState());
    EXPECT_EQ(Pers::sorted_destructibles(loaded.GetRegistry()).size(), 2u);

    chipped.damage += 1;
    ASSERT_TRUE(session.SaveWorldState());
    ASSERT_TRUE(loaded.LoadWorldState());
    const auto updated = Pers::sorted_destructibles(loaded.GetRegistry());
    ASSERT_EQ(updated.size(), 2u);
    EXPECT_EQ(updated.front()->damage, 33);
    const auto changed = loaded.CaptureAuthorityHashes();
    ASSERT_TRUE(changed.capture);
    if (!changed.capture) {
        return;
    }
    EXPECT_NE(changed.capture->composite, before.capture->composite);

    registry.clear<Comp::DestructibleComponent>();
    ASSERT_TRUE(session.SaveWorldState());
    ASSERT_TRUE(loaded.LoadWorldState());
    EXPECT_TRUE(Pers::sorted_destructibles(loaded.GetRegistry()).empty());
    const auto cleared = loaded.CaptureAuthorityHashes();
    ASSERT_TRUE(cleared.capture);
    const auto empty = session.CaptureAuthorityHashes();
    ASSERT_TRUE(empty.capture);
    if (!cleared.capture || !empty.capture) {
        return;
    }
    EXPECT_EQ(cleared.capture->composite, empty.capture->composite);
    EXPECT_NE(cleared.capture->composite, changed.capture->composite);
}

TEST_F(DestructionWorld, BreakCarvesPreviouslyUnloadedTerrainAndPersistsTheEdit) {
    Luminumbra::world::GameSession session;
    configure(session);
    ASSERT_TRUE(session.CreateWorld("Carve", "1337", "default"));
    const auto set = fixture_set();
    ASSERT_NE(set, nullptr);
    auto& system = session.GetDestructionSystem();
    system.register_fracture(set);
    auto& registry = session.GetRegistry();
    auto& wall = registry.emplace<Comp::DestructibleComponent>(registry.create());
    // Choose a distant unloaded column inside region (0, 0), 4 m below the surface
    // (above the 18 m cave cap so the target lattice point is guaranteed solid).
    constexpr int target_x = 200;
    constexpr int target_z = 200;
    const int target_y = static_cast<int>(std::floor(session.GetWorldSystem()->GetTerrainHeightAt(
                             static_cast<float>(target_x), static_cast<float>(target_z)))) -
                         4;
    const Sys::DestructibleSpec spec{
        .stable_id = 11,
        .origin_mm = {target_x * 1000, target_y * 1000, target_z * 1000},
        .ground_y_mm = target_y * 1000};
    ASSERT_TRUE(Sys::initialise_destructible(wall, *set, spec));
    const Luminumbra::IVec3 coords = Luminumbra::Systems::SHIELD_WorldSystem::world_to_chunk_coords(
        Luminumbra::Vec3(static_cast<float>(target_x),
                         static_cast<float>(target_y),
                         static_cast<float>(target_z)));
    ASSERT_FALSE(session.GetWorldSystem()->find_streamed_chunk(coords));
    system.queue_damage({.stable_id = 11,
                         .amount = 500,
                         .hit_mm = {target_x * 1000, target_y * 1000 + 750, target_z * 1000}});
    ASSERT_EQ(session.TickSimulation(session.GetSimulationClock().fixed_dt()), 1u);
    ASSERT_EQ(wall.carve_applied_mask, 1u);
    EXPECT_EQ(wall.carve_state, static_cast<std::uint8_t>(Comp::CarveState::Applied));
    const auto& records = session.GetActiveRegionLedger().records();
    ASSERT_TRUE(records.contains({0, 0}));
    EXPECT_TRUE(records.at({0, 0}).edited);
    EXPECT_EQ(records.at({0, 0}).last_edit, session.GetWorldClock().tick());
    const auto chunk = session.GetWorldSystem()->find_streamed_chunk(coords);
    ASSERT_TRUE(chunk);
    const int lx = target_x - coords.x * Luminumbra::CHUNK_SIZE_X;
    const int ly = target_y - coords.y * Luminumbra::CHUNK_SIZE_Y;
    const int lz = target_z - coords.z * Luminumbra::CHUNK_SIZE_Z;
    const std::size_t centre =
        static_cast<std::size_t>(lx) +
        17u * (static_cast<std::size_t>(ly) + 17u * static_cast<std::size_t>(lz));
    ASSERT_GT(chunk->sdf_data.size(), centre);
    EXPECT_NEAR(chunk->sdf_data.at(centre), 0.6f, 0.001f);
    ASSERT_TRUE(session.SaveWorldState());
    const auto saved = Pers::WorldSaveService::read_chunk(session.GetWorldSaveDir(), coords, true);
    ASSERT_TRUE(saved.chunk) << saved.error;
    EXPECT_EQ(saved.chunk->sdf_data, chunk->sdf_data);
    ASSERT_TRUE(session.LoadWorldState());
    ASSERT_EQ(session.TickSimulation(session.GetSimulationClock().fixed_dt()), 1u);
    const auto props = Pers::sorted_destructibles(registry);
    ASSERT_EQ(props.size(), 1u);
    EXPECT_EQ(props.front()->carve_applied_mask, 1u);
    EXPECT_EQ(props.front()->carve_retries, 0u);
    EXPECT_EQ(session.GetActiveRegionLedger().records().at({0, 0}).last_edit, 1u);
}

// ---------------------------------------------------------------- replication

namespace Net = Luminumbra::Net;

class BudgetTransport final : public Net::ILockstepTransport {
public:
    explicit BudgetTransport(Net::ILockstepTransport& target)
        : peer(target) {}
    bool SendFrame(const std::vector<std::uint8_t>& frame, Net::FrameDelivery delivery) override {
        EXPECT_LE(frame.size(), 100u);
        EXPECT_EQ(delivery, Net::FrameDelivery::Reliable);
        if (attempts++ == 0) {
            refused = frame;
            return false;
        }
        if (attempts == 2) {
            EXPECT_EQ(frame, refused);
        }
        return peer.SendFrame(frame, delivery);
    }
    bool TryReceiveFrame(std::vector<std::uint8_t>& frame) override {
        return peer.TryReceiveFrame(frame);
    }
    bool IsPeerConnected() const override {
        return peer.IsPeerConnected();
    }
    void Close() override {
        peer.Close();
    }

private:
    Net::ILockstepTransport& peer;
    std::vector<std::uint8_t> refused;
    int attempts = 0;
};

TEST(DestructionReplication, LiveEndpointsDeliverAllStagesBeforeBudgetedRubble) {
    Scene scene;
    const auto wall = scene.add(8);
    scene.system.set_carve_hook([](const Sys::CarveRequest&) { return true; });
    scene.hit(8, 500, 0, 750);
    scene.run_until_settled(wall);
    const auto damaged = scene.add(3);
    scene.get(damaged).damage = 70;
    auto pair = Net::MakeLoopbackPair();
    Net::ReplicationServer server;
    BudgetTransport transport(*pair.first);
    server.AddClient(1, &transport);
    Net::ReplicationClient client(1, pair.second.get());
    const auto& mirror = client.destruction_mirror();
    constexpr std::size_t budget = 100;
    const auto send = [&] {
        EXPECT_EQ(server.BroadcastDestruction(scene.registry, budget), 1u);
        client.PumpInbound();
    };
    EXPECT_EQ(server.BroadcastDestruction(scene.registry, 0), 0u);
    EXPECT_EQ(server.BroadcastDestruction(scene.registry, budget), 0u);
    client.PumpInbound();
    EXPECT_TRUE(mirror.empty());
    send();
    ASSERT_EQ(mirror.size(), 1u);
    EXPECT_EQ(mirror.at(3).damage, 70);
    send();
    ASSERT_EQ(mirror.size(), 2u);
    EXPECT_EQ(mirror.at(8).stage_value(), Comp::DestructionStage::Settled);
    EXPECT_EQ(mirror.at(8).damage, scene.get(wall).damage);
    send();
    EXPECT_EQ(mirror.at(8).fragment_state(kR1C1), Comp::FragmentState::Attached);
    scene.get(damaged).damage = 75;
    send();
    EXPECT_EQ(mirror.at(3).damage, 75);
    for (int i = 0; i < 8 && server.BroadcastDestruction(scene.registry, budget); ++i)
        client.PumpInbound();
    EXPECT_EQ(Pers::encode_destructible(mirror.at(8)).at("frags"),
              Pers::encode_destructible(scene.get(wall)).at("frags"));
    EXPECT_EQ(mirror.at(8).fragment_state(kR1C1), Comp::FragmentState::Rubble);
    EXPECT_EQ(server.BroadcastDestruction(scene.registry, budget), 0u);
    auto late = Net::MakeLoopbackPair();
    server.AddClient(2, late.first.get());
    Net::ReplicationClient peer(2, late.second.get());
    ASSERT_EQ(server.BroadcastDestruction(scene.registry), 1u);
    peer.PumpInbound();
    ASSERT_EQ(peer.destruction_mirror().size(), 2u);
    EXPECT_EQ(peer.destruction_mirror().at(8).fragment_state(kR1C1), Comp::FragmentState::Rubble);
}

TEST(DestructionReplication, DeltasFirstThenSnapshotsUnderASmallBudgetConverge) {
    Scene server;
    const auto entity = server.add(1, 800, 0);
    server.system.set_carve_hook([](const Sys::CarveRequest&) { return true; });
    server.hit(1, 500, 0, 750, 0, 800, 0);
    server.run_until_settled(entity);
    const std::vector<const Comp::DestructibleComponent*> objects{&server.get(entity)};

    Scene client;
    const auto mirror = client.add(1, 800, 0);

    Pers::ReplicationCursor cursor;
    std::vector<std::vector<std::uint8_t>> packets;
    for (int i = 0; i < 40; ++i) {
        auto packet = Pers::encode_replication(objects, cursor, 100);
        if (packet.bytes.empty()) {
            break;
        }
        // Count budget: a packet may exceed a tiny budget only by its single mandatory record.
        packets.push_back(packet.bytes);
        if (packet.deferred_records == 0) {
            break;
        }
    }
    ASSERT_GE(packets.size(), 2u) << "a 100 byte budget cannot carry delta and snapshot together";

    bool saw_snapshot = false;
    for (std::size_t i = 0; i < packets.size(); ++i) {
        Pers::DecodedReplication decoded;
        ASSERT_TRUE(Pers::decode_replication(packets[i], decoded));
        if (i == 0) {
            EXPECT_FALSE(decoded.deltas.empty()) << "stage delta must lead";
            EXPECT_TRUE(decoded.snapshots.empty());
        }
        for (const auto& d : decoded.deltas) {
            Pers::apply_stage_delta(client.get(mirror), d);
        }
        for (const auto& s : decoded.snapshots) {
            Pers::apply_snapshot(client.get(mirror), s);
            client.system.invalidate_view(client.get(mirror));
            saw_snapshot = true;
        }
    }
    EXPECT_TRUE(saw_snapshot);
    EXPECT_EQ(Sys::destructible_hash(client.get(mirror)),
              Sys::destructible_hash(server.get(entity)));

    // Nothing changed since: the next call is empty.
    const auto quiet = Pers::encode_replication(objects, cursor, 100);
    EXPECT_TRUE(quiet.bytes.empty());
    EXPECT_EQ(quiet.deferred_records, 0u);
}

TEST(DestructionReplication, RejectsMalformedBytes) {
    Pers::DecodedReplication out;
    EXPECT_FALSE(Pers::decode_replication({0xFF, 0x01, 0x02}, out));
    EXPECT_TRUE(out.deltas.empty());
    EXPECT_TRUE(out.snapshots.empty());

    Scene server;
    const auto entity = server.add(1);
    server.hit(1, 500, 0, 750);
    server.run_until_settled(entity);
    Pers::ReplicationCursor cursor;
    auto packet = Pers::encode_replication({&server.get(entity)}, cursor, 4000);
    ASSERT_FALSE(packet.bytes.empty());
    auto cut = packet.bytes;
    cut.pop_back();
    Pers::DecodedReplication partial;
    EXPECT_FALSE(Pers::decode_replication(cut, partial));
    EXPECT_TRUE(partial.deltas.empty());
    EXPECT_TRUE(partial.snapshots.empty());
}

} // namespace
