#include "luminumbra_common/materials/PhysicalMaterial.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <iterator>
#include <nlohmann/json.hpp>
#include <set>
#include <stdexcept>
#include <string>

namespace {
namespace fs = std::filesystem;
using namespace Luminumbra::Materials;
using Json = nlohmann::json;
const fs::path root = LUMINUMBRA_SOURCE_ROOT;

std::string Read(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in)
        throw std::runtime_error("missing " + path.filename().string());
    return {std::istreambuf_iterator<char>(in), {}};
}

class PhysicalMaterialTest : public testing::Test {
protected:
    std::string registry = Read(root / "data/common/physical_materials.json");

    // Parses a mutated copy and expects a refusal whose message contains `reason`.
    void Change(const char* pointer, const Json& value, std::string_view reason) {
        SCOPED_TRACE(pointer);
        auto document = Json::parse(registry);
        document[Json::json_pointer(pointer)] = value;
        Refuses(document.dump(), reason);
    }

    void Erase(const char* parent, const char* key, std::string_view reason) {
        SCOPED_TRACE(key);
        auto document = Json::parse(registry);
        document.at(Json::json_pointer(parent)).erase(key);
        Refuses(document.dump(), reason);
    }

    static void Refuses(const std::string& text, std::string_view reason) {
        try {
            (void)PhysicalMaterialRegistry::Parse(text);
            FAIL() << "accepted a broken registry, expected " << reason;
        } catch (const std::invalid_argument& error) {
            EXPECT_NE(std::string_view(error.what()).find(reason), std::string_view::npos)
                << error.what() << " expected " << reason;
        }
    }
};

TEST_F(PhysicalMaterialTest, LoadsTheShippedVillageRegistry) {
    const auto loaded = PhysicalMaterialRegistry::Parse(registry);
    EXPECT_GE(loaded.Materials().size(), 16u);
    EXPECT_LE(loaded.Materials().size(), 24u);
    for (const char* id :
         {"wood_dry", "wood_wet", "wood_charred", "stone", "fired_clay", "gourd_shell",  "fibre",
          "cloth",    "rope",     "leather",      "bone",  "steel",      "rusted_steel", "copper",
          "alloy",    "glass",    "wax",          "resin", "soil",       "thatch"})
        EXPECT_NE(loaded.Find(id), nullptr) << id;
    EXPECT_EQ(loaded.Find("unobtainium"), nullptr);
    EXPECT_EQ(loaded.Find(""), nullptr);
    EXPECT_TRUE(std::is_sorted(loaded.Materials().begin(),
                               loaded.Materials().end(),
                               [](const auto& a, const auto& b) { return a.id < b.id; }));
    const auto& steel = *loaded.Find("steel");
    EXPECT_FLOAT_EQ(steel.densityKgM3, 7850.0f);
    EXPECT_EQ(steel.acousticClass, AcousticClass::Metal);
    EXPECT_TRUE(loaded.Find("glass")->transparent);
    EXPECT_FALSE(loaded.Find("wood_dry")->transparent);
}

TEST_F(PhysicalMaterialTest, EveryMaterialHasAnAudibleFallbackInTheShippedBank) {
    auto bankText = Read(root / "data/audio/sfx_main.bank.json");
    if (bankText.starts_with("\xef\xbb\xbf"))
        bankText.erase(0, 3);
    const auto bank = Json::parse(bankText).at("events");
    const auto loaded = PhysicalMaterialRegistry::Parse(registry);
    for (const auto& m : loaded.Materials()) {
        for (const auto* sound : {&m.footstep, &m.impact, &m.scrape}) {
            EXPECT_TRUE(bank.contains(sound->fallback.event))
                << m.id << " fallback " << sound->fallback.event << " is not a shipped bank event";
            EXPECT_FALSE(sound->event.empty());
        }
        // The material's own footstep event either exists or has the fallback above.
        EXPECT_TRUE(bank.contains(m.footstep.event) || bank.contains(m.footstep.fallback.event))
            << m.id;
    }
}

TEST_F(PhysicalMaterialTest, PhysicalValuesAreOrderedSensibly) {
    const auto loaded = PhysicalMaterialRegistry::Parse(registry);
    EXPECT_GT(loaded.Find("steel")->densityKgM3, loaded.Find("stone")->densityKgM3);
    EXPECT_GT(loaded.Find("stone")->densityKgM3, loaded.Find("wood_dry")->densityKgM3);
    EXPECT_GT(loaded.Find("wood_wet")->densityKgM3, loaded.Find("wood_dry")->densityKgM3);
    EXPECT_LT(loaded.Find("glass")->breakEnergyJ, loaded.Find("steel")->breakEnergyJ);
    EXPECT_LT(loaded.Find("wax")->friction, loaded.Find("soil")->friction);
    for (const auto& m : loaded.Materials()) {
        EXPECT_LE(m.albedoMin, m.albedoMax) << m.id;
        // Absorption and transmission cannot together exceed the energy that arrives.
        for (std::size_t band = 0; band < kAcousticBandCount; ++band)
            EXPECT_LE(m.absorption[band] + m.transmission[band], 1.0f) << m.id;
    }
}

