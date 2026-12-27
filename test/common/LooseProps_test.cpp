// Loose props: hands, pushes, blows, breaks and rest on plain ground, and the same props in
// sessions that share their players.

#include "../support/CreatureStrike.h"
#include "../support/OptionalValue.h"
#include "../support/SessionBodyWorld.h"

#include "luminumbra_common/body/BodyMotion.h"
#include "luminumbra_common/core/ComponentRegistry.h"
#include "luminumbra_common/game/RuntimeCheckpoint.h"
#include "luminumbra_common/game/SessionInput.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/BodyHealth.h"
#include "luminumbra_common/world/LooseProps.h"

#include <entt/entt.hpp>
#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace {

namespace Support = Luminumbra::TestSupport;
using Luminumbra::ComponentRecord;
using Luminumbra::Vec3;
using Luminumbra::World::PropKind;
using Luminumbra::World::PropKindKey;
using Luminumbra::World::PropSite;
using Support::Value;
using namespace Luminumbra::world;

Luminumbra::World::PropKinds Kinds() {
    static const auto kinds = Luminumbra::World::InstalledPropKinds(LUMINUMBRA_SOURCE_ROOT);
    if (!kinds)
        throw std::runtime_error("The source tree has no physical materials");
    return kinds;
}

// The engine's kinds with thirty times the matter in the same shapes.
Luminumbra::World::PropKinds HeavyKinds() {
    auto heavy = *Kinds();
    for (auto& kind : heavy.kinds) {
        kind.pieces.clear();
        kind.whole.mass_g *= 30;
        kind.whole.row.density_kg_m3 *= 30;
    }
    return std::make_shared<const Luminumbra::World::PropCatalog>(std::move(heavy));
}

std::vector<ComponentRecord> Encoded(LooseProps& props) {
    std::vector<ComponentRecord> records;
    const entt::registry entities;
    EXPECT_TRUE(props.Module().components.front().encode(&props, entities, records));
    return records;
}

// Props on a level yard whose ground can be lowered, and which can hold boulders and water.
class Yard final : public PropListener {
public:
    LooseProps props;
    std::vector<PropWalker> walkers{{.body = 1, .feet = {0.5, 0, 0.5}}};
    double ground = 0;
    std::vector<PropBlock> blocks;
    std::optional<double> water; // level
    std::uint64_t tick = 0;
    std::vector<PropDamageReport> damage;
    std::size_t onsets = 0;

    explicit Yard(Luminumbra::World::PropKinds kinds = Kinds())
        : m_kinds(std::move(kinds)) {
        props.SetKinds(m_kinds);
        props.OpenForTest([this](Luminumbra::World::PropCell cell) {
            std::vector<PropSite> here;
            for (const auto& site : m_sites)
                if (Luminumbra::World::PropCellOf(site.id) == cell)
                    here.push_back(site);
            return here;
        });
        props.SetListener(this);
    }
    void OnPropStep(const PropStepReport& report) override {
        onsets += static_cast<std::size_t>(
            std::ranges::count_if(report.step.contacts, [](const auto& c) { return c.onset; }));
    }
    void OnPropDamage(const PropDamageReport& report) override {
        damage.push_back(report);
    }
    // Before the first tick.
    std::uint64_t Put(std::string_view part, double x, double z) {
        const auto* kind = m_kinds->Find(PropKindKey(part));
        if (!kind)
            throw std::runtime_error("No such prop");
        const auto cell = Luminumbra::World::PropCellAt(x, z);
        const auto id =
            Luminumbra::World::PropId(cell.x, cell.z, static_cast<unsigned>(m_sites.size()));
        m_sites.push_back({.id = id,
                           .kind = kind->key,
                           .position = {x, -static_cast<double>(kind->whole.low.y), z}});
        return id;
    }
    void Tick(int ticks = 1) {
        for (int i = 0; i < ticks; ++i) {
            for (auto& walker : walkers)
                walker.feet += walker.velocity / 30.0;
            props.Advance(++tick,
                          {[this](const glm::dvec3& from) {
                               return from.y >= ground
                                          ? PropGroundHit{PropGroundHit::Status::Found, ground}
                                          : PropGroundHit{PropGroundHit::Status::None, 0};
                           },
                           walkers,
                           [this](const glm::dvec3&, double) { return blocks; },
                           [this](double, double) {
                               return water ? std::optional(PropWater{ground, *water})
                                            : std::nullopt;
                           }});
        }
    }
    LooseProp At(std::uint64_t id) const {
        return Value(props.Find(id));
    }
    glm::dvec3 Center(std::uint64_t id) const {
        return props.CenterOf(At(id));
    }

    // In the hands of the first walker, or not at all.
    std::uint64_t PutInHand(std::string_view part, double x, double z) {
        const auto id = Put(part, x, z);
        Tick();
        if (!props.PickUp(walkers[0], Center(id)).ok())
            throw std::runtime_error("It cannot be picked up");
        return id;
    }

private:
    Luminumbra::World::PropKinds m_kinds;
    std::vector<PropSite> m_sites;
};

TEST(LoosePropsTest, UntouchedPropsCostNothing) {
    Yard yard;
    const auto crate = yard.Put("engine_crate", 3, 3);
    yard.Tick(60);
    ASSERT_EQ(yard.props.Near({3, 0, 3}, 2).size(), 1u);
    EXPECT_EQ(yard.At(crate).state, LoosePropState::Resting);
    EXPECT_TRUE(yard.props.Records().empty());
    EXPECT_EQ(yard.props.Islands(), 0u);
}

