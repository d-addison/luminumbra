#include "audio/SoundEvents.h"

#include "luminumbra_common/materials/PhysicalMaterial.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <set>
#include <stdexcept>
#include <string>

using namespace Luminumbra::Client::Audio;
using Json = nlohmann::json;

namespace {

Json Document(Json events) {
    return {{"schema", "luminumbra.sound_events.v1"}, {"events", std::move(events)}};
}

Json Footstep() {
    return Json::parse(R"({
        "role": "footstep",
        "layers": [
            {"clips": ["audio/a.wav", "audio/b.wav"], "gain_jitter_db": 1.5, "pitch_jitter": 0.5},
            {"clips": ["audio/splash.wav", "audio/a.wav"],
             "wetness": {"gain_db": [[0.2, -90], [1, 0]]}}
        ]})");
}

std::string Refusal(const Json& document) {
    try {
        (void)SoundLibrary::Parse(document.dump());
    } catch (const std::invalid_argument& error) {
        return error.what();
    }
    return "";
}

Luminumbra::Materials::PhysicalMaterialRegistry ShippedMaterials() {
    return Luminumbra::Materials::PhysicalMaterialRegistry::LoadFile(
        std::string(LUMINUMBRA_TEST_SOURCE_DIR) + "/data/common/physical_materials.json");
}

} // namespace

TEST(SoundEvents, RoleSuppliesLevelBusAndPriority) {
    const auto library = SoundLibrary::Parse(Document({{"footstep_stone", Footstep()}}).dump());
    const auto index = library.Find("footstep_stone");
    if (!index)
        FAIL();
    const SoundEvent& event = library.Events()[*index];
    const RoleMix& mix = DefaultRoleMix(SoundRole::Footstep);
    EXPECT_EQ(mix.name, "footstep");
    EXPECT_FLOAT_EQ(event.level_lufs, mix.level_lufs);
    EXPECT_EQ(event.bus, MixBus::Sfx);
    EXPECT_EQ(event.priority, mix.priority);
    EXPECT_FALSE(event.Loops());
    // Shared files are listed, and so decoded, once.
    EXPECT_EQ(library.ClipPaths(),
              (std::vector<std::string>{"audio/a.wav", "audio/b.wav", "audio/splash.wav"}));
    EXPECT_EQ(event.layers[1].clips, (std::vector<std::uint32_t>{2, 0}));
    EXPECT_FALSE(library.Find("footstep"));
}

TEST(SoundEvents, EveryRoleHasItsOwnName) {
    std::set<std::string_view> names;
    for (std::size_t i = 0; i < kSoundRoleCount; ++i)
        names.insert(DefaultRoleMix(static_cast<SoundRole>(i)).name);
    EXPECT_EQ(names.size(), kSoundRoleCount);
    EXPECT_EQ(DefaultRoleMix(SoundRole::RoomAir).name, "room_air");
    EXPECT_EQ(DefaultRoleMix(SoundRole::Music).name, "music");
}

TEST(SoundEvents, CurveInterpolatesAndHoldsItsEnds) {
    SoundCurve curve;
    EXPECT_FLOAT_EQ(curve.At(0.5f, 7.0f), 7.0f);
    curve.points[0] = {0.2f, -10.0f};
    curve.points[1] = {0.6f, 0.0f};
    curve.count = 2;
    EXPECT_FLOAT_EQ(curve.At(0.0f, 7.0f), -10.0f);
    EXPECT_NEAR(curve.At(0.4f, 7.0f), -5.0f, 1e-5f);
    EXPECT_FLOAT_EQ(curve.At(1.0f, 7.0f), 0.0f);
}

