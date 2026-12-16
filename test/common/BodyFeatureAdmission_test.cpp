// Body profiles (luminumbra.body_profile.v1): layering, restriction, rig pin,
// requirement resolution and canonical digests; the feature graph: binding,
// stable order, bounded callbacks, arbitration and slice records.
//
// Detectors: BodyFeatureAdmission.Policy, BodyFeatureAdmission.Graph,
// BodyFeatureAdmission.PolicySession* (per-session feature caps).
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "luminumbra_common/body/BodyIntent.h"
#include "luminumbra_common/body/BodyProfile.h"
#include "luminumbra_common/body/FeatureRegistry.h"
#include "luminumbra_common/body/RigGeometry.h"

namespace {

using namespace luminumbra::body;

const std::string kRigPin(64, 'a');
const std::string kOtherPin(64, 'b');

RigGeometry MakeRig(bool with_grip = true) {
    RigGeometry rig;
    rig.plan = RigPlan::Biped;
    rig.capabilities = kCapView | kCapBipedGait | (with_grip ? kCapItemUse : 0u);
    for (const char* id : {"root", "head", "hand_r"}) {
        RigRole role;
        role.id = id;
        rig.roles.push_back(role);
    }
    if (with_grip) {
        RigSocket grip;
        grip.id = "grip_r";
        grip.kind = SocketKind::Grip;
        rig.sockets.push_back(grip);
    }
    rig.envelope.height = 1'800'000;
    rig.envelope.radius = 300'000;
    rig.envelope.stepHeight = 400'000;
    return rig;
}

std::string Replace(std::string text, std::string_view from, std::string_view to) {
    const std::size_t at = text.find(from);
    if (at != std::string::npos) {
        text.replace(at, from.size(), to);
    }
    return text;
}

// The shared base. Feature order, key order and set order are arbitrary on purpose.
const std::string kBase = R"({
  "schema": "luminumbra.body_profile.v1",
  "id": "biped.core",
  "revision": 1,
  "rig": {"plan": "biped", "authority": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"},
  "physical": {"mass_g": 70000, "media": ["ground", "water"], "materials": [3, 1]},
  "capabilities": ["view", "item_use", "biped_gait"],
  "features": [
    {"id": "walk", "module": 1, "api": {"major": 1, "minor": 0}, "state": {"schema": 1, "bytes": 16},
     "phase": "motion", "writes": ["root", "gait"], "roles": ["root"], "capabilities": ["biped_gait"],
     "verbs": ["core.jump", "core.stance_step"], "params": {"speed_mm_s": 1500}, "queries": 4, "cost": 2},
    {"id": "slide", "module": 2, "api": {"major": 1, "minor": 0}, "state": {"schema": 1, "bytes": 8},
     "phase": "motion", "writes": ["additive"], "requires": ["walk"], "after": ["walk"],
     "verbs": ["core.traverse"], "optional": true, "queries": 2},
    {"id": "grip", "module": 3, "api": {"major": 1, "minor": 0}, "phase": "action", "writes": ["action"],
     "sockets": ["grip_r"], "capabilities": ["item_use"], "verbs": ["handling.use", "handling.reload"],
     "optional": true},
    {"id": "melee", "module": 4, "api": {"major": 1, "minor": 0}, "phase": "action", "writes": ["additive"],
     "requires": ["grip"], "verbs": ["handling.melee"], "optional": true, "cost": 5},
    {"id": "sway", "module": 5, "api": {"major": 1, "minor": 0}, "phase": "constraint",
     "residency": "cosmetic", "optional": true}
  ],
  "presentation": {"clips": ["idle", "walk"], "retarget": "biped"}
})";

const std::string kProfile = R"({
  "schema": "luminumbra.body_profile.v1",
  "id": "biped.player",
  "revision": 3,
  "base": "biped.core",
  "physical": {"height_mm": 1750},
  "features": [{"id": "walk", "params": {"accel_mm_s2": 4000}}]
})";

// kBase + kProfile with every object, set and feature list reordered.
const std::string kBaseReordered = R"({
  "presentation": {"retarget": "biped", "clips": ["idle", "walk"]},
  "features": [
    {"optional": true, "residency": "cosmetic", "phase": "constraint", "api": {"minor": 0, "major": 1},
     "module": 5, "id": "sway"},
    {"cost": 5, "optional": true, "verbs": ["handling.melee"], "requires": ["grip"], "writes": ["additive"],
     "phase": "action", "api": {"minor": 0, "major": 1}, "module": 4, "id": "melee"},
    {"optional": true, "verbs": ["handling.reload", "handling.use"], "capabilities": ["item_use"],
     "sockets": ["grip_r"], "writes": ["action"], "phase": "action", "api": {"minor": 0, "major": 1},
     "module": 3, "id": "grip"},
    {"queries": 2, "optional": true, "verbs": ["core.traverse"], "after": ["walk"], "requires": ["walk"],
     "writes": ["additive"], "phase": "motion", "state": {"bytes": 8, "schema": 1},
     "api": {"minor": 0, "major": 1}, "module": 2, "id": "slide"},
    {"cost": 2, "queries": 4, "params": {"speed_mm_s": 1500}, "verbs": ["core.stance_step", "core.jump"],
     "capabilities": ["biped_gait"], "roles": ["root"], "writes": ["gait", "root"], "phase": "motion",
     "state": {"bytes": 16, "schema": 1}, "api": {"minor": 0, "major": 1}, "module": 1, "id": "walk"}
  ],
  "capabilities": ["biped_gait", "item_use", "view"],
  "physical": {"materials": [3, 1], "media": ["water", "ground"], "mass_g": 70000},
  "rig": {"authority": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", "plan": "biped"},
  "revision": 1,
  "id": "biped.core",
  "schema": "luminumbra.body_profile.v1"
})";

const std::string kProfileReordered = R"({
  "features": [{"params": {"accel_mm_s2": 4000}, "id": "walk"}],
  "physical": {"height_mm": 1750},
  "base": "biped.core",
  "revision": 3,
  "id": "biped.player",
  "schema": "luminumbra.body_profile.v1"
})";

struct Compiled {
    bool ok = false;
    std::shared_ptr<const BodyProfile> profile;
    ProfileError error;
};

Compiled Compile(const std::string& profile,
                 const std::vector<std::string>& catalogue,
                 const std::string& mode = {},
                 const std::string& server = {},
                 const RigGeometry& rig = MakeRig(),
                 const std::string& pin = kRigPin,
                 const std::vector<std::string_view>& services = {}) {
    std::vector<std::string_view> views(catalogue.begin(), catalogue.end());
    ProfileInputs in;
    in.profile = profile;
    in.catalogue = views;
    in.mode = mode;
    in.server = server;
    in.rig = &rig;
    in.rig_authority = pin;
    in.host_services = services;
    Compiled out;
    out.ok = CompileBodyProfile(in, out.profile, out.error);
    return out;
}

