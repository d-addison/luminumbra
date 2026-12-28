#include "app/HeldDraws.h"
#include "app/JoinedDraws.h"
#include "app/KitBrowser.h"
#include "app/KitDraws.h"
#include "app/KitGroundDraws.h"
#include "app/KitPreviewPlan.h"
#include "luminumbra_client/world/WorldEntryPreparation.h"
#include "luminumbra_common/authoring/PrefabDigest.h"
#include "luminumbra_common/game/KitItemPlacement.h"
#include "luminumbra_common/game/SessionActions.h"
#include "persistence/WorldPersistenceRoundtrip.h"
#include "world/GroundObjectStore.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <deque>
#include <fstream>
#include <future>
#include <glm/ext/matrix_clip_space.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <gtest/gtest.h>
#include <luminumbra/rendering/StaticRenderer.h>
#include <memory>
#include <nlohmann/json.hpp>
#include <string_view>
#include <utility>

namespace {
using namespace Luminumbra;
using Client::App::KitBrowser;
using Client::App::KitResidency;
namespace fs = std::filesystem;
const fs::path fixture = KIT_BROWSER_FIXTURE;

// The host adapter from the engine request to the game's join.
luminumbra::game::KitPartRequest Part(const Client::App::KitPlacement& request) {
    return {request.bundle, request.part, request.pin, request.position};
}

void Load(KitBrowser& browser) {
    browser.Load(fixture / "library",
                 fixture / "installed",
                 fixture / "cache",
                 fs::path(LUMINUMBRA_SOURCE_ROOT) / "data/common");
}

TEST(KitBrowser, ListsPinnedManifestsAndPerLodFinishes) {
    KitBrowser browser;
    Load(browser);
    ASSERT_EQ(browser.Kits().size(), 2u);
    const auto& atlas = browser.Kits().at("atlas-fixture-v1");
    EXPECT_EQ(atlas.manifest.kitId, "atlas");
    // Fourteen parts share the same pair of pinned GLBs.
    EXPECT_EQ(atlas.glbBytes, 932u + 896u);
    EXPECT_EQ(atlas.textureBytes, 0u);
    EXPECT_EQ(atlas.manifest.parts.size(), 14u);
    EXPECT_EQ(atlas.manifest.parts.at("fern").lodGlbs,
              (std::vector<std::string>{"near.glb", "far.glb"}));
    const auto& props = browser.Kits().at("salvage-v1");
    EXPECT_EQ(props.manifest.parts.at("tin_cup").kind, "prop");
    EXPECT_EQ(props.lods.at("near.glb").finishes.at("material_0"), "painted_worn_metal");
    EXPECT_EQ(props.lods.at("far.glb").finishes.at("default"), "matte_dielectric");
    EXPECT_EQ(props.lods.at("glass.glb").finishes.at("material_0"), "glass");
    EXPECT_THROW(browser.Select("salvage-v1", "glass_cup"), std::invalid_argument);
    EXPECT_THROW(browser.Select("atlas-fixture-v1", "tin_cup"), std::out_of_range);
    EXPECT_FALSE(browser.Active());
}

TEST(KitBrowser, RefusesTheFirstKitBeyondCapacityAndKeepsThePreview) {
    const auto root = fixture / "residency";
    const auto pins = nlohmann::json::parse(std::ifstream(root / "pins.json"));
    ASSERT_EQ(pins.size(), KitResidency::maxKits + 1);
    const auto& members = pins.at("culture-00-v1").at("members");
    std::uint64_t glbBytes = 0;
    for (const auto& [name, member] : members.items()) {
        if (name.ends_with(".glb"))
            glbBytes += member.at("size").get<std::uint64_t>();
    }
    // The fracture map has three mip levels, 4x2, 2x1 and 1x1.
    constexpr auto textureBytes = 4u * (8 + 2 + 1);
    const auto bytes = glbBytes + textureBytes;
    KitBrowser browser;
    const auto scan = [&] {
        browser.Load(root,
                     root / "installed",
                     fixture / "cache",
                     fs::path(LUMINUMBRA_SOURCE_ROOT) / "data/common");
    };
    scan();
    ASSERT_EQ(browser.Kits().size(), KitResidency::maxKits);
    EXPECT_FALSE(browser.Kits().contains("culture-16-v1"));
    const auto& first = browser.Kits().at("culture-00-v1");
    EXPECT_EQ(first.glbBytes, glbBytes);
    EXPECT_EQ(first.textureBytes, textureBytes);
    const auto pin = first.pin;
    const auto digests = first.manifest.glbDigests;
    const auto& report = browser.Residency();
    EXPECT_EQ(report.attempted.kits, pins.size());
    EXPECT_EQ(report.attempted.bytes, pins.size() * bytes);
    EXPECT_EQ(report.loaded.kits, KitResidency::maxKits);
    EXPECT_EQ(report.loaded.bytes, KitResidency::maxKits * bytes);
    EXPECT_EQ(report.refused.kits, 1u);
    EXPECT_EQ(report.refused.bytes, bytes);
    EXPECT_EQ(report.peak.kits, KitResidency::maxKits);
    EXPECT_EQ(report.peak.bytes, KitResidency::maxKits * bytes);
    const auto& reason = report.diagnostics.at("culture-16-v1");
    EXPECT_NE(reason.find("culture_16"), std::string::npos);
    EXPECT_NE(reason.find("kit count limit"), std::string::npos);
    browser.Select("culture-00-v1", "tin_cup");
    const auto preview = browser.Frame(glm::dmat4(1), 0, false);
    EXPECT_THROW(browser.Select("culture-16-v1", "tin_cup"), std::invalid_argument);
    EXPECT_EQ(browser.Frame(glm::dmat4(1), 0, false).draws, preview.draws);

    Load(browser);
    EXPECT_EQ(browser.Residency().loaded.kits, 2u);
    EXPECT_EQ(browser.Residency().refused.kits, 0u);
    EXPECT_EQ(browser.Residency().peak.kits, KitResidency::maxKits);
    EXPECT_EQ(browser.Residency().peak.bytes, KitResidency::maxKits * bytes);
    scan();
    const auto& reloaded = browser.Kits().at("culture-00-v1");
    EXPECT_EQ(reloaded.pin, pin);
    EXPECT_EQ(reloaded.manifest.glbDigests, digests);
    EXPECT_EQ(browser.Residency().loaded.bytes, KitResidency::maxKits * bytes);
}

TEST(KitBrowser, ChecksBothByteLimitsBeforeReservingSpace) {
    KitResidency report;
    Client::App::BrowserKit kit;
    kit.manifest.kitId = "coast";
    kit.glbBytes = 1;
    kit.textureBytes = KitResidency::maxKitBytes;
    EXPECT_FALSE(report.Admit("oversized", kit));
    EXPECT_NE(report.diagnostics.at("oversized").find("per-kit byte limit"), std::string::npos);
    EXPECT_EQ(report.loaded.kits, 0u);
    EXPECT_EQ(report.peak.bytes, 0u);
    --kit.textureBytes;
    ASSERT_TRUE(report.Admit("east", kit));
    ASSERT_TRUE(report.Admit("west", kit));
    EXPECT_EQ(report.loaded.bytes, KitResidency::maxBytes);
    kit.textureBytes = 0;
    EXPECT_FALSE(report.Admit("south", kit));
    EXPECT_NE(report.diagnostics.at("south").find("session byte limit"), std::string::npos);
    EXPECT_EQ(report.attempted.kits, 4u);
    EXPECT_EQ(report.loaded.kits, 2u);
    EXPECT_EQ(report.refused.kits, 2u);
    EXPECT_EQ(report.refused.bytes, KitResidency::maxKitBytes + 2);
    EXPECT_EQ(report.peak.bytes, KitResidency::maxBytes);
    kit.textureBytes = UINT64_MAX;
    EXPECT_FALSE(report.Admit("overflow", kit));
    EXPECT_EQ(report.loaded.bytes, KitResidency::maxBytes);
    EXPECT_EQ(report.attempted.bytes, UINT64_MAX);
}

TEST(KitBrowser, RejectsAlteredPinsAndMismatchedGenerations) {
    KitBrowser browser;
    const auto invalid = fixture / "invalid";
    fs::create_directories(invalid);
    auto pins = nlohmann::json::parse(std::ifstream(fixture / "library/pins.json"));
    pins.at("salvage-v1").at("members").at("near.glb").at("size") = 1;
    std::ofstream(invalid / "pins.json") << pins;
    fs::copy_file(fixture / "library/bundles.json",
                  invalid / "bundles.json",
                  fs::copy_options::overwrite_existing);
    const auto data = fs::path(LUMINUMBRA_SOURCE_ROOT) / "data/common";
    EXPECT_THROW(browser.Load(invalid, fixture / "installed", fixture / "cache", data),
                 std::invalid_argument);
    EXPECT_TRUE(browser.Kits().empty());
    Load(browser);
    browser.Select("salvage-v1", "tin_cup");
    const auto original = browser.Frame(glm::dmat4(1), 0, false);
    const auto loadedBytes = browser.Residency().loaded.bytes;
    auto stale = nlohmann::json::parse(std::ifstream(fixture / "library/pins.json"));
    stale.at("salvage-v1").at("members").at("near.glb").at("sha256") = std::string(64, '0');
    std::ofstream(invalid / "pins.json") << stale;
    EXPECT_THROW(browser.Load(invalid, fixture / "installed", fixture / "cache", data),
                 std::invalid_argument);
    EXPECT_EQ(browser.Residency().loaded.bytes, loadedBytes);
    EXPECT_EQ(browser.Frame(glm::dmat4(1), 0, false).draws, original.draws);
    auto index = nlohmann::json::parse(std::ifstream(fixture / "cache/index.json"));
    const auto& members = pins.at("salvage-v1").at("members");
    auto& nearEntry = index.at(members.at("near.glb").at("sha256").get<std::string>());
    nearEntry.at("finishes").at("material_0") = "glass";
    std::ofstream(invalid / "index.json") << index;
    // Use a separate index with intact generation bytes.
    fs::copy(fixture / "cache/.luminumbra-author",
             invalid / ".luminumbra-author",
             fs::copy_options::recursive | fs::copy_options::overwrite_existing);
    browser.Load(fixture / "library", fixture / "installed", invalid, data);
    EXPECT_THROW(browser.Select("salvage-v1", "tin_cup"), std::invalid_argument);
    EXPECT_FALSE(browser.Active());
    nearEntry = index.at(members.at("far.glb").at("sha256").get<std::string>());
    std::ofstream(invalid / "index.json") << index;
    browser.Load(fixture / "library", fixture / "installed", invalid, data);
    EXPECT_THROW(browser.Select("salvage-v1", "tin_cup"), std::invalid_argument);
    EXPECT_FALSE(browser.Active());
}

TEST(KitBrowser, PropVariationFollowsTheSeedAcrossLods) {
    KitBrowser browser;
    Load(browser);
    const Rendering::PropVariationRanges ranges{.125f, .5f, .25f};
    const auto row = [&](bool debug) {
        return browser.Frame(glm::dmat4(1), 0, debug).draws->draws.at(0).variation;
    };
    browser.SelectCapture(R"({"bundle":"salvage-v1","part":"tin_cup","seed":3})");
    EXPECT_EQ(row(false), ranges.Sample(3));
    EXPECT_EQ(row(true), Rendering::PropVariation{});
    browser.ForceLod(1);
    EXPECT_EQ(row(false), ranges.Sample(3));
    browser.Select("salvage-v1", "tin_cup", 0, 14);
    EXPECT_EQ(row(false), ranges.Sample(14));
    EXPECT_THROW(browser.SelectCapture(R"({"bundle":"salvage-v1","part":"tin_cup","seed":-1})"),
                 std::invalid_argument);
}

TEST(KitBrowser, CosmeticStorySurvivesLodChangesAndClearsWithSelection) {
    Client::App::KitGroundDraws placed;
    KitBrowser browser([&](const Client::App::KitPlacement& request) {
        placed.Track(1, request);
        return true;
    });
    Load(browser);
    const auto story = [&](bool debug) {
        return browser.Frame(glm::dmat4(1), 0, debug).draws->draws.at(0).story;
    };
    browser.SelectCapture(
        R"({"bundle":"salvage-v1","part":"tin_cup","seed":3,"placement_tick":17})");
    const auto expected = Rendering::PropAppearance::Cosmetic({}, 3, 17).story;
    EXPECT_EQ(story(false), expected);
    EXPECT_EQ(story(true), Props::StoryPlacement{});
    browser.ForceLod(1);
    EXPECT_EQ(story(false), expected);
    EXPECT_THROW(
        browser.SelectCapture(R"({"bundle":"salvage-v1","part":"tin_cup","placement_tick":-1})"),
        std::invalid_argument);
    EXPECT_EQ(story(false), expected);
    ASSERT_TRUE(browser.Place());
    world::GroundObjectStore ground;
    ASSERT_TRUE(ground.insert({.id = 1, .type = 7}));
    const auto snapshot = placed.Snapshot(&ground);
    ASSERT_TRUE(snapshot);
    ASSERT_FALSE(snapshot->draws.empty());
    EXPECT_EQ(snapshot->draws.front().story, expected);
    browser.Select("salvage-v1", "tin_cup");
    EXPECT_EQ(story(false), Props::StoryPlacement{});
}

TEST(KitBrowser, PlacedPropLandsOnceInItsKitMaterial) {
    Client::App::KitGroundDraws placed;
    Client::App::KitPlacement request;
    KitBrowser browser([&](const Client::App::KitPlacement& given) {
        request = given;
        placed.Track(1, given);
        return true;
    });
    Load(browser);
    const auto& prop = browser.Kits().at("salvage-v1").manifest.parts.at("tin_cup").prop;
    if (!prop)
        FAIL();
    const auto material = prop->materialId;
    ASSERT_FALSE(material.empty());
    browser.Select("salvage-v1", "tin_cup");
    browser.Frame(glm::dmat4(1), 0, false);
    ASSERT_TRUE(browser.Place());

    world::GroundObjectStore falling, rested;
    ASSERT_TRUE(falling.insert({.id = 1, .type = 7, .y_mm = 1000}));
    ASSERT_TRUE(rested.insert({.id = 1, .type = 7, .flags = world::GroundObject::kSettled}));
    (void)placed.Snapshot(&falling);
    EXPECT_TRUE(placed.TakeLandings().empty());
    // The client takes a snapshot more than once in a frame.
    (void)placed.Snapshot(&rested);
    (void)placed.Snapshot(&rested);
    const auto landings = placed.TakeLandings();
    ASSERT_EQ(landings.size(), 1u);
    EXPECT_EQ(landings[0].material, material);
    EXPECT_EQ(landings[0].position, glm::dvec3(0));
    (void)placed.Snapshot(&rested);
    EXPECT_TRUE(placed.TakeLandings().empty());

    // It can settle before the first snapshot. Leaving the world drops what nobody took.
    placed.Track(1, request);
    (void)placed.Snapshot(&rested);
    EXPECT_EQ(placed.TakeLandings().size(), 1u);
    placed.Track(1, request);
    (void)placed.Snapshot(&rested);
    (void)placed.Snapshot(nullptr);
    EXPECT_TRUE(placed.TakeLandings().empty());
}

TEST(KitBrowser, ForcedLodChangesGeometryWithoutStaleSelection) {
    KitBrowser browser;
    Load(browser);
    browser.Select("salvage-v1", "tin_cup");
    const auto near = browser.Frame(glm::dmat4(1), 0, false);
    ASSERT_EQ(near.draws->draws.size(), 1u);
    EXPECT_EQ(near.draws->draws.front().mesh->indices.size(), 6u);
    EXPECT_EQ(near.draws->draws.front().lod_level, 0u);
    EXPECT_EQ(near.draws, browser.Frame(glm::dmat4(1), 0, false).draws);
    const auto debug = browser.Frame(glm::dmat4(1), 0, true);
    EXPECT_NE(debug.draws->draws.front().material->base_color,
              near.draws->draws.front().material->base_color);
    browser.ForceLod(1);
    const auto far = browser.Frame(glm::dmat4(1), 90, false);
    ASSERT_EQ(far.draws->draws.size(), 1u);
    EXPECT_EQ(far.draws->draws.front().mesh->indices.size(), 3u);
    EXPECT_EQ(far.draws->draws.front().lod_level, 1u);
    EXPECT_NEAR(far.bounds.maximum[0] - far.bounds.minimum[0], 0, 1e-6);
    EXPECT_THROW(browser.ForceLod(2), std::out_of_range);
    EXPECT_EQ(browser.Frame(glm::dmat4(1), 0, false).draws->draws.front().mesh,
              far.draws->draws.front().mesh);
}

TEST(KitBrowser, RejectedPlacementPreservesPreviewAndUsesTheDisplayedPivot) {
    glm::dvec3 requested{};
    KitBrowser browser([&](const Client::App::KitPlacement& request) {
        requested = request.position;
        return false;
    });
    Load(browser);
    EXPECT_THROW(browser.SelectCapture(R"({"bundle":"salvage-v1","part":"tin_cup","lod":0.5})"),
                 std::invalid_argument);
    const auto controls =
        browser.SelectCapture(R"({"bundle":"salvage-v1","part":"tin_cup","yaw":45,"finish":true})");
    EXPECT_EQ(controls.yaw, 45);
    EXPECT_TRUE(controls.finish);
    glm::dmat4 camera(1);
    camera[3] = {100, 30, 80, 1};
    const auto frame = browser.Frame(camera, controls.yaw, controls.finish);
    EXPECT_LT(frame.pivot.z, 80);
    EXPECT_FALSE(browser.Place());
    EXPECT_EQ(requested, frame.pivot);
    EXPECT_TRUE(browser.Active());
    browser.ForceLod(1);
    EXPECT_FALSE(browser.Place());
}

TEST(KitBrowser, PreviewCleanupPreservesWorldHashAndSaveUntilExplicitPlacement) {
    world::GroundObjectStore ground;
    ASSERT_TRUE(ground.insert({.id = 1, .type = 7}));
    const auto hash = [&] {
        return Persistence::ComposeWorldHash(
            "chunks", "", "", "", "", ground.canonical_bytes(), "");
    };
    const auto before = hash();
    const auto saved = ground.serialize();
    unsigned requests = 0;
    KitBrowser browser([&](const Client::App::KitPlacement& request) {
        ++requests;
        // The engine forwards the pinned identities and never derives game item names.
        EXPECT_EQ(request.bundle, "salvage-v1");
        EXPECT_EQ(request.kit, "salvage_props");
        EXPECT_EQ(request.part, "tin_cup");
        EXPECT_LT(request.position.z, -1);
        return ground.insert({.id = 2, .type = 8, .z_mm = std::llround(request.position.z * 1000)});
    });
    Load(browser);
    browser.Select("atlas-fixture-v1", "fern");
    browser.Frame(glm::dmat4(1), 0, false);
    EXPECT_FALSE(browser.Placeable());
    EXPECT_FALSE(browser.Place());
    browser.Select("salvage-v1", "tin_cup");
    EXPECT_FALSE(browser.Frame(glm::dmat4(1), 30, true).draws->draws.empty());
    EXPECT_EQ(hash(), before);
    browser.Clear();
    EXPECT_FALSE(browser.Active());
    EXPECT_TRUE(browser.Frame(glm::dmat4(1), 0, false).draws->draws.empty());
    EXPECT_FALSE(browser.Place());
    EXPECT_EQ(requests, 0u);
    EXPECT_EQ(hash(), before);
    EXPECT_EQ(ground.serialize(), saved);
    browser.Select("salvage-v1", "tin_cup");
    EXPECT_FALSE(browser.Place());
    browser.Frame(glm::dmat4(1), 0, false);
    EXPECT_TRUE(browser.Place());
    EXPECT_FALSE(browser.Place());
    EXPECT_EQ(requests, 1u);
    EXPECT_NE(hash(), before);
}

TEST(KitBrowser, PropsWithoutAHostHandlerPreviewButNeverPlace) {
    KitBrowser browser;
    Load(browser);
    browser.Select("salvage-v1", "tin_cup");
    EXPECT_FALSE(browser.Frame(glm::dmat4(1), 0, false).draws->draws.empty());
    EXPECT_TRUE(browser.Placeable());
    EXPECT_FALSE(browser.CanPlace());
    EXPECT_FALSE(browser.Place());
    EXPECT_TRUE(browser.Active());
}

luminumbra::game::ItemCatalogue
Items(const std::vector<std::pair<std::string, std::string>>& rendered) {
    std::vector<nlohmann::json> entries;
    entries.push_back({{"id", "farming-seed"},
                       {"despawn_after", 900},
                       {"payload", 0},
                       {"mass_g", 7},
                       {"volume_ml", 11}});
    for (const auto& [id, model] : rendered)
        entries.push_back({{"id", id},
                           {"despawn_after", 60},
                           {"payload", 5},
                           {"mass_g", 180},
                           {"volume_ml", 250},
                           {"render", {{"model_id", model}, {"material_id", 1}}}});
    std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
        return a.at("id").template get<std::string>() < b.at("id").template get<std::string>();
    });
    const nlohmann::json document{{"schema", luminumbra::game::ItemCatalogue::kSchema},
                                  {"items", entries}};
    luminumbra::game::ItemCatalogue items;
    std::string error;
    EXPECT_TRUE(luminumbra::game::ItemCatalogue::parse(document.dump() + "\n", items, error))
        << error;
    return items;
}