TEST_F(PhysicalMaterialTest, BurnParametersSeedCombustibleComponent) {
    const auto loaded = PhysicalMaterialRegistry::Parse(registry);
    const auto dry = CombustibleSeed(*loaded.Find("wood_dry"));
    if (!dry.has_value()) {
        FAIL() << "dry wood has no combustible seed";
    }
    EXPECT_EQ(dry->fuel_milli, 900);
    EXPECT_EQ(dry->moisture_milli, 100);
    EXPECT_EQ(dry->burn_ticks_remaining, 1800u);
    EXPECT_FLOAT_EQ(dry->ignition_radius, 1.5f);
    EXPECT_EQ(dry->state(), Luminumbra::Components::BurnState::Unburnt);
    const auto wet = CombustibleSeed(*loaded.Find("wood_wet"));
    if (!wet.has_value()) {
        FAIL() << "wet wood has no combustible seed";
    }
    EXPECT_GT(wet->moisture_milli, dry->moisture_milli);
    for (const char* id : {"steel", "stone", "glass", "soil", "wood_charred", "bone", "fired_clay"})
        EXPECT_FALSE(CombustibleSeed(*loaded.Find(id)).has_value()) << id;
    const auto thatch = CombustibleSeed(*loaded.Find("thatch"));
    if (!thatch.has_value()) {
        FAIL() << "thatch has no combustible seed";
    }
    EXPECT_GT(thatch->ignition_radius, dry->ignition_radius);
}

TEST_F(PhysicalMaterialTest, RetentionAcceptsLegacyRowsAndRejectsInvalidValues) {
    const auto loaded = PhysicalMaterialRegistry::Parse(registry);
    EXPECT_GT(loaded.Find("soil")->wetness.retention, loaded.Find("steel")->wetness.retention);
    auto legacy = Json::parse(registry);
    legacy.at("materials").at(0).at("wetness").erase("retention");
    const auto fallback = PhysicalMaterialRegistry::Parse(legacy.dump());
    EXPECT_FLOAT_EQ(fallback.Materials().front().wetness.retention, 0.5f);
    Change("/materials/0/wetness/retention", -0.01, "below range");
    Change("/materials/0/wetness/retention", 1.01, "above range");
    Change("/materials/0/wetness/retention", true, "expected a number");
}

TEST_F(PhysicalMaterialTest, MassFollowsDensityAndVolume) {
    const auto loaded = PhysicalMaterialRegistry::Parse(registry);
    EXPECT_FLOAT_EQ(MassKg(*loaded.Find("steel"), 0.001f), 7.85f);
}

TEST_F(PhysicalMaterialTest, LoadIsDeterministicAndIgnoresFormatting) {
    const auto first = PhysicalMaterialRegistry::Parse(registry);
    const auto again = PhysicalMaterialRegistry::Parse(registry);
    const auto reflowed = PhysicalMaterialRegistry::Parse(Json::parse(registry).dump(2));
    EXPECT_EQ(first.Digest(), again.Digest());
    EXPECT_EQ(first.Digest(), reflowed.Digest());
    EXPECT_EQ(first.Digest().size(), 64u);
    ASSERT_EQ(first.Materials().size(), again.Materials().size());
    for (std::size_t i = 0; i < first.Materials().size(); ++i)
        EXPECT_EQ(first.Materials()[i].id, again.Materials()[i].id);
    auto edited = Json::parse(registry);
    edited["materials"][0]["physics"]["friction"] = 0.41;
    EXPECT_NE(PhysicalMaterialRegistry::Parse(edited.dump()).Digest(), first.Digest());
}

TEST_F(PhysicalMaterialTest, RefusesUnknownKeysAtEveryLevel) {
    Change("/surprise", 1, "unknown key surprise");
    Change("/materials/0/surprise", 1, "unknown key surprise");
    Change("/materials/0/physics/surprise", 1, "unknown key surprise");
    Change("/materials/0/audio/surprise", 1, "unknown key surprise");
    Change("/materials/0/audio/footstep/surprise", 1, "unknown key surprise");
    Change("/materials/0/audio/footstep/fallback/surprise", 1, "unknown key surprise");
    Change("/materials/0/acoustics/surprise", 1, "unknown key surprise");
    Change("/materials/0/wetness/surprise", 1, "unknown key surprise");
    Change("/materials/0/burn/surprise", 1, "unknown key surprise");
    Change("/acoustic_bands/0/surprise", 1, "unknown key surprise");
}

TEST_F(PhysicalMaterialTest, RefusesMissingKeysAndWrongTypes) {
    Erase("/materials/0", "physics", "missing key physics");
    Erase("/materials/0/physics", "friction", "missing key friction");
    Erase("", "reference_sources", "missing key reference_sources");
    Change("/materials/0/physics/friction", "0.5", "expected a number");
    Change("/materials/0/physics/friction", true, "expected a number");
    Change("/materials/0/transparent", 1, "expected a boolean");
    Change("/materials/0/id", 7, "expected a string");
    Change("/reference_sources", Json::array(), "expected citations");
    Change("/materials", Json::array(), "expected 1 to 4096 materials");
    Change("/schema", "luminumbra.physical_materials.v2", "unsupported schema");
}