// A refusal must leave the destination untouched.
void ExpectRefusal(const ProfileInputs& in, const std::string& rule) {
    auto sentinel = std::make_shared<const BodyProfile>();
    std::shared_ptr<const BodyProfile> out = sentinel;
    ProfileError error;
    EXPECT_FALSE(CompileBodyProfile(in, out, error)) << rule;
    EXPECT_EQ(error.rule, rule) << error.message;
    EXPECT_EQ(out, sentinel) << rule;
}

void ExpectRefused(const std::string& profile,
                   const std::vector<std::string>& catalogue,
                   const std::string& rule,
                   const std::string& mode = {},
                   const std::string& server = {},
                   const RigGeometry& rig = MakeRig(),
                   const std::string& pin = kRigPin) {
    std::vector<std::string_view> views(catalogue.begin(), catalogue.end());
    ProfileInputs in;
    in.profile = profile;
    in.catalogue = views;
    in.mode = mode;
    in.server = server;
    in.rig = &rig;
    in.rig_authority = pin;
    ExpectRefusal(in, rule);
}

std::vector<std::string> Ids(const BodyProfile& p) {
    std::vector<std::string> ids;
    for (const ResolvedFeature& f : p.features) {
        ids.push_back(f.id);
    }
    return ids;
}

const ProfileDiagnostic* FindDiagnostic(const BodyProfile& p, const std::string& feature) {
    for (const ProfileDiagnostic& d : p.diagnostics) {
        if (d.feature == feature) {
            return &d;
        }
    }
    return nullptr;
}

bool Supports(const BodyProfile& p, std::uint8_t ns, std::uint8_t verb) {
    BodyEdge edge{};
    edge.verb_namespace = ns;
    edge.verb = verb;
    return p.verbs.Supports(edge);
}

std::string Restriction(const std::string& id, const std::string& body) {
    return R"({"schema": "luminumbra.body_restriction.v1", "id": ")" + id + "\"" +
           (body.empty() ? "" : ", " + body) + "}";
}

TEST(BodyFeatureAdmission, Policy) {
    // Defaults -> base -> profile resolve deterministically.
    const Compiled baseline = Compile(kProfile, {kBase});
    ASSERT_TRUE(baseline.ok) << baseline.error.rule << ": " << baseline.error.message;
    if (!baseline.profile) {
        FAIL() << "no profile";
    }
    const BodyProfile& p = *baseline.profile;
    EXPECT_EQ(p.id, "biped.player");
    EXPECT_EQ(p.revision, 3u);
    EXPECT_EQ(p.lineage, (std::vector<std::string>{"biped.core", "biped.player"}));
    EXPECT_EQ(Ids(p), (std::vector<std::string>{"grip", "melee", "slide", "sway", "walk"}));
    EXPECT_TRUE(p.disabled.empty());
    EXPECT_EQ(p.physical.height_mm, 1750); // profile layer
    EXPECT_EQ(p.physical.radius_mm, 300);  // built-in default from the rig envelope
    EXPECT_EQ(p.physical.mass_g, 70000);   // base layer
    EXPECT_EQ(p.physical.materials, (std::vector<std::uint32_t>{3, 1})); // meaningful order kept
    const ResolvedFeature* walk = p.find("walk");
    if (walk == nullptr) {
        FAIL() << "walk missing";
    }
    EXPECT_EQ(walk->params,
              (std::vector<ProfileParam>{{"accel_mm_s2", 4000}, {"speed_mm_s", 1500}}));
    EXPECT_EQ(walk->writes, static_cast<std::uint32_t>(kWriteRoot | kWriteGait));
    EXPECT_EQ(walk->roles, (std::vector<std::uint16_t>{0}));
    EXPECT_TRUE(Supports(p, verbs::kCore, verbs::kJump));
    EXPECT_TRUE(Supports(p, verbs::kHandling, verbs::kUse));
    EXPECT_FALSE(Supports(p, verbs::kHandling, verbs::kGuard));
    EXPECT_FALSE(Supports(p, verbs::kModule, 1));
    EXPECT_EQ(p.authority_sha256.size(), 64u);

    // Duplicate key anywhere refuses the whole compile; destination untouched.
    ExpectRefused(Replace(kProfile, "\"revision\": 3,", "\"revision\": 3, \"revision\": 4,"),
                  {kBase},
                  "profile.duplicate_key");
    ExpectRefused(kProfile,
                  {Replace(kBase, "\"mass_g\": 70000,", "\"mass_g\": 70000, \"mass_g\": 1,")},
                  "profile.duplicate_key");

    // Cycling bases refuses.
    const std::string a =
        Replace(kBase, "\"id\": \"biped.core\",", "\"id\": \"a\", \"base\": \"b\",");
    const std::string b = R"({"schema": "luminumbra.body_profile.v1", "id": "b", "base": "a"})";
    ExpectRefused(
        Replace(kProfile, "\"base\": \"biped.core\"", "\"base\": \"a\""), {a, b}, "profile.cycle");
    ExpectRefused(Replace(kProfile, "\"base\": \"biped.core\"", "\"base\": \"biped.player\""),
                  {kBase},
                  "profile.cycle");

    // Removing the grip socket disables the optional grip feature and its
    // dependents with diagnostics, or refuses when grip is mandatory.
    const RigGeometry gripless = MakeRig(false);
    {
        const Compiled c =
            Compile(Replace(kProfile,
                            "\"revision\": 3,",
                            "\"revision\": 3, \"capabilities\": [\"view\", \"biped_gait\"],"),
                    {kBase},
                    {},
                    {},
                    gripless);
        ASSERT_TRUE(c.ok) << c.error.rule << ": " << c.error.message;
        if (!c.profile) {
            FAIL() << "no profile";
        }
        EXPECT_EQ(Ids(*c.profile), (std::vector<std::string>{"slide", "sway", "walk"}));
        EXPECT_EQ(c.profile->disabled, (std::vector<std::string>{"grip", "melee"}));
        const ProfileDiagnostic* grip = FindDiagnostic(*c.profile, "grip");
        const ProfileDiagnostic* melee = FindDiagnostic(*c.profile, "melee");
        if (grip == nullptr || melee == nullptr) {
            FAIL() << "missing diagnostics";
        }
        EXPECT_EQ(grip->rule, "rig.socket");
        EXPECT_EQ(melee->rule, "feature.requires");
        EXPECT_FALSE(Supports(*c.profile, verbs::kHandling, verbs::kUse));
        EXPECT_FALSE(Supports(*c.profile, verbs::kHandling, verbs::kMelee));
    }
    ExpectRefused(Replace(kProfile,
                          R"([{"id": "walk", "params": {"accel_mm_s2": 4000}}])",
                          R"([{"id": "grip", "optional": false}])"),
                  {Replace(kBase, R"("capabilities": ["view", "item_use", "biped_gait"],)", "")},
                  "rig.socket",
                  {},
                  {},
                  gripless);
    // A profile requesting a capability the rig does not grant refuses.
    ExpectRefused(kProfile, {kBase}, "rig.capability", {}, {}, gripless);

    // Restriction layers only narrow: the mode denies slide, the server cannot
    // re-enable it, and a denied mandatory feature refuses.
    const std::string deny_slide = Restriction("mode.arena", R"("deny": ["slide"])");
    {
        const Compiled c = Compile(kProfile, {kBase}, deny_slide);
        ASSERT_TRUE(c.ok) << c.error.rule << ": " << c.error.message;
        if (!c.profile) {
            FAIL() << "no profile";
        }
        EXPECT_EQ(c.profile->disabled, (std::vector<std::string>{"slide"}));
        const ProfileDiagnostic* slide = FindDiagnostic(*c.profile, "slide");
        if (slide == nullptr) {
            FAIL() << "missing slide diagnostic";
        }
        EXPECT_EQ(slide->rule, "feature.denied");
        EXPECT_FALSE(Supports(*c.profile, verbs::kCore, verbs::kTraverse));
        EXPECT_NE(c.profile->authority_sha256, p.authority_sha256);
    }
    ExpectRefused(kProfile,
                  {kBase},
                  "restriction.widen",
                  deny_slide,
                  Restriction("server.main", R"("enable": ["slide"])"));
    ExpectRefused(
        kProfile, {kBase}, "feature.denied", {}, Restriction("server.main", R"("deny": ["walk"])"));

    // Equivalent reordered JSON matches; a changed physical policy changes the digest.
    const Compiled reordered = Compile(kProfileReordered, {kBaseReordered});
    ASSERT_TRUE(reordered.ok) << reordered.error.rule << ": " << reordered.error.message;
    if (!reordered.profile) {
        FAIL() << "no profile";
    }
    EXPECT_EQ(reordered.profile->authority_bytes, p.authority_bytes);
    EXPECT_EQ(reordered.profile->authority_sha256, p.authority_sha256);
    EXPECT_EQ(reordered.profile->visual_sha256, p.visual_sha256);

    const Compiled heavier =
        Compile(Replace(kProfile, "\"height_mm\": 1750", "\"height_mm\": 1750, \"mass_g\": 90000"),
                {kBase});
    ASSERT_TRUE(heavier.ok) << heavier.error.rule << ": " << heavier.error.message;
    if (!heavier.profile) {
        FAIL() << "no profile";
    }
    EXPECT_NE(heavier.profile->authority_sha256, p.authority_sha256);
    const Compiled swapped = Compile(kProfile, {Replace(kBase, "[3, 1]", "[1, 3]")});
    ASSERT_TRUE(swapped.ok) << swapped.error.rule << ": " << swapped.error.message;
    if (!swapped.profile) {
        FAIL() << "no profile";
    }
    EXPECT_NE(swapped.profile->authority_sha256,
              p.authority_sha256); // material order is meaningful
}