luminumbra::game::PinnedKitParts Pins() {
    luminumbra::game::PinnedKitParts pins;
    std::string error;
    EXPECT_TRUE(
        luminumbra::game::PinnedKitParts::LoadPartsLibrary(fixture / "library", pins, error))
        << error;
    return pins;
}

TEST(KitBrowser, PlaceSpawnsTheItemThatRendersTheSelectedPinnedPart) {
    using luminumbra::game::KitItemJoin;
    const auto pinned = nlohmann::json::parse(std::ifstream(fixture / "library/pins.json"))
                            .at("salvage-v1")
                            .at("members")
                            .at("manifest.json")
                            .at("sha256")
                            .get<std::string>();
    std::vector<Client::App::KitPlacement> requests;
    std::vector<std::pair<std::uint32_t, glm::dvec3>> spawned;
    std::vector<std::string> refusals;
    auto items = Items({{"tin-cup", "salvage-v1:tin_cup"}});
    const auto place = luminumbra::game::PlaceKitItems(
        [&] { return KitItemJoin(items, Pins()); },
        [&](const luminumbra::game::ItemDefinition& item, const glm::dvec3& position) {
            spawned.emplace_back(item.type, position);
            return item.despawn_after == 60 && item.payload == 5;
        },
        [&](const std::string& reason) { refusals.push_back(reason); });
    KitBrowser browser([&](const Client::App::KitPlacement& request) {
        requests.push_back(request);
        return place(Part(request));
    });
    Load(browser);
    browser.Select("salvage-v1", "tin_cup");
    const auto frame = browser.Frame(glm::dmat4(1), 30, false);
    ASSERT_TRUE(browser.CanPlace());
    EXPECT_TRUE(browser.Place()) << (refusals.empty() ? "" : refusals.back());
    ASSERT_EQ(requests.size(), 1u);
    EXPECT_EQ(requests[0].bundle, "salvage-v1");
    EXPECT_EQ(requests[0].part, "tin_cup");
    EXPECT_EQ(requests[0].pin, pinned);
    ASSERT_EQ(spawned.size(), 1u);
    EXPECT_EQ(spawned[0].first, luminumbra::game::ItemTypeId("tin-cup"));
    EXPECT_EQ(spawned[0].second, frame.pivot);
    EXPECT_TRUE(refusals.empty());
    EXPECT_FALSE(browser.Active());

    // Each refusal keeps the preview and names its reason.
    const auto refused = [&](std::string_view reason) {
        browser.Select("salvage-v1", "tin_cup");
        browser.Frame(glm::dmat4(1), 0, false);
        const auto before = spawned.size();
        EXPECT_FALSE(browser.Place());
        EXPECT_EQ(spawned.size(), before);
        EXPECT_TRUE(browser.Active());
        ASSERT_FALSE(refusals.empty());
        EXPECT_NE(refusals.back().find(reason), std::string::npos) << refusals.back();
    };
    items = Items({});
    refused("No game item renders salvage-v1:tin_cup.");
    items = Items({{"tin-cup", "salvage-v1:tin_cup"}, {"tin-mug", "salvage-v1:tin_cup"}});
    refused("Several game items render salvage-v1:tin_cup");
    items = Items({{"tin-cup", "salvage-v1:glass_pot"}});
    refused("unknown part of a pinned kit: tin-cup names salvage-v1:glass_pot");
    items = Items({{"tin-cup", "salvage-v2:tin_cup"}});
    refused("unpinned kit: tin-cup names salvage-v2:tin_cup");
    // The world spawn path may refuse too.
    items = Items({{"tin-cup", "salvage-v1:tin_cup"}});
    const auto reject = luminumbra::game::PlaceKitItems(
        [&] { return KitItemJoin(items, Pins()); },
        [](const luminumbra::game::ItemDefinition&, const glm::dvec3&) { return false; },
        [&](const std::string& reason) { refusals.push_back(reason); });
    Client::App::KitPlacement request = requests[0];
    EXPECT_FALSE(reject(Part(request)));
    EXPECT_EQ(refusals.back(), "The world refused to place tin-cup.");
    // A request whose pin differs from the reviewed library is not joined.
    request.pin = std::string(64, '0');
    EXPECT_FALSE(place(Part(request)));
    EXPECT_EQ(refusals.back(), "Kit salvage-v1 differs from the reviewed parts library pin.");
    request = requests[0];
    request.bundle = "pantry-v1";
    EXPECT_FALSE(place(Part(request)));
    EXPECT_EQ(refusals.back(), "Kit pantry-v1 is not pinned in the parts library.");
    request = requests[0];
    request.part = "glass_pot";
    EXPECT_FALSE(place(Part(request)));
    EXPECT_EQ(refusals.back(), "Pinned kit has no part salvage-v1:glass_pot.");
}

