#include "luminumbra_common/materials/DecalStamps.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <iterator>
#include <nlohmann/json.hpp>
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

const DecalManifest& Shipped() {
    static const DecalManifest manifest =
        DecalManifest::LoadFile((root / "data/common/decal_stamps.json").string());
    return manifest;
}

void Refuses(const Json& document, std::string_view reason) {
    try {
        (void)DecalManifest::Parse(document.dump());
        FAIL() << "accepted a broken manifest, expected " << reason;
    } catch (const std::invalid_argument& error) {
        EXPECT_NE(std::string_view(error.what()).find(reason), std::string_view::npos)
            << "message was: " << error.what();
    }
}

Json Document() {
    return Json::parse(Read(root / "data/common/decal_stamps.json"));
}

void Change(const char* pointer, const Json& value, std::string_view reason) {
    SCOPED_TRACE(pointer);
    auto document = Document();
    document[Json::json_pointer(pointer)] = value;
    Refuses(document, reason);
}

TEST(DecalManifest, ShippedManifestParsesAndIsConsistent) {
    const auto& manifest = Shipped();
    EXPECT_EQ(manifest.Stamps().size(), 6u);
    EXPECT_EQ(manifest.Digest().size(), 64u);
    for (std::size_t i = 0; i < manifest.Stamps().size(); ++i)
        EXPECT_EQ(manifest.Stamps()[i].cell, i);
    const auto registry =
        PhysicalMaterialRegistry::LoadFile((root / "data/common/physical_materials.json").string());
    EXPECT_TRUE(UndeclaredReceiverClasses(manifest, registry).empty());
}

TEST(DecalManifest, ShippedBytesParseIdentically) {
    const auto again = DecalManifest::Parse(Read(root / "data/common/decal_stamps.json"));
    EXPECT_EQ(again.Digest(), Shipped().Digest());
}

TEST(DecalManifest, SchemaFileMirrorsLimits) {
    const auto schema = Json::parse(Read(root / "docs/schemas/decal-stamps.v1.schema.json"));
    EXPECT_EQ(schema.at("properties").at("schema").at("const").get<std::string>(),
              kDecalStampsSchema);
    EXPECT_EQ(schema.at("properties").at("classes").at("maxItems"), kMaxDecalClasses);
    EXPECT_EQ(schema.at("properties").at("stamps").at("maxItems"), kMaxDecalStamps);
    EXPECT_EQ(schema.at("properties").at("rules").at("maxItems"), kMaxStampRules);
    EXPECT_EQ(schema.at("$defs").at("rule").at("properties").at("slots").at("maxItems"),
              kMaxSlotsPerRule);
    EXPECT_EQ(schema.at("$defs").at("slot").at("properties").at("stamps").at("maxItems"),
              kMaxStampChoicesPerSlot);
    // Every key the shipped data uses is declared, and the schema requires them all.
    const auto document = Document();
    const auto& stampSchema = schema.at("$defs").at("stamp");
    for (const auto& stamp : document.at("stamps"))
        for (const auto& item : stamp.items())
            EXPECT_TRUE(stampSchema.at("properties").contains(item.key())) << item.key();
    EXPECT_EQ(stampSchema.at("required").size(), stampSchema.at("properties").size());
}

TEST(DecalManifest, RefusesBadSchemaAndStructure) {
    Change("/schema", "luminumbra.decal_stamps.v2", "unsupported schema");
    Change("/summary", "", "expected text");
    Change("/classes", Json::array(), "expected 1 to 16 classes");
    Change("/classes", Json::array({"wood", "earth"}), "sorted and unique");
    Change("/classes", Json::array({"earth", "earth"}), "sorted and unique");
    Change("/classes/0", "Bad Id", "identifier must match");
    Change("/atlas/cell_px", 48, "power of two");
    Change("/atlas/cell_px", 8, "out of range");
    Change("/atlas/columns", 0, "out of range");
    Change("/atlas/columns", 2, "more stamps than atlas cells");
    Change("/stamps", Json::array(), "expected 1 to 64 stamps");
}