TEST(BodyFeatureAdmission, PolicyCosmeticStaysOutOfAuthority) {
    const Compiled baseline = Compile(kProfile, {kBase});
    ASSERT_TRUE(baseline.ok);
    const Compiled presented = Compile(
        kProfile,
        {Replace(kBase, "\"clips\": [\"idle\", \"walk\"]", "\"clips\": [\"walk\", \"idle\"]")});
    ASSERT_TRUE(presented.ok) << presented.error.rule;
    const Compiled no_sway = Compile(
        Replace(
            kProfile,
            R"({"id": "walk", "params": {"accel_mm_s2": 4000}})",
            R"({"id": "walk", "params": {"accel_mm_s2": 4000}}, {"id": "sway", "enabled": false})"),
        {kBase});
    ASSERT_TRUE(no_sway.ok) << no_sway.error.rule;
    if (!baseline.profile || !presented.profile || !no_sway.profile) {
        FAIL() << "no profile";
    }
    EXPECT_EQ(presented.profile->authority_sha256, baseline.profile->authority_sha256);
    EXPECT_NE(presented.profile->visual_sha256, baseline.profile->visual_sha256);
    EXPECT_EQ(no_sway.profile->authority_sha256, baseline.profile->authority_sha256);
    EXPECT_NE(no_sway.profile->visual_sha256, baseline.profile->visual_sha256);
    EXPECT_EQ(no_sway.profile->disabled, (std::vector<std::string>{"sway"}));
    const ProfileDiagnostic* sway = FindDiagnostic(*no_sway.profile, "sway");
    if (sway == nullptr) {
        FAIL() << "missing sway diagnostic";
    }
    EXPECT_EQ(sway->rule, "feature.disabled");
}

TEST(BodyFeatureAdmission, PolicyRestrictionNarrowing) {
    const std::string mode = Restriction(
        "mode.arena",
        R"("camera": ["first_person", "third_person"], "media": ["ground"], "assist_max_ppm": 500000,
           "limits": {"queries_per_tick": 32, "modules": 8})");
    const Compiled c = Compile(kProfile, {kBase}, mode);
    ASSERT_TRUE(c.ok) << c.error.rule << ": " << c.error.message;
    if (!c.profile) {
        FAIL() << "no profile";
    }
    EXPECT_EQ(c.profile->policy.camera, kCameraFirstPerson | kCameraThirdPerson);
    EXPECT_EQ(c.profile->physical.media, kMediumGround);
    EXPECT_EQ(c.profile->policy.assist_max_ppm, 500000);
    EXPECT_EQ(c.profile->limits.queries_per_tick, 32u);
    EXPECT_EQ(c.profile->limits.modules, 8u);

    const auto widen = [&](const std::string& body) {
        ExpectRefused(
            kProfile, {kBase}, "restriction.widen", mode, Restriction("server.main", body));
    };
    widen(R"("camera": ["free_look"])");
    widen(R"("media": ["water"])");
    widen(R"("assist_max_ppm": 600000)");
    widen(R"("limits": {"modules": 9})");
    widen(R"("enable": ["ghost"])");
    widen(R"("capabilities": ["view", "item_use", "biped_gait", "swim"])");
    // Narrowing below the enabled set refuses through the admission budgets.
    ExpectRefused(
        kProfile, {kBase}, "profile.count", Restriction("m", R"("limits": {"modules": 4})"));
    ExpectRefused(kProfile,
                  {kBase},
                  "profile.queries",
                  Restriction("m", R"("limits": {"queries_per_tick": 5})"));
    // Narrowing capabilities disables the optional grip chain.
    const Compiled no_items =
        Compile(kProfile, {kBase}, Restriction("m", R"("capabilities": ["view", "biped_gait"])"));
    ASSERT_TRUE(no_items.ok) << no_items.error.rule;
    if (!no_items.profile) {
        FAIL() << "no profile";
    }
    EXPECT_EQ(no_items.profile->disabled, (std::vector<std::string>{"grip", "melee"}));
    // Restriction documents are strict too.
    ExpectRefused(kProfile, {kBase}, "profile.field", Restriction("m", R"("widen": true)"));
    ExpectRefused(kProfile,
                  {kBase},
                  "profile.schema",
                  R"({"schema": "luminumbra.body_profile.v1", "id": "m"})");
}