TEST(KitBrowser, RuntimeRootJoinLoadsTheReviewedLibraryAndShippedItems) {
    // The client handler loads the runtime root. Shipped engine items render no kit part.
    const auto join = luminumbra::game::KitItemJoin::Load(LUMINUMBRA_SOURCE_ROOT);
    Client::App::KitPlacement request{
        "atlas-fixture-v1",
        "atlas",
        "fern",
        "d306d53e2d83aec67d964603f7171be6784bb1dbe5e1390c5480e6b3514358df",
        {}};
    try {
        (void)join.Resolve(Part(request));
        ADD_FAILURE() << "Expected a refusal";
    } catch (const std::invalid_argument& error) {
        EXPECT_STREQ(error.what(), "No game item renders atlas-fixture-v1:fern.");
    }
}

const auto materials = fixture / "materials";

void LoadTrim(KitBrowser& browser, const fs::path& cache, const fs::path& root = materials) {
    browser.Load(root / "library",
                 root / "installed",
                 cache,
                 fs::path(LUMINUMBRA_SOURCE_ROOT) / "data/common");
}

TEST(KitBrowser, LibraryLodsSharePixelsAndFinishOverlayIsTemporary) {
    KitBrowser browser;
    LoadTrim(browser, materials / "cache");
    // Rail and bead share one pack with two 8x8 entries and three RGBA layers per entry.
    EXPECT_EQ(browser.Kits().at("trim-kit-v1").textureBytes, 2u * 8 * 8 * 12);
    browser.Select("trim-kit-v1", "trim");
    const auto rail = browser.Frame(glm::dmat4(1), 30, false);
    ASSERT_EQ(rail.draws->draws.size(), 1u);
    const auto first = rail.draws->draws.front().material;
    ASSERT_NE(first->library, nullptr);
    EXPECT_EQ(first->library_entry, 1u);
    EXPECT_EQ(first->strip_v[0], .0625f);
    EXPECT_FALSE(browser.Frame(glm::dmat4(1), 30, true).draws->draws.front().material->library);
    EXPECT_EQ(browser.Frame(glm::dmat4(1), 30, false).draws->draws.front().material, first);
    browser.ForceLod(1);
    const auto bead = browser.Frame(glm::dmat4(1), 30, false);
    ASSERT_EQ(bead.draws->draws.size(), 1u);
    const auto second = bead.draws->draws.front().material;
    EXPECT_EQ(first->library, second->library);
    EXPECT_EQ(second->strip_v[0], .5625f);
    EXPECT_EQ(rail.draws->draws.front().material, first);
}

TEST(KitBrowser, LibraryAdmissionChecksEveryPartAndLodBeforeReplacingThePreview) {
    KitBrowser browser;
    LoadTrim(browser, materials / "cache");
    browser.Select("trim-kit-v1", "trim");
    const auto preview = browser.Frame(glm::dmat4(1), 0, false);
    const auto pin = browser.Kits().at("trim-kit-v1").pin;
    const auto check = [&](const char* source, const char* part, const char* reason) {
        SCOPED_TRACE(source);
        try {
            LoadTrim(browser, materials / "cache", materials / source);
            FAIL() << "Admitted an inconsistent library slot";
        } catch (const std::invalid_argument& error) {
            const std::string_view message(error.what());
            EXPECT_NE(message.find(part), std::string_view::npos) << message;
            EXPECT_NE(message.find(reason), std::string_view::npos) << message;
            EXPECT_NE(message.find("--matlib"), std::string_view::npos) << message;
        }
        EXPECT_EQ(browser.Kits().at("trim-kit-v1").pin, pin);
        EXPECT_EQ(browser.Frame(glm::dmat4(1), 0, false).draws, preview.draws);
    };
    check("unknown", "trim-kit-v1/trim (bead.glb)", "matlib.id: unknown entry absent_trim");
    check("physical", "trim-kit-v1/wrong_handle (rail.glb)", "matlib.physical: handle");
}