TEST_F(PhysicalMaterialTest, RefusesOutOfRangeValues) {
    Change("/materials/0/physics/friction", 2.5, "above range");
    Change("/materials/0/physics/friction", -0.1, "below range");
    Change("/materials/0/physics/restitution", 1.2, "above range");
    Change("/materials/0/physics/density_kg_m3", 0, "below range");
    Change("/materials/0/physics/density_kg_m3", 30000, "above range");
    Change(
        "/materials/0/acoustics/absorption", Json::array({0.1, 0.2}), "expected three band values");
    Change("/materials/0/acoustics/absorption", Json::array({0.1, 1.2, 0.3}), "above range");
    Change("/materials/0/acoustics/transmission/0", -0.5, "below range");
    Change("/materials/0/audio/footstep/fallback/gain_db", 12, "above range");
    Change("/materials/0/audio/footstep/fallback/pitch_ratio", 0.1, "below range");
    Change("/materials/0/wetness/darkening", 1.5, "above range");
    Change("/materials/0/wetness/drying_rate_per_s", 0, "below range");
    Change("/materials/0/break_energy_j", 0, "below range");
    Change("/materials/0/translucency", 2, "above range");
    Change("/materials/0/albedo_linear_luminance", Json::array({0.6, 0.2}), "min exceeds max");
    Change("/materials/0/albedo_linear_luminance/1", 1.5, "above range");
}

TEST_F(PhysicalMaterialTest, RefusesBadBurnProfiles) {
    const auto find = [&](const char* id) {
        const auto document = Json::parse(registry);
        for (std::size_t i = 0; i < document.at("materials").size(); ++i)
            if (document.at("materials")[i].at("id") == id)
                return std::to_string(i);
        return std::string("0");
    };
    const auto base = "/materials/" + find("wood_dry") + "/burn/";
    Change((base + "fuel_milli").c_str(), 1500, "out of range");
    Change((base + "fuel_milli").c_str(), 0, "out of range");
    Change((base + "moisture_milli").c_str(), 1001, "out of range");
    Change((base + "burn_ticks").c_str(), 0, "out of range");
    Change((base + "burn_ticks").c_str(), 1.5, "unsigned integer");
    Change((base + "ignition_radius_m").c_str(), 0, "below range");
    Erase(("/materials/" + find("wood_dry") + "/burn").c_str(),
          "fuel_milli",
          "missing key fuel_milli");
    // A non-flammable material carries no burn numbers.
    Change(("/materials/" + find("steel") + "/burn/fuel_milli").c_str(),
           500,
           "unknown key fuel_milli");
}

TEST_F(PhysicalMaterialTest, RefusesBadIdentifiers) {
    for (const char* bad : {"Wood", "1wood", "wood-dry", "wood dry", "", "wood.dry"})
        Change("/materials/0/id", bad, "identifier must match");
    Change("/materials/0/id", std::string(65, 'a'), "identifier must match");
    Change("/materials/0/decal_class", "Metal", "identifier must match");
    Change("/materials/0/audio/impact/event", "bad-event", "identifier must match");
    Change("/materials/0/audio/impact/fallback/event", "", "identifier must match");
    EXPECT_TRUE(IsPhysicalMaterialId("a"));
    EXPECT_TRUE(IsPhysicalMaterialId(std::string("a") + std::string(63, '9')));
    EXPECT_FALSE(IsPhysicalMaterialId(std::string("a") + std::string(64, '9')));
}

TEST_F(PhysicalMaterialTest, RefusesDuplicateUnsortedAndAmbiguousDocuments) {
    auto document = Json::parse(registry);
    auto duplicate = document;
    duplicate["materials"][1]["id"] = duplicate["materials"][0]["id"];
    Refuses(duplicate.dump(), "duplicate material id");
    auto unsorted = document;
    std::swap(unsorted["materials"][0], unsorted["materials"][1]);
    Refuses(unsorted.dump(), "sorted by id");
    auto text = registry;
    text.insert(text.find("\"summary\""), "\"schema\":\"luminumbra.physical_materials.v1\",");
    Refuses(text, "duplicate JSON key");
    text = registry;
    text.push_back('\0');
    Refuses(text, "embedded zero byte");
    Refuses("", "empty or oversized");
    Refuses(std::string(kMaxPhysicalMaterialBytes + 1, ' '), "empty or oversized");
    Refuses("{", "");
    Change("/materials/0/audio/acoustic_class", "plasma", "unknown acoustic class");
}

TEST_F(PhysicalMaterialTest, RefusesAChangedBandSet) {
    Change("/acoustic_bands/0/reference_hz", 500, "band reference differs");
    Change("/acoustic_bands/1/range_hz", Json::array({700, 8000}), "band edges differ");
    Change("/acoustic_bands/2/name", "ultra", "unexpected band");
    Change("/acoustic_bands", Json::array(), "exactly three bands");
    Change("/break_energy_reference_mass_kg", 2, "reference mass must be 1");
}
} // namespace