TEST(LoosePropsTest, AWalkerKnocksACrateAsideAndItComesToRest) {
    Yard yard;
    const auto crate = yard.Put("engine_crate", 0.5, 2.0);
    const auto before = yard.Center(crate);
    yard.walkers[0].velocity = {0, 0, 1.5};
    yard.Tick(45);
    EXPECT_GT(yard.props.Islands(), 0u);
    yard.walkers[0].velocity = {};
    yard.Tick(300);
    EXPECT_GT(yard.Center(crate).z, before.z + 0.3);
    EXPECT_EQ(yard.At(crate).state, LoosePropState::Resting);
    EXPECT_EQ(yard.props.Islands(), 0u);
    EXPECT_GT(yard.onsets, 0u);
}

TEST(LoosePropsTest, AHeldPropIsRefusedToEveryoneElse) {
    Yard yard;
    yard.walkers.push_back({.body = 2, .feet = {1.5, 0, 1.5}});
    const auto crate = yard.PutInHand("engine_crate", 0.5, 1.7);
    const auto& [holder, other] = std::tie(yard.walkers[0], yard.walkers[1]);
    const auto at = yard.Center(crate);
    EXPECT_EQ(yard.props.PickUp(holder, at).refusal, PropRefusal::HandsFull);
    EXPECT_EQ(yard.props.PickUp(other, at).refusal, PropRefusal::Taken);
    EXPECT_EQ(yard.props.Strike(other, at).refusal, PropRefusal::Taken);
    EXPECT_EQ(yard.props.Release(other, {}).refusal, PropRefusal::NothingHeld);
}

TEST(LoosePropsTest, AHeldCrateFollowsItsHolder) {
    Yard yard;
    const auto crate = yard.PutInHand("engine_crate", 0.5, 1.7);
    yard.walkers[0].velocity = {-2, 0, 0};
    yard.Tick(60);
    EXPECT_EQ(yard.At(crate).state, LoosePropState::Held);
    EXPECT_LT(glm::length(yard.Center(crate) - yard.walkers[0].feet), 1.8);
    EXPECT_GT(yard.Center(crate).y, 0.7);
}

TEST(LoosePropsTest, AHandSetsACrateDownWhereItAims) {
    Yard yard;
    const auto crate = yard.PutInHand("engine_crate", 0.5, 1.7);
    yard.walkers[0].velocity = {-2, 0, 0};
    yard.Tick(60);
    yard.walkers[0].velocity = {};
    const glm::dvec3 aim = yard.walkers[0].feet + glm::dvec3(0, 0, 1.1);
    ASSERT_TRUE(yard.props.Release(yard.walkers[0], aim).ok());
    yard.Tick(200);
    const auto rests = yard.At(crate);
    EXPECT_EQ(rests.state, LoosePropState::Resting);
    EXPECT_EQ(rests.holder, 0u);
    EXPECT_NEAR(rests.position.x, aim.x, 0.1);
    EXPECT_NEAR(rests.position.z, aim.z, 0.1);
    EXPECT_NEAR(rests.position.y, 0.25, 0.03);
}

TEST(LoosePropsTest, AThrownPotFliesAndAPlayerWhoLeavesLetsGo) {
    Yard yard;
    const auto pot = yard.Put("engine_pot", 0.5, 1.5);
    yard.Tick();
    ASSERT_TRUE(yard.props.PickUp(yard.walkers[0], yard.Center(pot)).ok());
    yard.Tick(5);
    yard.props.Drop(1);
    EXPECT_FALSE(yard.props.HeldBy(1));
    EXPECT_EQ(yard.At(pot).state, LoosePropState::Loose);
    ASSERT_TRUE(yard.props.PickUp(yard.walkers[0], yard.Center(pot)).ok());
    yard.Tick();
    ASSERT_TRUE(yard.props.Release(yard.walkers[0], {0.5, 1.2, 6.5}).ok());
    const auto thrown = yard.Center(pot);
    yard.Tick(8);
    // The pot itself may break when it lands.
    EXPECT_GT(yard.Center(pot).z, thrown.z + 1.5);
}

TEST(LoosePropsTest, ABarrelIsDraggedAlongTheGround) {
    Yard yard;
    const auto barrel = yard.Put("engine_barrel", 0.5, 1.7);
    yard.Tick();
    ASSERT_TRUE(yard.props.PickUp(yard.walkers[0], yard.Center(barrel)).ok());
    EXPECT_NE(yard.At(barrel).state, LoosePropState::Held);
    yard.walkers[0].velocity = {0, 0, -1};
    yard.Tick(90);
    yard.walkers[0].velocity = {};
    EXPECT_LT(yard.Center(barrel).z, 0.0);
    EXPECT_LT(yard.Center(barrel).y, 0.8);
    ASSERT_TRUE(yard.props.HeldBy(1));
    ASSERT_TRUE(yard.props.Release(yard.walkers[0], {}).ok());
    yard.Tick(300);
    EXPECT_EQ(yard.At(barrel).state, LoosePropState::Resting);
}

