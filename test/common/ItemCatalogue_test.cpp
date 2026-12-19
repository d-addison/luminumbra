#include "../support/UniqueTempPath.h"
#include "luminumbra_common/core/FilesystemPath.h"
#include "luminumbra_common/game/ItemCatalogue.h"
#include "luminumbra_common/persistence/SavedInputLimits.h"
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <iterator>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

namespace {
using luminumbra::game::ItemCatalogue;
using luminumbra::game::ItemTypeId;
using luminumbra::game::PinnedKitParts;
using Json = nlohmann::json;
Json CatalogueDocument() {
    return {
        {"schema", ItemCatalogue::kSchema},
        {"items", Json::array({{{"id", "farming-seed"}, {"despawn_after", 900}, {"payload", 0}}})}};
}
std::string Bytes(const Json& document) {
    return document.dump() + "\n";
}

TEST(ItemCatalogueTest, PinnedTypeVectorsAndRealCollision) {
    EXPECT_EQ(ItemTypeId(""), 2166136261u);
    EXPECT_EQ(ItemTypeId("a"), 3826002220u);
    EXPECT_EQ(ItemTypeId("farming-seed"), 516719959u);
    EXPECT_EQ(ItemTypeId("costarring"), 1582148253u);
    EXPECT_EQ(ItemTypeId("liquid"), 1582148253u);
    EXPECT_EQ(ItemTypeId("fxdsatwp"), 0u);
}
TEST(ItemCatalogueTest, FindByNameAndTypeAndUnsignedBoundaries) {
    ItemCatalogue catalogue;
    std::string error;
    auto document = CatalogueDocument();
    document["items"][0]["despawn_after"] = UINT32_MAX;
    document["items"][0]["payload"] = UINT32_MAX;
    ASSERT_TRUE(ItemCatalogue::parse(Bytes(document), catalogue, error)) << error;
    const auto* seed = catalogue.FindByName("farming-seed");
    ASSERT_NE(seed, nullptr);
    EXPECT_EQ(catalogue.FindByType(516719959u), seed);
    EXPECT_EQ(seed->despawn_after, UINT32_MAX);
    EXPECT_EQ(seed->payload, UINT32_MAX);
    EXPECT_EQ(catalogue.FindByName("Farming-seed"), nullptr);
    EXPECT_EQ(catalogue.FindByType(0), nullptr);
    EXPECT_FALSE(catalogue.ValidateGameAdmission(error));
    document["items"][0]["payload"] = 0;
    document["items"][0]["despawn_after"] = 0;
    ASSERT_TRUE(ItemCatalogue::parse(Bytes(document), catalogue, error));
    EXPECT_TRUE(catalogue.ValidateGameAdmission(error));
    seed = catalogue.FindByName("farming-seed");
    ASSERT_NE(seed, nullptr);
    EXPECT_EQ(seed->despawn_after, 0u);
}
TEST(ItemCatalogueTest, StrictRefusalsLeavePreviouslyParsedStateUnchanged) {
    ItemCatalogue catalogue;
    std::string error;
    const auto valid = CatalogueDocument();
    ASSERT_TRUE(ItemCatalogue::parse(Bytes(valid), catalogue, error));
    std::vector<std::string> invalid = {
        "",
        "{}\n",
        "[]\n",
        Bytes(valid) + "{}\n",
        Bytes(valid).substr(0, Bytes(valid).size() - 1),
        "\xef\xbb\xbf" + Bytes(valid),
        "{\r\n}\r\n",
        "{\"schema\":\"luminumbra.game.items.v1\",\"schema\":\"luminumbra.game.items.v1\","
        "\"items\":[]}\n",
        "{\"schema\":\"luminumbra.game.items.v1\",\"items\":[{\"id\":\"a\",\"payload\":0,"
        "\"payload\":0,\"despawn_after\":1}]}\n"};
    for (const char* key : {"schema", "items"}) {
        auto document = valid;
        document.erase(key);
        invalid.push_back(Bytes(document));
    }
    for (const char* key : {"id", "payload", "despawn_after"}) {
        auto document = valid;
        document["items"][0].erase(key);
        invalid.push_back(Bytes(document));
    }
    for (const Json& value : {Json(true),
                              Json(false),
                              Json(1.5),
                              Json("1"),
                              Json(-1),
                              Json(nullptr),
                              Json(4294967296ull)}) {
        for (const char* key : {"payload", "despawn_after"}) {
            auto document = valid;
            document["items"][0][key] = value;
            invalid.push_back(Bytes(document));
        }
    }
    for (const auto& name : {"", "A", "a_b", "-a", "a-", "a--b", "fxdsatwp"}) {
        auto document = valid;
        document["items"][0]["id"] = name;
        invalid.push_back(Bytes(document));
    }
    for (const std::string& name :
         {std::string(65, 'a'), std::string("a\0b", 3), std::string("caf\xc3\xa9")}) {
        auto document = valid;
        document["items"][0]["id"] = name;
        invalid.push_back(Bytes(document));
    }
    auto document = valid;
    document["unknown"] = 1;
    invalid.push_back(Bytes(document));
    document = valid;
    document["schema"] = "luminumbra.game.items.v2";
    invalid.push_back(Bytes(document));
    document = valid;
    document["items"][0]["type"] = 516719959u;
    invalid.push_back(Bytes(document));
    document = valid;
    document["items"].push_back(document["items"][0]);
    invalid.push_back(Bytes(document));
    document = valid;
    document["items"].push_back({{"id", "a"}, {"payload", 0}, {"despawn_after", 0}});
    invalid.push_back(Bytes(document));
    document = valid;
    document["items"] = Json::array();
    for (const char* name : {"costarring", "liquid"})
        document["items"].push_back({{"id", name}, {"payload", 0}, {"despawn_after", 0}});
    invalid.push_back(Bytes(document));
    auto decimal = Bytes(valid);
    decimal.replace(decimal.find("900"), 3, "900.0");
    invalid.push_back(decimal);
    auto exponent = Bytes(valid);
    exponent.replace(exponent.find("900"), 3, "9e2");
    invalid.push_back(exponent);
    auto bad_utf8 = Bytes(valid);
    bad_utf8.insert(bad_utf8.find("farming-seed"), 1, '\xff');
    invalid.push_back(bad_utf8);
    invalid.push_back(std::string(ItemCatalogue::kMaxBytes + 1, ' '));
    for (const auto& bytes : invalid) {
        EXPECT_FALSE(ItemCatalogue::parse(bytes, catalogue, error)) << bytes.substr(0, 180);
        EXPECT_FALSE(error.empty());
        ASSERT_NE(catalogue.FindByName("farming-seed"), nullptr);
        const auto* seed = catalogue.FindByType(516719959u);
        ASSERT_NE(seed, nullptr);
        EXPECT_EQ(seed->despawn_after, 900u);
    }
}
TEST(ItemCatalogueTest, OptionalRenderIsStrictAndRequiresReferenceResolution) {
    ItemCatalogue catalogue;
    std::string error;
    auto document = CatalogueDocument();
    document["items"][0]["render"] = {{"model_id", "atlas-fixture-v1:fern"}, {"material_id", 2}};
    ASSERT_TRUE(ItemCatalogue::parse(Bytes(document), catalogue, error));
    EXPECT_FALSE(catalogue.ValidateGameAdmission(error));
    for (const Json& render :
         {Json(nullptr),
          Json::object(),
          Json{{"model_id", "atlas-fixture-v1:fern"}},
          Json{{"model_id", "atlas-fixture-v1:fern"}, {"material_id", true}},
          Json{{"model_id", "atlas-fixture-v1:fern"}, {"material_id", 2}, {"extra", 0}}}) {
        document["items"][0]["render"] = render;
        EXPECT_FALSE(ItemCatalogue::parse(Bytes(document), catalogue, error));
        const auto* seed = catalogue.FindByName("farming-seed");
        ASSERT_NE(seed, nullptr);
        const auto& saved_render = seed->render;
        if (saved_render.has_value()) {
            EXPECT_EQ(saved_render->material_id, 2u);
        } else {
            FAIL() << "Refused parsing discarded the saved render reference.";
        }
    }
}
const std::string kPin(64, 'a');
Json RenderingCatalogue(const std::string& model_id) {
    auto document = CatalogueDocument();
    document["items"].push_back({{"id", "tin-cup"},
                                 {"despawn_after", 0},
                                 {"payload", 3},
                                 {"render", {{"model_id", model_id}, {"material_id", 0}}}});
    return document;
}
PinnedKitParts SalvagePins() {
    PinnedKitParts pins;
    std::string error;
    EXPECT_TRUE(pins.Add("salvage-v1", kPin, {"tin_cup", "glass_cup"}, error)) << error;
    return pins;
}
TEST(ItemCatalogueTest, RenderReferenceToAPinnedKitPartIsAdmitted) {
    ItemCatalogue catalogue;
    std::string error;
    ASSERT_TRUE(
        ItemCatalogue::parse(Bytes(RenderingCatalogue("salvage-v1:tin_cup")), catalogue, error))
        << error;
    const auto pins = SalvagePins();
    EXPECT_TRUE(catalogue.ValidateGameAdmission(pins, error)) << error;
    EXPECT_TRUE(error.empty());
    const auto named = catalogue.FindByModel("salvage-v1:tin_cup");
    ASSERT_EQ(named.size(), 1u);
    EXPECT_EQ(named.front(), catalogue.FindByName("tin-cup"));
    const auto& render = named.front()->render;
    ASSERT_TRUE(render.has_value());
    if (!render.has_value())
        return;
    EXPECT_EQ(render->material_id, 0u);
    EXPECT_TRUE(catalogue.FindByModel("salvage-v1:glass_cup").empty());
    // The reviewed engine parts library pins the Atlas fixture by its manifest bytes.
    PinnedKitParts library;
    ASSERT_TRUE(PinnedKitParts::LoadLibrary(
        Luminumbra::Filesystem::PathFromUtf8(LUMINUMBRA_SOURCE_ROOT) / "parts-library",
        library,
        error))
        << error;
    ASSERT_NE(library.Pin("atlas-fixture-v1"), nullptr);
    EXPECT_EQ(*library.Pin("atlas-fixture-v1"),
              "d306d53e2d83aec67d964603f7171be6784bb1dbe5e1390c5480e6b3514358df");
    ASSERT_TRUE(
        ItemCatalogue::parse(Bytes(RenderingCatalogue("atlas-fixture-v1:fern")), catalogue, error));
    EXPECT_TRUE(catalogue.ValidateGameAdmission(library, error)) << error;
}
TEST(ItemCatalogueTest, RenderReferenceToAnUnknownPartIsRefused) {
    ItemCatalogue catalogue;
    std::string error;
    ASSERT_TRUE(
        ItemCatalogue::parse(Bytes(RenderingCatalogue("salvage-v1:tin_pot")), catalogue, error));
    EXPECT_FALSE(catalogue.ValidateGameAdmission(SalvagePins(), error));
    EXPECT_EQ(error,
              "Item catalogue render reference names an unknown part of a pinned kit: tin-cup "
              "names salvage-v1:tin_pot");
}
TEST(ItemCatalogueTest, RenderReferenceToAnUnpinnedKitIsRefused) {
    ItemCatalogue catalogue;
    std::string error;
    const auto pins = SalvagePins();
    for (const char* model : {"salvage-v2:tin_cup", "salvage-v1.1:tin_cup", "pantry-v1:tin_cup"}) {
        ASSERT_TRUE(ItemCatalogue::parse(Bytes(RenderingCatalogue(model)), catalogue, error));
        EXPECT_FALSE(catalogue.ValidateGameAdmission(pins, error));
        EXPECT_EQ(
            error,
            std::string("Item catalogue render reference names an unpinned kit: tin-cup names ") +
                model);
    }
    // Without pins no kit is pinned, and a kit cannot be recorded without a SHA-256 pin.
    ASSERT_TRUE(
        ItemCatalogue::parse(Bytes(RenderingCatalogue("salvage-v1:tin_cup")), catalogue, error));
    EXPECT_FALSE(catalogue.ValidateGameAdmission(error));
    EXPECT_NE(error.find("unpinned kit"), std::string::npos) << error;
    PinnedKitParts unpinned;
    for (const auto& pin : {std::string(), std::string(63, 'a'), std::string(64, 'A'), kPin + "a"})
        EXPECT_FALSE(unpinned.Add("salvage-v1", pin, {"tin_cup"}, error)) << pin;
    EXPECT_EQ(unpinned.Pin("salvage-v1"), nullptr);
    EXPECT_FALSE(catalogue.ValidateGameAdmission(unpinned, error));
    EXPECT_NE(error.find("unpinned kit"), std::string::npos) << error;
}
TEST(ItemCatalogueTest, MalformedRenderReferenceIsRefused) {
    ItemCatalogue catalogue;
    std::string error;
    ASSERT_TRUE(
        ItemCatalogue::parse(Bytes(RenderingCatalogue("salvage-v1:tin_cup")), catalogue, error));
    for (const auto& model : {std::string("farming-seed"),
                              std::string("tin_cup"),
                              std::string("salvage-v1"),
                              std::string("salvage-v1:"),
                              std::string(":tin_cup"),
                              std::string("salvage:tin_cup"),
                              std::string("salvage-v:tin_cup"),
                              std::string("salvage-v1.:tin_cup"),
                              std::string("salvage-v1..2:tin_cup"),
                              std::string("-v1:tin_cup"),
                              std::string("Salvage-v1:tin_cup"),
                              std::string("salvage-v1:Tin_cup"),
                              std::string("salvage-v1:tin-cup"),
                              std::string("salvage-v1:1tin"),
                              std::string("salvage-v1:tin:cup"),
                              std::string("salvage-v1/tin_cup"),
                              "salvage-v1:" + std::string(65, 'a'),
                              std::string(62, 'a') + "-v1:tin_cup"}) {
        EXPECT_FALSE(ItemCatalogue::parse(Bytes(RenderingCatalogue(model)), catalogue, error))
            << model;
        EXPECT_NE(error.find("malformed render model_id"), std::string::npos)
            << model << ": " << error;
        const auto* kept = catalogue.FindByName("tin-cup");
        ASSERT_NE(kept, nullptr);
        const auto& render = kept->render;
        ASSERT_TRUE(render.has_value());
        if (!render.has_value())
            return;
        EXPECT_EQ(render->model_id, "salvage-v1:tin_cup");
    }
    for (const auto& model : {std::string("a-v1:b"),
                              std::string("salvage-v1.2.10:tin_cup"),
                              std::string("old-v2-kit-v3:tin_2"),
                              std::string(61, 'a') + "-v1:" + std::string(64, 'b')})
        EXPECT_TRUE(ItemCatalogue::parse(Bytes(RenderingCatalogue(model)), catalogue, error))
            << model << ": " << error;
}
TEST(ItemCatalogueTest, PinnedLibraryRequiresTheReviewedManifestBytes) {
    const auto root = Luminumbra::TestSupport::CreateUniqueTempDirectory("pinned_kit_parts_");
    struct Cleanup {
        std::filesystem::path root;
        ~Cleanup() {
            std::error_code ec;
            std::filesystem::remove_all(root, ec);
        }
    } cleanup{root};
    const auto source =
        Luminumbra::Filesystem::PathFromUtf8(LUMINUMBRA_SOURCE_ROOT) / "parts-library";
    std::filesystem::copy(source, root / "library", std::filesystem::copy_options::recursive);
    const auto library = root / "library";
    PinnedKitParts pins;
    std::string error;
    ASSERT_TRUE(PinnedKitParts::LoadLibrary(library, pins, error)) << error;
    EXPECT_TRUE(pins.Contains("atlas-fixture-v1", "fern"));
    EXPECT_FALSE(pins.Contains("atlas-fixture-v1", "tin_cup"));
    const auto manifest = library / "manifests/atlas-fixture-v1.json";
    std::string bytes;
    {
        std::ifstream input(manifest, std::ios::binary);
        bytes.assign(std::istreambuf_iterator<char>(input), {});
    }
    // Same size, one changed part ID byte.
    auto altered = bytes;
    altered.replace(altered.find("\"fern\""), 6, "\"ferm\"");
    std::ofstream(manifest, std::ios::binary | std::ios::trunc) << altered;
    EXPECT_FALSE(PinnedKitParts::LoadLibrary(library, pins, error));
    EXPECT_NE(error.find("reviewed manifest does not match its pin: atlas-fixture-v1"),
              std::string::npos)
        << error;
    EXPECT_TRUE(pins.Contains("atlas-fixture-v1", "fern"));
    std::filesystem::remove(manifest);
    EXPECT_FALSE(PinnedKitParts::LoadLibrary(library, pins, error));
    EXPECT_NE(error.find("atlas-fixture-v1.json"), std::string::npos) << error;
    EXPECT_TRUE(pins.Contains("atlas-fixture-v1", "fern"));
}
TEST(ItemCatalogueTest, SharedJsonDepthLimitRefusesBeforeRecursiveSerialization) {
    constexpr auto limit = Luminumbra::Persistence::SavedInputLimits::kJsonNestingDepth;
    ItemCatalogue catalogue;
    std::string error;
    ASSERT_TRUE(ItemCatalogue::parse(Bytes(CatalogueDocument()), catalogue, error)) << error;
    // Construct bounded text directly: the test must not recurse while building its input.
    for (const bool objects : {false, true}) {
        for (const auto depth : {limit, limit + 1, std::size_t{4096}}) {
            std::string bytes;
            for (std::size_t index = 0; index < depth; ++index)
                bytes += objects ? "{\"child\":" : "[";
            bytes += "0";
            bytes.append(depth, objects ? '}' : ']');
            bytes += '\n';
            ASSERT_LT(bytes.size(), ItemCatalogue::kMaxBytes);
            EXPECT_FALSE(ItemCatalogue::parse(bytes, catalogue, error));
            EXPECT_NE(error.find(depth > limit ? "nesting depth" : "root/schema"),
                      std::string::npos)
                << error;
            const auto* seed = catalogue.FindByName("farming-seed");
            ASSERT_NE(seed, nullptr);
            EXPECT_EQ(seed->despawn_after, 900u);
        }
    }
    // Quoted brackets and escaped quotes do not count as containers.
    auto quoted = CatalogueDocument();
    quoted["items"][0]["id"] = std::string(limit + 1, '[') + "\\\"{}]";
    EXPECT_FALSE(ItemCatalogue::parse(Bytes(quoted), catalogue, error));
    EXPECT_NE(error.find("item id"), std::string::npos) << error;
    ASSERT_TRUE(ItemCatalogue::parse(Bytes(CatalogueDocument()), catalogue, error)) << error;
    EXPECT_TRUE(error.empty());
    EXPECT_TRUE(catalogue.ValidateGameAdmission(error));
    ASSERT_TRUE(ItemCatalogue::load(Luminumbra::Filesystem::PathFromUtf8(LUMINUMBRA_SOURCE_ROOT) /
                                        "data/common/items/items.json",
                                    catalogue,
                                    error))
        << error;
    EXPECT_TRUE(catalogue.ValidateGameAdmission(error));
}
TEST(ItemCatalogueTest, EntryLimitAndRequiredSeedAdmission) {
    ItemCatalogue catalogue;
    std::string error;
    auto document = CatalogueDocument();
    document["items"] = Json::array();
    ASSERT_TRUE(ItemCatalogue::parse(Bytes(document), catalogue, error));
    EXPECT_FALSE(catalogue.ValidateGameAdmission(error));
    for (std::size_t i = 0; i < ItemCatalogue::kMaxItems; ++i) {
        const auto digits = std::to_string(i);
        document["items"].push_back(
            {{"id", "entry-" + std::string(4 - digits.size(), '0') + digits},
             {"payload", 0},
             {"despawn_after", 0}});
    }
    ASSERT_TRUE(ItemCatalogue::parse(Bytes(document), catalogue, error)) << error;
    EXPECT_NE(catalogue.FindByName("entry-4095"), nullptr);
    document["items"].push_back({{"id", "entry-4096"}, {"payload", 0}, {"despawn_after", 0}});
    EXPECT_FALSE(ItemCatalogue::parse(Bytes(document), catalogue, error));
    EXPECT_NE(error.find("limit"), std::string::npos);
}
TEST(ItemCatalogueTest, LoaderRefusesAbsentNonregularAndMalformedContentTransactionally) {
    const auto root = Luminumbra::TestSupport::CreateUniqueTempDirectory("item_catalogue_");
    struct Cleanup {
        std::filesystem::path root;
        ~Cleanup() {
            std::error_code ec;
            std::filesystem::remove_all(root, ec);
        }
    } cleanup{root};
    ItemCatalogue catalogue;
    std::string error;
    const auto path = root / "items.json";
    std::ofstream(path, std::ios::binary) << Bytes(CatalogueDocument());
    ASSERT_TRUE(ItemCatalogue::load(path, catalogue, error));
    EXPECT_FALSE(ItemCatalogue::load(root / "absent.json", catalogue, error));
    EXPECT_FALSE(ItemCatalogue::load(root, catalogue, error));
    std::ofstream(path, std::ios::binary) << "{}\n";
    EXPECT_FALSE(ItemCatalogue::load(path, catalogue, error));
    const auto* seed = catalogue.FindByName("farming-seed");
    ASSERT_NE(seed, nullptr);
    EXPECT_EQ(seed->type, 516719959u);
}
} // namespace