TEST(KitBrowser, BrokenLibraryBindingsNeverReachThePlacementHandler) {
    using Json = nlohmann::json;
    const auto pins = Json::parse(std::ifstream(materials / "library/pins.json"));
    const auto sha =
        pins.at("trim-kit-v1").at("members").at("rail.glb").at("sha256").get<std::string>();
    unsigned requests = 0;
    const std::map<std::string, std::string> cases{{"missing", "matlib.bindings"},
                                                   {"malformed", "matlib.placement"},
                                                   {"pin", "matlib.pin"},
                                                   {"mesh", "matlib.mesh"},
                                                   {"id", "matlib.id"},
                                                   {"strip", "matlib.bindings"},
                                                   {"digest", "matlib.bindings digest mismatch"},
                                                   {"receipt", "matlib.required"},
                                                   {"stale", "matlib.pin"},
                                                   {"pack", "matlib.pin"},
                                                   {"map", "matlib.map"}};
    for (const auto& [mutation, rule] : cases) {
        SCOPED_TRACE(mutation);
        const auto cache = materials / mutation;
        fs::copy(materials / "cache",
                 cache,
                 fs::copy_options::recursive | fs::copy_options::overwrite_existing);
        auto index = Json::parse(std::ifstream(cache / "index.json"));
        auto& entry = index.at(sha);
        const auto path = cache / "parts" / sha / entry.at("bindings").get<std::string>() /
                          "part.lmesh.matlib.json";
        auto doc = Json::parse(std::ifstream(path));
        const std::string_view change(mutation);
        if (change == "missing")
            fs::remove(path);
        else if (change == "malformed")
            std::ofstream(path) << "{";
        else if (change == "receipt") {
            entry.erase("matlib");
            entry.erase("bindings");
            std::ofstream(cache / "index.json") << index;
        } else if (change == "stale") {
            entry["matlib"] = std::string(64, '0');
            std::ofstream(cache / "index.json") << index;
        } else if (change == "pack") {
            const auto pack = cache / "matlib" / entry.at("matlib").get<std::string>();
            std::ofstream(pack / "matlib.json", std::ios::app) << '\n';
        } else if (change == "map") {
            fs::remove(cache / "matlib" / entry.at("matlib").get<std::string>() /
                       "wood_trim.orm.rgb8");
        } else {
            if (change == "pin")
                doc["sha256"] = std::string(64, '0');
            if (change == "mesh")
                doc["mesh_sha256"] = std::string(64, '0');
            if (change == "id")
                doc.at("ranges").at(0)["id"] = "missing_wood";
            if (change == "strip")
                doc.at("ranges").at(0)["strip"] = "bead";
            const auto bytes = doc.dump() + "\n";
            std::ofstream(path, std::ios::binary) << bytes;
            if (change == "id" || change == "strip") {
                // A self-consistent stale receipt must still match the source slots.
                const auto digest = Authoring::Detail::Sha256(
                    {reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()});
                fs::copy(path.parent_path(),
                         path.parent_path().parent_path() / digest,
                         fs::copy_options::recursive | fs::copy_options::overwrite_existing);
                entry["bindings"] = digest;
                std::ofstream(cache / "index.json") << index;
            }
        }
        KitBrowser browser([&](const auto&) {
            ++requests;
            return true;
        });
        try {
            LoadTrim(browser, cache);
            ADD_FAILURE() << "Accepted stale library data at admission";
        } catch (const std::invalid_argument& error) {
            const std::string_view message(error.what());
            EXPECT_NE(message.find(rule), std::string_view::npos) << message;
            EXPECT_NE(message.find("trim-kit-v1"), std::string_view::npos) << message;
            EXPECT_NE(message.find("prepare_kit_browser.py"), std::string_view::npos) << message;
        }
        EXPECT_TRUE(browser.Kits().empty());
        EXPECT_EQ(browser.Residency().loaded.kits, 0u);
        EXPECT_FALSE(browser.Active());
        EXPECT_FALSE(browser.Place());
        EXPECT_EQ(requests, 0u);
    }
}

TEST(KitBrowser, PlacedGroundPropsPreserveSeedVariationAcrossSettlement) {
    const Rendering::PropVariationRanges ranges{.125f, .5f, .25f};
    const auto place_pair = [&](bool load_trim,
                                const char* bundle,
                                const char* part,
                                Client::App::KitGroundDraws& placed,
                                world::GroundObjectStore& ground) {
        std::uint64_t next_id = 1;
        KitBrowser browser([&](const Client::App::KitPlacement& request) {
            const auto id = next_id++;
            if (!ground.insert({.id = id,
                                .type = 7,
                                .x_mm = std::llround(request.position.x * 1000),
                                .y_mm = std::llround(request.position.y * 1000),
                                .z_mm = std::llround(request.position.z * 1000)})) {
                return false;
            }
            placed.Track(id, request);
            return true;
        });
        if (load_trim) {
            LoadTrim(browser, materials / "cache");
        } else {
            Load(browser);
        }
        for (const std::uint64_t seed : {3ull, 14ull}) {
            browser.Select(bundle, part, 0, seed);
            browser.Frame(glm::dmat4(1), 0, false);
            EXPECT_TRUE(browser.Place());
        }
    };

    Client::App::KitGroundDraws placed;
    world::GroundObjectStore ground;
    place_pair(false, "salvage-v1", "tin_cup", placed, ground);
    const auto before = placed.Snapshot(&ground);
    ASSERT_TRUE(before);
    ASSERT_EQ(before->draws.size(), 2u);
    EXPECT_EQ(before->draws[0].variation, ranges.Sample(3));
    EXPECT_EQ(before->draws[1].variation, ranges.Sample(14));
    EXPECT_NE(before->draws[0].variation, before->draws[1].variation);

    const auto* first = ground.find(1);
    ASSERT_NE(first, nullptr);
    ground.age_region(world::GroundObjectStore::region_of(*first), [](auto& item) {
        if (item.id == 1) {
            item.y_mm -= 500;
            item.flags = world::GroundObject::kSettled;
            return true;
        }
        return false;
    });
    const auto settled = placed.Snapshot(&ground);
    ASSERT_TRUE(settled);
    ASSERT_EQ(settled->draws.size(), 2u);
    EXPECT_EQ(settled->draws[0].variation, ranges.Sample(3));
    EXPECT_EQ(settled->draws[1].variation, ranges.Sample(14));

    // In a hand the part leaves the ground list, which a moving hand never rebuilds. The held
    // draw keeps its look and follows the hand inside one and the same list.
    ASSERT_TRUE(ground.erase(1));
    Client::App::HeldDraws hands([](std::uint32_t) -> std::optional<Client::App::KitPlacement> {
        ADD_FAILURE() << "A tracked part needs no lookup";
        return std::nullopt;
    });
    hands.Update({{.id = 1, .type = 7, .position = {5.0, 1.0, 5.0}}}, placed);
    const auto resting = placed.Snapshot(&ground);
    ASSERT_TRUE(resting);
    ASSERT_EQ(resting->draws.size(), 1u);
    EXPECT_EQ(resting->draws[0].variation, ranges.Sample(14));
    const auto carried = hands.AddTo(resting);
    ASSERT_TRUE(carried);
    ASSERT_EQ(carried->draws.size(), 2u);
    EXPECT_EQ(carried->draws[1].variation, ranges.Sample(3));
    const auto model = carried->draws[1].model;
    const auto bounds = carried->draws[1].world_bounds;
    const auto neighbour = carried->draws[0].model;

    hands.Update({{.id = 1, .type = 7, .position = {6.0, 1.0, 5.0}}}, placed);
    EXPECT_EQ(placed.Snapshot(&ground), resting);
    EXPECT_EQ(hands.AddTo(resting), carried);
    EXPECT_NEAR(carried->draws[1].model[12] - model[12], 1.0, 1e-9);
    EXPECT_NEAR(carried->draws[1].world_bounds.minimum[0] - bounds.minimum[0], 1.0, 1e-9);
    EXPECT_EQ(carried->draws[0].model, neighbour);

    // Nobody holds it and it is not on the ground: it is gone.
    hands.Update({}, placed);
    const auto gone = placed.Snapshot(&ground);
    ASSERT_TRUE(gone);
    EXPECT_EQ(gone->draws.size(), 1u);
    EXPECT_EQ(hands.AddTo(gone), gone);
    EXPECT_EQ(placed.Tracked(1), nullptr);

    Client::App::KitGroundDraws plain_placed;
    world::GroundObjectStore plain_ground;
    place_pair(true, "trim-kit-v1", "twin", plain_placed, plain_ground);
    const auto plain = plain_placed.Snapshot(&plain_ground);
    ASSERT_TRUE(plain);
    ASSERT_EQ(plain->draws.size(), 2u);
    EXPECT_EQ(plain->draws[0].variation, Rendering::PropVariation{});
    EXPECT_EQ(plain->draws[1].variation, Rendering::PropVariation{});
}

// Red: after a load nothing was placed here, so the item in the hand is not drawn. Green: its
// saved type finds the model once, and an item without a model shows as a plain box.
TEST(KitBrowser, HeldItemsFindTheirModelByTypeAfterALoad) {
    KitBrowser browser;
    Load(browser);
    const auto pin = browser.Kits().at("salvage-v1").pin;
    EXPECT_FALSE(browser.Part("salvage-v1", "tin_cup", pin + "0")) << "another review of the kit";
    EXPECT_FALSE(browser.Part("salvage-v1", "no_such_part", pin));
    EXPECT_FALSE(browser.Part("no-such-kit", "tin_cup", pin));

    int lookups = 0;
    Client::App::HeldDraws hands([&](std::uint32_t type) {
        ++lookups;
        if (type == 9)
            throw std::invalid_argument("refused kit");
        return type == 7 ? browser.Part("salvage-v1", "tin_cup", pin) : std::nullopt;
    });
    Client::App::KitGroundDraws placed;
    world::GroundObjectStore ground;
    const auto show = [&](const std::vector<Client::App::HeldPart>& held) {
        hands.Update(held, placed);
        return hands.AddTo(placed.Snapshot(&ground));
    };
    const auto cup = show({{.id = 1, .type = 7, .position = {5.0, 1.0, 5.0}}});
    ASSERT_TRUE(cup);
    ASSERT_FALSE(cup->draws.empty());
    EXPECT_NE(cup->draws.front().mesh->identity, "held/standin/box");
    EXPECT_FALSE(placed.Material(1).empty()) << "its sounds know the material again";
    EXPECT_EQ(show({{.id = 1, .type = 7, .position = {5.0, 1.5, 5.0}}}), cup);
    EXPECT_EQ(lookups, 1);

    // One type without a model, and one whose kit is refused.
    const auto both = show({{.id = 2, .type = 8, .position = {1.0, 2.0, 3.0}},
                            {.id = 3, .type = 9, .position = {4.0, 2.0, 3.0}}});
    ASSERT_TRUE(both);
    EXPECT_NE(both, cup);
    ASSERT_EQ(both->draws.size(), 2u);
    for (const auto& draw : both->draws) {
        EXPECT_EQ(draw.mesh->identity, "held/standin/box");
        ASSERT_TRUE(draw.material);
    }
    EXPECT_NEAR(both->draws[0].model[12], 1.0, 1e-9);
    EXPECT_NEAR(both->draws[0].model[13], 2.0, 1e-9);
    EXPECT_NEAR(both->draws[0].model[14], 3.0, 1e-9);
    EXPECT_EQ(show({{.id = 2, .type = 8, .position = {1.0, 2.0, 4.0}},
                    {.id = 3, .type = 9, .position = {4.0, 2.0, 3.0}}}),
              both);
    EXPECT_EQ(lookups, 3);

    EXPECT_FALSE(show({}));
}

