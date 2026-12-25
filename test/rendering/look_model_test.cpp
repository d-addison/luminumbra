#include "luminumbra_client/rendering/LookFollower.h"
#include "luminumbra_client/rendering/LookModel.h"
#include "luminumbra_common/core/IntegerPrimitives.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <array>
#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <string>
#include <string_view>

namespace {
using namespace Luminumbra::Rendering;
using Json = nlohmann::json;

Json Document() {
    return {{"schema", "luminumbra.look_model.v1"}, {"look_model_version", 1}};
}

void ExpectRejection(const Json& document, std::string_view path, std::string_view reason) {
    std::string error;
    EXPECT_FALSE(LookModel::FromJson(document, error).has_value());
    EXPECT_NE(error.find(path), std::string::npos) << error;
    EXPECT_NE(error.find(reason), std::string::npos) << error;
}

TEST(LookModelTest, PhotorealDefaultPreservesPbrAndDisablesStylization) {
    const LookModel model;
    EXPECT_EQ(LookModel::look_model_version, 1);
    EXPECT_EQ(model.preset(), LookPreset::PhotorealDefault);
    const auto look = model.Resolve();
    const LookRgb white{1.0, 1.0, 1.0};
    EXPECT_EQ(look.tone_curve, 1.0);
    EXPECT_EQ(look.contrast, 1.0);
    EXPECT_EQ(look.exposure_bias_ev, 0.0);
    EXPECT_EQ(look.shadow_tint, white);
    EXPECT_EQ(look.color_ramp_low, white);
    EXPECT_EQ(look.color_ramp_high, white);
    EXPECT_EQ(look.ambient_tint, white);
    EXPECT_EQ(look.ambient_intensity, 1.0);
    EXPECT_EQ(look.quantization, 0.0);
    EXPECT_EQ(look.banding, 0.0);

    std::string error = "stale";
    const auto implicit = LookModel::FromJson(Document(), error);
    if (!implicit) {
        FAIL() << "implicit is missing" << ": " << error;
    }
    EXPECT_TRUE(error.empty());
    EXPECT_EQ(*implicit, model);
    EXPECT_EQ(model.Resolve("forest", "night"), look);
}

// Hash the sorted, compact JSON of every resolved field, independent of struct
// padding, host byte order, and whether the author spelled out the preset.
std::uint64_t ReferenceHash(const LookParameters& look) {
    const auto bytes = look.ToJson().dump();
    return Luminumbra::Core::Fnv1a64(
        bytes.data(), bytes.size(), Luminumbra::Core::kFnv1a64StandardBasis);
}

TEST(LookModelTest, PhotorealReferenceDetectsDrift) {
    constexpr std::uint64_t reference = 0xcc4094b3084a8785ULL;
    const auto baseline = LookModel{}.Resolve();
    EXPECT_EQ(ReferenceHash(baseline), reference);
    auto changed = baseline;
    changed.color_ramp_high.back() = 0.999;
    EXPECT_NE(ReferenceHash(changed), reference);
    changed = baseline;
    changed.quantization = 0.01;
    EXPECT_NE(ReferenceHash(changed), reference);
}

TEST(LookModelTest, PresetsAreDistinctAndRoundTripWithoutOverrides) {
    for (const auto* name : {"PhotorealDefault", "AtmosphericFilm", "StylisedPainterly"}) {
        SCOPED_TRACE(name);
        auto doc = Document();
        doc.emplace("preset", name);
        std::string error;
        const auto model = LookModel::Parse(doc.dump(), error);
        if (!model) {
            FAIL() << "model is missing" << ": " << error;
        }
        EXPECT_EQ(model->ToJson(), doc);
        EXPECT_EQ(*model, LookModel(model->preset()));
        const auto look = model->Resolve();
        if (std::string_view(name) == "PhotorealDefault") {
            EXPECT_EQ(*model, LookModel{});
        } else if (std::string_view(name) == "AtmosphericFilm") {
            EXPECT_EQ(model->preset(), LookPreset::AtmosphericFilm);
            EXPECT_NE(look.shadow_tint, LookParameters{}.shadow_tint);
            EXPECT_EQ(look.quantization, 0.0);
        } else {
            EXPECT_EQ(model->preset(), LookPreset::StylisedPainterly);
            EXPECT_GT(look.quantization, 0.0);
            EXPECT_GT(look.banding, 0.0);
        }
    }
}

TEST(LookModelTest, SparseOverridesResolveByFieldAndRoundTripExactly) {
    constexpr std::string_view bytes = R"({
        "schema": "luminumbra.look_model.v1",
        "look_model_version": 1,
        "preset": "StylisedPainterly",
        "overrides": {
            "tone_curve": 1.0000000000000002, "exposure_bias_ev": -1.5, "contrast": 1.125,
            "color_ramp_low": [0.5, 0.625, 0.75], "ambient_intensity": 0.875
        },
        "scene_overrides": {
            "dusk": {"exposure_bias_ev": 0.0, "ambient_tint": [1.0, 0.875, 0.5],
                     "banding": 0.0, "quantization": 0.0},
            "noon": {"contrast": 1.5}
        },
        "biome_overrides": {
            "forest": {"exposure_bias_ev": 0.75, "contrast": 1.25, "banding": 0.5,
                       "shadow_tint": [0.75, 0.875, 1.0], "color_ramp_high": [1.0, 1.1, 1.2]},
            "254": {"ambient_intensity": 0.25}
        }
    })";
    std::string error;
    const auto model = LookModel::Parse(bytes, error);
    if (!model) {
        FAIL() << "model is missing" << ": " << error;
    }
    const auto base = model->Resolve();
    EXPECT_EQ(base.tone_curve, std::nextafter(1.0, 2.0));
    EXPECT_EQ(base.exposure_bias_ev, -1.5);
    EXPECT_EQ(base.contrast, 1.125);
    EXPECT_EQ(base.color_ramp_low, (LookRgb{0.5, 0.625, 0.75}));
    EXPECT_EQ(base.ambient_intensity, 0.875);
    EXPECT_EQ(model->Resolve("254").ambient_intensity, 0.25);
    EXPECT_EQ(model->Resolve("desert", "noon").contrast, 1.5);

    auto forest = base;
    forest.exposure_bias_ev = 0.75;
    forest.contrast = 1.25;
    forest.banding = 0.5;
    forest.shadow_tint = {0.75, 0.875, 1.0};
    forest.color_ramp_high = {1.0, 1.1, 1.2};
    EXPECT_EQ(model->Resolve("forest"), forest);

    auto dusk = forest;
    dusk.exposure_bias_ev = 0.0;
    dusk.ambient_tint = {1.0, 0.875, 0.5};
    dusk.quantization = 0.0;
    dusk.banding = 0.0;
    EXPECT_EQ(model->Resolve("forest", "dusk"), dusk);
    EXPECT_EQ(model->Resolve("unknown", "unknown"), base);
    EXPECT_EQ(model->Resolve("forest", "noon").contrast, 1.5);
    EXPECT_EQ(model->Resolve("forest", "dusk"), dusk);

    const auto encoded = model->ToJson();
    EXPECT_EQ(encoded, Json::parse(bytes));
    const auto restored = LookModel::Parse(encoded.dump(), error);
    if (!restored) {
        FAIL() << "restored is missing" << ": " << error;
    }
    EXPECT_EQ(*restored, *model);
    EXPECT_EQ(restored->Resolve("forest", "dusk"), dusk);
    EXPECT_EQ(restored->ToJson().dump(), encoded.dump());
}