TEST(DecalManifest, RefusesUnknownMissingAndDuplicateKeys) {
    auto extra = Document();
    extra["unknown"] = 1;
    Refuses(extra, "unknown key unknown");
    auto missing = Document();
    missing.erase("rules");
    Refuses(missing, "missing key rules");
    auto stampExtra = Document();
    stampExtra["stamps"][0]["bonus"] = 1;
    Refuses(stampExtra, "unknown key bonus");

    auto text = Read(root / "data/common/decal_stamps.json");
    const auto at = text.find("\"summary\"");
    ASSERT_NE(at, std::string::npos);
    text.insert(at, "\"summary\": \"first\", ");
    EXPECT_THROW((void)DecalManifest::Parse(text), std::invalid_argument);
    EXPECT_THROW((void)DecalManifest::Parse(""), std::invalid_argument);
    EXPECT_THROW((void)DecalManifest::Parse("{"), std::invalid_argument);
    EXPECT_THROW((void)DecalManifest::Parse(std::string(kMaxDecalManifestBytes + 1, ' ')),
                 std::invalid_argument);
}

TEST(DecalManifest, RefusesBadStamps) {
    Change("/stamps/0/kind", "scribble", "unknown stamp kind");
    Change("/stamps/0/layer", "paint", "unknown stamp layer");
    Change("/stamps/0/receivers", Json::array(), "expected one or more declared classes");
    Change("/stamps/0/receivers/0", "plasma", "undeclared class");
    Change("/stamps/0/receivers", Json::array({"wood", "wood"}), "duplicate receiver class");
    Change("/stamps/0/size_m", Json::array({0.0, 1.0}), "value below range");
    Change("/stamps/0/size_m", Json::array({1.0, 9.0}), "value above range");
    Change("/stamps/0/size_m", Json::array({1.0}), "wrong element count");
    Change("/stamps/0/opacity", 1.5, "value above range");
    Change("/stamps/0/roughness_delta", -1.5, "value below range");
    Change("/stamps/0/angle_fade_deg", Json::array({70.0, 70.0}), "start must be below end");
    Change("/stamps/0/angle_fade_deg", Json::array({80.0, 50.0}), "start must be below end");
    Change("/stamps/0/angle_fade_deg", Json::array({0.0, 91.0}), "value above range");
    Change("/stamps/0/edge_fade", 0.9, "value above range");
    Change("/stamps/0/tint", Json::array({1.0, "x", 1.0}), "expected a number");
    // Ids must be sorted; swapping two stamp ids breaks the order.
    Change("/stamps/0/id", "zz_last", "sorted by unique id");
    Change("/stamps/1/id", "crack_hairline", "sorted by unique id");
}

TEST(DecalManifest, RefusesBadRules) {
    Change("/rules/0/role", "zzz_after", "sorted by unique role");
    Change("/rules/0/slots", Json::array(), "expected 1 to 16 slots");
    Change("/rules/0/slots/0/stamps/0", "no_such_stamp", "unknown stamp");
    Change("/rules/0/slots/0/stamps", Json::array(), "expected 1 to 8 stamp ids");
    Change("/rules/0/slots/0/normal", Json::array({0.0, 0.0, 0.0}), "direction must not be zero");
    Change("/rules/0/slots/0/chance_milli", 1001, "value out of range");
    Change("/rules/0/slots/0/chance_milli", -1, "expected an unsigned integer");
    Change("/rules/0/slots/0/roll_deg", Json::array({10.0, -10.0}), "min exceeds max");
    Change("/rules/0/slots/0/state", "Not An Id", "state must be empty or an identifier");
    Change("/rules/0/slots/1/id", "brand", "duplicate slot id");
}