TEST(BodyFeatureAdmission, PolicyFieldValidation) {
    const auto feature = [](const std::string& extra) {
        return Replace(kProfile,
                       R"({"id": "walk", "params": {"accel_mm_s2": 4000}})",
                       R"({"id": "walk", "params": {"accel_mm_s2": 4000}}, )" + extra);
    };
    const std::string api = R"("api": {"major": 1, "minor": 0})";
    ExpectRefused(
        feature(R"({"id": "x", "module": 9, )" + api + R"(, "phase": "motion", "cost": -1})"),
        {kBase},
        "feature.cost");
    ExpectRefused(
        feature(R"({"id": "x", "module": 9, "api": {"major": 2, "minor": 0}, "phase": "motion"})"),
        {kBase},
        "feature.version");
    ExpectRefused(
        feature(R"({"id": "x", "module": 9, "api": {"major": 1, "minor": 1}, "phase": "motion"})"),
        {kBase},
        "feature.version");
    ExpectRefused(feature(R"({"id": "x", "module": 1, )" + api + R"(, "phase": "motion"})"),
                  {kBase},
                  "feature.module");
    ExpectRefused(feature(R"({"id": "x", "module": 9, )" + api +
                          R"(, "phase": "motion", "excludes": ["slide"]})"),
                  {kBase},
                  "feature.excludes");
    ExpectRefused(feature(R"({"id": "x", "module": 9, )" + api +
                          R"(, "phase": "motion", "params": {"speed": 1}})"),
                  {kBase},
                  "feature.param");
    ExpectRefused(
        feature(R"({"id": "x", "module": 9, )" + api + R"(, "phase": "motion", "colour": 1})"),
        {kBase},
        "profile.field");
    ExpectRefused(feature(R"({"id": "x", "module": 9, )" + api + R"(, "phase": "late"})"),
                  {kBase},
                  "feature.phase");
    ExpectRefused(feature(R"({"id": "x", "module": 9, )" + api +
                          R"(, "phase": "motion", "verbs": ["core.fly"]})"),
                  {kBase},
                  "feature.verb");
    ExpectRefused(feature(R"({"id": "x", "module": 9, )" + api +
                          R"(, "phase": "motion", "residency": "cosmetic", "writes": ["root"]})"),
                  {kBase},
                  "feature.residency");
    ExpectRefused(feature(R"({"id": "x", "module": 9, )" + api +
                          R"(, "phase": "motion", "requires": ["x"]})"),
                  {kBase},
                  "feature.self");
    ExpectRefused(feature(R"({"id": "x", "module": 9, )" + api +
                          R"(, "phase": "motion", "services": ["nav"]})"),
                  {kBase},
                  "feature.service");
    ExpectRefused(feature(R"({"id": "x", "module": 9, )" + api +
                          R"(, "phase": "motion", "roles": ["tail"]})"),
                  {kBase},
                  "rig.role");
    ExpectRefused(feature(R"({"id": "x", "module": 9, )" + api +
                          R"(, "phase": "motion", "after": ["a", "a"]})"),
                  {kBase},
                  "profile.duplicate");
    // Sets are canonicalised before the repeat check, so a non-adjacent repeat is caught too.
    ExpectRefused(feature(R"({"id": "x", "module": 9, )" + api +
                          R"(, "phase": "motion", "after": ["walk", "hop", "walk"]})"),
                  {kBase},
                  "profile.duplicate");
    // An optional feature needing a service is disabled; a provider or host service admits it.
    const std::string optional_nav =
        feature(R"({"id": "x", "module": 9, )" + api +
                R"(, "phase": "motion", "services": ["nav"], "optional": true})");
    const Compiled no_nav = Compile(optional_nav, {kBase});
    ASSERT_TRUE(no_nav.ok) << no_nav.error.rule;
    if (!no_nav.profile) {
        FAIL() << "no profile";
    }
    EXPECT_EQ(no_nav.profile->find("x"), nullptr);
    const Compiled host_nav = Compile(optional_nav, {kBase}, {}, {}, MakeRig(), kRigPin, {"nav"});
    ASSERT_TRUE(host_nav.ok) << host_nav.error.rule;
    if (!host_nav.profile) {
        FAIL() << "no profile";
    }
    EXPECT_NE(host_nav.profile->find("x"), nullptr);

    // Rig pin, limits, base lookup and the catalogue.
    ExpectRefused(kProfile, {kBase}, "rig.pin", {}, {}, MakeRig(), kOtherPin);
    ExpectRefused(
        kProfile, {Replace(kBase, "\"plan\": \"biped\"", "\"plan\": \"bird\"")}, "rig.plan");
    ExpectRefused(
        Replace(kProfile, "\"revision\": 3,", "\"revision\": 3, \"limits\": {\"modules\": 33},"),
        {kBase},
        "profile.number");
    ExpectRefused(kProfile, {}, "profile.base");
    ExpectRefused(kProfile, {kBase, kBase}, "profile.duplicate");
    ExpectRefused(Replace(kProfile, "\"revision\": 3,", ""), {kBase}, "profile.field");
    ExpectRefused(Replace(kProfile, "v1", "v2"), {kBase}, "profile.schema");
    ExpectRefused(kProfile + "x", {kBase}, "profile.json");

    ProfileInputs no_rig;
    no_rig.profile = kProfile;
    ExpectRefusal(no_rig, "profile.rig");
}

TEST(BodyFeatureAdmission, PolicyModuleBudget) {
    // 33 enabled features exceed the 32-module engine budget even when the
    // profile does not lower it.
    std::string features;
    for (int i = 0; i < 33; ++i) {
        features += (i == 0 ? "" : ", ");
        features += R"({"id": "f)" + std::to_string(i) + R"(", "module": )" +
                    std::to_string(100 + i) +
                    R"(, "api": {"major": 1, "minor": 0}, "phase": "cost", "optional": true})";
    }
    const std::string base = R"({"schema": "luminumbra.body_profile.v1", "id": "many",
      "rig": {"plan": "biped", "authority": ")" +
                             kRigPin + R"("},
      "physical": {"mass_g": 1000}, "features": [)" +
                             features + "]}";
    const std::string profile =
        R"({"schema": "luminumbra.body_profile.v1", "id": "p", "revision": 1, "base": "many"})";
    ExpectRefused(profile, {base}, "profile.count");
    const Compiled thirty_two =
        Compile(Replace(profile,
                        "\"base\": \"many\"",
                        R"("base": "many", "features": [{"id": "f0", "enabled": false}])"),
                {base});
    ASSERT_TRUE(thirty_two.ok) << thirty_two.error.rule << ": " << thirty_two.error.message;
    if (!thirty_two.profile) {
        FAIL() << "no profile";
    }
    EXPECT_EQ(thirty_two.profile->features.size(), 32u);
}