TEST(LookModelTest, RejectsUnknownSchemaVersionPresetAndFields) {
    ExpectRejection(Json::array(), "/", "object");
    auto doc = Document();
    doc.erase("schema");
    ExpectRejection(doc, "/schema", "expected");
    doc = Document();
    doc.at("schema") = "luminumbra.look_model.v2";
    ExpectRejection(doc, "/schema", "expected");
    doc = Document();
    doc.erase("look_model_version");
    ExpectRejection(doc, "/look_model_version", "version 1");
    const auto versions = Json::array({0, 2, 4294967297ULL, 1.5, "1", true, nullptr});
    for (const auto& version : versions) {
        doc["look_model_version"] = version;
        ExpectRejection(doc, "/look_model_version", "version 1");
    }
    doc = Document();
    doc.emplace("preset", "photorealdefault");
    ExpectRejection(doc, "/preset", "unknown");
    doc = Document();
    doc.emplace("constrast", 1.0);
    ExpectRejection(doc, "/constrast", "unknown");
}

TEST(LookModelTest, AcceptsInclusiveLimitsAndRejectsAdjacentValuesWithoutRounding) {
    struct Limit {
        const char* name;
        double low;
        double high;
    };
    constexpr auto limits = std::to_array<Limit>({
        {"tone_curve", 0.5, 2.0},
        {"contrast", 0.0, 2.0},
        {"exposure_bias_ev", -8.0, 8.0},
        {"ambient_intensity", 0.0, 4.0},
        {"quantization", 0.0, 1.0},
        {"banding", 0.0, 1.0},
    });
    for (const auto& [name, low, high] : limits) {
        SCOPED_TRACE(name);
        auto doc = Document();
        doc.emplace("preset", "AtmosphericFilm");
        auto& knob = doc["overrides"][name];
        for (const double value : {low, high}) {
            knob = value;
            std::string error;
            const auto model = LookModel::FromJson(doc, error);
            if (!model) {
                FAIL() << "model is missing" << ": " << error;
            }
            EXPECT_EQ(model->Resolve().ToJson().at(name).get<double>(), value);
        }
        const auto path = std::string("/overrides/") + name;
        knob = std::nextafter(low, -10.0);
        ExpectRejection(doc, path, "out of range");
        knob = std::nextafter(high, 10.0);
        ExpectRejection(doc, path, "out of range");
    }
}