TEST(DecalPlacement, DeterministicAndSeedSensitive) {
    const auto& manifest = Shipped();
    const std::string_view states[] = {"worn", "repaired"};
    const auto first = PlaceStamps(manifest, "crate_side", 1234, states);
    const auto second = PlaceStamps(manifest, "crate_side", 1234, states);
    ASSERT_EQ(first.size(), second.size());
    ASSERT_FALSE(first.empty());
    for (std::size_t i = 0; i < first.size(); ++i) {
        EXPECT_EQ(first[i].stampIndex, second[i].stampIndex);
        EXPECT_EQ(first[i].slotIndex, second[i].slotIndex);
        EXPECT_EQ(first[i].position, second[i].position);
        EXPECT_EQ(first[i].rollRad, second[i].rollRad);
    }
    bool anyDifferent = false;
    for (std::uint64_t seed = 1; seed < 40 && !anyDifferent; ++seed) {
        const auto other = PlaceStamps(manifest, "crate_side", seed, states);
        anyDifferent = other.size() != first.size() ||
                       std::equal(first.begin(), first.end(), other.begin(), [](auto& a, auto& b) {
                           return a.position != b.position;
                       });
    }
    EXPECT_TRUE(anyDifferent) << "the seed never changes placement";
}

TEST(DecalPlacement, GoldenValuesPinTheHashing) {
    // These numbers pin the integer hash chain and ordering across compilers and platforms.
    const auto& manifest = Shipped();
    const std::string_view worn[] = {"worn"};
    const auto placed = PlaceStamps(manifest, "hull_plate", 7, worn);
    ASSERT_FALSE(placed.empty());
    EXPECT_EQ(placed.front().layer, StampLayer::Maker);
    const auto& stamp = manifest.Stamps()[placed.front().stampIndex];
    EXPECT_EQ(stamp.id, "maker_stamp_ring");
    EXPECT_NEAR(placed.front().position[2], 0.05f, 1.0e-5f);
}

TEST(DecalPlacement, StateKeysGateSlotsAndOrderIsLayerThenId) {
    const auto& manifest = Shipped();
    const auto none = PlaceStamps(manifest, "crate_side", 99);
    for (const auto& p : none)
        EXPECT_NE(manifest.Stamps()[p.stampIndex].layer, StampLayer::Damage);
    const std::string_view states[] = {"worn", "repaired"};
    const auto all = PlaceStamps(manifest, "crate_side", 99, states);
    EXPECT_GT(all.size(), none.size());
    for (std::size_t i = 1; i < all.size(); ++i) {
        const auto& a = all[i - 1];
        const auto& b = all[i];
        const bool ordered =
            a.layer < b.layer || (a.layer == b.layer && manifest.Stamps()[a.stampIndex].id <=
                                                            manifest.Stamps()[b.stampIndex].id);
        EXPECT_TRUE(ordered) << i;
    }
}

TEST(DecalPlacement, UnknownRoleAndCapAtEightStamps) {
    const auto& manifest = Shipped();
    EXPECT_TRUE(PlaceStamps(manifest, "no_such_role", 1).empty());
    // A rule with 16 always-on slots still yields at most eight stamps.
    auto document = Document();
    auto slots = Json::array();
    for (int i = 0; i < 16; ++i) {
        slots.push_back({{"id", "s" + std::to_string(i)},
                         {"stamps", Json::array({"maker_stamp_ring"})},
                         {"anchor", Json::array({0.0, 0.0, 0.0})},
                         {"normal", Json::array({0.0, 1.0, 0.0})},
                         {"jitter_m", Json::array({0.0, 0.0})},
                         {"roll_deg", Json::array({0.0, 0.0})},
                         {"chance_milli", 1000},
                         {"state", ""}});
    }
    document["rules"] = Json::array({{{"role", "wall"}, {"slots", slots}}});
    const auto dense = DecalManifest::Parse(document.dump());
    EXPECT_EQ(PlaceStamps(dense, "wall", 5).size(), kMaxStampsPerPart);
}

TEST(DecalPlacement, ChanceZeroNeverPlacesAndFullAlwaysPlaces) {
    auto document = Document();
    document["rules"][0]["slots"][0]["chance_milli"] = 0;
    document["rules"][0]["slots"][1]["chance_milli"] = 1000;
    const auto manifest = DecalManifest::Parse(document.dump());
    for (std::uint64_t seed = 0; seed < 64; ++seed) {
        const auto placed = PlaceStamps(manifest, "crate_side", seed);
        for (const auto& p : placed)
            EXPECT_NE(manifest.Stamps()[p.stampIndex].id, "maker_stamp_ring");
        EXPECT_TRUE(std::any_of(placed.begin(), placed.end(), [&](const auto& p) {
            return manifest.Stamps()[p.stampIndex].id == "glyph_trade_mark";
        }));
    }
}