// ---- session feature caps ------------------------------------------------------

// kProfile plus feature `id` (module 9) with the given extra fields.
std::string WithFeature(const std::string& id, const std::string& fields) {
    return Replace(kProfile,
                   R"({"id": "walk", "params": {"accel_mm_s2": 4000}})",
                   R"({"id": "walk", "params": {"accel_mm_s2": 4000}}, {"id": ")" + id +
                       R"(", "module": 9, "api": {"major": 1, "minor": 0}, "phase": "cost")" +
                       (fields.empty() ? "" : ", " + fields) + "}");
}

std::string WithState(int bytes) {
    return WithFeature("x", R"("state": {"schema": 1, "bytes": )" + std::to_string(bytes) + "}");
}

std::string WithEvents(int events) {
    return WithFeature("x", R"("events": )" + std::to_string(events));
}

Compiled CompileCaps(const std::string& profile, const FeatureCaps& caps) {
    const RigGeometry rig = MakeRig();
    const std::vector<std::string_view> catalogue{kBase};
    ProfileInputs in;
    in.profile = profile;
    in.catalogue = catalogue;
    in.rig = &rig;
    in.rig_authority = kRigPin;
    in.caps = caps;
    Compiled out;
    out.ok = CompileBodyProfile(in, out.profile, out.error);
    return out;
}

FeatureCaps Caps(std::uint16_t state_bytes, std::uint16_t id_length, std::uint16_t events) {
    FeatureCaps caps;
    caps.state_bytes = state_bytes;
    caps.id_length = id_length;
    caps.events = events;
    return caps;
}

TEST(BodyFeatureAdmission, PolicySessionStateCap) {
    // Defaults keep the old limit: 1024 bytes admit, 1025 and 1500 refuse.
    EXPECT_TRUE(CompileCaps(WithState(1024), {}).ok);
    EXPECT_EQ(CompileCaps(WithState(1025), {}).error.rule, "profile.number");
    EXPECT_EQ(CompileCaps(WithState(1500), {}).error.rule, "profile.number");
    // A 2048-byte session cap admits 1500; a 512-byte cap refuses 1024.
    const Compiled raised = CompileCaps(WithState(1500), Caps(2048, 64, 16));
    EXPECT_TRUE(raised.ok) << raised.error.rule << ": " << raised.error.message;
    EXPECT_EQ(CompileCaps(WithState(1024), Caps(512, 64, 16)).error.rule, "profile.number");
}

TEST(BodyFeatureAdmission, PolicySessionEventCap) {
    EXPECT_TRUE(CompileCaps(WithEvents(16), {}).ok);
    EXPECT_EQ(CompileCaps(WithEvents(17), {}).error.rule, "profile.number");
    EXPECT_TRUE(CompileCaps(WithEvents(20), Caps(1024, 64, 32)).ok);
    EXPECT_EQ(CompileCaps(WithEvents(5), Caps(1024, 64, 4)).error.rule, "profile.number");
}

TEST(BodyFeatureAdmission, PolicySessionIdCap) {
    const std::string id64(64, 'i');
    const std::string id80(80, 'i');
    EXPECT_TRUE(CompileCaps(WithFeature(id64, ""), {}).ok);
    EXPECT_EQ(CompileCaps(WithFeature(id64 + "i", ""), {}).error.rule, "profile.id");
    EXPECT_TRUE(CompileCaps(WithFeature(id80, ""), Caps(1024, 96, 16)).ok);
    // The cap covers every identifier: "biped.player" is 12 bytes.
    EXPECT_EQ(CompileCaps(kProfile, Caps(1024, 11, 16)).error.rule, "profile.id");
}

TEST(BodyFeatureAdmission, PolicySessionCapsBindDigest) {
    // Explicit default caps are the implicit ones and leave the digest unchanged.
    const Compiled implicit = Compile(kProfile, {kBase});
    const Compiled explicit_defaults = CompileCaps(kProfile, FeatureCaps{});
    const Compiled raised = CompileCaps(kProfile, Caps(2048, 64, 16));
    if (!implicit.profile || !explicit_defaults.profile || !raised.profile) {
        FAIL() << "compile refused";
    }
    EXPECT_EQ(explicit_defaults.profile->authority_sha256, implicit.profile->authority_sha256);
    EXPECT_EQ(explicit_defaults.profile->authority_bytes, implicit.profile->authority_bytes);
    // Non-default caps are bound, so peers with different caps disagree on the digest.
    EXPECT_NE(raised.profile->authority_sha256, implicit.profile->authority_sha256);
    EXPECT_EQ(raised.profile->caps, Caps(2048, 64, 16));
    EXPECT_EQ(raised.profile->visual_sha256, implicit.profile->visual_sha256);
}

TEST(BodyFeatureAdmission, PolicySessionCapsValidated) {
    std::vector<FeatureCaps> bad(7);
    bad[0].plugin_features = 0;
    bad[1].plugin_features = kPluginFeaturesCeiling + 1;
    bad[2].state_bytes = 0;
    bad[3].state_bytes = kFeatureStateBytesCeiling + 1;
    bad[4].id_length = kFeatureIdLengthCeiling + 1;
    bad[5].events = 0;
    bad[6].events = kFeatureEventsCeiling + 1;
    for (const FeatureCaps& caps : bad) {
        const Compiled refused = CompileCaps(kProfile, caps);
        EXPECT_FALSE(refused.ok);
        EXPECT_EQ(refused.error.rule, "profile.caps");
        EXPECT_NE(refused.error.message.find("session feature cap"), std::string::npos);
    }
    EXPECT_TRUE(FeatureCapsProblem({}).empty());
    EXPECT_NE(FeatureCapsProblem(bad[3]).find("state_bytes"), std::string::npos);
    EXPECT_TRUE(
        CompileCaps(kProfile,
                    Caps(kFeatureStateBytesCeiling, kFeatureIdLengthCeiling, kFeatureEventsCeiling))
            .ok);
}

// ---- feature graph -------------------------------------------------------------

