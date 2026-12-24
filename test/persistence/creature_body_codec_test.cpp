#include <gtest/gtest.h>

#include "ai/CreatureBodyCodec.h"
#include "ai/CreaturePersistence.h"
#include "ai/EcologyHash.h"
#include "components/CoreComponents.h"
#include "components/CreatureComponents.h"

#include <entt/entt.hpp>

#include <bit>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
namespace A = luminumbra::ai;
namespace B = luminumbra::body;
namespace C = Luminumbra::Components;

constexpr A::CreatureSnapshotOptions kBodies{.bodies = true};

B::SweepShapeSet Shapes() {
    B::SweepShapeSet shapes;
    shapes.count = 1;
    shapes.shapes[0].a = {0, 300, 0};
    shapes.shapes[0].b = {0, 900, 0};
    shapes.shapes[0].radius = 300;
    return shapes;
}

A::CreatureBodySeed Seed(std::uint64_t tick = 40) {
    A::CreatureBodySeed seed;
    seed.profile_digest = std::string(64, 'a');
    seed.shapes = Shapes();
    seed.support = {
        .kind = B::SupportKind::Terrain, .support_id = 9, .local_mm = {}, .normal = {0, 32767, 0}};
    seed.tick = tick;
    return seed;
}

entt::entity Creature(entt::registry& r, std::uint64_t id, bool participating = true) {
    const auto e = r.create();
    r.emplace<C::TransformComponent>(e).position = {1.2345f + static_cast<float>(id), 2.5f, -7.75f};
    auto& creature = r.emplace<C::CreatureComponent>(e);
    creature.species_id = 1;
    creature.stamina = 0.7f;
    creature.energy = 1.0f / 3.0f;
    r.emplace<C::CreatureRegionComponent>(e).persistent_id = id;
    r.emplace<C::CreatureCoarseComponent>(e);
    r.emplace<C::CreatureControllerComponent>(e, participating);
    auto& motion = r.emplace<C::CreatureLocomotionStateComponent>(e);
    motion.velocity_x = 0.1f;
    motion.grounded = true;
    return e;
}

entt::entity Adopted(entt::registry& r, std::uint64_t id) {
    const auto e = Creature(r, id);
    std::string error;
    EXPECT_TRUE(A::AdoptCreatureBody(r, e, Seed(), error)) << error;
    return e;
}

std::string Save(const entt::registry& r) {
    return A::SerializeCreatureSnapshot(A::BuildCreatureSnapshot(r, kBodies));
}

entt::entity Find(const entt::registry& r, std::uint64_t id) {
    for (const auto e : r.view<const C::CreatureRegionComponent>())
        if (r.get<C::CreatureRegionComponent>(e).persistent_id == id)
            return e;
    return entt::null;
}

TEST(CreatureBodyCodec, LegacyWorldKeepsItsBytes) {
    entt::registry r;
    Creature(r, 1);
    Creature(r, 2, false);
    const auto plain = A::SerializeCreatureSnapshot(A::BuildCreatureSnapshot(r));
    EXPECT_EQ(plain, Save(r));
    EXPECT_NE(plain.find(A::kCreatureSchema), std::string::npos);
    EXPECT_EQ(plain.find("\"Body\""), std::string::npos);

    A::CreatureSnapshot loaded;
    std::string error;
    ASSERT_TRUE(A::LoadCreatureSnapshot(plain, loaded, error, kBodies)) << error;
    EXPECT_EQ(A::SerializeCreatureSnapshot(loaded), plain);
}

TEST(CreatureBodyCodec, DisabledPathRefusesABodyInsteadOfDroppingIt) {
    entt::registry r;
    Adopted(r, 1);
    EXPECT_THROW(static_cast<void>(A::BuildCreatureSnapshot(r)), std::invalid_argument);

    A::CreatureSnapshot out;
    out.entities.push_back({77, {}});
    std::string error;
    EXPECT_FALSE(A::LoadCreatureSnapshot(Save(r), out, error));
    EXPECT_FALSE(error.empty());
    ASSERT_EQ(out.entities.size(), 1u);
    EXPECT_EQ(out.entities[0].id, 77u);
}

