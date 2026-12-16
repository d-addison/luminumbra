#include "mods/PropMods.h"
#include "props/PropCodec.h"
#include <gtest/gtest.h>

namespace {
using namespace luminumbra::mods;
using Luminumbra::Props::Digest;
using Luminumbra::scripting::SimCommandBuffer;
const PropBinding slot{"fixture.data", "kit", "block", "lever", PropHook::Use};
constexpr auto operations = Grant(PropOp::Set) | Grant(PropOp::Read) | Grant(PropOp::Feedback);

PropPackage Data() {
    PropPackage p;
    p.manifest.id = slot.owner;
    p.manifest.version = "1.0.0";
    p.assets["part"] = {PropPayload::Kind::Json, Digest("{}"), 2};
    p.gameplay = Digest("mass_g=1000");
    p.slots[slot].ids.fill(1);
    return p;
}
PropPackage Script(const std::string& source = "state.set(0, state.get(0))\nfeedback.request(0, 7)",
                   std::uint32_t capabilities = operations) {
    PropPackage p;
    p.manifest.id = "fixture.script";
    p.manifest.version = "1.0.0";
    p.manifest.tier = ModTier::SimScript;
    p.manifest.dependencies.push_back({slot.owner, "^1.0.0", false});
    p.scripts.push_back({slot, 1, capabilities, source, Digest(source)});
    return p;
}
// Independent SHA-256 pins over little-endian fields and the two-byte JSON fixture.
PropPolicy Pins() {
    return {{slot.owner, {"0a0fe295606995325320f9dddf2cb0d24030357543afcae2f2121666e7c07d44", {}}},
            {"fixture.script",
             {"e75c7a7638020b09668f6977de7a138583e2a22b3a9461a9b59f2649c26924ba",
              {{slot, operations}}}}};
}

// Re-pin a deliberate input mutation so it reaches the deeper admission rule.
bool Probe(PropMods& mods, const PropPackage& data, const PropPackage& script, std::string& error) {
    const PropPackage packages[] = {data, script};
    auto pins = Pins();
    pins.at(slot.owner).delivery = PropMods::Fingerprint(data);
    auto& policy = pins.at("fixture.script");
    policy.delivery = PropMods::Fingerprint(script);
    policy.grants.at(slot) = script.scripts.at(0).capabilities;
    return mods.Resolve(packages, pins, error);
}

TEST(PropModClosure, ApprovedOrderAndSeparateProjections) {
    PropMods mods;
    std::string error;
    ASSERT_TRUE(mods.Resolve({}, {}, error));
    EXPECT_TRUE(mods.order().empty());
    EXPECT_EQ(mods.capabilities(), 0u);
    const auto empty = mods.authority();
    auto pins = Pins();
    auto data = Data();
    ASSERT_EQ(PropMods::Fingerprint(data), pins.at(slot.owner).delivery);
    ASSERT_TRUE(mods.Resolve({&data, 1}, {{slot.owner, pins.at(slot.owner)}}, error));
    EXPECT_NE(empty, mods.authority());
    EXPECT_EQ(mods.capabilities(), 0u);
    const auto data_only = mods.authority();
    std::vector<PropPackage> packages{Script(), data};
    ASSERT_EQ(PropMods::Fingerprint(packages[0]), pins.at("fixture.script").delivery);
    ASSERT_TRUE(mods.Resolve(packages, pins, error)) << error;
    EXPECT_NE(data_only, mods.authority());
    EXPECT_EQ(mods.authority(), "e2747df05f76411d6610ac75b7639cbea238c81262657afa6694ef1a77dbcec4");
    const auto authority = mods.authority(), delivery = mods.delivery();
    EXPECT_EQ(mods.capabilities(), operations);
    EXPECT_EQ(mods.order(), (std::vector<std::string>{slot.owner, "fixture.script"}));
    std::ranges::reverse(packages);
    ASSERT_TRUE(mods.Resolve(packages, pins, error));
    EXPECT_EQ(delivery, mods.delivery());
    auto cosmetic = data;
    cosmetic.manifest.id = "fixture.tint";
    cosmetic.manifest.tier = ModTier::ClientCosmetic;
    cosmetic.slots.clear();
    cosmetic.gameplay.clear();
    packages.push_back(cosmetic);
    pins[cosmetic.manifest.id].delivery = PropMods::Fingerprint(cosmetic);
    ASSERT_TRUE(mods.Resolve(packages, pins, error));
    EXPECT_EQ(authority, mods.authority());
    EXPECT_NE(delivery, mods.delivery());
    packages.back().gameplay = Digest("mass_g=999");
    pins.at(cosmetic.manifest.id).delivery = PropMods::Fingerprint(packages.back());
    EXPECT_FALSE(mods.Resolve(packages, pins, error));
    EXPECT_EQ(error, "prop.package.tier");
    EXPECT_EQ(authority, mods.authority());
}

TEST(PropModClosure, RejectCycleNativePayloadStaleSourceAndMissingGrant) {
    PropMods mods;
    std::string error;
    auto p = Data();
    auto script = Script();
    p.manifest.dependencies.push_back({"fixture.script", "*", false});
    EXPECT_FALSE(Probe(mods, p, script, error));
    EXPECT_NE(error.find("cycle"), std::string::npos);
    p = Data();
    p.manifest.tier = ModTier::SimNative;
    EXPECT_FALSE(Probe(mods, p, script, error));
    EXPECT_EQ(error, "prop.package.tier");
    p = Data();
    p.scripts = script.scripts;
    EXPECT_FALSE(Probe(mods, p, script, error));
    EXPECT_EQ(error, "prop.package.tier");
    p = Data();
    p.assets.begin()->second.kind = static_cast<PropPayload::Kind>(99);
    EXPECT_FALSE(Probe(mods, p, script, error));
    p = Data();
    p.slots.at(slot).required = true;
    EXPECT_FALSE(mods.Resolve({&p, 1}, {{slot.owner, {PropMods::Fingerprint(p), {}}}}, error));
    EXPECT_EQ(error, "prop.script.required");
    PropPackage packages[] = {Data(), script};
    auto pins = Pins();
    pins.at("fixture.script").grants.at(slot) = Grant(PropOp::Read);
    EXPECT_FALSE(mods.Resolve(packages, pins, error));
    EXPECT_EQ(error, "prop.script.grant");
    packages[1].scripts[0].source += " ";
    EXPECT_FALSE(mods.Resolve(packages, Pins(), error));
    EXPECT_EQ(error, "prop.package.pin");
    for (const auto* code : {"os.clock()",
                             "require(0)",
                             "io.open(1)",
                             "network.send(0,1)",
                             "state.set(0,1.5)",
                             "state.set(0,2147483648)",
                             "state.set(1,1)",
                             "while true do end",
                             "state.set(0,1) debug.traceback()"}) {
        EXPECT_FALSE(Probe(mods, Data(), Script(code, Grant(PropOp::Set)), error)) << code;
        EXPECT_EQ(error, "prop.script.program");
    }
    EXPECT_FALSE(Probe(mods, Data(), Script(std::string(65537, ' ')), error));
}

TEST(PropModClosure, CosmeticOrderingCannotRescheduleAuthority) {
    auto other = Data();
    other.manifest.id = "fixture.second";
    other.slots.clear();
    auto cosmetic = other;
    cosmetic.manifest.id = "fixture.tint";
    cosmetic.manifest.tier = ModTier::ClientCosmetic;
    cosmetic.gameplay.clear();
    cosmetic.manifest.load_before.push_back(slot.owner);
    PropPackage packages[] = {Data(), other, cosmetic};
    PropPolicy pins;
    for (const auto& package : packages)
        pins[package.manifest.id].delivery = PropMods::Fingerprint(package);
    PropMods mods;
    std::string error;
    EXPECT_FALSE(mods.Resolve(packages, pins, error));
    EXPECT_EQ(error, "prop.package.dependency");
    EXPECT_TRUE(mods.order().empty());
}

TEST(PropModClosure, BoundedProposalsAndAtomicRefusal) {
    PropMods mods;
    std::string error;
    ASSERT_TRUE(Probe(mods, Data(), Script(), error));
    PropMeter meter;
    PropCall call;
    call.self = 41;
    call.state[0] = 22;
    SimCommandBuffer journal;
    const auto outcome = mods.Dispatch(slot, call, meter, journal);
    EXPECT_EQ(outcome.status, PropDispatch::Proposed);
    ASSERT_EQ(journal.commands().size(), 2u);
    EXPECT_EQ(journal.commands().front().target, 41u);
    EXPECT_EQ(journal.commands().front().payload[0], std::byte{22});
    EXPECT_EQ(meter.instructions, 3u);
    EXPECT_EQ(meter.queries, 1u);
    auto other = slot;
    other.hook = PropHook::Place;
    EXPECT_EQ(mods.Dispatch(other, call, meter, journal).status, PropDispatch::Denied);
    for (const auto& [line, cap, count] :
         std::array{std::tuple{"state.get(0)\n", PropOp::Read, 16},
                    std::tuple{"rng.next(0)\n", PropOp::Random, 8},
                    std::tuple{"feedback.request(0,7)\n", PropOp::Feedback, 7}}) {
        std::string code = "feedback.request(0, 1)\n";
        for (int i = 0; i < count; ++i)
            code += line;
        const auto allowed = Grant(PropOp::Feedback) | Grant(cap);
        ASSERT_TRUE(Probe(mods, Data(), Script(code, allowed), error)) << error;
        EXPECT_EQ(mods.Dispatch(slot, call, meter, journal).status, PropDispatch::Proposed);
        const auto before = journal.commands().size();
        ASSERT_TRUE(Probe(mods, Data(), Script(code + line, allowed), error));
        const auto rejected = mods.Dispatch(slot, call, meter, journal);
        EXPECT_EQ(rejected.status, PropDispatch::Limit);
        EXPECT_EQ(rejected.consumed_draws, 0u);
        EXPECT_EQ(journal.commands().size(), before);
    }
    meter.calls = 32;
    EXPECT_EQ(mods.Dispatch(slot, call, meter, journal).status, PropDispatch::Deferred);
    EXPECT_EQ(meter.calls, 32u);
}
} // namespace