// Order in the document is shuffled; `vault` runs after `walk` and `zeta` before
// `alpha`, both against ascending ID. `ghost` is optional and denied by the mode.
const std::string kGraphProfile = R"({
  "schema": "luminumbra.body_profile.v1",
  "id": "graph",
  "revision": 1,
  "rig": {"plan": "biped", "authority": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"},
  "physical": {"mass_g": 70000},
  "features": [
    {"id": "stamina", "module": 3, "api": {"major": 1, "minor": 0}, "phase": "cost",
     "state": {"schema": 2, "bytes": 4}, "writes": ["cost", "constraint"], "events": 2},
    {"id": "alpha", "module": 6, "api": {"major": 1, "minor": 0}, "phase": "constraint",
     "state": {"schema": 1, "bytes": 4}, "writes": ["additive"]},
    {"id": "vault", "module": 2, "api": {"major": 1, "minor": 0}, "phase": "motion", "after": ["walk"],
     "state": {"schema": 1, "bytes": 4}, "writes": ["root", "cost", "additive"], "queries": 2},
    {"id": "zeta", "module": 5, "api": {"major": 1, "minor": 0}, "phase": "constraint",
     "before": ["alpha"], "state": {"schema": 1, "bytes": 4}, "writes": ["constraint"]},
    {"id": "walk", "module": 1, "api": {"major": 1, "minor": 0}, "phase": "motion",
     "state": {"schema": 1, "bytes": 8}, "writes": ["root", "cost"], "queries": 3},
    {"id": "ghost", "module": 7, "api": {"major": 1, "minor": 0}, "phase": "motion",
     "state": {"schema": 1, "bytes": 4}, "writes": ["additive"], "queries": 4, "optional": true},
    {"id": "trail", "module": 8, "api": {"major": 1, "minor": 0}, "phase": "intent",
     "residency": "cosmetic", "optional": true}
  ]
})";

const std::string kDenyGhost =
    R"({"schema": "luminumbra.body_restriction.v1", "id": "m", "deny": ["ghost"]})";

struct Calls {
    int initialize = 0;
    int propose = 0;
    int settle = 0;
    int encode = 0;
    int restore = 0;
    int validate = 0;
};

struct Script {
    FeatureProposal proposal;
    FeatureStatus propose_status = FeatureStatus::Ok;
    FeatureStatus settle_status = FeatureStatus::Ok;
    FeatureStatus validate_status = FeatureStatus::Ok;
    int attempt_queries = 0;
    bool escape = false;
    std::uint16_t events = 0;
    bool short_restore = false;
};

// Deterministic scripted feature: its state is a little-endian tick counter.
class ScriptedFeature final : public Feature {
public:
    ScriptedFeature(FeatureDesc desc, Script script, std::shared_ptr<Calls> calls)
        : desc_(std::move(desc))
        , script_(script)
        , calls_(std::move(calls)) {}

    [[nodiscard]] FeatureDesc describe() const override {
        return desc_;
    }
    FeatureStatus validate(const ResolvedFeature& declared, const RigGeometry& rig) const override {
        ++calls_->validate;
        (void)rig;
        return declared.id == desc_.id ? script_.validate_status : FeatureStatus::Refused;
    }
    FeatureStatus initialize(const SpawnView& spawn, StateBuffer& state) const override {
        ++calls_->initialize;
        std::fill(state.data, state.data + state.capacity, static_cast<std::uint8_t>(spawn.seed));
        state.size = state.capacity;
        return FeatureStatus::Ok;
    }
    FeatureStatus propose(const TickView& tick,
                          const StateView& state,
                          QueryGate& queries,
                          FeatureProposal& proposal) const override {
        ++calls_->propose;
        (void)tick;
        (void)state;
        for (int i = 0; i < script_.attempt_queries; ++i) {
            WorldHit hit;
            (void)queries.Cast(WorldQuery{}, hit);
        }
        proposal = script_.proposal;
        return script_.propose_status;
    }
    FeatureStatus settle(const ResultView& result,
                         const StateView& state,
                         StateBuffer& next,
                         EventBuffer& events) const override {
        ++calls_->settle;
        std::copy(state.data, state.data + state.size, next.data);
        if (next.capacity >= 4) {
            const std::uint32_t counter = (static_cast<std::uint32_t>(next.data[0]) |
                                           (static_cast<std::uint32_t>(next.data[1]) << 8)) +
                                          (result.accepted ? 1u : 0u);
            next.data[0] = static_cast<std::uint8_t>(counter);
            next.data[1] = static_cast<std::uint8_t>(counter >> 8);
        }
        next.size = static_cast<std::uint16_t>(next.capacity + (script_.escape ? 1 : 0));
        for (std::uint16_t i = 0; i < script_.events && i < events.capacity; ++i) {
            events.data[i] = {desc_.module, static_cast<std::int32_t>(result.resolved.cost)};
        }
        events.count = script_.events;
        return script_.settle_status;
    }
    FeatureStatus encode(const StateView& state, StateBuffer& canonical) const override {
        ++calls_->encode;
        std::copy(state.data, state.data + state.size, canonical.data);
        canonical.size = state.size;
        return FeatureStatus::Ok;
    }
    FeatureStatus restore(const StateView& canonical,
                          StateBuffer& scratch,
                          std::uint16_t& consumed) const override {
        ++calls_->restore;
        const std::uint16_t take =
            script_.short_restore && canonical.size > 0 ? canonical.size - 1 : canonical.size;
        std::copy(canonical.data, canonical.data + take, scratch.data);
        std::fill(scratch.data + take, scratch.data + scratch.capacity, 0);
        scratch.size = scratch.capacity;
        consumed = take;
        return FeatureStatus::Ok;
    }

private:
    FeatureDesc desc_;
    Script script_;
    std::shared_ptr<Calls> calls_;
};

class CountingWorld final : public WorldQueries {
public:
    WorldHit Cast(const WorldQuery& query) noexcept override {
        (void)query;
        ++casts;
        return {true, casts * 100, 1};
    }
    std::int32_t casts = 0;
};

FeatureDesc DescOf(const BodyProfile& profile, const std::string& id) {
    const ResolvedFeature* f = profile.find(id);
    if (f == nullptr) {
        // Disabled features are not in the resolved list; describe ghost by hand.
        return {id, 7, 1, 0, 1, 4, FeatureResidency::Authority, 1, kWriteAdditive};
    }
    return {f->id,
            f->module,
            f->api_major,
            f->api_minor,
            f->state_schema,
            f->state_bytes,
            f->residency,
            f->phase,
            f->writes};
}

struct GraphFixture {
    std::shared_ptr<const BodyProfile> profile;
    std::map<std::string, Script> scripts;
    std::map<std::string, std::shared_ptr<Calls>> calls;
    RigGeometry rig = MakeRig();

