// Loose props for the player: which one is in sight, where a held one goes, what the keys
// offer, how props are drawn and what they sound like.
#include "../support/OptionalValue.h"

#include "luminumbra_client/app/PropDraws.h"
#include "luminumbra_client/app/PropSounds.h"
#include "luminumbra_client/app/PropUse.h"

#include "luminumbra_common/materials/PhysicalMaterial.h"
#include "luminumbra_common/world/PropSites.h"

#include <gtest/gtest.h>
#include <luminumbra/rendering/StaticScene.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using namespace Luminumbra::Client::App;
using namespace Luminumbra::world;
using Luminumbra::Client::Audio::SurfaceContact;
using Luminumbra::Client::Audio::WorldSound;
using Luminumbra::TestSupport::Value;
using Luminumbra::World::PropKindKey;
using Luminumbra::World::PropKinds;
using Luminumbra::World::PropSite;
namespace Materials = Luminumbra::Materials;
namespace PropAudio = Luminumbra::Client::PropAudio;

const std::filesystem::path kRoot = LUMINUMBRA_SOURCE_ROOT;
const PropKeys kKeys{.take = "F", .toss = "3", .strike = "O"};
const glm::dvec3 kEye{0, 1.6, 0};

PropKinds Kinds() {
    static const auto kinds = Luminumbra::World::InstalledPropKinds(kRoot);
    if (!kinds)
        throw std::runtime_error("The source tree has no physical materials");
    return kinds;
}

double Level(double, double) {
    return 0.0;
}

// Props on level ground around one player at the origin, who looks along +z.
struct Yard {
    LooseProps props;
    std::vector<PropWalker> walkers{{.body = 1}};
    std::vector<PropSite> sites;
    std::uint64_t tick = 0;

    explicit Yard(const PropKinds& kinds = Kinds()) {
        props.SetKinds(kinds);
        props.OpenForTest([this](Luminumbra::World::PropCell cell) {
            std::vector<PropSite> here;
            for (const auto& site : sites)
                if (Luminumbra::World::PropCellOf(site.id) == cell)
                    here.push_back(site);
            return here;
        });
    }
    // Before the first tick.
    std::uint64_t Put(std::string_view part, double x, double z) {
        const auto* kind = props.Kinds()->Find(PropKindKey(part));
        if (!kind)
            throw std::runtime_error("No such prop");
        const auto cell = Luminumbra::World::PropCellAt(x, z);
        const auto id =
            Luminumbra::World::PropId(cell.x, cell.z, static_cast<unsigned>(sites.size()));
        sites.push_back({.id = id,
                         .kind = kind->key,
                         .position = {x, -static_cast<double>(kind->whole.low.y), z}});
        return id;
    }
    void Tick(int ticks = 1) {
        for (int i = 0; i < ticks; ++i) {
            for (auto& walker : walkers)
                walker.feet += walker.velocity / 30.0;
            props.Advance(
                ++tick,
                {[](const glm::dvec3&) { return PropGroundHit{PropGroundHit::Status::Found, 0.0}; },
                 walkers});
        }
    }
    glm::dvec3 Center(std::uint64_t id) const {
        const auto prop = props.Find(id);
        if (!prop)
            throw std::runtime_error("No such prop");
        return props.CenterOf(*prop);
    }
};

// --- Hands ---

TEST(PropUseTest, TheFirstPropInSightCounts) {
    Yard yard;
    const auto near = yard.Put("engine_crate", 0, 1.6);
    const auto far = yard.Put("engine_crate", 0, 2.4);
    yard.Tick();
    const auto front = yard.Center(near) - kEye;
    const auto sight = Value(PropInSight(yard.props, kEye, front));
    EXPECT_EQ(sight.id, near);
    EXPECT_EQ(sight.aim, yard.Center(near));
    EXPECT_GT(sight.distance, 1.0);
    EXPECT_LT(sight.distance, glm::length(front));

    const auto behind = Value(PropInSight(yard.props, kEye, yard.Center(far) - kEye, 3.4, near));
    EXPECT_EQ(behind.id, far);
    EXPECT_FALSE(PropInSight(yard.props, kEye, {0, 0, -1}));
    EXPECT_FALSE(PropInSight(yard.props, kEye, front, 0.8)) << "out of reach";
}