TEST(LoosePropsTest, HandsReachOnlyWhatIsNear) {
    Yard yard;
    const auto crate = yard.Put("engine_crate", 0.5, 7.0);
    yard.Tick();
    const auto aim = yard.Center(crate);
    EXPECT_EQ(yard.props.PickUp(yard.walkers[0], aim).refusal, PropRefusal::TooFar);
    EXPECT_EQ(yard.props.Strike(yard.walkers[0], aim).refusal, PropRefusal::TooFar);
    EXPECT_EQ(yard.props.PickUp(yard.walkers[0], {0.5, 0, 3}).refusal, PropRefusal::NothingThere);
    EXPECT_TRUE(yard.props.Records().empty()) << "a refusal changes nothing";
}

class BrokenCrateTest : public testing::Test {
protected:
    Yard yard;
    std::uint64_t crate = yard.Put("engine_crate", 0.5, 1.7);
    const PropKind* kind = Kinds()->Find(PropKindKey("engine_crate"));

    void SetUp() override {
        yard.Tick();
        for (int blow = 0; blow < 60 && yard.props.Find(crate); ++blow)
            Strike();
        ASSERT_FALSE(yard.props.Find(crate)) << "nothing broke";
        ASSERT_FALSE(kind->pieces.empty());
    }
    void Strike() {
        // Stay in reach of it.
        yard.walkers[0].feet = yard.Center(crate) - glm::dvec3(0, yard.Center(crate).y, 1.2);
        if (!yard.props.Strike(yard.walkers[0], yard.Center(crate)).ok())
            throw std::runtime_error("A blow was refused");
        if (yard.props.Find(crate))
            yard.Tick(120);
    }
    std::vector<LooseProp> Pieces() const {
        std::vector<LooseProp> pieces;
        for (std::size_t i = 1; i <= kind->pieces.size(); ++i)
            pieces.push_back(yard.At(Luminumbra::World::PropPieceId(crate, i)));
        return pieces;
    }
};

TEST_F(BrokenCrateTest, ItCrackedFirst) {
    ASSERT_EQ(yard.damage.size(), 2u);
    EXPECT_FALSE(yard.damage[0].broke);
    EXPECT_TRUE(yard.damage[1].broke);
}

TEST_F(BrokenCrateTest, ThePiecesKeepItsMassAndMomentum) {
    std::uint64_t grams = 0;
    glm::dvec3 momentum(0.0);
    for (const auto& piece : Pieces()) {
        const auto mass = yard.props.ShapeOf(piece)->mass_g;
        grams += mass;
        momentum += glm::dvec3(piece.velocity) * (mass / 1000.0);
    }
    EXPECT_EQ(grams, kind->whole.mass_g);
    // It lay still, so all of its momentum is the shove of the last blow.
    EXPECT_NEAR(momentum.x, 0.0, 0.05);
    EXPECT_NEAR(momentum.y, 0.0, 0.05);
    EXPECT_NEAR(momentum.z, 30.0, 0.1);
}

TEST_F(BrokenCrateTest, ThePiecesComeToRestAndDoNotBreakAgain) {
    yard.Tick(400);
    for (const auto& piece : Pieces())
        EXPECT_EQ(piece.state, LoosePropState::Resting);
    EXPECT_EQ(yard.damage.size(), 2u);
}

// --- Boulders ---

PropBlock Boulder(double x, double top, double z) {
    return {{x, top - 0.5, z}, {0.8f, 0.5f, 0.8f}};
}

TEST(LoosePropsTest, APropRestsOnABoulderAndFallsWhenItIsGone) {
    Yard yard;
    yard.blocks = {Boulder(0.5, 0.6, 2.0)};
    const auto crate = yard.PutInHand("engine_crate", 0.5, 1.3);
    ASSERT_TRUE(yard.props.Release(yard.walkers[0], {0.5, 0.6, 1.7}).ok());
    yard.Tick(200);
    EXPECT_EQ(yard.At(crate).state, LoosePropState::Resting);
    EXPECT_NEAR(yard.At(crate).position.y, 0.85, 0.04);
    yard.blocks.clear();
    yard.Tick(200);
    EXPECT_EQ(yard.At(crate).state, LoosePropState::Resting);
    EXPECT_NEAR(yard.At(crate).position.y, 0.25, 0.04);
}

TEST(LoosePropsTest, ABoulderStopsAThrownProp) {
    Yard yard;
    yard.blocks = {{{0.5, 1.5, 4.0}, {2.0f, 1.5f, 0.5f}}};
    yard.PutInHand("engine_crate", 0.5, 1.7);
    ASSERT_TRUE(yard.props.Release(yard.walkers[0], {0.5, 1.2, 8.0}).ok());
    yard.Tick(300);
    // It may break against it.
    const auto left = yard.props.Near({0.5, 1, 4}, 20);
    ASSERT_FALSE(left.empty());
    for (const auto& prop : left)
        EXPECT_LT(yard.props.CenterOf(prop).z, 3.5);
}

// --- Water ---