TEST(DecalPlacement, PlacementStaysOnTheSurfacePlane) {
    const auto& manifest = Shipped();
    const std::string_view states[] = {"worn", "repaired"};
    for (std::uint64_t seed = 0; seed < 32; ++seed)
        for (const auto& p : PlaceStamps(manifest, "crate_side", seed, states))
            EXPECT_NEAR(p.position[2], 0.25f, 1.0e-4f) << "jitter must stay on the tangent plane";
}

TEST(DecalBudget, QualityNamesAndCaps) {
    DecalQuality parsed = DecalQuality::Off;
    for (const auto q :
         {DecalQuality::Off, DecalQuality::Low, DecalQuality::Medium, DecalQuality::High}) {
        ASSERT_TRUE(ParseDecalQuality(DecalQualityName(q), parsed));
        EXPECT_EQ(parsed, q);
    }
    EXPECT_FALSE(ParseDecalQuality("ultra", parsed));
    EXPECT_EQ(BudgetFor(DecalQuality::Off).maxDecals, 0u);
    EXPECT_LT(BudgetFor(DecalQuality::Low).maxDecals, BudgetFor(DecalQuality::Medium).maxDecals);
    EXPECT_LT(BudgetFor(DecalQuality::Medium).maxDecals, BudgetFor(DecalQuality::High).maxDecals);
    EXPECT_LT(BudgetFor(DecalQuality::Low).maxDistanceM,
              BudgetFor(DecalQuality::High).maxDistanceM);
}

std::vector<DecalCandidate> Ring(std::size_t count) {
    std::vector<DecalCandidate> out;
    for (std::size_t i = 0; i < count; ++i)
        out.push_back({i + 1, {static_cast<float>(i % 20) + 1.0f, 0.0f, 0.0f}, 0.5f});
    return out;
}

TEST(DecalBudget, CapIsEnforcedAndKeepsTheNearest) {
    const auto candidates = Ring(1000);
    const DecalBudget budget{32, 500.0f};
    const auto selection = SelectDecals(candidates, {0, 0, 0}, budget);
    ASSERT_EQ(selection.indices.size(), 32u);
    EXPECT_EQ(selection.culledByCap, 1000u - 32u);
    EXPECT_TRUE(std::is_sorted(selection.indices.begin(), selection.indices.end()));
    for (const auto index : selection.indices)
        EXPECT_LE(candidates[index].center[0], 3.0f) << "a far decal displaced a near one";
}

TEST(DecalBudget, TieBreakIsCandidateOrderIndependent) {
    auto candidates = Ring(200);
    const DecalBudget budget{10, 500.0f};
    const auto first = SelectDecals(candidates, {0, 0, 0}, budget);
    std::reverse(candidates.begin(), candidates.end());
    const auto second = SelectDecals(candidates, {0, 0, 0}, budget);
    std::vector<std::uint64_t> a;
    std::vector<std::uint64_t> b;
    const auto forward = Ring(200);
    for (const auto i : first.indices)
        a.push_back(forward[i].id);
    for (const auto i : second.indices)
        b.push_back(candidates[i].id);
    std::sort(a.begin(), a.end());
    std::sort(b.begin(), b.end());
    EXPECT_EQ(a, b);
}

TEST(DecalBudget, DistanceFrustumAndOffCulls) {
    const std::vector<DecalCandidate> candidates{
        {1, {5, 0, 0}, 0.5f}, {2, {500, 0, 0}, 0.5f}, {3, {-5, 0, 0}, 0.5f}};
    const auto distance = SelectDecals(candidates, {0, 0, 0}, {10, 50.0f});
    EXPECT_EQ(distance.indices.size(), 2u);
    EXPECT_EQ(distance.culledByDistance, 1u);
    // Plane facing +X at the origin keeps x >= 0.
    const std::vector<DecalFrustumPlane> planes{{1, 0, 0, 0}};
    const auto frustum = SelectDecals(candidates, {0, 0, 0}, {10, 50.0f}, planes);
    ASSERT_EQ(frustum.indices.size(), 1u);
    EXPECT_EQ(frustum.indices[0], 0u);
    EXPECT_EQ(frustum.culledByFrustum, 1u);
    EXPECT_TRUE(SelectDecals(candidates, {0, 0, 0}, BudgetFor(DecalQuality::Off)).indices.empty());
}