TEST(CreatureBodyCodec, AdoptionNeedsExplicitParticipation) {
    entt::registry r;
    const auto e = Creature(r, 1, false);
    r.get<C::CreatureLocomotionStateComponent>(e).velocity_x = 3;
    std::string error;
    EXPECT_FALSE(A::AdoptCreatureBody(r, e, Seed(), error));
    EXPECT_FALSE(r.all_of<A::CreatureBodyComponent>(e));

    r.remove<C::CreatureControllerComponent>(e);
    EXPECT_FALSE(A::AdoptCreatureBody(r, e, Seed(), error));

    const auto stripped = Creature(r, 2);
    r.remove<C::CreatureLocomotionStateComponent>(stripped);
    EXPECT_FALSE(A::AdoptCreatureBody(r, stripped, Seed(), error));
}

TEST(CreatureBodyCodec, RoundTripKeepsIdentityStateAndExactFloats) {
    entt::registry r;
    const auto carried = Adopted(r, 5);
    const auto carrier = Adopted(r, 9);
    auto& body = r.get<A::CreatureBodyComponent>(carried);
    body.link = A::CreatureLink::Carried;
    body.parent = r.get<A::CreatureBodyComponent>(carrier).state.key;
    body.state.gait_phase = 1234;
    body.state.position_residual = {7, -3, 0};
    body.state.modules = {{.module_id = 3, .version = 1, .bytes = {1, 2, 3}}};
    body.pending = {{.tick = 40, .source = body.parent, .delta_mm_s = {10, -20, 30}}};
    body.outside_ticks = 12;
    body.load = {.gear_g = 1,
                 .inventory_g = 2,
                 .supported_g = 3,
                 .leg_injured = true,
                 .wing_incapacitated = false};
    r.get<C::CreatureComponent>(carried).energy = std::nextafter(0.25f, 1.0f);

    const auto bytes = Save(r);
    A::CreatureSnapshot loaded;
    std::string error;
    ASSERT_TRUE(A::LoadCreatureSnapshot(bytes, loaded, error, kBodies)) << error;
    entt::registry restored;
    A::ApplyCreatureSnapshot(restored, loaded);
    const auto again = Find(restored, 5);
    ASSERT_TRUE(restored.valid(again));
    EXPECT_TRUE(restored.get<A::CreatureBodyComponent>(again) == body);
    EXPECT_EQ(std::bit_cast<std::uint32_t>(restored.get<C::CreatureComponent>(again).energy),
              std::bit_cast<std::uint32_t>(r.get<C::CreatureComponent>(carried).energy));
    EXPECT_EQ(Save(restored), bytes);
    EXPECT_EQ(A::ComputeEcologySubHash(restored), A::ComputeEcologySubHash(r));

    restored.get<A::CreatureBodyComponent>(again).state.gait_phase++;
    EXPECT_NE(A::ComputeEcologySubHash(restored), A::ComputeEcologySubHash(r));
}