TEST(LoosePropsTest, WoodFloatsAndRestsOnTheWater) {
    Yard yard;
    yard.ground = -1.2;
    yard.water = 0.0;
    const auto crate = yard.PutInHand("engine_crate", 0.5, 1.7);
    ASSERT_TRUE(yard.props.Release(yard.walkers[0], {0.5, 0.5, 2.0}).ok());
    yard.Tick(900);
    EXPECT_EQ(yard.At(crate).state, LoosePropState::Afloat);
    EXPECT_NEAR(yard.At(crate).position.y, 0.0, 0.25);
    EXPECT_EQ(yard.props.Islands(), 0u) << "still water costs nothing";
    yard.water.reset();
    yard.Tick(300);
    EXPECT_EQ(yard.At(crate).state, LoosePropState::Resting);
    EXPECT_NEAR(yard.At(crate).position.y, -0.95, 0.05);
}

TEST(LoosePropsTest, ClaySinks) {
    Yard yard;
    yard.ground = -3.0;
    yard.water = 0.0;
    const auto pot = yard.PutInHand("engine_pot", 0.5, 1.5);
    ASSERT_TRUE(yard.props.Release(yard.walkers[0], {0.5, 0.3, 1.6}).ok());
    yard.Tick(600);
    ASSERT_TRUE(yard.props.Find(pot)) << "the water broke its fall";
    EXPECT_EQ(yard.At(pot).state, LoosePropState::Resting);
    EXPECT_LT(yard.At(pot).position.y, -2.7);
}

// --- Players against heavy props ---

TEST(LoosePropsTest, OnlyWhatCannotBePushedBlocks) {
    Yard light;
    light.Put("engine_barrel", 0.5, 2.0);
    light.Tick();
    EXPECT_TRUE(light.props.Blockers(light.walkers).empty());

    Yard heavy(HeavyKinds());
    const auto crate = heavy.Put("engine_crate", 0.5, 2.0);
    heavy.Put("engine_crate", 0.5, 60.0); // too far to matter
    heavy.Tick();
    const auto solids = heavy.props.Blockers(heavy.walkers);
    ASSERT_EQ(solids.size(), 1u);
    EXPECT_EQ(solids[0].key.provider, luminumbra::body::kPropProvider);
    EXPECT_NEAR(solids[0].center.z, heavy.Center(crate).z, 0.001);
    EXPECT_NEAR(solids[0].half_extents.y, 0.25, 0.01);
    EXPECT_EQ(heavy.props.PickUp(heavy.walkers[0], heavy.Center(crate)).refusal,
              PropRefusal::TooHeavy);
}

TEST(LoosePropsTest, AHeavyPropLetsAPlayerInsideItOut) {
    Yard yard(HeavyKinds());
    const auto crate = yard.Put("engine_crate", 0.5, 2.0);
    yard.Tick();
    auto inside = yard.walkers;
    inside[0].feet = {0.5, 0, yard.Center(crate).z};
    EXPECT_TRUE(yard.props.Blockers(inside).empty());
}

TEST(LoosePropsTest, TheNearestHeavyPropsBlockInAFixedOrder) {
    Yard yard(HeavyKinds());
    for (int i = 0; i < 20; ++i)
        yard.Put("engine_pot", -3.5 + (i % 7), 2.0 + (i / 7));
    yard.Tick();
    const auto first = yard.props.Blockers(yard.walkers);
    const auto again = yard.props.Blockers(yard.walkers);
    ASSERT_EQ(first.size(), LooseProps::kMaxBlockers);
    EXPECT_TRUE(std::ranges::equal(
        first, again, [](const auto& a, const auto& b) { return a.key == b.key; }));
}

TEST(LoosePropsTest, APropFallsWhenItsGroundIsDugAway) {
    Yard yard;
    const auto crate = yard.Put("engine_crate", 0.5, 3.0);
    yard.Tick(30);
    yard.ground = -1.0;
    yard.walkers[0].feet.y = -1.0;
    yard.Tick(200);
    EXPECT_EQ(yard.At(crate).state, LoosePropState::Resting);
    EXPECT_NEAR(yard.At(crate).position.y, -0.75, 0.05);
}

TEST(LoosePropsTest, AMovingPropRestsWhenEveryPlayerIsFarAway) {
    Yard yard;
    const auto crate = yard.Put("engine_crate", 0.5, 1.7);
    yard.Tick();
    ASSERT_TRUE(yard.props.Strike(yard.walkers[0], yard.Center(crate)).ok());
    yard.Tick(2);
    ASSERT_EQ(yard.props.Islands(), 1u);
    yard.walkers[0].feet.x = 1000;
    yard.Tick();
    EXPECT_EQ(yard.props.Islands(), 0u);
    EXPECT_EQ(yard.At(crate).state, LoosePropState::Resting);
}

TEST(LoosePropsTest, DamagedRecordsAreRefused) {
    Yard yard;
    const auto crate = yard.Put("engine_crate", 0.5, 1.7);
    yard.Tick();
    ASSERT_TRUE(yard.props.PickUp(yard.walkers[0], yard.Center(crate)).ok());
    const auto good = Encoded(yard.props);
    ASSERT_EQ(good.size(), 2u);
    const auto codec = yard.props.Module().components.front();
    std::string reason;
    EXPECT_TRUE(codec.validate(good, reason)) << reason;
    auto shorter = good;
    shorter[1].bytes.pop_back();
    EXPECT_FALSE(codec.validate(shorter, reason));
    auto state = good;
    state[1].bytes[8] = '\x7f';
    EXPECT_FALSE(codec.validate(state, reason));
    EXPECT_FALSE(codec.validate(std::span(good).subspan(1), reason)) << "no world marker";
}

