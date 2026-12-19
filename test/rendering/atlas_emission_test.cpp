#include "AtlasGlowFixture.h"

#include "audio/NullAudioManager.h"
#include "systems/AetherFieldSystem.h"
#include <gtest/gtest.h>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::Rendering;

TEST(AtlasEmission, RequiresLuminousRoleRealMaskAndBoundedProfile) {
    TestSupport::GlowFixture f;
    const nlohmann::json mutations = {{"intensity", 9},
                                      {"radius_m", 6.01},
                                      {"pulse_hz", .51},
                                      {"pulse_amplitude", .11},
                                      {"aether_response", -1},
                                      {"linear_rgb", {0, 2, 0}},
                                      {"material_version", 2},
                                      {"masks", {"near"}}};
    for (const auto& [key, value] : mutations.items()) {
        auto bad = f;
        bad.profile[key] = value;
        EXPECT_THROW((void)bad.admit(), std::invalid_argument) << key;
    }
    f.levels.back() = std::make_shared<StaticMaterial>();
    EXPECT_THROW((void)f.admit(), std::invalid_argument);
    f = TestSupport::GlowFixture{};
    f.kit.parts.at("prism").prop.emplace().materialId = "soil";
    EXPECT_THROW((void)f.admit(), std::invalid_argument);
    f = TestSupport::GlowFixture{};
    f.profile["hum"]["acoustic_version"] = 2;
    EXPECT_THROW((void)f.admit(), std::invalid_argument);
    f.profile["hum"]["acoustic_version"] = 1;
    f.profile["hum"]["event"] = "unbound";
    EXPECT_THROW((void)f.admit(), std::invalid_argument);
    f.profile.erase("hum");
    EXPECT_TRUE(f.admit().hum.empty());
}

TEST(AtlasEmission, NearestEightStableSilentAndIndependentOfField) {
    Systems::AetherFieldSystem field(424242);
    field.Update(137, Vec3(0));
    const auto before = field.ComputeAetherSubHash();
    const auto glow = TestSupport::GlowFixture{}.admit();
    StaticDrawSnapshot snapshot;
    auto& draw = snapshot.draws.emplace_back();
    draw.key.instance_id = "anchor";
    draw.material = std::make_shared<StaticMaterial>(glow.material(0, 0));
    std::vector<Landmark> authored;
    OfferAuthoredLights(authored, snapshot, glm::vec3(0));
    draw.material = std::make_shared<StaticMaterial>(glow.material(1, 0));
    OfferAuthoredLights(authored, snapshot, glm::vec3(0));
    ASSERT_EQ(authored.size(), 1u);
    EXPECT_EQ(authored.front().hum, "quiet");
    EXPECT_EQ(authored.front().light.intensity, 3);
    std::vector<Landmark> sites;
    for (std::uint64_t id = 0; id < 65; ++id) {
        auto l = glow.landmark(id, glm::vec3(1), static_cast<double>(id) / 30);
        EXPECT_LE(l.light.radius, 6);
        EXPECT_GE(l.light.intensity, 2.7f);
        EXPECT_LE(l.light.intensity, 3.3f);
        sites.push_back(l);
    }
    const auto first = NearbyLandmarks(sites, glm::vec3(0));
    std::ranges::reverse(sites);
    const auto second = NearbyLandmarks(sites, glm::vec3(0));
    ASSERT_EQ(first.size(), 8u);
    ASSERT_EQ(second.size(), first.size());
    for (std::size_t i = 0; i < first.size(); ++i) {
        EXPECT_EQ(first[i].site, i);
        EXPECT_EQ(second[i].site, i);
    }
    struct Recorder {
        int loops = 0;
        float gain = 0;
        void PlayAmbientLoop(const std::string&, glm::vec3, float) {
            ++loops;
        }
        void StopAmbientLoop(const std::string&) {
            --loops;
        }
        void SetAmbientVolume(const std::string&, float value) {
            gain = value;
        }
    } recorder;
    LandmarkHum hum;
    hum.update(recorder, first, false);
    EXPECT_GT(recorder.gain, 0);
    hum.update(recorder, second, true);
    EXPECT_EQ(recorder.loops, 1);
    EXPECT_EQ(recorder.gain, 0);
    hum.update(recorder, {}, false);
    EXPECT_EQ(recorder.loops, 0);
    Client::NullAudioManager silent;
    hum.update(silent, first, false);
    hum.update(silent, {}, false);
    EXPECT_EQ(before, field.ComputeAetherSubHash());
}
} // namespace