TEST(DecalAtlas, BakeIsDeterministicAndHasCoverage) {
    const auto& manifest = Shipped();
    const auto a = BakeProceduralAtlas(manifest);
    const auto b = BakeProceduralAtlas(manifest);
    EXPECT_EQ(a.rgba, b.rgba);
    const auto side = manifest.Atlas().cellPx * manifest.Atlas().columns;
    EXPECT_EQ(a.width, side);
    EXPECT_EQ(a.rgba.size(), static_cast<std::size_t>(side) * side * 4u);
    for (const auto& stamp : manifest.Stamps()) {
        const auto rect = AtlasRect(manifest, stamp);
        std::size_t covered = 0;
        std::size_t total = 0;
        for (auto y = static_cast<std::uint32_t>(rect[1] * static_cast<float>(side));
             y < static_cast<std::uint32_t>(rect[3] * static_cast<float>(side));
             ++y)
            for (auto x = static_cast<std::uint32_t>(rect[0] * static_cast<float>(side));
                 x < static_cast<std::uint32_t>(rect[2] * static_cast<float>(side));
                 ++x) {
                ++total;
                covered += a.rgba[(static_cast<std::size_t>(y) * side + x) * 4u + 3u] > 128u;
            }
        EXPECT_GT(covered, total / 100) << stamp.id << " bakes to an empty cell";
        EXPECT_LT(covered, total * 9 / 10) << stamp.id << " bakes to a solid cell";
    }
}

TEST(DecalAtlas, StampPixelsDoNotDependOnManifestOrder) {
    // The generator seed is the stamp id, so adding a stamp never repaints the others.
    const auto& base = Shipped();
    auto document = Document();
    auto extra = document["stamps"][5];
    extra["id"] = "splatter_zz";
    document["stamps"].push_back(extra);
    const auto grown = DecalManifest::Parse(document.dump());
    const auto before = BakeProceduralAtlas(base);
    const auto after = BakeProceduralAtlas(grown);
    const auto side = base.Atlas().cellPx * base.Atlas().columns;
    for (const auto& stamp : base.Stamps()) {
        const auto rect = AtlasRect(base, stamp);
        const auto x0 = static_cast<std::uint32_t>(rect[0] * static_cast<float>(side));
        const auto y0 = static_cast<std::uint32_t>(rect[1] * static_cast<float>(side));
        for (std::uint32_t y = y0; y < y0 + base.Atlas().cellPx; ++y)
            for (std::uint32_t x = x0; x < x0 + base.Atlas().cellPx; ++x)
                for (std::uint32_t c = 0; c < 4; ++c)
                    ASSERT_EQ(before.rgba[(static_cast<std::size_t>(y) * side + x) * 4 + c],
                              after.rgba[(static_cast<std::size_t>(y) * side + x) * 4 + c])
                        << stamp.id;
    }
}

TEST(DecalReceivers, MaterialClassBitsAndUndeclaredDetection) {
    const auto& manifest = Shipped();
    EXPECT_NE(manifest.ClassBit("wood"), 0);
    EXPECT_EQ(manifest.ClassBit("plasma"), 0);
    EXPECT_NE(manifest.ClassBit("wood"), manifest.ClassBit("metal"));
    auto document = Document();
    document["classes"] = Json::array({"earth", "fabric", "glass", "masonry", "metal", "organic"});
    // Drop wood everywhere it is referenced.
    for (auto& stamp : document["stamps"]) {
        auto& receivers = stamp["receivers"];
        receivers.erase(std::remove(receivers.begin(), receivers.end(), "wood"), receivers.end());
    }
    const auto reduced = DecalManifest::Parse(document.dump());
    const auto registry =
        PhysicalMaterialRegistry::LoadFile((root / "data/common/physical_materials.json").string());
    const auto problems = UndeclaredReceiverClasses(reduced, registry);
    ASSERT_FALSE(problems.empty());
    EXPECT_NE(problems.front().find("wood"), std::string::npos);
}
} // namespace