// --- In a session ---

struct Peer {
    LooseProps* loose = nullptr; // of the session, which can move into a restored world
    [[nodiscard]] LooseProps& props() const {
        return *loose;
    }
    SessionPlayers players;
    std::vector<Luminumbra::World::PlayerAvatar> avatars;
    std::unique_ptr<GameSession> session;
};

class LoosePropSessionTest : public testing::Test {
protected:
    Support::HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    std::uint32_t sequence = 0;

    void SetUp() override {
        jobs.startup(1);
    }
    std::unique_ptr<GameSession> Session(LooseProps* props,
                                         bool persistent,
                                         const char* seed = "1337",
                                         Luminumbra::World::PropKinds played = nullptr) {
        auto game = std::make_unique<GameSession>(OwnerContinuationOptions{
            .owner_continuation = !persistent,
            .body_plan = persistent ? nullptr : Support::SessionBodyPlan()});
        game->SetRootPath(root.root_string());
        game->SetJobSystem(&jobs);
        game->SetActiveRegionsEnabled(true);
        game->SetAetherStateEnabled(!persistent);
        std::string error;
        if (props ? !props->Register(*game, error)
                  : played && !game->RegisterPlayModules(error, std::move(played)))
            throw std::runtime_error(error);
        if (!(persistent ? game->CreateWorld("Props", seed, "default")
                         : game->CreateTransientWorld("Props", seed, "default")))
            throw std::runtime_error(game->GetWorldOpenError());
        return game;
    }
    std::unique_ptr<Peer> Open(bool host = true, Luminumbra::World::PropKinds kinds = Kinds()) {
        auto peer = std::make_unique<Peer>();
        peer->session = Session(nullptr, false, "1337", std::move(kinds));
        peer->loose = peer->session->Props();
        if (!peer->players.Register(*peer->session, Support::SessionPolicy()))
            throw std::runtime_error("Registration failed");
        if (host) // or the target of a checkpoint
            peer->session->ConfigureOwnerContinuation(peer->avatars, 0, false, false);
        return peer;
    }
    static bool Tick(Peer& peer,
                     std::vector<Luminumbra::Net::SessionEvent> events = {},
                     std::vector<Luminumbra::Net::SessionInput> inputs = {}) {
        Luminumbra::Net::SessionTickRecord record;
        record.tick = peer.session->GetSimulationTickCount() + 1;
        record.events = std::move(events);
        record.inputs = std::move(inputs);
        return Support::AdvanceSession(*peer.session, peer.avatars, peer.players, record);
    }
    // A prop that one hand can carry, away from the others.
    static LooseProp Light(const LooseProps& props) {
        for (const auto& prop : props.Near({0, 0, 0}, 400))
            if (props.ShapeOf(prop)->Kilograms() <= LooseProps::kCarryKg &&
                props.Near(props.CenterOf(prop), 2.5).size() == 1)
                return prop;
        throw std::runtime_error("The world has no light prop");
    }
    static std::string Hash(GameSession& session) {
        namespace P = Luminumbra::Persistence;
        const auto result = session.CaptureAuthorityHashes({}, P::AuthorityCaptureParts::Composite);
        return result.capture ? result.capture->composite : std::string{};
    }
};

// Two worlds that apply the same records, with a player on two sides of one prop.
class SharedPropTest : public LoosePropSessionTest {
protected:
    std::unique_ptr<Peer> host, guest;
    LooseProp site;
    glm::dvec3 at{0.0};

    void Meet(const Luminumbra::World::PropKinds& kinds, bool light) {
        host = Open(true, kinds);
        guest = Open(true, kinds);
        ASSERT_TRUE(Tick(*host) && Tick(*guest));
        site = light ? Light(host->props()) : Barrier(*host);
        EXPECT_EQ(guest->props().Find(site.id), site) << "the places follow from the seed";
        at = host->props().CenterOf(site);
        const auto x = static_cast<float>(at.x), z = static_cast<float>(at.z);
        Both({Support::Arrival(1, Support::StandingEye(*host->session, x, z - 1.3f)),
              Support::Arrival(2, Support::StandingEye(*host->session, x + 1.3f, z))});
    }
    void Both(const std::vector<Luminumbra::Net::SessionEvent>& events = {},
              const std::vector<Luminumbra::Net::SessionInput>& inputs = {}) {
        ASSERT_TRUE(Tick(*host, events, inputs) && Tick(*guest, events, inputs));
        ASSERT_EQ(Encoded(guest->props()), Encoded(host->props()));
    }
    void Act(std::uint64_t player, SessionActionKind kind, const glm::dvec3& aim) {
        const auto mm = Value(SessionActionAim(Vec3(aim)));
        Both({}, {{player, JoinSessionInput(SessionAction{++sequence, kind, mm, 0}, {})}});
        for (int i = 0; i < 40 && !HasFatalFailure(); ++i)
            Both();
    }
    SessionActionResult Answer(std::uint64_t player) const {
        const auto* hands = host->players.actions().Find(player);
        return hands ? hands->last_result : SessionActionResult::Unsupported;
    }
    LooseProp Now() const {
        return Value(host->props().Find(site.id));
    }
    // A lone prop too high to step onto from where the first player starts to walk.
    template<class World>
    static LooseProp Barrier(World& world) {
        const auto& props = world.props();
        for (const auto& prop : props.Near({0, 0, 0}, 400)) {
            const auto center = props.CenterOf(prop);
            const auto boxes = props.Boxes(center, 2.5);
            if (props.Near(center, 2.5).size() != 1 || boxes.size() != 1)
                continue;
            const auto& solid = boxes.front().solid;
            const float ground = world.session->GetWorldSystem()->GetTerrainHeightAt(
                static_cast<float>(center.x), static_cast<float>(center.z - 1.3));
            const auto top = static_cast<double>(solid.center.y + solid.half_extents.y);
            if (top - ground > luminumbra::body::kStepUpMm / 1000.0 + 0.1)
                return prop;
        }
        throw std::runtime_error("The world has no lone prop that blocks");
    }
};

