// Destructible props: fracture contract loader, staged break simulation, support
// propagation, deterministic debris, terrain-carve hook, persistence and replication.
// Everything runs headless against the synthetic wall fixture generated at build time
// (test/fixtures/fracture/make_fracture_fixture.py).

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include <entt/entt.hpp>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "components/DestructionComponents.h"
#include "destruction/FractureSet.h"
#include "persistence/DestructionPersistence.h"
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

    auto first_of = [&](Sys::DestructionEventType type) -> std::size_t {
        const auto& events = scene.system.events();
        for (std::size_t i = 0; i < events.size(); ++i) {
            if (events[i].type == type) {
                return i;
            }
        }
        return events.size();
    };
    const auto n = scene.system.events().size();
    const auto cracked = first_of(Sys::DestructionEventType::Cracked);
    const auto broken = first_of(Sys::DestructionEventType::Broken);
    const auto lost = first_of(Sys::DestructionEventType::SupportLost);
    const auto released = first_of(Sys::DestructionEventType::FragmentReleased);
    const auto settled = first_of(Sys::DestructionEventType::FragmentSettled);
    const auto done = first_of(Sys::DestructionEventType::ObjectSettled);
    ASSERT_LT(done, n);
    EXPECT_LT(cracked, broken);
    EXPECT_LT(broken, lost);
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
    refuses([](Json& j) { j["digest"] = 12345; });
    refuses([](Json& j) { j["yaw"] = 9; });
    refuses([](Json& j) { j["stage"] = 7; });
    refuses([](Json& j) { j["origin"][0] = 2000000000; });
    refuses([](Json& j) {
        j["break"] = 5;
        j["crack"] = 50;
    });
    refuses([](Json& j) { j.erase("frags"); });
    refuses([](Json& j) { j["frags"].erase(j["frags"].begin()); });
    refuses([](Json& j) { j["stage"] = 0; }); // intact but fragments are rubble
}

// ---------------------------------------------------------------- replication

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