// The box is seen from outside, whichever way the hand turns.
TEST(KitBrowser, TheHeldStandInFacesOutwards) {
    Client::App::HeldDraws hands(
        [](std::uint32_t) -> std::optional<Client::App::KitPlacement> { return std::nullopt; });
    Client::App::KitGroundDraws placed;
    hands.Update({{.id = 1, .type = 1, .position = {}, .yaw = 0.7f}}, placed);
    const auto list = hands.AddTo({});
    ASSERT_TRUE(list);
    ASSERT_EQ(list->draws.size(), 1u);
    const auto& draw = list->draws.front();
    EXPECT_FALSE(draw.reverse_front_face);
    EXPECT_GT(glm::determinant(glm::dmat3(glm::make_mat4(draw.model.data()))), 0.0);
    const auto& mesh = *draw.mesh;
    ASSERT_EQ(mesh.indices.size(), 36u);
    const auto at = [&](std::size_t i) {
        return glm::make_vec3(mesh.vertices[mesh.indices[i]].position.data());
    };
    for (std::size_t i = 0; i < mesh.indices.size(); i += 3) {
        const auto face = glm::cross(at(i + 1) - at(i), at(i + 2) - at(i));
        EXPECT_GT(glm::dot(face, at(i)), 0.0f) << "triangle " << i / 3;
    }
}

// Red: after a load, items on the ground were tracked only when placed in that run, so none were
// drawn. Green: what lies near the viewer has the model of its type, or a plain box.
TEST(KitBrowser, ItemsThatLieInTheWorldAreDrawnAfterALoad) {
    KitBrowser browser;
    Load(browser);
    const auto pin = browser.Kits().at("salvage-v1").pin;
    int lookups = 0;
    Client::App::HeldDraws items([&](std::uint32_t type) {
        ++lookups;
        return type == 7 ? browser.Part("salvage-v1", "tin_cup", pin) : std::nullopt;
    });
    world::GroundObjectStore ground;
    const auto put = [&](std::uint64_t id, std::uint32_t type, std::int64_t x) {
        world::GroundObject object;
        object.id = id;
        object.type = type;
        object.x_mm = x;
        object.y_mm = 1000;
        object.flags = world::GroundObject::kSettled;
        ASSERT_TRUE(ground.insert(object));
    };
    put(1, 7, 2000);
    put(2, 8, -3000); // no model, and in another region
    put(3, 7, 90000); // far away

    int listed = 0;
    const auto types = [&] {
        ++listed;
        return std::vector<std::uint32_t>{7};
    };
    items.Preload(types);
    items.Preload(types);
    EXPECT_EQ(listed, 1);
    EXPECT_EQ(lookups, 1);

    Client::App::KitGroundDraws lying;
    items.Lay(ground, glm::dvec3(0.0), lying);
    const auto draws = lying.Snapshot(&ground);
    ASSERT_TRUE(draws);
    EXPECT_EQ(lying.size(), 2u);
    EXPECT_EQ(lookups, 2) << "the model of type 7 was read ahead";
    EXPECT_FALSE(lying.Material(1).empty());
    const auto box = std::ranges::find_if(
        draws->draws, [](const auto& draw) { return draw.mesh->identity == "held/standin/box"; });
    ASSERT_NE(box, draws->draws.end());
    EXPECT_NEAR(box->world_bounds.minimum[1], 1.0, 1e-6) << "it stands on the ground";
    EXPECT_NEAR(box->model[12], -3.0, 1e-9);
    EXPECT_GT(draws->draws.size(), 1u);
    EXPECT_TRUE(lying.TakeLandings().empty()) << "it came to rest long ago";
    items.Lay(ground, glm::dvec3(0.0), lying);
    EXPECT_EQ(lying.Snapshot(&ground), draws);

    // The viewer walks to the far one.
    items.Lay(ground, glm::dvec3(90.0, 0.0, 0.0), lying);
    EXPECT_EQ(lying.size(), 1u);
    EXPECT_NE(lying.Tracked(3), nullptr);

    items.Clear(); // the next world
    items.Preload(types);
    EXPECT_EQ(listed, 2);
}

TEST(KitBrowser, ItemPreloadSurvivesBackgroundWorldEntryPreparation) {
    KitBrowser browser;
    Load(browser);
    const auto pin = browser.Kits().at("salvage-v1").pin;
    int lookups = 0;
    Client::App::HeldDraws items([&](std::uint32_t type) {
        ++lookups;
        return type == 7 ? browser.Part("salvage-v1", "tin_cup", pin) : std::nullopt;
    });
    int listed = 0;
    const auto types = [&] {
        ++listed;
        return std::vector<std::uint32_t>{7};
    };

    Client::ActiveSession active;
    Client::WorldEntryPreparation preparation(active);
    EXPECT_FALSE(preparation.session_present());

    active = std::make_unique<world::GameSession>();
    EXPECT_TRUE(preparation.session_present());
    const auto frame_step = [&] {
        if (active)
            items.Preload(types);
        else if (!preparation.session_present())
            items.Clear();
    };
    frame_step();
    EXPECT_EQ(listed, 1);
    EXPECT_EQ(lookups, 1);

    std::promise<void> release;
    auto released = release.get_future().share();
    ASSERT_EQ(preparation.advance([released](world::GameSession&) {
        return released.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
    }),
              Client::WorldEntryResult::Pending);
    EXPECT_FALSE(active);
    EXPECT_TRUE(preparation.busy());
    EXPECT_TRUE(preparation.session_present());
    for (int frame = 0; frame < 3; ++frame)
        frame_step();

    release.set_value();
    ASSERT_EQ(preparation.finish(), Client::WorldEntryResult::Complete);
    EXPECT_TRUE(active);
    EXPECT_FALSE(preparation.busy());
    EXPECT_TRUE(preparation.session_present());
    // Restoring ownership on the entry frame must not trigger another preload.
    frame_step();
    EXPECT_EQ(listed, 1);
    EXPECT_EQ(lookups, 1);

    // Dropping the session when idle still clears the cache for the next world.
    active.reset();
    EXPECT_FALSE(preparation.session_present());
    frame_step();
    active = std::make_unique<world::GameSession>();
    frame_step();
    EXPECT_EQ(listed, 2);
    EXPECT_EQ(lookups, 2);
}

TEST(KitBrowser, WaitingDropsLeaveRoomForGroundItemsAndSettleAsFound) {
    static_assert(Client::App::KitGroundDraws::kMaxWaiting ==
                  world::SessionActions::kMaxOutstanding);
    KitBrowser browser;
    Load(browser);
    const auto cup = browser.Part("salvage-v1", "tin_cup", browser.Kits().at("salvage-v1").pin);
    if (!cup || !cup->draws)
        FAIL() << "Expected tin_cup draw data";
    ASSERT_FALSE(cup->draws->draws.empty());
    Client::App::HeldDraws items([&](std::uint32_t) { return cup; });
    Client::App::KitGroundDraws placed;
    world::GroundObjectStore ground;
    ASSERT_TRUE(ground.insert({.id = 1, .type = 7, .x_mm = -1000}));
    ASSERT_TRUE(ground.insert({.id = 2, .type = 7, .x_mm = 100000}));
    std::deque<world::GroundObject> waiting;
    for (std::size_t i = 0; i < world::SessionActions::kMaxOutstanding; ++i) {
        waiting.push_back({.id = i + 3,
                           .type = 7,
                           .x_mm = static_cast<std::int64_t>(i),
                           .flags = world::GroundObject::kSettled});
    }
    ASSERT_GE(waiting.size(), Client::App::HeldDraws::kMaxLying);
    const auto show = [&](double x) {
        items.Update({}, placed);
        items.Lay(ground, {x, 0.0, 0.0}, placed, waiting);
        return placed.Snapshot(&ground);
    };
    const auto full = show(0.0);
    ASSERT_TRUE(full);
    EXPECT_EQ(full->draws.size(), (waiting.size() + 1) * cup->draws->draws.size());
    EXPECT_EQ(placed.size(), 1u);
    EXPECT_NE(placed.Tracked(1), nullptr);
    const auto retry = waiting.front();
    EXPECT_EQ(placed.Tracked(retry.id), nullptr);
    EXPECT_FALSE(placed.Material(retry.id).empty());

    // Waiting presentation stays bounded even if a caller supplies more entries.
    waiting.push_back({.id = waiting.size() + 3,
                       .type = 7,
                       .x_mm = static_cast<std::int64_t>(waiting.size()),
                       .flags = world::GroundObject::kSettled});
    EXPECT_EQ(show(0.0), full);
    waiting.pop_back();

    ASSERT_TRUE(ground.insert(retry));
    waiting.pop_front();
    const auto settled = show(0.0);
    ASSERT_TRUE(settled);
    EXPECT_EQ(settled->draws.size(), full->draws.size());
    ASSERT_NE(placed.Tracked(retry.id), nullptr);
    EXPECT_TRUE(placed.Tracked(retry.id)->found);
    EXPECT_TRUE(placed.TakeLandings().empty());

    const auto far = show(100.0);
    ASSERT_TRUE(far);
    EXPECT_EQ(far->draws.size(), cup->draws->draws.size());
    EXPECT_EQ(placed.size(), 1u);
    EXPECT_EQ(placed.Tracked(retry.id), nullptr);
    EXPECT_NE(placed.Tracked(2), nullptr);

    // Closing the world forgets the waiting drops that are still shown, material included.
    ASSERT_TRUE(show(0.0));
    ASSERT_FALSE(waiting.empty());
    const auto shown = waiting.front().id;
    ASSERT_FALSE(placed.Material(shown).empty());
    EXPECT_FALSE(placed.Snapshot(nullptr));
    EXPECT_TRUE(placed.Material(shown).empty());
    EXPECT_FALSE(placed.Snapshot(&ground));
}