    explicit GraphFixture(const std::string& json = kGraphProfile,
                          const std::string& mode = kDenyGhost) {
        const Compiled c = Compile(json, {}, mode);
        EXPECT_TRUE(c.ok) << c.error.rule << ": " << c.error.message;
        profile = c.profile;
        FeatureProposal walk;
        walk.writes = kWriteRoot | kWriteCost;
        walk.root_priority = 1;
        walk.root_velocity_mm_s = {1500, 0, 0};
        walk.cost = 2;
        FeatureProposal vault;
        vault.writes = kWriteRoot | kWriteCost | kWriteAdditive;
        vault.root_priority = 5;
        vault.root_velocity_mm_s = {2000, 0, 900};
        vault.additive_mm_s2 = {0, 0, 300};
        vault.cost = 7;
        FeatureProposal stamina;
        stamina.writes = kWriteCost | kWriteConstraint;
        stamina.cost = 1;
        stamina.speed_cap_mm_s = 2500;
        FeatureProposal zeta;
        zeta.writes = kWriteConstraint;
        zeta.speed_cap_mm_s = 1800;
        FeatureProposal alpha;
        alpha.writes = kWriteAdditive;
        alpha.additive_mm_s2 = {10, 20, -30};
        scripts["walk"] = {walk};
        scripts["walk"].attempt_queries = 5;
        scripts["vault"] = {vault};
        scripts["vault"].attempt_queries = 1;
        scripts["stamina"] = {stamina};
        scripts["stamina"].events = 2;
        scripts["zeta"] = {zeta};
        scripts["alpha"] = {alpha};
        scripts["ghost"] = {alpha};
        scripts["ghost"].attempt_queries = 4;
        scripts["trail"] = {};
        for (const auto& [id, script] : scripts) {
            (void)script;
            calls[id] = std::make_shared<Calls>();
        }
    }

    std::shared_ptr<const Feature> Make(const std::string& id) const {
        return std::make_shared<ScriptedFeature>(
            DescOf(*profile, id), scripts.at(id), calls.at(id));
    }

    // Binds in the given order and compiles.
    bool
    Build(FeatureRegistry& registry, const std::vector<std::string>& ids, GraphError& error) const {
        for (const std::string& id : ids) {
            if (!registry.Bind(Make(id), error)) {
                return false;
            }
        }
        const std::array<std::string, 0> services{};
        return registry.Compile(profile, rig, services, error);
    }
};

const std::vector<std::string> kAllIds{
    "alpha", "ghost", "stamina", "trail", "vault", "walk", "zeta"};

TEST(BodyFeatureAdmission, Graph) {
    GraphFixture fx;
    if (!fx.profile) {
        FAIL() << "no profile";
    }
    EXPECT_EQ(fx.profile->disabled, (std::vector<std::string>{"ghost"}));

    // Stable ID order inside fixed phases, independent of binding order.
    FeatureRegistry a;
    FeatureRegistry b;
    GraphError error;
    ASSERT_TRUE(fx.Build(a, kAllIds, error)) << error.rule << ": " << error.message;
    std::vector<std::string> reversed(kAllIds.rbegin(), kAllIds.rend());
    ASSERT_TRUE(fx.Build(b, reversed, error)) << error.rule << ": " << error.message;
    const std::vector<std::string> expected{"trail", "walk", "vault", "zeta", "alpha", "stamina"};
    EXPECT_EQ(a.order(), expected);
    EXPECT_EQ(b.order(), expected);
    for (const auto& [id, calls] : fx.calls) {
        EXPECT_EQ(calls->validate, id == "ghost" ? 0 : 2) << id;
    }

    std::vector<ModuleSlice> sa;
    std::vector<ModuleSlice> sb;
    ASSERT_TRUE(a.Initialize({0, 0}, sa, error)) << error.message;
    ASSERT_TRUE(b.Initialize({0, 0}, sb, error)) << error.message;
    ASSERT_EQ(sa.size(), 5u); // authority features only: walk vault stamina zeta alpha
    EXPECT_TRUE(std::is_sorted(sa.begin(), sa.end(), [](const auto& x, const auto& y) {
        return x.module_id < y.module_id;
    }));

    // Bounded propose/settle: one root proposal accepted, costs charged once.
    CountingWorld world;
    const StepResult r = a.Step({1, 0, 0}, sa, &world);
    ASSERT_TRUE(r.published) << r.fault;
    EXPECT_EQ(r.resolved.root_module, 2); // vault outranks walk
    EXPECT_EQ(r.resolved.root_velocity_mm_s, (std::array<std::int32_t, 3>{2000, 0, 900}));
    EXPECT_EQ(r.resolved.additive_mm_s2, (std::array<std::int32_t, 3>{10, 20, 270}));
    EXPECT_EQ(r.resolved.speed_cap_mm_s, 1800);
    EXPECT_EQ(r.resolved.cost, 8); // vault 7 + stamina 1; the losing walk is not charged
    EXPECT_EQ(r.proposals, 5u);
    EXPECT_EQ(r.accepted, 4u);
    EXPECT_EQ(r.events.size(), 2u);
    // walk tries 5 casts against its budget of 3, vault 1 of 2.
    EXPECT_EQ(r.queries, (QueryCounters{6, 4, 2, 3}));
    EXPECT_EQ(world.casts, 4);
    // Zero calls and zero queries for the disabled feature; cosmetic stays out of authority.
    EXPECT_EQ(fx.calls.at("ghost")->propose, 0);
    EXPECT_EQ(fx.calls.at("ghost")->settle, 0);
    EXPECT_EQ(fx.calls.at("ghost")->initialize, 0);
    EXPECT_EQ(fx.calls.at("trail")->propose, 0);
    EXPECT_EQ(fx.calls.at("walk")->propose, 1);

    const StepResult rb = b.Step({1, 0, 0}, sb, &world);
    ASSERT_TRUE(rb.published) << rb.fault;
    EXPECT_EQ(rb.trace, r.trace);
    EXPECT_EQ(sb, sa);

    // Encode/restore round trip; trailing bytes and short decodes refuse into scratch.
    std::vector<std::uint8_t> record;
    ASSERT_TRUE(a.Encode(sa, record, error)) << error.message;
    std::vector<ModuleSlice> restored;
    ASSERT_TRUE(a.Restore(record, restored, error)) << error.message;
    EXPECT_EQ(restored, sa);
    std::vector<std::uint8_t> trailing = record;
    trailing.push_back(0);
    const std::vector<ModuleSlice> untouched = restored;
    EXPECT_FALSE(a.Restore(trailing, restored, error));
    EXPECT_EQ(error.rule, "graph.restore");
    EXPECT_EQ(restored, untouched);
    std::vector<std::uint8_t> truncated(record.begin(), record.end() - 1);
    EXPECT_FALSE(a.Restore(truncated, restored, error));
    EXPECT_EQ(restored, untouched);

    // Inject a cycle.
    {
        GraphFixture cyc(Replace(kGraphProfile,
                                 R"("phase": "constraint",
     "state": {"schema": 1, "bytes": 4}, "writes": ["additive"]})",
                                 R"("phase": "constraint", "before": ["zeta"],
     "state": {"schema": 1, "bytes": 4}, "writes": ["additive"]})"));
        FeatureRegistry registry;
        EXPECT_FALSE(cyc.Build(registry, kAllIds, error));
        EXPECT_EQ(error.rule, "graph.cycle");
        EXPECT_FALSE(registry.running());
        EXPECT_EQ(cyc.calls.at("walk")->validate, 0);
    }
    // Exclusive writers.
    {
        GraphFixture two(Replace(Replace(kGraphProfile,
                                         R"("writes": ["additive"]})",
                                         R"("writes": ["additive", "posture"]})"),
                                 R"("writes": ["constraint"]})",
                                 R"("writes": ["constraint", "posture"]})"));
        two.scripts["alpha"].proposal.writes |= kWritePosture;
        FeatureRegistry registry;
        EXPECT_FALSE(two.Build(registry, kAllIds, error));
        EXPECT_EQ(error.rule, "graph.writer");
    }
    // A 33rd module is refused at binding.
    {
        FeatureRegistry registry;
        for (int i = 0; i < 32; ++i) {
            FeatureDesc desc{"m" + std::to_string(i), static_cast<std::uint16_t>(100 + i)};
            ASSERT_TRUE(registry.Bind(
                std::make_shared<ScriptedFeature>(desc, Script{}, std::make_shared<Calls>()),
                error))
                << i;
        }
        FeatureDesc desc{"m32", 132};
        EXPECT_FALSE(registry.Bind(
            std::make_shared<ScriptedFeature>(desc, Script{}, std::make_shared<Calls>()), error));
        EXPECT_EQ(error.rule, "graph.count");
        EXPECT_EQ(registry.bound(), 32u);
    }
    // Escaped slice, failed callbacks and undeclared writes publish nothing.
    const auto expect_unpublished =
        [&](const std::string& id, const auto& mutate, const std::string& rule) {
            GraphFixture bad;
            mutate(bad.scripts[id]);
            FeatureRegistry registry;
            GraphError e;
            ASSERT_TRUE(bad.Build(registry, kAllIds, e)) << e.message;
            std::vector<ModuleSlice> slices;
            ASSERT_TRUE(registry.Initialize({0, 3}, slices, e));
            const std::vector<ModuleSlice> before = slices;
            CountingWorld w;
            const StepResult step = registry.Step({1, 0, 0}, slices, &w);
            EXPECT_FALSE(step.published) << id;
            EXPECT_EQ(step.fault, rule) << id;
            EXPECT_EQ(slices, before) << id;
            EXPECT_TRUE(step.events.empty()) << id;
        };
    expect_unpublished("zeta", [](Script& s) { s.escape = true; }, "graph.escaped_slice");
    expect_unpublished(
        "walk", [](Script& s) { s.propose_status = FeatureStatus::Fault; }, "graph.fault");
    expect_unpublished(
        "stamina", [](Script& s) { s.settle_status = FeatureStatus::Fault; }, "graph.fault");
    expect_unpublished(
        "alpha", [](Script& s) { s.proposal.writes |= kWriteCamera; }, "graph.undeclared_write");
    expect_unpublished("stamina", [](Script& s) { s.events = 3; }, "graph.events");

    // Shutdown quiesces: no callback runs afterwards.
    const int proposes = fx.calls.at("walk")->propose;
    a.Shutdown();
    EXPECT_FALSE(a.running());
    const StepResult after = a.Step({2, 0, 0}, sa, &world);
    EXPECT_FALSE(after.published);
    EXPECT_EQ(after.fault, "graph.state");
    EXPECT_EQ(fx.calls.at("walk")->propose, proposes);
}

