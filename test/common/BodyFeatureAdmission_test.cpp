// Body profiles (luminumbra.body_profile.v1): layering, restriction, rig pin,
// requirement resolution and canonical digests.
//
// Detector: BodyFeatureAdmission.Policy.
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

} // namespace