TEST(KitBrowser, WaitingDrawsChangeOnlyWithTheVisibleDrops) {
    Client::App::HeldDraws items({});
    Client::App::KitGroundDraws placed;
    world::GroundObjectStore ground;
    std::deque<world::GroundObject> waiting{{.id = 4, .type = 7, .x_mm = 2000},
                                            {.id = 2, .type = 7, .x_mm = 2000},
                                            {.id = 3, .type = 7, .x_mm = 52000}};
    const auto show = [&](double x) {
        items.Lay(ground, {x, 0.0, 0.0}, placed, waiting);
        return placed.Snapshot(&ground);
    };
    const auto first = show(0.0);
    ASSERT_TRUE(first);
    ASSERT_EQ(first->draws.size(), 1u);
    EXPECT_EQ(first->draws.front().key.instance_id, "ground_2");
    EXPECT_NEAR(first->draws.front().world_bounds.minimum[1], 0.0, 1e-6);
    std::ranges::rotate(waiting, waiting.begin() + 1);
    EXPECT_EQ(show(1.0), first);
    waiting.back().id = 5; // Still behind the lower id.
    EXPECT_EQ(show(1.0), first);

    // Changing the ordinary ground list must leave the cached waiting list intact.
    ASSERT_TRUE(ground.insert({.id = 1, .type = 7}));
    const auto both = show(1.0);
    ASSERT_TRUE(both);
    EXPECT_EQ(both->draws.size(), 2u);
    ASSERT_TRUE(ground.erase(1));
    EXPECT_EQ(show(1.0), first);
    items.Update({{.id = 6, .type = 7, .position = {0.0, 1.0, 0.0}}}, placed);
    const auto moving = items.AddTo(show(1.0));
    ASSERT_TRUE(moving);
    ASSERT_EQ(moving->draws.size(), 2u);
    items.Update({{.id = 6, .type = 7, .position = {1.0, 1.0, 0.0}}}, placed);
    EXPECT_EQ(items.AddTo(show(1.0)), moving);
    EXPECT_EQ(moving->draws.front().model, first->draws.front().model);
    EXPECT_DOUBLE_EQ(moving->draws.back().model[12], 1.0);

    waiting.pop_front();
    const auto next = show(1.0);
    ASSERT_TRUE(next);
    EXPECT_NE(next, first);
    ASSERT_EQ(next->draws.size(), 1u);
    EXPECT_EQ(next->draws.front().key.instance_id, "ground_5");
    waiting.back().x_mm = 3000;
    const auto moved = show(1.0);
    ASSERT_TRUE(moved);
    ASSERT_EQ(moved->draws.size(), 1u);
    EXPECT_DOUBLE_EQ(moved->draws.front().model[12], 3.0);
    const auto nearer = show(5.0);
    ASSERT_TRUE(nearer);
    EXPECT_EQ(nearer->draws.size(), 2u);
    // Closing the world forgets the waiting draws that are still shown, not only the ones that
    // went out of range.
    EXPECT_FALSE(placed.Snapshot(nullptr));
    EXPECT_FALSE(placed.Snapshot(&ground));
    ASSERT_TRUE(show(5.0));
    EXPECT_FALSE(show(-50.0));
}

std::shared_ptr<const Rendering::StaticDrawSnapshot> Placement(const char* id, std::size_t count) {
    auto list = std::make_shared<Rendering::StaticDrawSnapshot>();
    list->draws.resize(count);
    for (std::size_t i = 0; i < count; ++i)
        list->draws[i].key = {id, "part", static_cast<std::uint32_t>(i)};
    return list;
}

TEST(KitBrowser, GroundOverflowKeepsCompleteGameplayPlacements) {
    constexpr auto limit = Client::App::HeldDraws::kDrawLimit;
    Client::App::KitDraws composition;
    Client::App::HeldDraws held(nullptr);
    const auto one = Placement("ground", 1);
    {
        const auto world = Placement("world", limit);
        const auto capped = composition.Compose(world, one, {}, &held);
        ASSERT_TRUE(capped);
        ASSERT_EQ(capped->draws.size(), limit);
        EXPECT_EQ(capped->draws.back().key, world->draws.back().key);
        EXPECT_EQ(composition.Compose(world, one, {}, &held), capped);
    }

    const auto space = Placement("current", limit - 1);
    const auto pair = Placement("ground", 2);
    const auto empty = std::make_shared<Rendering::StaticDrawSnapshot>();
    const auto whole = composition.Compose(space, pair, empty, nullptr);
    ASSERT_TRUE(whole);
    ASSERT_EQ(whole->draws.size(), limit - 1);
    EXPECT_EQ(whole->draws.back().key, space->draws.back().key);
    const auto exact = composition.Compose(space, one, {}, &held);
    ASSERT_TRUE(exact);
    ASSERT_EQ(exact->draws.size(), limit);
    EXPECT_EQ(exact->draws.back().key, one->draws.front().key);
}

TEST(KitBrowser, OnlyARealPreviewRefusesDrawOverflow) {
    KitBrowser browser;
    Load(browser);
    browser.Select("salvage-v1", "tin_cup");
    const auto preview = browser.Frame(glm::dmat4(1), 0, false).draws;
    ASSERT_TRUE(preview);
    constexpr auto limit = Client::App::HeldDraws::kDrawLimit;
    ASSERT_GT(preview->draws.size(), 0u);
    ASSERT_LT(preview->draws.size(), limit);
    const auto world = Placement("world", limit - preview->draws.size());
    const auto ground = Placement("ground", 1);
    Client::App::KitDraws composition;
    Client::App::HeldDraws held(nullptr);
    const auto exact = composition.Compose(world, {}, preview, &held);
    ASSERT_TRUE(exact);
    ASSERT_EQ(exact->draws.size(), limit);
    EXPECT_EQ(exact->draws.back().key, preview->draws.back().key);
    EXPECT_THROW(composition.Compose(world, ground, preview, &held), std::invalid_argument);
    const auto gameplay = composition.Compose(world, ground, {}, &held);
    ASSERT_TRUE(gameplay);
    ASSERT_EQ(gameplay->draws.size(), world->draws.size() + 1);
    EXPECT_EQ(gameplay->draws.back().key, ground->draws.front().key);
}

TEST(KitBrowser, RendererIsRestoredWheneverNoBrowserIsActive) {
    namespace Plan = Client::App::KitPreviewPlan;
    for (int bits = 0; bits < 32; ++bits) {
        const Plan::BeginState state{
            (bits & 1) != 0, (bits & 2) != 0, (bits & 4) != 0, (bits & 8) != 0, (bits & 16) != 0};
        auto other = state;
        other.groundItems = !state.groundItems;
        const auto steps = Plan::Begin(state);
        const auto flipped = Plan::Begin(other);
        // Resting ground items may only decide whether their own list is cleared.
        EXPECT_EQ(steps.clearGround, !state.groundItems) << bits;
        EXPECT_EQ(steps.endCapture, flipped.endCapture) << bits;
        EXPECT_EQ(steps.stopHidden, flipped.stopHidden) << bits;
        EXPECT_EQ(steps.restoreRenderer, flipped.restoreRenderer) << bits;
        EXPECT_EQ(steps.beginCapture, flipped.beginCapture) << bits;
        // The browser is still active afterwards only if nothing stopped it.
        const bool active = state.browserActive && !steps.endCapture && !steps.stopHidden;
        EXPECT_EQ(steps.restoreRenderer, !active) << bits;
        EXPECT_EQ(steps.endCapture, state.capture && !state.sceneCapture) << bits;
        if (!state.browserActive) {
            EXPECT_TRUE(steps.restoreRenderer) << bits;
        }
    }
    // Ordinary play with a ground item and no browser takes TAAU and render scale back.
    EXPECT_TRUE(Plan::Begin({false, false, false, true, true}).restoreRenderer);
    // A visible panel keeps its preview. A hidden one stops outside a capture only.
    EXPECT_FALSE(Plan::Begin({true, false, false, true, true}).restoreRenderer);
    const auto hidden = Plan::Begin({true, false, false, false, true});
    EXPECT_TRUE(hidden.stopHidden);
    EXPECT_TRUE(hidden.restoreRenderer);
    const auto capturing = Plan::Begin({true, true, true, false, true});
    EXPECT_FALSE(capturing.stopHidden);
    EXPECT_FALSE(capturing.restoreRenderer);
    EXPECT_FALSE(capturing.beginCapture);
    const auto ended = Plan::Begin({true, true, false, true, false});
    EXPECT_TRUE(ended.endCapture);
    EXPECT_TRUE(ended.restoreRenderer);
    EXPECT_TRUE(Plan::Begin({false, false, true, true, false}).beginCapture);
}

TEST(KitBrowser, OnlyAnActiveBrowserWithDrawsEntersThePreviewBranch) {
    namespace Plan = Client::App::KitPreviewPlan;
    EXPECT_FALSE(Plan::EntersPreview(false, 0));
    EXPECT_FALSE(Plan::EntersPreview(false, 12)); // ordinary play, however many parts rest
    EXPECT_FALSE(Plan::EntersPreview(true, 0));
    EXPECT_TRUE(Plan::EntersPreview(true, 1));
    const auto interactive = Plan::OnPreviewFailure(false);
    EXPECT_TRUE(interactive.stopBrowser);
    EXPECT_TRUE(interactive.restoreRenderer);
    EXPECT_FALSE(interactive.rethrow);
    EXPECT_TRUE(interactive.showMessage);
    const auto capture = Plan::OnPreviewFailure(true);
    EXPECT_TRUE(capture.stopBrowser);
    EXPECT_TRUE(capture.restoreRenderer);
    EXPECT_TRUE(capture.rethrow);
    EXPECT_FALSE(capture.showMessage);
}