TEST(LookModelTest, PhotorealRequiresZeroInEveryLayer) {
    for (const auto* knob : {"quantization", "banding"}) {
        auto doc = Document();
        doc["overrides"][knob] = 0.01;
        ExpectRejection(doc, std::string("/overrides/") + knob, "requires zero");
        doc.emplace("preset", "PhotorealDefault");
        doc["overrides"][knob] = 0.0;
        for (const auto* group : {"biome_overrides", "scene_overrides"}) {
            doc[group]["test"][knob] = 0.01;
            ExpectRejection(doc, std::string("/") + group + "/test/" + knob, "requires zero");
            doc[group]["test"][knob] = 0.0;
        }
        std::string error;
        EXPECT_TRUE(LookModel::FromJson(doc, error)) << error;
    }
}

TEST(LookModelTest, RejectsNonFiniteInputsBeforeSerializationCanTurnThemIntoNull) {
    constexpr double infinity = std::numeric_limits<double>::infinity();
    for (const double value : {std::numeric_limits<double>::quiet_NaN(), infinity, -infinity}) {
        auto doc = Document();
        doc["overrides"]["contrast"] = value;
        ExpectRejection(doc, "/overrides/contrast", "finite");
        doc = Document();
        doc["scene_overrides"]["noon"]["ambient_tint"] = {0.0, value, 2.0};
        ExpectRejection(doc, "/scene_overrides/noon/ambient_tint/1", "finite");
    }
}

TEST(LookModelTest, RejectsMalformedOverridesEvenForInactiveLayers) {
    auto doc = Document();
    doc["biome_overrides"] = Json::array();
    ExpectRejection(doc, "/biome_overrides", "object");
    for (const auto* id : {"", "01", "255", "Bad", "bad id"}) {
        doc = Document();
        doc["biome_overrides"][id] = {{"contrast", 1}};
        ExpectRejection(doc, std::string("/biome_overrides/") + id, "invalid override ID");
    }
    doc = Document();
    doc["scene_overrides"]["12"] = {{"contrast", 1}};
    ExpectRejection(doc, "/scene_overrides/12", "invalid override ID");
    doc = Document();
    auto& layer = doc["scene_overrides"]["fog"];
    layer = nullptr;
    ExpectRejection(doc, "/scene_overrides/fog", "object");
    layer = Json::object();
    ExpectRejection(doc, "/scene_overrides/fog", "non-empty");
    layer = {{"contrsat", 1.0}};
    ExpectRejection(doc, "/scene_overrides/fog/contrsat", "unknown");
    layer = {{"contrast", true}};
    ExpectRejection(doc, "/scene_overrides/fog/contrast", "number");
    layer = {{"shadow_tint", {1, 1}}};
    ExpectRejection(doc, "/scene_overrides/fog/shadow_tint", "three RGB channels");
    layer = {{"color_ramp_low", {0, 1, 2.01}}};
    ExpectRejection(doc, "/scene_overrides/fog/color_ramp_low/2", "out of range");
    layer = {{"color_ramp_high", {-0.01, 1, 1}}};
    ExpectRejection(doc, "/scene_overrides/fog/color_ramp_high/0", "out of range");
    layer = {{"ambient_tint", {1, "1", 1}}};
    ExpectRejection(doc, "/scene_overrides/fog/ambient_tint/1", "number");
}