TEST_F(SharedPropTest, EveryPlayerOfASessionSeesTheSameProps) {
    ASSERT_NO_FATAL_FAILURE(Meet(Kinds(), true));
    ASSERT_NO_FATAL_FAILURE(Act(1, SessionActionKind::PickUp, at));
    EXPECT_EQ(Answer(1), SessionActionResult::Done);
    EXPECT_EQ(Now().state, LoosePropState::Held);
    ASSERT_NO_FATAL_FAILURE(Act(2, SessionActionKind::PickUp, host->props().CenterOf(Now())));
    EXPECT_EQ(Answer(2), SessionActionResult::Taken);
    ASSERT_NO_FATAL_FAILURE(Act(1, SessionActionKind::Throw, at + glm::dvec3(0, 1.5, 6)));
    EXPECT_EQ(Answer(1), SessionActionResult::Done);
    EXPECT_FALSE(host->props().HeldBy(Luminumbra::World::SessionBodyKey(1).id));
    EXPECT_EQ(Hash(*guest->session), Hash(*host->session));
}

TEST_F(SharedPropTest, SuspensionReleasesThePropInEveryWorld) {
    ASSERT_NO_FATAL_FAILURE(Meet(Kinds(), true));
    ASSERT_NO_FATAL_FAILURE(Act(1, SessionActionKind::PickUp, at));
    const auto key = Luminumbra::World::SessionBodyKey(1);
    ASSERT_TRUE(host->props().HeldBy(key.id));
    ASSERT_NO_FATAL_FAILURE(Both({{Luminumbra::Net::SessionEventKind::Suspend, 1, 1, {}}}));
    EXPECT_TRUE(host->session->BodyIsDown(key));
    EXPECT_FALSE(host->props().HeldBy(key.id));
    EXPECT_FALSE(guest->props().HeldBy(key.id));
    EXPECT_EQ(Hash(*guest->session), Hash(*host->session));
}

