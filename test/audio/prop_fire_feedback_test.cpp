#include <gtest/gtest.h>

#include "app/FrameAudioState.h"
#include "audio/PropAudioDrive.h"
#include "persistence/PropCombustion.h"
#include "systems/FireSpreadSystem.h"

#include <array>
#include <map>

namespace {
namespace C = Luminumbra::Components;
using namespace Luminumbra::Persistence;
using namespace luminumbra::sim;
using State = C::BurnState;

struct Materials final : C::BurnMaterials {
    const C::BurnMaterial wood{600, 300, 100, 1000, 900, 3};
    const C::BurnMaterial wick{600, 200, 200, 600, 300, 0};
    const C::BurnMaterial inert{};
    const C::BurnMaterial* Lookup(std::string_view id) const override {
        if (id == "wood")
            return &wood;
        if (id == "wick")
            return &wick;
        return id == "stone" ? &inert : nullptr;
    }
};

struct BurnFieldTrace : testing::Test {
    entt::registry reg;
    Materials rows;
    entt::entity Spawn(std::uint64_t id,
                       float x,
                       std::uint16_t moisture = 0,
                       const std::string& material = "wood") {
        auto e = reg.create();
        reg.emplace<C::SimulationIdentityComponent>(e, id);
        reg.emplace<C::TransformComponent>(e).position.x = x;
        auto& fuel = reg.emplace<C::CombustibleComponent>(e);
        fuel.moisture_milli = moisture;
        fuel.fuel_milli = rows.Resolve(material)->capacity_milli;
        reg.emplace<C::PropCombustionComponent>(e, material, true);
        return e;
    }
    auto Tick(std::uint64_t tick,
              std::span<const FireAction> actions = {},
              std::span<const FireIgnitionSource> strikes = {}) {
        return RunFireSpreadOnTick<true>(reg, tick, {}, strikes, {}, nullptr, {&rows, actions});
    }
    auto& Fuel(entt::entity e) {
        return reg.get<C::CombustibleComponent>(e);
    }
    auto& Prop(entt::entity e) {
        return reg.get<C::PropCombustionComponent>(e);
    }
    auto Save(entt::entity e) {
        return EncodePropCombustion(Fuel(e), Prop(e), rows);
    }
    const std::array<FireAction, 1> light{{{7, 42, true, false, 900}}};
    const std::array<FireAction, 1> quench{{{7, 42, true, true, 0}}};
};

TEST_F(BurnFieldTrace, SaturatedControlAndIncrementalFuel) {
    const auto dry = Spawn(2, 0);
    const auto wet = Spawn(1, 0, 1000);
    const FireIgnitionSource strikes[2]{};
    Tick(1, {}, strikes);
    EXPECT_EQ(Fuel(wet).state(), State::Unburnt);
    EXPECT_EQ(Fuel(dry).state(), State::Burning);
    Tick(2);
    EXPECT_EQ(Fuel(dry).fuel_milli, 500);
    EXPECT_EQ(Prop(dry).char_milli, 150);
    EXPECT_EQ(Prop(wet).heat_milli, 0);
}

TEST_F(BurnFieldTrace, PermissionsInertAndExposure) {
    const auto source = Spawn(7, 0);
    const auto stone = Spawn(8, 0, 0, "stone");
    auto denied = light;
    denied.front().permitted = false;
    EXPECT_TRUE(Tick(1, denied).transitions.empty());
    Prop(source).ignition_permitted = false;
    EXPECT_EQ(Tick(2, light).ignited, 0);
    EXPECT_EQ(Prop(source).heat_milli, 0);
    Prop(source).ignition_permitted = true;
    EXPECT_EQ(Tick(3).ignited, 0);
    Fuel(source).moisture_milli = 800;
    EXPECT_EQ(Tick(4, light).ignited, 0);
    EXPECT_GT(Prop(source).heat_milli, 0);
    Fuel(source).moisture_milli = 0;
    ASSERT_EQ(Tick(5, light).ignited, 1);
    Tick(6);
    EXPECT_EQ(Fuel(stone).state(), State::Unburnt);
    Fuel(source).moisture_milli = 1000;
    Tick(7);
    EXPECT_EQ(Fuel(source).state(), State::Unburnt);
    EXPECT_EQ(Fuel(source).fuel_milli, 500);
}

TEST_F(BurnFieldTrace, StableOneEdgeAndWetAttenuation) {
    auto c = Spawn(5, 2);
    auto b = Spawn(4, 1);
    auto a = Spawn(7, 0);
    auto other = Spawn(3, 0);
    auto damp = Spawn(9, -1, 800);
    auto wick = Spawn(10, 1, 0, "wick");
    const auto first = Tick(1, light);
    ASSERT_EQ(first.transitions.size(), 1u);
    EXPECT_EQ(Prop(a).ignition_source, 42u);
    EXPECT_EQ(Fuel(b).state(), State::Unburnt);
    const auto second = Tick(2);
    ASSERT_EQ(second.transitions.size(), 3u);
    EXPECT_EQ(second.transitions[0].id, 3u);
    EXPECT_EQ(second.transitions[1].id, 4u);
    EXPECT_EQ(second.transitions[2].id, 10u);
    EXPECT_EQ(Fuel(other).state(), State::Burning);
    EXPECT_EQ(Fuel(c).state(), State::Unburnt);
    EXPECT_EQ(Fuel(damp).state(), State::Unburnt);
    EXPECT_EQ(Prop(damp).heat_milli, 100u);
    EXPECT_EQ(Fuel(wick).burn_ticks_remaining, 3u);
    EXPECT_EQ(Prop(b).ignition_source, 7u);
    Tick(3);
    EXPECT_EQ(Prop(c).ignition_source, 4u);
    EXPECT_EQ(Fuel(c).state(), State::Burning);
    EXPECT_EQ(Fuel(wick).fuel_milli, 400u);
    EXPECT_EQ(Prop(wick).char_milli, 100u);
}

TEST_F(BurnFieldTrace, ExtinguishResumeBurnOutAndRoundTrip) {
    const auto e = Spawn(7, 0, 123);
    Tick(1, light);
    Tick(2);
    ASSERT_EQ(Tick(3, quench).transitions.size(), 1u);
    EXPECT_EQ(Fuel(e).state(), State::Unburnt);
    EXPECT_EQ(Fuel(e).fuel_milli, 500);
    EXPECT_EQ(Prop(e).char_milli, 150);
    EXPECT_EQ(Prop(e).heat_milli, 0);
    Tick(4, light);
    ASSERT_EQ(Fuel(e).burn_ticks_remaining, 5u);
    Tick(5);
    const auto mid = Save(e);
    const auto decoded = DecodePropCombustion(mid, rows);
    if (!decoded.has_value())
        FAIL() << "the mid-burn row did not decode";
    const auto restored = *decoded;
    const auto finish = [&]() {
        for (unsigned tick = 6; tick < 9; ++tick)
            EXPECT_TRUE(Tick(tick).transitions.empty());
        auto stats = Tick(9);
        EXPECT_EQ(stats.burnt_out, 1);
        EXPECT_EQ(Fuel(e).fuel_milli, 0);
        EXPECT_EQ(Prop(e).char_milli, 900);
        EXPECT_EQ(Prop(e).transition, 4u);
        EXPECT_EQ(Prop(e).ember_ticks_remaining, 3);
        return Save(e);
    };
    const auto burnt = finish();
    Fuel(e) = restored.fuel;
    Prop(e) = restored.prop;
    EXPECT_EQ(Save(e), mid);
    EXPECT_EQ(finish(), burnt);
    ASSERT_TRUE(DecodePropCombustion(burnt, rows));
    for (unsigned tick = 10; tick <= 12; ++tick)
        EXPECT_TRUE(Tick(tick, light).transitions.empty());
    EXPECT_EQ(Prop(e).heat_milli, 0);
    EXPECT_EQ(Prop(e).ember_ticks_remaining, 0);
    EXPECT_EQ(Fuel(e).state(), State::Burnt);
    for (std::size_t n = 0; n < mid.size(); ++n)
        EXPECT_FALSE(DecodePropCombustion(std::string_view(mid).substr(0, n), rows));
    EXPECT_FALSE(DecodePropCombustion(mid + "x", rows));
    auto corrupt = mid;
    corrupt[0] = 2;
    EXPECT_FALSE(DecodePropCombustion(corrupt, rows));
    corrupt = mid;
    corrupt[3] = 'W';
    EXPECT_FALSE(DecodePropCombustion(corrupt, rows));
}

TEST_F(BurnFieldTrace, RefusesInvalidJoinBeforeSpendingFuel) {
    const auto a = Spawn(7, 0);
    Tick(1, light);
    const auto saved = Save(a);
    const auto b = Spawn(8, 1);
    for (const std::string id : {"", "_bad", "a-b", "A", "1", "unknown"}) {
        Prop(b).material_id = id;
        EXPECT_THROW(Tick(2), std::invalid_argument);
        EXPECT_EQ(Save(a), saved);
    }
    EXPECT_FALSE(Luminumbra::Props::ValidId(std::string(65, 'a')));
    EXPECT_TRUE(Luminumbra::Props::ValidId(std::string(64, 'a')));
    Prop(b).material_id = "wood";
    EXPECT_THROW(RunFireSpreadOnTick(reg, 2), std::invalid_argument);
    // One burning source plus 512 strikes exceeds the pair budget by one.
    std::array<FireIgnitionSource, 512> many{};
    EXPECT_THROW(Tick(2, {}, many), std::length_error);
    EXPECT_EQ(Save(a), saved);
    EXPECT_EQ(Tick(2, {}, std::span{many}.first(511)).prop_neighbor_tests, 512u);
}

TEST_F(BurnFieldTrace, FeedbackCoverage) {
    using namespace Luminumbra::Client::PropAudio;
    PartSound sound;
    sound.material_id = "wood";
    const Site site{7, 1, "fire"};
    float hz = 200;
    for (auto layer : {Layer::Ignite, Layer::Extinguish, Layer::BurnOut, Layer::Fire}) {
        sound.layers[layer] = Recipe{480, 120, 0.4f, 1, 0.5f, hz, {}, false};
        hz += 75;
    }
    const auto e = Spawn(7, 0);
    Luminumbra::Client::App::FrameAudioState frame;
    std::size_t diffs = 0, covered = 0;
    for (unsigned tick = 101; tick < 113; ++tick) {
        const auto before = Fuel(e).state();
        const auto stats = tick == 101 || tick == 104 ? Tick(tick, light)
                           : tick == 103              ? Tick(tick, quench)
                                                      : Tick(tick);
        const auto after = Fuel(e).state();
        const auto authoritative = Save(e);
        const auto visible = PresentFire(sound, site, {}, tick, Fuel(e), Prop(e), true, true);
        const auto culled = PresentFire(sound, site, {}, tick, Fuel(e), Prop(e), false, false);
        EXPECT_EQ(Save(e), authoritative);
        EXPECT_FALSE(culled.light);
        EXPECT_EQ(culled.ember_glow, 0);
        EXPECT_EQ(visible.ember_glow > 0,
                  after == State::Burning || Prop(e).ember_ticks_remaining != 0);
        EXPECT_LE(visible.ember_glow, 1);
        if (tick == 103) {
            EXPECT_GT(visible.char_fraction, 0);
            EXPECT_EQ(visible.ember_glow, 0);
        }
        if (tick == 110) {
            EXPECT_FLOAT_EQ(visible.ember_glow, .0625f);
        }
        EXPECT_EQ(visible.light.has_value(), after == State::Burning);
        EXPECT_EQ(visible.crackle.has_value(), after == State::Burning);
        EXPECT_EQ(culled.crackle.has_value(), visible.crackle.has_value());
        ASSERT_EQ(stats.transitions.size(), before == after ? 0u : 1u);
        if (before != after) {
            ++diffs;
            const auto& change = stats.transitions.front();
            EXPECT_EQ(change.before, before);
            EXPECT_EQ(change.after, after);
            EXPECT_EQ(change.tick, tick);
            const auto cue = FireChange(sound, site, {}, change);
            const auto expected = after == State::Burning ? Layer::Ignite
                                  : after == State::Burnt ? Layer::BurnOut
                                                          : Layer::Extinguish;
            EXPECT_EQ(cue.layer, expected);
            const bool visual = after == State::Burning ? visible.flame > 0 && visible.smoke > 0
                                : after == State::Burnt
                                    ? visible.char_fraction > 0 && visible.flame == 0
                                    : visible.flame == 0 && visible.smoke == 0;
            const bool submitted = frame.props.Submit(cue);
            EXPECT_TRUE(submitted) << tick;
            EXPECT_FALSE(frame.props.Submit(cue));
            std::array<float, 480> stem{};
            MixDry(frame.props.Pending(), tick * kTick, stem);
            if (visual && submitted && stem[0] > 0)
                ++covered;
        }
        if (visible.crackle) {
            ASSERT_TRUE(frame.props.Submit(*visible.crackle));
            std::array<float, kTick> loop{};
            if (!culled.crackle.has_value())
                FAIL() << "the culled view lost the crackle at tick " << tick;
            MixDry({&*culled.crackle, 1}, tick * kTick, loop);
            EXPECT_TRUE(std::ranges::any_of(loop, [](float v) { return v != 0; }));
        }
        frame.props.Flush(nullptr);
    }
    EXPECT_EQ(diffs, 4u);
    EXPECT_EQ(covered, diffs);
}

TEST_F(BurnFieldTrace, IdlePropsSpendNoNeighborTests) {
    for (unsigned id = 1; id <= 32; ++id)
        Spawn(id, static_cast<float>(id));
    EXPECT_EQ(Tick(1).prop_neighbor_tests, 0u);
    EXPECT_EQ(Tick(2, light).prop_neighbor_tests, 0u);
    EXPECT_EQ(Tick(3).prop_neighbor_tests, 31u);
}

TEST_F(BurnFieldTrace, FrozenAndElapsedUseOnlyDueInputs) {
    using namespace Luminumbra::world;
    const auto source = Spawn(7, 0);
    const auto neighbor = Spawn(8, 1);
    const auto frozen = Spawn(9, 512);
    const auto saved = Save(frozen);
    const std::array<RegionKey, 1> due{{{0, 0}}};
    const std::map<RegionKey, std::uint32_t> windows{{{0, 0}, 3}};
    const RegionConsumerGate gate(reg, due, RegionElapsedTicks(windows));
    const auto first =
        RunFireSpreadOnTick<true, true>(reg, 3, {}, {}, gate, nullptr, {&rows, light});
    ASSERT_EQ(first.transitions.size(), 1u);
    EXPECT_EQ(first.transitions[0].tick, 3u);
    EXPECT_EQ(Fuel(neighbor).state(), State::Unburnt);
    const auto second =
        RunFireSpreadOnTick<true, true>(reg, 6, {}, {}, gate, nullptr, {&rows, quench});
    ASSERT_EQ(second.transitions.size(), 2u);
    EXPECT_EQ(second.transitions[0].tick, 4u);
    EXPECT_EQ(second.transitions[1].tick, 6u);
    EXPECT_EQ(Fuel(source).fuel_milli, 400);
    EXPECT_EQ(Fuel(neighbor).fuel_milli, 400);
    EXPECT_EQ(Save(frozen), saved);
}
} // namespace