TEST(LookModelTest, RejectsDuplicateKeysAndMalformedJson) {
    std::string error;
    constexpr std::string_view duplicate = R"({
        "schema": "luminumbra.look_model.v1", "look_model_version": 1,
        "overrides": {"contrast": -1, "contrast": 1}
    })";
    EXPECT_FALSE(LookModel::Parse(duplicate, error));
    EXPECT_NE(error.find("/overrides/contrast"), std::string::npos) << error;
    EXPECT_NE(error.find("duplicate"), std::string::npos) << error;
    constexpr std::string_view overflow = R"({
        "schema": "luminumbra.look_model.v1", "look_model_version": 1,
        "biome_overrides": {"forest": {"contrast": 1e999}}
    })";
    EXPECT_FALSE(LookModel::Parse(overflow, error));
    EXPECT_NE(error.find("/biome_overrides/forest/contrast"), std::string::npos) << error;
    EXPECT_FALSE(LookModel::Parse("{", error));
    EXPECT_NE(error.find("invalid JSON"), std::string::npos) << error;
    EXPECT_FALSE(LookModel::Parse(Document().dump() + '\0' + "trailing", error));
    EXPECT_NE(error.find("zero byte"), std::string::npos) << error;
}

LookModel PlacesModel() {
    auto doc = Document();
    doc["biome_overrides"] = {{"forest", {{"contrast", 1.5}}},
                              {"desert", {{"contrast", 0.5}, {"exposure_bias_ev", 1.0}}}};
    doc["scene_overrides"] = {{"underwater", {{"ambient_intensity", 2.0}}}};
    std::string error;
    const auto model = LookModel::FromJson(doc, error);
    EXPECT_TRUE(model) << error;
    return model.value_or(LookModel{});
}

LookPlace In(std::string_view biome, float x = 0.0f) {
    LookPlace place;
    place.biome = biome;
    place.x = x;
    return place;
}

TEST(LookFollowerTest, EntersAtOnceThenEasesIntoTheNextBiome) {
    LookFollower follower;
    follower.set_model(PlacesModel());
    EXPECT_EQ(follower.update(In("forest"), 0.016).contrast, 1.5);
    double last = 1.5;
    for (int frame = 0; frame < 60; ++frame) {
        const auto look = follower.update(In("desert"), 0.05);
        EXPECT_LT(look.contrast, last);
        EXPECT_GT(look.contrast, last - 0.05) << "a visible step at frame " << frame;
        last = look.contrast;
    }
    for (int frame = 0; frame < 600; ++frame)
        (void)follower.update(In("desert"), 0.05);
    EXPECT_EQ(follower.update(In("desert"), 0.05), PlacesModel().Resolve("desert"));
}

TEST(LookFollowerTest, FrameRateDoesNotChangeTheBlend) {
    LookFollower slow, fast;
    for (auto* follower : {&slow, &fast}) {
        follower->set_model(PlacesModel());
        (void)follower->update(In("forest"), 0.0);
    }
    for (int frame = 0; frame < 20; ++frame)
        (void)slow.update(In("desert"), 0.05);
    for (int frame = 0; frame < 200; ++frame)
        (void)fast.update(In("desert"), 0.005);
    EXPECT_NEAR(
        slow.update(In("desert"), 0.0).contrast, fast.update(In("desert"), 0.0).contrast, 1.0e-9);
}

TEST(LookFollowerTest, BordersShareBothBiomesAndScenesApplyOnTop) {
    LookFollower follower;
    follower.set_model(PlacesModel());
    const auto look = follower.update(
        {.biome = "forest", .neighbor = "desert", .neighbor_weight = 0.25f, .scene = "underwater"},
        0.0);
    EXPECT_NEAR(look.contrast, 1.25, 1.0e-9);
    EXPECT_NEAR(look.exposure_bias_ev, 0.25, 1.0e-9);
    EXPECT_EQ(look.ambient_intensity, 2.0);
}

TEST(LookFollowerTest, TeleportsSnapAndPinnedLayersStay) {
    LookFollower follower;
    follower.set_model(PlacesModel());
    (void)follower.update(In("forest"), 0.0);
    EXPECT_EQ(follower.update(In("desert", 500.0f), 0.016).contrast, 0.5);
    follower.pin("forest", "underwater");
    const auto pinned = PlacesModel().Resolve("forest", "underwater");
    EXPECT_EQ(follower.update(In("desert", 500.0f), 0.016), pinned);
    EXPECT_EQ(
        follower.update(
            {.biome = "desert", .neighbor = "desert", .neighbor_weight = 0.5f, .scene = ""}, 0.016),
        pinned);
}

TEST(LookFollowerTest, TheDefaultLookNeverMoves) {
    LookFollower follower;
    for (const auto* biome : {"forest", "desert", ""})
        EXPECT_EQ(follower.update(In(biome), 0.05), LookParameters{});
}
} // namespace