TEST(PropUseTest, AHeldPropGoesOnWhatIsInSightOrAnArmsLengthAhead) {
    Yard yard;
    const auto crate = yard.Put("engine_crate", 0, 1.2);
    yard.Tick();
    const auto top = PropSetDownAim(yard.props, 0, Level, kEye, yard.Center(crate) - kEye);
    EXPECT_NEAR(top.x, 0.0, 0.01);
    EXPECT_NEAR(top.y, 0.5, 0.01) << "on the crate";
    EXPECT_NEAR(top.z, 1.2, 0.01);

    // The held prop itself is never what it is put on.
    const auto ground = PropSetDownAim(yard.props, crate, Level, kEye, {1, 0, 0});
    EXPECT_NEAR(ground.y, 0.0, 0.05);
    EXPECT_GT(ground.x, 0.8);
    EXPECT_LT(ground.x, 1.6) << "farther would be a throw";

    const auto level = PropThrowAim(Level, kEye, {1, 0, 0});
    EXPECT_NEAR(level.x, 6.0, 1e-6);
    EXPECT_NEAR(level.y, kEye.y, 1e-6);
    EXPECT_GE(PropThrowAim(Level, kEye, {1, -1, 0}).y, 0.0) << "not into the ground";
}

TEST(PropUseTest, CommandsNameTheVerbAndTheAim) {
    EXPECT_EQ(PropCommand(PropVerb::PickUp, {1, 2.5, -3}), "prop.pick_up 1.000 2.500 -3.000");
    EXPECT_EQ(PropCommand(PropVerb::Release, {0, 0, 0}), "prop.throw 0.000 0.000 0.000");
    EXPECT_EQ(PropCommand(PropVerb::Strike, {0, 0, 1}), "prop.strike 0.000 0.000 1.000");
}

TEST(PropUseTest, ThePromptOffersWhatTheHandsCanDo) {
    auto heavy = std::make_shared<Luminumbra::World::PropCatalog>(*Kinds());
    for (auto& kind : heavy->kinds)
        if (kind.part == "engine_pot")
            kind.whole.mass_g = 150'000;
    Yard yard(heavy);
    const auto crate = yard.Put("engine_crate", 0, 1.5);
    const auto barrel = yard.Put("engine_barrel", 2, 0);
    const auto pot = yard.Put("engine_pot", -2, 0);
    yard.Tick();
    const auto prompt = [&](std::uint64_t id) {
        const auto sight = PropInSight(yard.props, kEye, yard.Center(id) - kEye);
        EXPECT_TRUE(sight && sight->id == id);
        return PropPrompt(yard.props, yard.props.HeldBy(1), sight, kKeys);
    };
    const auto has = [](const std::string& text, const char* part) {
        return text.find(part) != std::string::npos;
    };
    EXPECT_TRUE(has(prompt(crate), "<strong>F</strong> pick up the crate"));
    EXPECT_TRUE(has(prompt(crate), "<strong>O</strong> hit"));
    EXPECT_TRUE(has(prompt(barrel), "drag the barrel"));
    EXPECT_TRUE(has(prompt(pot), "Too heavy to move."));
    EXPECT_FALSE(has(prompt(pot), "<strong>F</strong>"));
    EXPECT_EQ(PropPrompt(yard.props, std::nullopt, std::nullopt, kKeys), "");

    ASSERT_TRUE(yard.props.PickUp(yard.walkers[0], yard.Center(crate)).ok());
    const auto held = PropPrompt(yard.props, yard.props.HeldBy(1), std::nullopt, kKeys);
    EXPECT_TRUE(has(held, "set down the crate"));
    EXPECT_TRUE(has(held, "<strong>3</strong> throw"));
    EXPECT_FALSE(
        has(PropPrompt(yard.props, yard.props.HeldBy(1), std::nullopt, {.take = "F"}), "throw"))
        << "a key that does nothing here";
}

// --- Drawing ---

TEST(PropDrawsTest, PropsNearTheEyeAreDrawnAndOnlyMovementMakesNewDraws) {
    Yard yard;
    const auto crate = yard.Put("engine_crate", 0, 1.5);
    yard.Put("engine_barrel", 5, 5);
    yard.Put("engine_pot", -5, 5);
    yard.Tick();
    PropDraws draws;
    const auto frame = [&](const glm::vec3& eye) {
        return draws.Frame(yard.props, {}, eye, yard.tick, 1.0);
    };
    const auto first = frame(glm::vec3(kEye));
    ASSERT_TRUE(first);
    EXPECT_GE(first->draws.size(), 3u);
    for (const auto& draw : first->draws) {
        ASSERT_TRUE(draw.mesh);
        EXPECT_FALSE(draw.mesh->indices.empty());
    }
    yard.Tick();
    EXPECT_EQ(frame(glm::vec3(kEye)), first) << "nothing moved";
    EXPECT_EQ(draws.AddTo(nullptr), first);

    ASSERT_TRUE(yard.props.PickUp(yard.walkers[0], yard.Center(crate)).ok());
    yard.Tick(10);
    EXPECT_EQ(frame(glm::vec3(kEye)), first) << "the way to the new tick begins at the old one";
    const auto moved = frame(glm::vec3(kEye));
    ASSERT_TRUE(moved);
    EXPECT_NE(moved, first);
    EXPECT_GT(moved->revision, first->revision);
    EXPECT_EQ(moved->draws.size(), first->draws.size());

    EXPECT_FALSE(frame({500, 0, 0})) << "too far away to be seen";
    draws.Clear();
    EXPECT_FALSE(draws.AddTo(nullptr));
}