TEST(KitBrowser, OverflowFallsBackToCompleteGameplayPlacementsAndRecovers) {
    namespace Plan = Client::App::KitPreviewPlan;
    KitBrowser browser;
    Load(browser);
    constexpr auto limit = Client::App::HeldDraws::kDrawLimit;
    const auto world = Placement("world", limit);
    const auto ground = Placement("ground", 3);
    Client::App::KitDraws composition;
    Client::App::HeldDraws held(nullptr);

    // Ground items and a full world with no browser: no preview, complete composition.
    ASSERT_FALSE(Plan::EntersPreview(browser.Active(), 0));
    const auto idle = composition.Compose(world, ground, {}, &held);
    ASSERT_TRUE(idle);
    EXPECT_EQ(idle->draws.size(), limit);
    EXPECT_TRUE(Plan::Begin({browser.Active(), false, false, true, true}).restoreRenderer);

    // A preview that no longer fits refuses. Interactive play then recovers in the same frame.
    browser.Select("salvage-v1", "tin_cup");
    ASSERT_TRUE(browser.Active());
    const auto preview = browser.Frame(glm::dmat4(1), 0, false).draws;
    ASSERT_TRUE(preview);
    ASSERT_TRUE(Plan::EntersPreview(browser.Active(), preview->draws.size()));
    EXPECT_THROW(composition.Compose(world, ground, preview, &held), std::invalid_argument);
    const auto failure = Plan::OnPreviewFailure(false);
    ASSERT_FALSE(failure.rethrow);
    if (failure.stopBrowser)
        browser.Clear();
    EXPECT_FALSE(browser.Active());
    EXPECT_TRUE(failure.restoreRenderer);
    const auto recovered = composition.Compose(world, ground, {}, &held);
    ASSERT_TRUE(recovered);
    EXPECT_EQ(recovered->draws.size(), limit);
    // The next frame starts without a browser and keeps the renderer restored.
    EXPECT_TRUE(Plan::Begin({browser.Active(), false, false, true, true}).restoreRenderer);
    EXPECT_FALSE(Plan::EntersPreview(browser.Active(), 0));
}

TEST(KitBrowser, JoinedListsAreCopiedOnlyWhenOneChanges) {
    const auto list = [](const char* node) {
        auto made = std::make_shared<Rendering::StaticDrawSnapshot>();
        made->draws.emplace_back().key.node_id = node;
        return std::shared_ptr<const Rendering::StaticDrawSnapshot>(made);
    };
    const auto first = list("a"), second = list("b"), other = list("c");
    Client::App::JoinedDraws join;
    EXPECT_FALSE(join.Join({}, {}));
    EXPECT_EQ(join.Join(first, {}), first);
    EXPECT_EQ(join.Join({}, second), second);
    const auto joined = join.Join(first, second);
    ASSERT_TRUE(joined);
    ASSERT_EQ(joined->draws.size(), 2u);
    EXPECT_EQ(joined->draws[0].key.node_id, "a");
    EXPECT_EQ(joined->draws[1].key.node_id, "b");
    EXPECT_EQ(join.Join(first, second), joined);
    const auto changed = join.Join(first, other);
    EXPECT_NE(changed, joined);
    EXPECT_EQ(changed->draws[1].key.node_id, "c");
}

TEST(KitBrowser, PlacementRetainsAdmittedMeshesAndSharedArrayLayers) {
    std::vector<Client::App::KitPlacement> accepted;
    KitBrowser browser([&](const auto& request) {
        accepted.push_back(request);
        return true;
    });
    LoadTrim(browser, materials / "cache");
    const auto& lods = browser.Kits().at("trim-kit-v1").lods;
    for (const auto level : {0u, 1u, 0u}) {
        const auto& lod = lods.at(level == 0 ? "rail.glb" : "bead.glb");
        ASSERT_TRUE(lod.libraryDraws);
        ASSERT_EQ(lod.libraryDraws->draws.size(), 1u);
        const auto& admitted = lod.libraryDraws->draws.front();
        browser.Select("trim-kit-v1", "trim", level);
        const auto overlay = browser.Frame(glm::dmat4(1), 45, true);
        ASSERT_TRUE(browser.Place());
        ASSERT_FALSE(accepted.empty());
        const auto& request = accepted.back();
        EXPECT_EQ(request.position, overlay.pivot);
        ASSERT_TRUE(request.draws);
        ASSERT_EQ(request.draws->draws.size(), 1u);
        const auto& draw = request.draws->draws.front();
        EXPECT_EQ(draw.key.instance_id, "placed");
        EXPECT_EQ(draw.lod_level, level);
        EXPECT_EQ(draw.mesh, admitted.mesh);
        EXPECT_EQ(draw.material, admitted.material);
        EXPECT_EQ(draw.material_id, "wood_trim");
        ASSERT_TRUE(draw.material);
        ASSERT_TRUE(draw.material->library);
        EXPECT_EQ(draw.material->library->identity, lod.libraryPin);
        EXPECT_EQ(draw.material->library_entry, 1u);
        EXPECT_EQ(draw.material->strip_v,
                  std::to_array<float>({level == 0 ? .0625f : .5625f, .375f}));
    }
    ASSERT_EQ(accepted.size(), 3u);
    const auto& rail = accepted.front().draws->draws.front();
    const auto& bead = accepted.at(1).draws->draws.front();
    EXPECT_EQ(rail.material->library, bead.material->library);
    EXPECT_EQ(rail.mesh, accepted.back().draws->draws.front().mesh);
    EXPECT_EQ(rail.material, accepted.back().draws->draws.front().material);
}

Rendering::RenderView TrimView(unsigned columns) {
    Rendering::RenderViewDescription camera;
    camera.width = 64 * columns;
    camera.height = 64;
    camera.revision = 1;
    camera.near_plane = .1;
    camera.far_plane = 100;
    const double half = .5 * columns;
    const auto projection =
        glm::orthoRH_ZO(-half, half, -.5, .5, camera.far_plane, camera.near_plane);
    std::copy_n(glm::value_ptr(projection), 16, camera.projection.begin());
    return Rendering::RenderView::Validate(camera);
}

TEST(KitBrowserCapture, PlacedLibraryStripsShareOnePairOfArrays) {
    using namespace Rendering;
    world::GroundObjectStore ground;
    Client::App::KitGroundDraws placed;
    KitBrowser browser([&](const auto& request) {
        const std::uint64_t id = ground.size() + 1;
        if (!ground.insert(
                {.id = id, .type = 1, .x_mm = id == 1 ? -1000 : 0, .y_mm = -500, .z_mm = -3000}))
            return false;
        placed.Track(id, request);
        return true;
    });
    LoadTrim(browser, materials / "cache");
    for (const auto level : {0u, 1u}) {
        browser.Select("trim-kit-v1", "trim", level);
        browser.Frame(glm::dmat4(1), 0, true);
        ASSERT_TRUE(browser.Place());
    }
    const auto scene = placed.Snapshot(&ground);
    ASSERT_TRUE(scene);
    ASSERT_EQ(scene->draws.size(), 2u);
    StaticRenderer renderer(LUMINUMBRA_SOURCE_ROOT, true);
    const auto view = TrimView(2);
    StaticRenderOptions options;
    options.read_material_planes = true;
    const auto frame = renderer.Render(view, scene, options);
    EXPECT_EQ(frame.draw_count, 2u);
    EXPECT_EQ(frame.uploaded_textures, 2u);
    constexpr std::size_t rail = 8 * 128 + 8;
    constexpr std::size_t bead = rail + 64;
    ASSERT_TRUE(frame.coverage8.at(rail));
    ASSERT_TRUE(frame.coverage8.at(bead));
    // The two strips differ in both the sRGB base layer and the linear ORM layer.
    EXPECT_NEAR(frame.material.albedo_rgb.at(3 * rail), .188, .005);
    EXPECT_NEAR(frame.material.albedo_rgb.at(3 * bead), .246, .005);
    EXPECT_NEAR(frame.material.roughness.at(rail), 192. / 255, .005);
    EXPECT_NEAR(frame.material.roughness.at(bead), 208. / 255, .005);
    const auto repeated = renderer.Render(view, scene, options);
    EXPECT_EQ(repeated.uploaded_textures, 0u);
    EXPECT_EQ(repeated.rgba8, frame.rgba8);
}