TEST(BodyFeatureAdmission, GraphBindingMatchesDeclaration) {
    GraphError error;
    {
        GraphFixture fx;
        FeatureRegistry registry;
        std::vector<std::string> ids = kAllIds;
        ids.erase(std::find(ids.begin(), ids.end(), "walk"));
        EXPECT_FALSE(fx.Build(registry, ids, error));
        EXPECT_EQ(error.rule, "graph.missing");
    }
    {
        GraphFixture fx;
        FeatureRegistry registry;
        FeatureDesc desc = DescOf(*fx.profile, "walk");
        desc.state_bytes = 16;
        ASSERT_TRUE(registry.Bind(
            std::make_shared<ScriptedFeature>(desc, Script{}, std::make_shared<Calls>()), error));
        EXPECT_FALSE(registry.Bind(fx.Make("walk"), error));
        EXPECT_EQ(error.rule, "graph.duplicate");
        const std::array<std::string, 0> services{};
        EXPECT_FALSE(registry.Compile(fx.profile, fx.rig, services, error));
        EXPECT_EQ(error.rule, "graph.describe");
    }
    {
        GraphFixture fx;
        FeatureRegistry registry;
        FeatureDesc desc{"stranger", 40};
        ASSERT_TRUE(registry.Bind(
            std::make_shared<ScriptedFeature>(desc, Script{}, std::make_shared<Calls>()), error));
        EXPECT_FALSE(fx.Build(registry, kAllIds, error));
        EXPECT_EQ(error.rule, "graph.unknown");
    }
    {
        GraphFixture fx;
        fx.scripts["zeta"].validate_status = FeatureStatus::Refused;
        FeatureRegistry registry;
        EXPECT_FALSE(fx.Build(registry, kAllIds, error));
        EXPECT_EQ(error.rule, "graph.validate");
        EXPECT_FALSE(registry.running());
    }
    {
        // Without the mode denial ghost is enabled and runs; with it the profile differs.
        GraphFixture fx(kGraphProfile, {});
        FeatureRegistry registry;
        ASSERT_TRUE(fx.Build(registry, kAllIds, error)) << error.message;
        EXPECT_EQ(registry.order(),
                  (std::vector<std::string>{
                      "trail", "ghost", "walk", "vault", "zeta", "alpha", "stamina"}));
    }
}

TEST(BodyFeatureAdmission, GraphQueryBudgetPerTick) {
    // The profile's per-tick budget caps the sum across features.
    GraphFixture fx(kGraphProfile,
                    R"({"schema": "luminumbra.body_restriction.v1", "id": "m", "deny": ["ghost"],
                        "limits": {"queries_per_tick": 5}})");
    if (!fx.profile) {
        FAIL() << "no profile";
    }
    fx.scripts["vault"].attempt_queries = 2;
    FeatureRegistry registry;
    GraphError error;
    ASSERT_TRUE(fx.Build(registry, kAllIds, error)) << error.message;
    std::vector<ModuleSlice> slices;
    ASSERT_TRUE(registry.Initialize({0, 0}, slices, error));
    CountingWorld world;
    StepResult r = registry.Step({1, 0, 0}, slices, &world);
    ASSERT_TRUE(r.published);
    EXPECT_EQ(r.queries, (QueryCounters{7, 5, 2, 3}));
    // Without a world every query is refused, and the tick still publishes.
    r = registry.Step({2, 0, 0}, slices, nullptr);
    ASSERT_TRUE(r.published);
    EXPECT_EQ(r.queries, (QueryCounters{7, 0, 7, 0}));
}

} // namespace