TEST_F(SharedPropTest, ADeadPlayerLetsGoOfItsPropInEveryWorld) {
    ASSERT_NO_FATAL_FAILURE(Meet(Kinds(), true));
    ASSERT_NO_FATAL_FAILURE(Act(1, SessionActionKind::PickUp, at));
    const auto key = Luminumbra::World::SessionBodyKey(1);
    ASSERT_TRUE(host->props().HeldBy(key.id));
    const auto feet = host->session->BodyRoster().Find(key)->ledger.state().position_mm;
    for (auto* world : {host.get(), guest.get()}) {
        ASSERT_NE(world->session->Health(), nullptr);
        ASSERT_TRUE(world->session->Health()->Set(key.id, {.health = 1}));
        ASSERT_TRUE(Luminumbra::TestSupport::VisitAndStrike(
            *world->session,
            {.creature = 9,
             .target = key,
             .from_mm = {feet[0], feet[1] + 800, feet[2] + 1200},
             .at_mm = {feet[0], feet[1] + 1000, feet[2] + 200},
             .mass_g = 2'000,
             .closing_mm_s = 5'000}));
    }
    ASSERT_NO_FATAL_FAILURE(Both());
    ASSERT_TRUE(host->session->Health()->Find(key.id)->health.down());
    EXPECT_FALSE(host->props().HeldBy(key.id));
    for (int i = 0; i < 40; ++i)
        ASSERT_NO_FATAL_FAILURE(Both());
    EXPECT_EQ(Hash(*guest->session), Hash(*host->session));
}

TEST_F(SharedPropTest, AHeavyPropStopsAPlayerInEveryWorld) {
    ASSERT_NO_FATAL_FAILURE(Meet(HeavyKinds(), false));
    const auto before = Encoded(host->props());
    const auto boxes = host->props().Boxes(at, 0.5);
    ASSERT_EQ(boxes.size(), 1u);
    const auto& solid = boxes.front().solid;
    // How far the middle of the first avatar, the first of the two to arrive, is from the prop.
    const auto gap = [&] {
        const double x = host->avatars[0].position.x - solid.center.x;
        const double z = host->avatars[0].position.z - solid.center.z;
        const double c = std::cos(solid.yaw);
        const double s = std::sin(solid.yaw);
        return std::hypot(std::max(std::abs(c * x - s * z) - solid.half_extents.x, 0.0),
                          std::max(std::abs(s * x + c * z) - solid.half_extents.z, 0.0));
    };
    const double radius = host->session->BodyPlan()->profile->physical.radius_mm / 1000.0;
    double nearest = gap();
    ASSERT_GT(nearest, radius + 0.2);
    for (int i = 0; i < 90; ++i) {
        auto step =
            Support::WalkBytes(*host->session, Luminumbra::World::SessionBodyKey(1), 0.0f, 1.0f);
        ASSERT_NO_FATAL_FAILURE(Both({}, {{1, std::move(step)}}));
        nearest = std::min(nearest, gap());
    }
    // The prop stands turned, so a player who keeps walking slides round it, but never into it.
    EXPECT_LT(nearest, radius + 0.05) << "it walked up to the prop";
    EXPECT_GT(nearest, radius - 0.02) << "it did not walk through";
    EXPECT_EQ(Encoded(host->props()), before) << "it did not push the prop";
    EXPECT_EQ(Hash(*guest->session), Hash(*host->session));
}

// The keys of the body itself, which every world has.
class BodyPropTest : public SharedPropTest {
protected:
    void Press(std::uint8_t verb, std::uint8_t sector = 0) {
        namespace body = luminumbra::body;
        const auto* entry = host->session->BodyRoster().Find(Luminumbra::World::SessionBodyKey(1));
        ASSERT_TRUE(entry);
        const auto& state = entry->ledger.state();
        auto poll = SessionWalkInput(state, 0.0f, 0.0f);
        body::BodyEdge edge;
        edge.verb_namespace = body::verbs::kHandling;
        edge.verb = verb;
        edge.sector = sector;
        // A grab always names something. For a carrier that is the prop in the arms.
        if (verb == luminumbra::body::verbs::kGrab)
            edge.target = luminumbra::body::BodyKey{luminumbra::body::BodyKind::Other, Now().id, 1};
        poll.edges.push_back(edge);
        body::BodyIntentV1 command;
        ASSERT_EQ(luminumbra::ai::SealLocalInput(
                      *host->session->BodyPlan()->profile, state, poll, command),
                  luminumbra::ai::WishStatus::Ready);
        Both({}, {{1, EncodeSessionIntents({&command, 1})}});
    }
    // A step to the prop, which an arm must reach.
    void Approach() {
        auto step =
            Support::WalkBytes(*host->session, Luminumbra::World::SessionBodyKey(1), 0.0f, 1.0f);
        for (int i = 0; i < 60 && at.z - host->avatars[0].position.z > 0.8; ++i) {
            ASSERT_NO_FATAL_FAILURE(Both({}, {{1, std::move(step)}}));
            step = Support::WalkBytes(
                *host->session, Luminumbra::World::SessionBodyKey(1), 0.0f, 1.0f);
        }
    }
    int Hits() const {
        int hits = 0;
        for (const auto& entry : host->session->CombatLog())
            for (const auto& impact : entry.report.impacts)
                hits += impact.id.target.id == site.id;
        return hits;
    }
};

TEST_F(BodyPropTest, ASwingMovesAPropOnceInEveryWorld) {
    ASSERT_NO_FATAL_FAILURE(Meet(Kinds(), true));
    ASSERT_NO_FATAL_FAILURE(Approach());
    const auto before = Now();
    ASSERT_NO_FATAL_FAILURE(Press(luminumbra::body::verbs::kMelee, 1));
    for (int i = 0; i < 40 && !HasFatalFailure(); ++i)
        Both();
    EXPECT_EQ(Hits(), 1);
    // It can break, and then its pieces lie there.
    const auto after = host->props().Find(site.id);
    EXPECT_TRUE(!after || after->position != before.position);
    EXPECT_EQ(Hash(*guest->session), Hash(*host->session));
}

TEST_F(BodyPropTest, TheThrowKeyThrowsTheCarriedProp) {
    ASSERT_NO_FATAL_FAILURE(Meet(Kinds(), true));
    ASSERT_NO_FATAL_FAILURE(Act(1, SessionActionKind::PickUp, at));
    ASSERT_EQ(Now().state, LoosePropState::Held);
    ASSERT_NO_FATAL_FAILURE(Press(luminumbra::body::verbs::kThrow));
    EXPECT_NE(Now().state, LoosePropState::Held);
    EXPECT_GT(Now().velocity.z, 1.0f) << "ahead of the player";
    EXPECT_EQ(host->session->CombatLog().back().report.prop_releases.size(), 1u);
}

TEST_F(BodyPropTest, TheGrabKeySetsTheCarriedPropDown) {
    ASSERT_NO_FATAL_FAILURE(Meet(Kinds(), true));
    ASSERT_NO_FATAL_FAILURE(Act(1, SessionActionKind::PickUp, at));
    ASSERT_EQ(Now().state, LoosePropState::Held);
    ASSERT_NO_FATAL_FAILURE(Press(luminumbra::body::verbs::kGrab));
    for (int i = 0; i < 40 && !HasFatalFailure(); ++i)
        Both();
    EXPECT_NE(Now().state, LoosePropState::Held);
    const auto way = host->props().CenterOf(Now()) - glm::dvec3(host->avatars[0].position);
    EXPECT_LT(std::hypot(way.x, way.z), 2.0);
}

// A world that a prop tumbles through, and one that joins it from a checkpoint.
class JoinedPropTest : public LoosePropSessionTest {
protected:
    std::unique_ptr<Peer> host, joined;
    std::unique_ptr<RestoredCheckpointWorld> world;

    void StartATumble() {
        host = Open();
        ASSERT_TRUE(Tick(*host));
        const auto at = host->props().CenterOf(Light(host->props()));
        const auto eye = Support::StandingEye(
            *host->session, static_cast<float>(at.x), static_cast<float>(at.z) - 1.3f);
        const auto act = [](std::uint32_t order, SessionActionKind kind, const glm::dvec3& aim) {
            const auto mm = Value(SessionActionAim(Vec3(aim)));
            return JoinSessionInput(SessionAction{order, kind, mm, 0}, {});
        };
        ASSERT_TRUE(Tick(*host, {Support::Arrival(1, eye)}));
        ASSERT_TRUE(Tick(*host, {}, {{1, act(1, SessionActionKind::PickUp, at)}}));
        // Hands need a moment between two actions.
        for (int i = 0; i < 6; ++i)
            ASSERT_TRUE(Tick(*host));
        ASSERT_TRUE(
            Tick(*host, {}, {{1, act(2, SessionActionKind::Throw, at + glm::dvec3(0, 1.5, 6))}}));
        ASSERT_TRUE(Tick(*host));
        ASSERT_GT(host->props().Islands(), 0u) << "it must still move";
    }
    void Join() {
        RuntimeCheckpointReport report;
        std::string bytes, error;
        const auto frozen = RuntimeCheckpoint::Capture(*host->session, report);
        ASSERT_TRUE(frozen) << report.error;
        ASSERT_TRUE(frozen->Encode(bytes, report)) << report.error;
        joined = Open(false);
        world = RuntimeCheckpoint::Restore(bytes, std::move(joined->session), root.path(), report);
        ASSERT_TRUE(world) << report.error;
        ASSERT_TRUE(joined->players.BindRestored(world->session(), error)) << error;
    }
    bool TickBoth() {
        Luminumbra::Net::SessionTickRecord record;
        record.tick = host->session->GetSimulationTickCount() + 1;
        return Support::AdvanceSession(*host->session, host->avatars, host->players, record) &&
               Support::AdvanceSession(world->session(), world->avatars(), joined->players, record);
    }
};

TEST_F(JoinedPropTest, AJoiningPlayerReceivesARunningTumble) {
    ASSERT_NO_FATAL_FAILURE(StartATumble());
    ASSERT_NO_FATAL_FAILURE(Join());
    EXPECT_EQ(Encoded(joined->props()), Encoded(host->props()));
    EXPECT_EQ(joined->props().Islands(), host->props().Islands());
    for (int i = 0; i < 60; ++i) {
        ASSERT_TRUE(TickBoth());
        ASSERT_EQ(Encoded(joined->props()), Encoded(host->props())) << i;
    }
}

class SavedPropTest : public LoosePropSessionTest {
protected:
    LooseProps props;
    std::unique_ptr<GameSession> session;

    void SetUp() override {
        LoosePropSessionTest::SetUp();
        props.SetKinds(Kinds());
        session = Session(&props, true);
        ASSERT_TRUE(TickOnce(*session));
    }
    static bool TickOnce(GameSession& game) {
        return game.TickSimulation(game.GetSimulationClock().fixed_dt()) == 1u;
    }
};

TEST_F(SavedPropTest, ASaveKeepsMovedProps) {
    const auto site = Light(props);
    const auto at = props.CenterOf(site);
    const PropWalker hand{.body = 9, .feet = {at.x, site.ground, at.z - 1.2}};
    ASSERT_TRUE(props.Strike(hand, at).ok());
    ASSERT_TRUE(TickOnce(*session)); // nobody is near, so it rests at once
    const auto records = Encoded(props);
    ASSERT_EQ(records.size(), 2u);
    const auto save = root.path() / "moved";
    ASSERT_TRUE(session->SaveWorldStateTo(save, nullptr, true));
    ASSERT_TRUE(props.Strike(hand, at).ok());
    ASSERT_TRUE(session->LoadWorldStateFrom(save)) << session->GetWorldOpenError();
    EXPECT_EQ(Encoded(props), records);
    ASSERT_TRUE(TickOnce(*session));
    EXPECT_EQ(Encoded(props), records);
    EXPECT_FALSE(props.Near({0, 0, 0}, 400).empty());
}

TEST_F(SavedPropTest, AWorldThatWasSavedWithoutPropsStaysWithoutThem) {
    ASSERT_FALSE(props.Near({0, 0, 0}, 400).empty());
    LooseProps none; // no kinds, so its world has no props
    const auto old = Session(&none, true, "4242");
    ASSERT_TRUE(TickOnce(*old));
    // A save without any changed ground still counts as a new world.
    const auto spawn = old->GetMetadata().spawnPoint;
    const float ground = old->GetWorldSystem()->GetTerrainHeightAt(spawn.x, spawn.z);
    ASSERT_TRUE(old->EditTerrain({spawn.x, ground, spawn.z}, 2, false));
    EXPECT_TRUE(Encoded(none).empty());
    const auto before = root.path() / "before";
    ASSERT_TRUE(old->SaveWorldStateTo(before, nullptr, true));
    ASSERT_TRUE(session->LoadWorldStateFrom(before)) << session->GetWorldOpenError();
    ASSERT_TRUE(TickOnce(*session));
    EXPECT_TRUE(props.Near({0, 0, 0}, 400).empty());
    EXPECT_TRUE(Encoded(props).empty());
}

} // namespace
