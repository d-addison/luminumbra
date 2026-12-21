#include "persistence/PropState.h"
#include "props/PropCodec.h"
#include "systems/PropIsland.h"
#include <gtest/gtest.h>

namespace {
using namespace Luminumbra::Props;
using Luminumbra::Systems::PropIsland;
const auto key = std::pair{std::string("fixture"), std::string("piece")};
Defaults FixtureDefaults() {
    Defaults d;
    d.baseline = Digest("baseline");
    d.parts[key][Tag::Body][0] = {1000, 0, 0, 0, 0};
    d.parts[key][Tag::Light][0] = {1000, 1, 0, 0, 0, 100};
    return d;
}
Record Piece(Id id, Region region = {-1, 2}) {
    Record r;
    r.id = r.group = id;
    r.generation = r.revision = 1;
    r.owner = region;
    r.creation = {key.first, key.second, Source::Player, {-2, 33}, id, 1, 1, 0, 25};
    r.components = FixtureDefaults().parts.at(key);
    return r;
}
State Fixture() {
    State s;
    s.identity.authority = Digest("density1000");
    s.identity.simulation = PropIsland::Profile();
    s.identity.baseline = Digest("baseline");
    s.identity.scripts = Digest("");
    s.roots = {Piece(1), Piece(2, {0, 0})};
    s.allocator = 3;
    return s;
}
Delta Next(const State& s) {
    Delta d;
    d.identity = s.identity;
    d.base = s.sequence;
    d.sequence = s.sequence + 1;
    d.tick = s.tick + 1;
    d.allocator = s.allocator;
    Change c;
    c.operation = Operation::Update;
    c.id = 1;
    c.previous = s.roots[0].revision;
    c.revision = c.previous + 1;
    c.generation = 1;
    c.feedback = 10;
    d.changes.push_back(c);
    return d;
}

TEST(PropProjection, StoryRoundTripsWithoutBakingClientTimeIntoAuthority) {
    const auto defaults = FixtureDefaults();
    auto state = Fixture();
    EXPECT_EQ(StoryState::Quantize(0), 0);
    EXPECT_EQ(StoryState::Quantize(.5f), 128);
    EXPECT_EQ(StoryState::Quantize(1), 255);
    EXPECT_THROW(static_cast<void>(StoryState::Quantize(-1)), std::invalid_argument);
    state.tick = 73;
    auto& root = state.roots.front();
    root.creation.birth_tick = state.tick;
    const auto plain = Canonical(state);
    ASSERT_FALSE(plain.empty());
    root.story = {20, 81, 17, 254, 128, StoryState::decay};
    const auto encoded = Canonical(state);
    ASSERT_EQ(encoded.size(), plain.size() + 8);
    const auto before = Digest(encoded);
    Checkpoint saved;
    ASSERT_TRUE(Compact(state, defaults, saved));
    State restored;
    ASSERT_TRUE(Resolve(saved, defaults, state.identity, restored));
    ASSERT_EQ(restored.roots, state.roots);
    const auto client = restored.roots.front().Placement();
    EXPECT_EQ(client.At(72), root.story);
    EXPECT_EQ(client.At(73 + 1799), root.story);
    const auto aged = client.At(73 + 5400);
    EXPECT_EQ(aged, (StoryState{21, 84, 17, 254, 128, StoryState::decay}));
    EXPECT_EQ(client.At(UINT64_MAX), (StoryState{255, 255, 17, 254, 128, StoryState::decay}));
    EXPECT_EQ(client.At(73), root.story);
    EXPECT_EQ(Digest(Canonical(restored)), before);
    Checkpoint after;
    ASSERT_TRUE(Compact(restored, defaults, after));
    EXPECT_EQ(after.pages, saved.pages);
    EXPECT_EQ(after.index, saved.index);

    auto change = Next(restored);
    change.changes.front().story = StoryState{.damage = 255};
    ASSERT_TRUE(Apply(restored, EncodeDelta(change), defaults));
    EXPECT_EQ(restored.roots.front().story.FractureWeight(), 1.f);
    change = Next(restored);
    change.changes.front().story = StoryState{};
    ASSERT_TRUE(Apply(restored, EncodeDelta(change), defaults));
    EXPECT_EQ(restored.roots.front().Placement().At(UINT64_MAX), StoryState{});
    root.story.reserved = 1;
    EXPECT_TRUE(Canonical(state).empty());
    root.story = {.flags = 128};
    EXPECT_TRUE(Canonical(state).empty());
}

TEST(PropProjection, CanonicalPagesRegionsAndIdentity) {
    const auto defaults = FixtureDefaults();
    auto s = Fixture();
    for (Id i = 3; i <= 131; ++i)
        s.roots.push_back(Piece(i));
    s.allocator = 132;
    const Region west{-1, 2}, east{0, 0};
    const auto base = Canonical(s);
    ASSERT_FALSE(base.empty());
    const auto local = Canonical(s, west), remote = Canonical(s, east);
    Checkpoint a, b;
    ASSERT_TRUE(Compact(s, defaults, a));
    EXPECT_EQ(a.pages.size(), 3u);
    std::ranges::reverse(s.roots);
    EXPECT_EQ(base, Canonical(s));
    ASSERT_TRUE(Compact(s, defaults, b));
    EXPECT_EQ(a.index, b.index);
    EXPECT_EQ(a.pages, b.pages);
    State restored;
    ASSERT_TRUE(Resolve(a, defaults, s.identity, restored));
    EXPECT_EQ(base, Canonical(restored));
    EXPECT_EQ(local, Canonical(restored, west));
    s.roots.front().components.at(Tag::Light).at(0)[0] = 900;
    EXPECT_NE(local, Canonical(s, west));
    EXPECT_EQ(remote, Canonical(s, east));
    EXPECT_NE(base, Canonical(s));
    s.identity.authority = Digest("density1001");
    EXPECT_NE(remote, Canonical(s, east));
    EXPECT_FALSE(Compatible(s.identity, restored.identity));
    const auto prior = Canonical(restored);
    EXPECT_FALSE(Resolve(a, defaults, s.identity, restored));
    EXPECT_EQ(prior, Canonical(restored));
    RecordProperty("resolved_sha256", Digest(base));
}

TEST(PropProjection, ResetAndVisibleSequenceSurviveCompaction) {
    auto s = Fixture();
    const auto defaults = FixtureDefaults();
    auto change = Next(s);
    change.changes[0].values[Tag::Light][0] = {200, 1, 0, 0, 0, 50};
    change.command = Receipt{3, 11, 1, 1, 1, 1, 0};
    const auto bytes = EncodeDelta(change);
    ASSERT_TRUE(Apply(s, bytes, defaults));
    EXPECT_FALSE(Apply(s, bytes, defaults));
    Receipt prior;
    EXPECT_EQ(Lookup(s, 3, 11, prior), Request::Duplicate);
    EXPECT_EQ(prior, *change.command);
    EXPECT_EQ(Lookup(s, 3, 10, prior), Request::Stale);
    EXPECT_EQ(Lookup(s, 3, 12, prior), Request::New);
    auto reset = Next(s);
    EXPECT_TRUE(EncodeDelta(reset).empty());
    reset.changes.front().reset = 1u << (static_cast<unsigned>(Tag::Light) - 1);
    auto truncated = EncodeDelta(reset);
    ASSERT_FALSE(truncated.empty());
    truncated.pop_back();
    const auto before = Canonical(s);
    EXPECT_FALSE(Apply(s, truncated, defaults));
    auto mismatch = reset;
    mismatch.identity.capabilities = 1;
    EXPECT_FALSE(Apply(s, EncodeDelta(mismatch), defaults));
    EXPECT_EQ(before, Canonical(s));
    ASSERT_TRUE(Apply(s, EncodeDelta(reset), defaults));
    EXPECT_EQ(s.roots.front().components, Piece(1).components);
    ASSERT_EQ(s.pending.size(), 2u);
    EXPECT_EQ(s.pending[1].ordinal, 2u);
    EXPECT_EQ(s.pending[1].feedback, 10u);
    Checkpoint checkpoint;
    ASSERT_TRUE(Compact(s, defaults, checkpoint));
    State copy;
    ASSERT_TRUE(Resolve(checkpoint, defaults, s.identity, copy));
    EXPECT_EQ(Canonical(copy), Canonical(s));
    EXPECT_EQ(copy.pending, s.pending);
    EXPECT_EQ(Lookup(copy, 3, 11, prior), Request::Duplicate);
}

TEST(PropProjection, CreateMoveRemoveAndRetainTerminalRevision) {
    auto s = Fixture();
    const auto defaults = FixtureDefaults();
    auto create = Next(s);
    auto& c = create.changes[0];
    c.operation = Operation::Create;
    c.id = 3;
    c.previous = 0;
    c.revision = 1;
    c.creation = Piece(3);
    c.creation->creation.birth_tick = create.tick;
    create.allocator = 4;
    ASSERT_TRUE(Apply(s, EncodeDelta(create), defaults));
    EXPECT_EQ(s.roots.back().creation.cost, 25u);
    auto transfer = Next(s);
    auto& t = transfer.changes[0];
    t.operation = Operation::Transfer;
    t.destination = Region{-4, -7};
    t.id = 3;
    ASSERT_TRUE(Apply(s, EncodeDelta(transfer), defaults));
    EXPECT_EQ(s.roots.back().owner, *t.destination);
    auto remove = Next(s);
    auto& r = remove.changes[0];
    r.operation = Operation::Remove;
    r.reason = 4;
    r.id = 3;
    r.previous = 2;
    r.revision = 3;
    ASSERT_TRUE(Apply(s, EncodeDelta(remove), defaults));
    Checkpoint pages;
    ASSERT_TRUE(Compact(s, defaults, pages));
    State copy;
    ASSERT_TRUE(Resolve(pages, defaults, s.identity, copy));
    const auto it = std::ranges::find(copy.roots, 3u, &Record::id);
    ASSERT_NE(it, copy.roots.end());
    EXPECT_EQ(it->decision, Decision::Removed);
    EXPECT_EQ(it->revision, 3u);
    EXPECT_EQ(it->reason, 4u);
    EXPECT_TRUE(it->components.empty());
    auto stale = Next(s);
    auto& update = stale.changes[0];
    update.id = 3;
    update.previous = 3;
    update.revision = 4;
    update.values[Tag::Body][0] = {1000, 1, 0, 0, 0};
    EXPECT_FALSE(Apply(copy, EncodeDelta(stale), defaults));
}

TEST(PropProjection, RefuseCorruptClosureWithoutPublishing) {
    auto s = Fixture();
    auto defaults = FixtureDefaults();
    Checkpoint good;
    ASSERT_TRUE(Compact(s, defaults, good));
    State live = Fixture();
    live.tick = 25;
    const auto before = Canonical(live);
    for (int kind = 0; kind < 5; ++kind) {
        auto bad = good;
        if (kind == 0)
            bad.pages.begin()->second.pop_back();
        if (kind == 1)
            bad.pages.erase(bad.pages.begin());
        if (kind == 2)
            bad.pages["orphan"] = "x";
        if (kind == 3)
            bad.index[std::string_view("luminumbra.prop_state.v1").size()] = 2;
        if (kind == 4)
            bad.index.push_back('x');
        EXPECT_FALSE(Resolve(bad, defaults, s.identity, live));
        EXPECT_EQ(before, Canonical(live));
    }
    defaults.parts.at(key).at(Tag::Body).at(0)[0] = 999;
    EXPECT_FALSE(Resolve(good, defaults, s.identity, live));
    s.roots.push_back(s.roots[0]);
    EXPECT_TRUE(Canonical(s).empty());
    s.roots.pop_back();
    s.roots[0].components[Tag::Custody][0] = {2, 0, 0, 1000, 1};
    s.roots[1].components[Tag::Custody][0] = {1, 0, 0, 1000, 1};
    EXPECT_TRUE(Canonical(s).empty());
    s = Fixture();
    s.roots[0].components[Tag::Body][0].pop_back();
    EXPECT_TRUE(Canonical(s).empty());
    s = Fixture();
    s.roots[0].components[static_cast<Tag>(31)][0] = {1};
    EXPECT_TRUE(Canonical(s).empty());
    s = Fixture();
    s.roots[0].components[Tag::Motion][0] = Row(16, 0);
    EXPECT_TRUE(Canonical(s).empty());
    s.roots[0].components[Tag::Motion][0][9] = std::bit_cast<std::uint32_t>(1.0f);
    ASSERT_FALSE(Canonical(s).empty());
    s.roots[0].components[Tag::Motion][0][3] = std::bit_cast<std::uint32_t>(0.001f);
    EXPECT_TRUE(Canonical(s).empty());
}

TEST(PropProjection, NoLegacySuffixAndIndependentSolverAttachment) {
    Luminumbra::Persistence::AuthorityContributorRegistry registry;
    PropContribution contributor;
    ASSERT_TRUE(registry.Register(contributor));
    EXPECT_TRUE(registry.SerializeCanonicalState().empty());
    EXPECT_TRUE(Compatible({}, {}));
    auto s = Fixture();
    EXPECT_FALSE(Compatible({}, s.identity));
    auto empty = s;
    empty.roots.clear();
    empty.allocator = 1;
    Checkpoint pages;
    ASSERT_TRUE(Compact(empty, FixtureDefaults(), pages));
    EXPECT_FALSE(pages.index.empty());
    EXPECT_TRUE(pages.pages.empty());
    ASSERT_TRUE(contributor.Stage(s));
    const auto before = registry.SerializeCanonicalState();
    ASSERT_FALSE(before.empty());
    using namespace Luminumbra::Systems;
    PropScene scene;
    scene.floor_material_id = "block";
    PropBody body;
    body.id = body.group = body.part = 1;
    body.mass_g = body.part_mass_g = 1000;
    body.position = {0, 2, 0};
    PropSolid solid;
    solid.material_id = "block";
    solid.half_extent = {0.05f, 0.05f, 0.05f};
    body.solids.push_back(solid);
    scene.bodies.push_back(body);
    const auto material = [](std::string_view) {
        return PropMaterial{1000, 500, 0};
    };
    PropIsland island, restored;
    ASSERT_TRUE(island.Open(scene, material));
    PropStep step;
    ASSERT_TRUE(island.Step(1, {}, {}, step));
    s.tick = 1;
    s.islands[2] = island.Capture();
    EXPECT_TRUE(Canonical(s).empty());
    EXPECT_FALSE(Compact(s, FixtureDefaults(), pages));
    s.islands.clear();
    s.islands[1] = island.Capture();
    auto mismatch = s;
    mismatch.roots[0].components[Tag::Body][0][0] = 1001;
    EXPECT_TRUE(Canonical(mismatch).empty());
    auto other = scene;
    other.bodies.front().group = 2;
    ASSERT_TRUE(restored.Open(other, material));
    mismatch = s;
    mismatch.islands.at(1) = restored.Capture();
    EXPECT_TRUE(Canonical(mismatch).empty());
    auto truncated = s.islands.at(1);
    truncated.resize(truncated.size() - 72);
    truncated += Digest(truncated);
    EXPECT_FALSE(PropIsland::Inspect(truncated));
    ASSERT_TRUE(contributor.Stage(s));
    EXPECT_NE(before, registry.SerializeCanonicalState());
    ASSERT_TRUE(Compact(s, FixtureDefaults(), pages));
    State copy;
    ASSERT_TRUE(Resolve(pages, FixtureDefaults(), s.identity, copy));
    ASSERT_TRUE(restored.Restore(scene, material, copy.islands.at(1)));
    ASSERT_TRUE(island.Step(2, {}, {}, step));
    ASSERT_TRUE(restored.Step(2, {}, {}, step));
    EXPECT_EQ(island.Capture(), restored.Capture());
}
} // namespace