TEST(KitBrowserCapture, PlacedLibraryTrimMatchesOrdinaryTwin) {
    using namespace Rendering;
    world::GroundObjectStore ground;
    Client::App::KitGroundDraws placed;
    std::vector<Client::App::KitPlacement> accepted;
    luminumbra::game::PinnedKitParts pins;
    std::string error;
    ASSERT_TRUE(
        luminumbra::game::PinnedKitParts::LoadPartsLibrary(materials / "library", pins, error))
        << error;
    const auto items = Items({{"plain", "trim-kit-v1:plain"},
                              {"trim", "trim-kit-v1:trim"},
                              {"twin", "trim-kit-v1:twin"}});
    const auto spawn = luminumbra::game::PlaceKitItems(
        [&] { return luminumbra::game::KitItemJoin(items, pins); },
        [&](const auto& item, const glm::dvec3&) {
            // Settle every item at the same known site.
            return ground.insert(
                {.id = 1, .type = item.type, .x_mm = -500, .y_mm = -500, .z_mm = -3000});
        },
        [](const std::string& reason) { ADD_FAILURE() << reason; });
    KitBrowser browser([&](const auto& request) {
        if (!spawn(Part(request)))
            return false;
        accepted.push_back(request);
        placed.Track(1, request);
        return true;
    });
    LoadTrim(browser, materials / "cache");
    StaticRenderer renderer(LUMINUMBRA_SOURCE_ROOT, true);
    const auto view = TrimView(1);
    StaticRenderOptions options;
    options.read_material_planes = true;
    const auto place = [&](const char* part) {
        browser.Select("trim-kit-v1", part);
        browser.Frame(glm::dmat4(1), 0, false);
        EXPECT_TRUE(browser.Place());
        EXPECT_FALSE(browser.Active());
        const auto snapshot = placed.Snapshot(&ground);
        EXPECT_EQ(snapshot, placed.Snapshot(&ground));
        EXPECT_TRUE(ground.erase(1));
        EXPECT_FALSE(placed.Snapshot(&ground));
        return snapshot;
    };
    const auto twin = renderer.Render(view, place("twin"), options);
    const auto trim = place("trim");
    const auto linked = renderer.Render(view, trim, options);
    ASSERT_EQ(accepted.size(), 2u);
    EXPECT_EQ(accepted.front().position, accepted.back().position);
    ASSERT_EQ(accepted.front().draws->draws.size(), 1u);
    ASSERT_EQ(accepted.back().draws->draws.size(), 1u);
    EXPECT_FALSE(accepted.front().draws->draws.front().material->library);
    EXPECT_TRUE(accepted.back().draws->draws.front().material->library);
    ASSERT_GT(std::ranges::count(twin.coverage8, 1), 1900);
    ASSERT_EQ(linked.coverage8, twin.coverage8);
    EXPECT_EQ(twin.uploaded_textures, 0u);
    EXPECT_EQ(linked.uploaded_textures, 2u);
    // Permit one G-buffer quantization step and two display levels for the
    // encoded flat normal (128,128,255) versus the twin's geometric normal.
    float materialError = 0;
    int displayError = 0;
    for (std::size_t i = 0; i < twin.coverage8.size(); ++i) {
        if (!twin.coverage8[i])
            continue;
        materialError =
            std::max(materialError,
                     std::abs(linked.material.roughness.at(i) - twin.material.roughness.at(i)));
        for (std::size_t c = 0; c < 3; ++c) {
            materialError = std::max(materialError,
                                     std::abs(linked.material.albedo_rgb.at(3 * i + c) -
                                              twin.material.albedo_rgb.at(3 * i + c)));
            displayError = std::max(
                displayError, std::abs(linked.rgba8.at(4 * i + c) - twin.rgba8.at(4 * i + c)));
        }
    }
    constexpr float tolerance = 1.01f / 255;
    EXPECT_LE(materialError, tolerance);
    EXPECT_LE(displayError, 2);

    // Keep the placement and geometry identical and disable only library sampling.
    auto disabled = std::make_shared<StaticDrawSnapshot>(*trim);
    auto unbound = std::make_shared<StaticMaterial>(*disabled->draws.front().material);
    unbound->library.reset();
    disabled->draws.front().material = std::move(unbound);
    const auto control = renderer.Render(view, disabled, options);
    ASSERT_EQ(control.coverage8, twin.coverage8);
    constexpr std::size_t sample = 8 * 64 + 8;
    ASSERT_TRUE(twin.coverage8.at(sample));
    EXPECT_GT(std::abs(control.material.albedo_rgb.at(3 * sample) -
                       twin.material.albedo_rgb.at(3 * sample)),
              tolerance);
    EXPECT_GT(std::abs(control.material.roughness.at(sample) - twin.material.roughness.at(sample)),
              tolerance);

    // The untextured decoy used by the old placement path must fail parity.
    const auto plain = renderer.Render(view, place("plain"), options);
    ASSERT_EQ(plain.coverage8, twin.coverage8);
    EXPECT_GT(plain.material.albedo_rgb.at(3 * sample) - twin.material.albedo_rgb.at(3 * sample),
              .4f);
}

TEST(KitBrowserCapture, PinnedCardIsVisibleAndCleanupRestoresBackground) {
    using namespace Rendering;
    KitBrowser browser;
    Load(browser);
    StaticRenderer renderer(LUMINUMBRA_SOURCE_ROOT, true);
    RenderViewDescription camera;
    camera.width = camera.height = 128;
    camera.revision = 1;
    const auto projection =
        glm::perspectiveRH_ZO(glm::radians(60.0), 1.0, camera.far_plane, camera.near_plane);
    std::copy_n(glm::value_ptr(projection), 16, camera.projection.begin());
    const auto view = RenderView::Validate(camera);
    Client::App::KitViewControls controls;
    const auto render = [&] {
        return renderer.Render(view,
                               browser.Frame(glm::dmat4(1), controls.yaw, controls.finish).draws);
    };
    const auto empty = render();
    controls = browser.SelectCapture(R"({"bundle":"atlas-fixture-v1","part":"fern","lod":0})");
    const auto card = render();
    const auto coverage = std::ranges::count(card.coverage8, 1);
    EXPECT_GT(coverage, 2000);
    EXPECT_LT(coverage, 6000);
    EXPECT_EQ(card.coverage8[64 * 128 + 64], 1);
    EXPECT_EQ(card.rgba8, render().rgba8);
    std::size_t lit = 0;
    for (std::size_t i = 0; i < card.coverage8.size(); ++i)
        if (card.coverage8[i] && card.rgba8[4 * i] > 20)
            ++lit;
    EXPECT_GT(lit, 2000u);
    controls = browser.SelectCapture(R"({"bundle":"atlas-fixture-v1","part":"fern","lod":1})");
    const auto proxy = render();
    const auto proxyPixels = std::ranges::count(proxy.coverage8, 1);
    EXPECT_LE(std::abs(proxyPixels * 2 - coverage), 100);
    RecordProperty("card_pixels", std::to_string(coverage));
    RecordProperty("lit_pixels", std::to_string(lit));
    RecordProperty("proxy_pixels", std::to_string(proxyPixels));
    browser.Clear();
    EXPECT_EQ(render().rgba8, empty.rgba8);
}

TEST(KitBrowserCapture, PlacedGroundPropsRenderDistinctSeedSwatchesAndRepeatBytes) {
    using namespace Rendering;
    StaticRenderer renderer(LUMINUMBRA_SOURCE_ROOT, true);
    RenderViewDescription camera;
    camera.width = camera.height = 128;
    camera.revision = 1;
    const auto projection =
        glm::perspectiveRH_ZO(glm::radians(60.0), 1.0, camera.far_plane, camera.near_plane);
    std::copy_n(glm::value_ptr(projection), 16, camera.projection.begin());
    const auto view = RenderView::Validate(camera);
    StaticRenderOptions options;
    options.read_material_planes = true;

    const auto render_placed = [&](bool load_trim,
                                   const char* bundle,
                                   const char* part,
                                   std::uint64_t seed,
                                   std::string& authority_bytes) {
        world::GroundObjectStore ground;
        Client::App::KitGroundDraws placed;
        KitBrowser browser([&](const Client::App::KitPlacement& request) {
            if (!ground.insert({.id = 1,
                                .type = 7,
                                .x_mm = std::llround(request.position.x * 1000),
                                .y_mm = std::llround(request.position.y * 1000),
                                .z_mm = std::llround(request.position.z * 1000)})) {
                return false;
            }
            placed.Track(1, request);
            return true;
        });
        if (load_trim) {
            LoadTrim(browser, materials / "cache");
        } else {
            Load(browser);
        }
        browser.Select(bundle, part, 0, seed);
        browser.Frame(glm::dmat4(1), 0, false);
        EXPECT_TRUE(browser.Place());
        authority_bytes = ground.serialize();
        const auto snapshot = placed.Snapshot(&ground);
        EXPECT_TRUE(snapshot);
        return renderer.Render(view, snapshot, options);
    };

    std::string authority_first, authority_repeat, authority_second;
    const auto first = render_placed(false, "salvage-v1", "tin_cup", 3, authority_first);
    const auto repeat = render_placed(false, "salvage-v1", "tin_cup", 3, authority_repeat);
    const auto second = render_placed(false, "salvage-v1", "tin_cup", 14, authority_second);
    ASSERT_GT(std::ranges::count(first.coverage8, 1), 2000);
    EXPECT_EQ(repeat.coverage8, first.coverage8);
    EXPECT_EQ(repeat.rgba8, first.rgba8);
    EXPECT_EQ(repeat.material.albedo_rgb, first.material.albedo_rgb);
    EXPECT_EQ(repeat.material.roughness, first.material.roughness);
    EXPECT_EQ(second.coverage8, first.coverage8);
    EXPECT_NE(second.rgba8, first.rgba8);
    EXPECT_EQ(authority_repeat, authority_first);
    EXPECT_EQ(authority_second, authority_first);

    float max_albedo_delta = 0.0f;
    float max_roughness_delta = 0.0f;
    int max_display_delta = 0;
    for (std::size_t i = 0; i < first.coverage8.size(); ++i) {
        if (!first.coverage8[i]) {
            continue;
        }
        max_roughness_delta =
            std::max(max_roughness_delta,
                     std::abs(second.material.roughness[i] - first.material.roughness[i]));
        for (std::size_t c = 0; c < 3; ++c) {
            max_albedo_delta = std::max(max_albedo_delta,
                                        std::abs(second.material.albedo_rgb[3 * i + c] -
                                                 first.material.albedo_rgb[3 * i + c]));
            max_display_delta = std::max(max_display_delta,
                                         std::abs(static_cast<int>(second.rgba8[4 * i + c]) -
                                                  static_cast<int>(first.rgba8[4 * i + c])));
        }
    }
    EXPECT_GT(max_albedo_delta, 0.02f);
    EXPECT_GT(max_roughness_delta, 0.01f);
    EXPECT_GT(max_display_delta, 2);

    // Negative control: a part without variation ranges renders byte-identical across seeds.
    std::string plain_first_auth, plain_second_auth;
    const auto plain_first = render_placed(true, "trim-kit-v1", "twin", 3, plain_first_auth);
    const auto plain_second = render_placed(true, "trim-kit-v1", "twin", 14, plain_second_auth);
    ASSERT_GT(std::ranges::count(plain_first.coverage8, 1), 100);
    EXPECT_EQ(plain_second.coverage8, plain_first.coverage8);
    EXPECT_EQ(plain_second.rgba8, plain_first.rgba8);
    EXPECT_EQ(plain_second.material.albedo_rgb, plain_first.material.albedo_rgb);
    EXPECT_EQ(plain_second.material.roughness, plain_first.material.roughness);
    EXPECT_EQ(plain_second_auth, plain_first_auth);
}
} // namespace