TEST(CreatureBodyCodec, SnapshotRefusesInconsistentBodies) {
    using Edit = std::function<void(entt::registry&, entt::entity, A::CreatureBodyComponent&)>;
    const std::vector<std::pair<const char*, Edit>> cases{
        {"participation without a body",
         [](auto& r, auto e, auto&) {
             r.template remove<A::CreatureBodyComponent>(e);
         }},
        {"body without participation",
         [](auto& r, auto e, auto&) {
             r.template get<C::CreatureControllerComponent>(e).physics_controlled = false;
         }},
        {"missing locomotion state",
         [](auto& r, auto e, auto&) {
             r.template remove<C::CreatureLocomotionStateComponent>(e);
         }},
        {"second owner",
         [](auto& r, auto e, auto&) {
             r.template emplace<C::CreaturePhysicsComponent>(e);
         }},
        {"identity",
         [](auto&, auto, auto& b) {
             b.state.key.id = 100;
         }},
        {"position",
         [](auto&, auto, auto& b) {
             b.state.position_mm[0] += 2;
         }},
        {"velocity",
         [](auto&, auto, auto& b) {
             b.state.velocity_mm_s[2] = 500;
         }},
        {"support",
         [](auto&, auto, auto& b) {
             b.state.support = {};
         }},
        {"tier",
         [](auto&, auto, auto& b) {
             b.tier = A::CreatureBodyTier::Coarse;
         }},
        {"absent parent",
         [](auto&, auto, auto& b) {
             b.link = A::CreatureLink::Carried;
             b.parent = {B::BodyKind::Creature, 55, 0};
         }},
        {"wrong parent generation",
         [](auto&, auto, auto& b) {
             b.link = A::CreatureLink::Carried;
             b.parent = {B::BodyKind::Creature, 2, 1};
         }},
        {"avatar parent before player keys exist",
         [](auto&, auto, auto& b) {
             b.link = A::CreatureLink::Possession;
             b.parent = {B::BodyKind::Avatar, 1, 0};
         }},
        {"link without a parent",
         [](auto&, auto, auto& b) {
             b.link = A::CreatureLink::Seat;
         }},
        {"absent impulse source",
         [](auto&, auto, auto& b) {
             b.pending = {{.tick = 40, .source = {B::BodyKind::Creature, 55, 0}}};
         }},
        {"stale impulse",
         [](auto&, auto, auto& b) {
             b.pending = {{.tick = 39, .source = {}}};
         }},
        {"profile digest",
         [](auto&, auto, auto& b) {
             b.profile_digest = "none";
         }},
        {"flat shape",
         [](auto&, auto, auto& b) {
             b.shapes.shapes[0].radius = 0;
         }},
        {"huge shape",
         [](auto&, auto, auto& b) {
             b.shapes.shapes[0].a.y = std::numeric_limits<std::int32_t>::max();
         }},
    };
    for (const auto& [name, edit] : cases) {
        SCOPED_TRACE(name);
        entt::registry r;
        const auto e = Adopted(r, 1);
        Adopted(r, 2);
        ASSERT_NO_THROW(static_cast<void>(Save(r)));
        edit(r, e, r.get<A::CreatureBodyComponent>(e));
        EXPECT_THROW(static_cast<void>(Save(r)), std::invalid_argument);
    }
}

TEST(CreatureBodyCodec, RefusesCyclesAndOversizedGroups) {
    entt::registry r;
    std::vector<entt::entity> all;
    for (std::uint64_t id = 1; id <= A::kMaxCreatureGroup + 1; ++id)
        all.push_back(Adopted(r, id));
    const auto link = [&](std::size_t child, std::size_t parent) {
        auto& body = r.get<A::CreatureBodyComponent>(all[child]);
        body.link = A::CreatureLink::Seat;
        body.parent = r.get<A::CreatureBodyComponent>(all[parent]).state.key;
    };
    for (std::size_t i = 1; i < A::kMaxCreatureGroup; ++i)
        link(i, 0);
    EXPECT_NO_THROW(static_cast<void>(Save(r)));
    link(A::kMaxCreatureGroup, 0);
    EXPECT_THROW(static_cast<void>(Save(r)), std::invalid_argument);

    auto& last = r.get<A::CreatureBodyComponent>(all[A::kMaxCreatureGroup]);
    last.link = A::CreatureLink::None;
    last.parent = {};
    link(0, 1);
    EXPECT_THROW(static_cast<void>(Save(r)), std::invalid_argument);
}