TEST(SoundEvents, RefusalNamesTheEventAndField) {
    const auto with = [](auto change) {
        Json event = Footstep();
        change(event);
        return Refusal(Document({{"step", event}}));
    };
    EXPECT_NE(with([](Json& e) { e["volume"] = 1; }).find("step: unknown field 'volume'"),
              std::string::npos);
    EXPECT_NE(with([](Json& e) { e["role"] = "boom"; }).find("step.role"), std::string::npos);
    EXPECT_NE(with([](Json& e) { e["layers"] = Json::array(); }).find("step.layers"),
              std::string::npos);
    EXPECT_NE(with([](Json& e) { e["layers"][0]["clips"] = {"../secret.wav"}; }).find("clips"),
              std::string::npos);
    EXPECT_NE(with([](Json& e) { e["layers"][0]["clips"] = {"C:\\a.wav"}; }).find("clips"),
              std::string::npos);
    EXPECT_NE(with([](Json& e) { e["layers"][0]["clips"] = {"a.wav", "a.wav"}; }).find("twice"),
              std::string::npos);
    EXPECT_NE(with([](Json& e) { e["layers"][0].erase("clips"); }).find("either clips or synth"),
              std::string::npos);
    EXPECT_NE(with([](Json& e) { e["stop_below"] = 0.5; }).find("stop_below"), std::string::npos);
    EXPECT_NE(with([](Json& e) { e["max_distance_m"] = 0.5; }).find("max_distance_m"),
              std::string::npos);
    EXPECT_NE(with([](Json& e) {
                  e["layers"][1]["wetness"]["gain_db"] = {{0.5, 0}, {0.5, 1}};
              }).find("positions must rise"),
              std::string::npos);
    EXPECT_NE(with([](Json& e) { e["layers"][0]["gain_db"] = "loud"; }).find("gain_db"),
              std::string::npos);
    EXPECT_NE(Refusal(Document({{"Bad Name", Footstep()}})).find("Bad Name"), std::string::npos);
    EXPECT_NE(Refusal({{"schema", "v0"}, {"events", Json::object()}}).find("schema"),
              std::string::npos);
    EXPECT_THROW((void)SoundLibrary::Parse("{"), std::invalid_argument);
}

TEST(SoundEvents, AnEventCanWaitForItsRecording) {
    const auto library = SoundLibrary::Parse(
        Document({{"thump", {{"role", "impact"}, {"no_recording", true}}}, {"step", Footstep()}})
            .dump());
    EXPECT_EQ(library.AwaitingRecordings(), std::vector<std::string>{"thump"});
    const auto index = library.Find("thump");
    if (!index)
        FAIL();
    const auto& thump = library.Events()[*index];
    EXPECT_TRUE(thump.layers.empty());
    EXPECT_FALSE(thump.Loops());

    // It is one or the other, and an empty event must say so.
    Json both = Footstep();
    both["no_recording"] = true;
    EXPECT_NE(Refusal(Document({{"step", both}})).find("no_recording must go"), std::string::npos);
    EXPECT_NE(Refusal(Document({{"step", {{"role", "impact"}}}})).find("step.layers"),
              std::string::npos);
}

TEST(SoundEvents, AWaitingMaterialEventIsNotReplacedByItsFallback) {
    const auto library = SoundLibrary::Parse(
        Document({{"footstep_wood", {{"role", "footstep"}, {"no_recording", true}}},
                  {"footstep_stone", Footstep()}})
            .dump());
    const auto materials = ShippedMaterials();
    const auto request = library.Resolve(materials.Find("wood_dry")->footstep);
    if (!request)
        FAIL();
    EXPECT_EQ(library.Events()[request->event].name, "footstep_wood");
}

TEST(SoundEvents, DuplicateEventIsRefused) {
    const std::string body = Footstep().dump();
    EXPECT_THROW(
        (void)SoundLibrary::Parse(R"({"schema":"luminumbra.sound_events.v1","events":{"a":)" +
                                  body + R"(,"a":)" + body + "}}"),
        std::invalid_argument);
}

TEST(SoundEvents, MaterialBindingUsesItsEventThenItsFallback) {
    const auto materials = ShippedMaterials();
    ASSERT_FALSE(materials.Materials().empty());
    const auto& binding = materials.Materials().front().footstep;

    const auto fallback_only =
        SoundLibrary::Parse(Document({{binding.fallback.event, Footstep()}}).dump());
    const auto fallback = fallback_only.Resolve(binding);
    if (!fallback)
        FAIL();
    EXPECT_FLOAT_EQ(fallback->gain_db, binding.fallback.gainDb);
    EXPECT_FLOAT_EQ(fallback->pitch, binding.fallback.pitchRatio);

    const auto both = SoundLibrary::Parse(
        Document({{binding.event, Footstep()}, {binding.fallback.event, Footstep()}}).dump());
    const auto own = both.Resolve(binding);
    if (!own)
        FAIL();
    EXPECT_EQ(both.Events()[own->event].name, binding.event);
    EXPECT_FLOAT_EQ(own->gain_db, 0.0f);
    EXPECT_FLOAT_EQ(own->pitch, 1.0f);
}

TEST(SoundEvents, CoverageCheckNamesEverySilentMaterial) {
    const auto materials = ShippedMaterials();
    Json events = Json::object();
    for (const auto& material : materials.Materials()) {
        events[material.footstep.event] = Footstep();
        events[material.impact.event] = Footstep();
        events[material.scrape.event] = Footstep();
    }
    EXPECT_TRUE(SoundLibrary::Parse(Document(events).dump()).UnmappedMaterials(materials).empty());

    const auto nothing = SoundLibrary::Parse(Document(Json::object()).dump());
    EXPECT_EQ(nothing.UnmappedMaterials(materials).size(), materials.Materials().size() * 3);
}
