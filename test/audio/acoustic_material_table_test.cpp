#include "luminumbra_client/audio/AcousticMaterialTable.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {
using Luminumbra::Client::Audio::AcousticBands;
using Luminumbra::Client::Audio::AcousticMaterial;
using Luminumbra::Client::Audio::AcousticMaterialTable;
using Luminumbra::Client::Audio::DynamicBodyAcousticClassification;
using Luminumbra::Client::Audio::DynamicBodyAcousticDefinition;
using Luminumbra::Client::Audio::kDefaultDynamicBodyMaterialId;
using Luminumbra::Client::Audio::kRequiredAcousticMaterialIds;
using Json = nlohmann::json;

std::filesystem::path ShippedMaterialsPath() {
    return std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "data/audio/acoustic_materials.json";
}

std::string ReadShippedJsonText() {
    std::ifstream input(ShippedMaterialsPath(), std::ios::binary);
    EXPECT_TRUE(input.good());
    return std::string{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

Json LoadShippedJson() {
    return Json::parse(ReadShippedJsonText());
}

void ExpectValidBands(const AcousticBands& bands) {
    EXPECT_TRUE(std::isfinite(bands.low));
    EXPECT_TRUE(std::isfinite(bands.mid));
    EXPECT_TRUE(std::isfinite(bands.high));
    EXPECT_GE(bands.low, 0.0f);
    EXPECT_LE(bands.low, 1.0f);
    EXPECT_GE(bands.mid, 0.0f);
    EXPECT_LE(bands.mid, 1.0f);
    EXPECT_GE(bands.high, 0.0f);
    EXPECT_LE(bands.high, 1.0f);
}

TEST(AcousticMaterialTableTest, LoadsShippedMaterialsWithExpectedPhysicalOrdering) {
    const AcousticMaterialTable table = AcousticMaterialTable::LoadFile(ShippedMaterialsPath());
    EXPECT_FALSE(table.Empty());
    EXPECT_GE(table.Size(), kRequiredAcousticMaterialIds.size());

    for (const std::string_view required_id : kRequiredAcousticMaterialIds) {
        const AcousticMaterial* entry = table.Find(required_id);
        ASSERT_NE(entry, nullptr) << "missing required material: " << required_id;
        EXPECT_EQ(entry->id, required_id);
        ExpectValidBands(entry->absorption);
        ExpectValidBands(entry->scattering);
        ExpectValidBands(entry->transmission);
    }

    const AcousticMaterial& stone = table.Require("stone");
    const AcousticMaterial& foliage = table.Require("foliage");
    const AcousticMaterial& snow = table.Require("snow");
    const AcousticMaterial& glass = table.Require("glass");
    const AcousticMaterial& dynamic_body = table.Require("dynamic_body");

    EXPECT_GT(foliage.absorption.high, stone.absorption.high);
    EXPECT_GT(snow.absorption.high, stone.absorption.high);
    EXPECT_GT(glass.transmission.mid, stone.transmission.mid);
    EXPECT_GT(dynamic_body.absorption.high, stone.absorption.high);
    EXPECT_NE(dynamic_body, stone);

    EXPECT_EQ(table.BandRanges().low_min_hz, 0u);
    EXPECT_EQ(table.BandRanges().low_max_hz, 800u);
    EXPECT_EQ(table.BandRanges().mid_min_hz, 800u);
    EXPECT_EQ(table.BandRanges().mid_max_hz, 8000u);
    EXPECT_EQ(table.BandRanges().high_min_hz, 8000u);
    EXPECT_EQ(table.BandRanges().high_max_hz, 24000u);
}

TEST(AcousticMaterialTableTest, DynamicBodyWithExplicitMaterialResolvesToExplicitEntry) {
    const AcousticMaterialTable table = AcousticMaterialTable::LoadFile(ShippedMaterialsPath());

    const DynamicBodyAcousticClassification cloth_body =
        table.ClassifyDynamicBody(DynamicBodyAcousticDefinition{.material_id = "flesh_cloth"});
    ASSERT_NE(cloth_body.material, nullptr);
    EXPECT_FALSE(cloth_body.used_default_fallback);
    EXPECT_EQ(cloth_body.material->id, "flesh_cloth");
    EXPECT_EQ(*cloth_body.material, table.Require("flesh_cloth"));

    const DynamicBodyAcousticClassification crate_body =
        table.ClassifyDynamicBody(DynamicBodyAcousticDefinition{.material_id = "wood_crate"});
    ASSERT_NE(crate_body.material, nullptr);
    EXPECT_FALSE(crate_body.used_default_fallback);
    EXPECT_EQ(crate_body.material->id, "wood_crate");
    EXPECT_EQ(*crate_body.material, table.Require("wood_crate"));

    const DynamicBodyAcousticClassification wood_body =
        table.ClassifyDynamicBody(DynamicBodyAcousticDefinition{.material_id = "wood"});
    ASSERT_NE(wood_body.material, nullptr);
    EXPECT_FALSE(wood_body.used_default_fallback);
    EXPECT_EQ(wood_body.material->id, "wood");
}

TEST(AcousticMaterialTableTest, DynamicBodyWithoutExplicitMaterialFallsBackToDynamicBodyNotStone) {
    const AcousticMaterialTable table = AcousticMaterialTable::LoadFile(ShippedMaterialsPath());
    const AcousticMaterial& stone = table.Require("stone");
    const AcousticMaterial& expected_default = table.DefaultDynamicBodyMaterial();
    EXPECT_EQ(expected_default.id, kDefaultDynamicBodyMaterialId);
    EXPECT_NE(expected_default.id, "stone");

    const DynamicBodyAcousticClassification unspecified =
        table.ClassifyDynamicBody(DynamicBodyAcousticDefinition{});
    ASSERT_NE(unspecified.material, nullptr);
    EXPECT_TRUE(unspecified.used_default_fallback);
    EXPECT_EQ(unspecified.material->id, "dynamic_body");
    EXPECT_NE(unspecified.material->id, "stone");
    EXPECT_EQ(*unspecified.material, expected_default);
    EXPECT_NE(*unspecified.material, stone);

    const DynamicBodyAcousticClassification empty_id =
        table.ClassifyDynamicBody(DynamicBodyAcousticDefinition{.material_id = ""});
    ASSERT_NE(empty_id.material, nullptr);
    EXPECT_TRUE(empty_id.used_default_fallback);
    EXPECT_EQ(empty_id.material->id, "dynamic_body");

    const DynamicBodyAcousticClassification unknown_id = table.ClassifyDynamicBody(
        DynamicBodyAcousticDefinition{.material_id = "unregistered_body_surface"});
    ASSERT_NE(unknown_id.material, nullptr);
    EXPECT_TRUE(unknown_id.used_default_fallback);
    EXPECT_EQ(unknown_id.material->id, "dynamic_body");
    EXPECT_NE(unknown_id.material->id, "stone");
}

TEST(AcousticMaterialTableTest, RejectsMissingBand) {
    Json document = LoadShippedJson();
    document.at("materials").at("stone").at("absorption").erase("high");
    EXPECT_THROW(static_cast<void>(AcousticMaterialTable::Parse(document.dump())),
                 std::invalid_argument);
}

TEST(AcousticMaterialTableTest, RejectsNonFiniteCoefficients) {
    const std::string shipped = ReadShippedJsonText();
    const std::size_t pos = shipped.find("0.04");
    ASSERT_NE(pos, std::string::npos);

    for (const char* token : {"NaN", "Infinity", "-Infinity", "1e400"}) {
        std::string corrupted = shipped;
        corrupted.replace(pos, 4u, token);
        EXPECT_THROW(static_cast<void>(AcousticMaterialTable::Parse(corrupted)),
                     std::invalid_argument)
            << "token=" << token;
    }
}

TEST(AcousticMaterialTableTest, RejectsOutOfRangeAndBooleanCoefficients) {
    for (const double bad_value : {-0.001, 1.001, -5.0, 2.0}) {
        Json document = LoadShippedJson();
        document.at("materials").at("wood").at("scattering").at("mid") = bad_value;
        EXPECT_THROW(static_cast<void>(AcousticMaterialTable::Parse(document.dump())),
                     std::invalid_argument)
            << "bad_value=" << bad_value;
    }

    Json bool_doc = LoadShippedJson();
    bool_doc.at("materials").at("glass").at("transmission").at("low") = true;
    EXPECT_THROW(static_cast<void>(AcousticMaterialTable::Parse(bool_doc.dump())),
                 std::invalid_argument);
}

TEST(AcousticMaterialTableTest, RejectsMissingRequiredMaterials) {
    for (const std::string_view required_id : kRequiredAcousticMaterialIds) {
        Json document = LoadShippedJson();
        document.at("materials").erase(std::string(required_id));
        EXPECT_THROW(static_cast<void>(AcousticMaterialTable::Parse(document.dump())),
                     std::invalid_argument)
            << "missing=" << required_id;
    }
}

TEST(AcousticMaterialTableTest, RejectsUnknownSchemaAndUnknownFields) {
    Json bad_schema = LoadShippedJson();
    bad_schema.at("schema") = "luminumbra.acoustic_materials.v99";
    EXPECT_THROW(static_cast<void>(AcousticMaterialTable::Parse(bad_schema.dump())),
                 std::invalid_argument);

    Json root_extra = LoadShippedJson();
    root_extra["unexpected_root"] = 1;
    EXPECT_THROW(static_cast<void>(AcousticMaterialTable::Parse(root_extra.dump())),
                 std::invalid_argument);

    Json material_extra = LoadShippedJson();
    material_extra.at("materials").at("stone")["unexpected_prop"] = {
        {"low", 0.1}, {"mid", 0.1}, {"high", 0.1}};
    EXPECT_THROW(static_cast<void>(AcousticMaterialTable::Parse(material_extra.dump())),
                 std::invalid_argument);

    Json band_extra = LoadShippedJson();
    band_extra.at("materials").at("stone").at("absorption")["ultra"] = 0.2;
    EXPECT_THROW(static_cast<void>(AcousticMaterialTable::Parse(band_extra.dump())),
                 std::invalid_argument);
}

TEST(AcousticMaterialTableTest, RejectsStoneDefaultDynamicMaterialAndDuplicateKeys) {
    Json stone_default = LoadShippedJson();
    stone_default.at("default_dynamic_material") = "stone";
    EXPECT_THROW(static_cast<void>(AcousticMaterialTable::Parse(stone_default.dump())),
                 std::invalid_argument);

    const std::string duplicate_keys = R"({"schema":"luminumbra.acoustic_materials.v1",)"
                                       R"("schema":"luminumbra.acoustic_materials.v1"})";
    EXPECT_THROW(static_cast<void>(AcousticMaterialTable::Parse(duplicate_keys)),
                 std::invalid_argument);

    EXPECT_THROW(static_cast<void>(AcousticMaterialTable::LoadFile(
                     std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) /
                     "data/audio/does_not_exist_acoustic_materials.json")),
                 std::invalid_argument);
}

} // namespace