TEST(CreatureBodyCodec, LoadRefusesTamperedDocumentsAtomically) {
    entt::registry r;
    Adopted(r, 1);
    const auto good = Save(r);
    using Edit = std::function<void(nlohmann::json&)>;
    const auto body = [](nlohmann::json& j) -> nlohmann::json& {
        return j["entities"][0]["components"]["Body"];
    };
    const std::vector<std::pair<const char*, Edit>> cases{
        {"body under v1",
         [](auto& j) {
             j["schema"] = A::kCreatureSchema;
         }},
        {"unknown schema",
         [](auto& j) {
             j["schema"] = "luminumbra.creature_entities.v3";
         }},
        {"component version",
         [&](auto& j) {
             body(j)["version"] = 2;
         }},
        {"extra key",
         [&](auto& j) {
             body(j)["data"]["note"] = 1;
         }},
        {"no blocks",
         [&](auto& j) {
             body(j)["data"]["blocks"] = nlohmann::json::array();
         }},
        {"wrong block type",
         [&](auto& j) {
             body(j)["data"]["blocks"][0] = 4;
         }},
        {"flipped byte",
         [&](auto& j) {
             auto text = body(j)["data"]["blocks"][0].template get<std::string>();
             text[40] = text[40] == '0' ? '1' : '0';
             body(j)["data"]["blocks"][0] = text;
         }},
        {"upper case",
         [&](auto& j) {
             auto text = body(j)["data"]["blocks"][0].template get<std::string>();
             const auto at = text.find_first_of("abcdef");
             text[at] = static_cast<char>(text[at] - 'a' + 'A');
             body(j)["data"]["blocks"][0] = text;
         }},
        {"too many blocks",
         [&](auto& j) {
             body(j)["data"]["blocks"] =
                 std::vector<std::string>(A::kMaxCreatureBodyBlocks + 1, std::string(1024, '0'));
         }},
        {"v2 without a body",
         [](auto& j) {
             j["entities"][0]["components"].erase("Body");
         }},
    };
    A::CreatureSnapshot out;
    std::string error;
    ASSERT_TRUE(A::LoadCreatureSnapshot(good, out, error, kBodies)) << error;
    for (const auto& [name, edit] : cases) {
        SCOPED_TRACE(name);
        auto document = nlohmann::json::parse(good);
        edit(document);
        EXPECT_FALSE(A::LoadCreatureSnapshot(document.dump() + "\n", out, error, kBodies));
        EXPECT_EQ(A::SerializeCreatureSnapshot(out), good);
    }
}

TEST(CreatureBodyCodec, BytesAreBoundedAndRefusalLeavesTheOutputAlone) {
    entt::registry r;
    const auto e = Adopted(r, 1);
    const auto body = r.get<A::CreatureBodyComponent>(e);
    std::string bytes;
    ASSERT_TRUE(A::EncodeCreatureBody(body, bytes));
    A::CreatureBodyComponent out;
    out.route_cursor = 99;
    const auto before = out;
    for (std::size_t size = 0; size < bytes.size(); ++size)
        ASSERT_FALSE(A::DecodeCreatureBody(std::string_view(bytes).substr(0, size), out));
    EXPECT_FALSE(A::DecodeCreatureBody(bytes + '\0', out));
    auto version = bytes;
    version[0] = 2;
    EXPECT_FALSE(A::DecodeCreatureBody(version, out));
    EXPECT_TRUE(out == before);
    ASSERT_TRUE(A::DecodeCreatureBody(bytes, out));
    EXPECT_TRUE(out == body);

    auto crowded = body;
    crowded.pending.assign(A::kMaxCreatureImpulses, {.tick = 40, .source = {}});
    EXPECT_TRUE(A::EncodeCreatureBody(crowded, bytes));
    crowded.pending.push_back({.tick = 40, .source = {}});
    const auto kept = bytes;
    EXPECT_FALSE(A::EncodeCreatureBody(crowded, bytes));
    EXPECT_EQ(bytes, kept);
}
} // namespace