// --- Sound ---

class PropSoundsTest : public testing::Test {
protected:
    Yard yard;
    Materials::PhysicalMaterialRegistry materials = [] {
        std::ifstream file(kRoot / "data/common/physical_materials.json", std::ios::binary);
        return Materials::PhysicalMaterialRegistry::Parse(
            std::string(std::istreambuf_iterator<char>(file), {}));
    }();
    PropAudio::Queue queue;
    std::vector<WorldSound> handed;
    PropSounds sounds; // goes away before the props do

    void SetUp() override {
        sounds.Attach(&yard.props, &materials, [](const glm::dvec3&) { return "stone"; });
    }
    void Throw(std::uint64_t crate) {
        ASSERT_TRUE(yard.props.PickUp(yard.walkers[0], yard.Center(crate)).ok());
        yard.Tick(3);
        ASSERT_TRUE(yard.props.Release(yard.walkers[0], {0, 1.2, 6}).ok());
        yard.Tick(45);
    }
};

TEST_F(PropSoundsTest, AThrownCrateLandsInItsMaterialAndTheGrounds) {
    const auto crate = yard.Put("engine_crate", 0, 1.2);
    yard.Tick();
    sounds.Play(true, handed, queue);
    EXPECT_TRUE(handed.empty()) << "a resting prop is silent";
    Throw(crate);
    sounds.Play(true, handed, queue);
    std::set<std::string> struck;
    for (const auto& sound : handed)
        if (sound.contact == SurfaceContact::Impact)
            struck.insert(sound.material);
    EXPECT_EQ(struck, (std::set<std::string>{"stone", "wood_dry"}));
}

TEST_F(PropSoundsTest, ADraggedBarrelScrapesForAsLongAsItMoves) {
    const auto barrel = yard.Put("engine_barrel", 0, 1.2);
    yard.Tick();
    ASSERT_TRUE(yard.props.PickUp(yard.walkers[0], yard.Center(barrel)).ok());
    yard.walkers[0].velocity = {0, 0, -1.5};
    const auto scrapes = [&] {
        handed.clear();
        sounds.Play(true, handed, queue);
        return std::ranges::any_of(handed, [](const WorldSound& sound) {
            return sound.contact == SurfaceContact::Scrape && sound.sustain != 0;
        });
    };
    bool scraped = false;
    for (int i = 0; i < 60; ++i) {
        yard.Tick();
        scraped = scrapes() || scraped;
    }
    EXPECT_TRUE(scraped);
    yard.walkers[0].velocity = {};
    ASSERT_TRUE(yard.props.Release(yard.walkers[0], {}).ok());
    yard.Tick(300);
    ASSERT_EQ(yard.props.Islands(), 0u);
    EXPECT_FALSE(scrapes());
}

TEST_F(PropSoundsTest, BlowsCrackThenBreak) {
    const auto crate = yard.Put("engine_crate", 0, 1.2);
    yard.Tick();
    for (int blow = 0; blow < 60 && yard.props.Find(crate); ++blow) {
        const auto center = yard.Center(crate);
        yard.walkers[0].feet = {center.x, 0, center.z - 1.2};
        ASSERT_TRUE(yard.props.Strike(yard.walkers[0], center).ok());
        yard.Tick(60);
    }
    ASSERT_FALSE(yard.props.Find(crate));
    sounds.Play(true, handed, queue);
    ASSERT_EQ(queue.Pending().size(), 2u);
    EXPECT_EQ(queue.Pending()[0].layer, PropAudio::Layer::Crack);
    EXPECT_EQ(queue.Pending()[1].layer, PropAudio::Layer::Release);
}

TEST_F(PropSoundsTest, WhatHappensWhileNothingPlaysIsForgotten) {
    const auto crate = yard.Put("engine_crate", 0, 1.2);
    yard.Tick();
    Throw(crate);
    sounds.Play(false, handed, queue);
    EXPECT_TRUE(handed.empty());
    yard.Tick(300);
    sounds.Play(true, handed, queue);
    EXPECT_TRUE(
        std::ranges::none_of(handed, [](const WorldSound& sound) { return sound.sustain != 0; }));

    sounds.Attach(nullptr);
    EXPECT_EQ(sounds.Attached(), nullptr);
    handed.clear();
    yard.walkers[0].feet = yard.Center(crate) - glm::dvec3(0, yard.Center(crate).y, 1.2);
    ASSERT_TRUE(yard.props.PickUp(yard.walkers[0], yard.Center(crate)).ok());
    yard.Tick(5);
    sounds.Play(true, handed, queue);
    EXPECT_TRUE(handed.empty());
}

} // namespace
