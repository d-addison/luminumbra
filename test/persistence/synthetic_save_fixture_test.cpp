#include "../support/IndexedSaveFixture.h"
#include "luminumbra_common/ecs/EntitySnapshot.h"

#include <gtest/gtest.h>

#include "luminumbra_common/persistence/SavedInputLimits.h"
#include "luminumbra_common/persistence/SavedWorldCatalog.h"
#include "luminumbra_common/persistence/SyntheticSaveFixture.h"
#include "luminumbra_common/persistence/WorldPersistenceRoundtrip.h"
#include "luminumbra_common/persistence/WorldSaveService.h"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

namespace {
namespace fs = std::filesystem;
using namespace Luminumbra;
using Persistence::FixturePayload;
using Persistence::SyntheticSaveSpec;
using Persistence::WorldSaveService;
using Persistence::WriteSyntheticSave;

std::string Read(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    std::ostringstream bytes;
    bytes << input.rdbuf();
    return bytes.str();
}
std::map<std::string, std::string> DiskBytes(const fs::path& root) {
    std::map<std::string, std::string> result;
    for (const auto& entry : fs::recursive_directory_iterator(root)) {
        const auto key = entry.path().lexically_relative(root).generic_string();
        result.emplace(key, entry.is_directory() ? "<directory>" : Read(entry.path()));
    }
    return result;
}
std::map<std::string, std::string> RegionBytes(const fs::path& save_dir) {
    std::map<std::string, std::string> result;
    for (const auto& entry : fs::directory_iterator(WorldSaveService::region_directory(save_dir))) {
        if (entry.is_regular_file() && entry.path().extension() == ".lmr")
            result.emplace(entry.path().filename().generic_string(), Read(entry.path()));
    }
    return result;
}

class SyntheticSaveFixture : public testing::Test {
protected:
    std::vector<fs::path> roots;

    fs::path NewRoot(const std::string& tag) {
        auto root = fs::temp_directory_path() /
                    ("synthetic_save_fixture_" + tag + "_" +
                     std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        roots.push_back(root);
        return root;
    }
    void TearDown() override {
        WorldSaveService::set_interrupt_before_region_replace_for_testing(false);
        for (const auto& root : roots) {
            std::error_code ec;
            static_cast<void>(fs::remove_all(root, ec));
        }
    }
};

SyntheticSaveSpec Spec(const std::string& world_id, std::uint32_t chunks) {
    SyntheticSaveSpec spec;
    spec.world_id = world_id;
    spec.chunk_count = chunks;
    spec.preset_source = fs::path(LUMINUMBRA_SOURCE_ROOT) / "worlds/atlas/presets/default.json";
    return spec;
}

TEST_F(SyntheticSaveFixture, CoordinateSpiralMatchesDocumentedPrefix) {
    const std::pair<int, int> columns[13] = {{0, 0},
                                             {1, 0},
                                             {1, 1},
                                             {0, 1},
                                             {-1, 1},
                                             {-1, 0},
                                             {-1, -1},
                                             {0, -1},
                                             {1, -1},
                                             {2, -1},
                                             {2, 0},
                                             {2, 1},
                                             {2, 2}};
    const auto coords = Persistence::SyntheticChunkCoords(26);
    ASSERT_EQ(coords.size(), 26u);
    for (int j = 0; j < 13; ++j) {
        for (int half = 0; half < 2; ++half) {
            const auto& c = coords[static_cast<std::size_t>(2 * j + half)];
            EXPECT_EQ(c.x, columns[static_cast<std::size_t>(j)].first) << "column " << j;
            EXPECT_EQ(c.y, half) << "column " << j;
            EXPECT_EQ(c.z, columns[static_cast<std::size_t>(j)].second) << "column " << j;
        }
    }
}

TEST_F(SyntheticSaveFixture, CoordinatesAreUniqueAtHistoricalCount) {
    const auto coords = Persistence::SyntheticChunkCoords(5433);
    ASSERT_EQ(coords.size(), 5433u);
    std::set<std::tuple<int, int, int>> unique;
    for (const auto& c : coords)
        unique.insert(std::make_tuple(c.x, c.y, c.z));
    EXPECT_EQ(unique.size(), 5433u);
}

TEST_F(SyntheticSaveFixture, WorldFixturesPublishAnIndexedEmptyPlantRoster) {
    const auto root = NewRoot("plants");
    const auto synthetic = WriteSyntheticSave(Spec("synthetic", 1), root);
    ASSERT_TRUE(synthetic.ok) << synthetic.error;
    const auto check = [](const fs::path& save) {
        SCOPED_TRACE(save);
        const auto path = WorldSaveService::plant_entities_path(save);
        ASSERT_TRUE(fs::is_regular_file(path));
        EXPECT_EQ(nlohmann::json::parse(Read(path)).at("schema"), "luminumbra.plants.v2");
        // The committed reader also checks presence, size and digest in the index.
        Luminumbra::Ecs::EntityRegistrySnapshot roster;
        ASSERT_TRUE(WorldSaveService::load_plant_entities(roster, save));
        EXPECT_TRUE(roster.entities.empty());
        EXPECT_EQ(roster.next_id, 1u);
    };
    check(synthetic.save_dir);
    WorldStreamingState state;
    ASSERT_NE(state.get_or_create_chunk({0, 0, 0}), nullptr);
    const auto populated = root / "with-chunks";
    ASSERT_TRUE(Luminumbra::Test::SaveIndexedWorld(state, populated));
    ASSERT_TRUE(WorldSaveService::has_chunk_snapshot(populated));
    check(populated);
    const auto empty = root / "no-chunks";
    ASSERT_TRUE(Luminumbra::Test::PublishIndexedSave(empty, [] { return true; }));
    check(empty);
}

TEST_F(SyntheticSaveFixture, WritesCatalogValidWorld) {
    const auto root = NewRoot("catalog");
    SyntheticSaveSpec spec = Spec("catalog_world", 24);
    spec.preset_source = fs::path(LUMINUMBRA_SOURCE_ROOT) / "worlds/atlas/presets/default.json";
    const auto report = WriteSyntheticSave(spec, root);
    ASSERT_TRUE(report.ok) << report.error;
    EXPECT_EQ(report.chunks_written, 24u);
    EXPECT_GT(report.region_files, 0u);
    const auto metadata = nlohmann::json::parse(Read(report.save_dir / "world_info.json"));
    EXPECT_EQ(metadata.at("presetFormat"), Persistence::kSavedPresetFormat);
    EXPECT_EQ(metadata.at("presetIdentity"),
              Persistence::StableChecksum(
                  nlohmann::json::parse(Read(report.save_dir / "preset.json")).dump()));
    EXPECT_EQ(Read(report.save_dir / "preset.json"), Read(spec.preset_source));

    const auto inspected =
        Persistence::InspectSavedWorld(root, fs::path(LUMINUMBRA_SOURCE_ROOT), spec.world_id);
    EXPECT_EQ(inspected.error, "");
    EXPECT_TRUE(WorldSaveService::validate_save(report.save_dir));
    EXPECT_TRUE(fs::exists(WorldSaveService::world_manifest_path(report.save_dir)));

    for (const auto& entry : fs::recursive_directory_iterator(report.save_dir))
        EXPECT_NE(entry.path().filename(), "fixture.json") << entry.path();
    EXPECT_FALSE(fs::exists(root / "worlds/saves" / (spec.world_id + ".fixture.json")));
}

TEST_F(SyntheticSaveFixture, RepeatRunsAreByteIdentical) {
    for (const auto payload : {FixturePayload::Noise, FixturePayload::Flat}) {
        SyntheticSaveSpec spec = Spec("repeat", 24);
        spec.edit_count = 3;
        spec.payload = payload;
        const auto first_root = NewRoot("repeat_a");
        const auto second_root = NewRoot("repeat_b");
        const auto first = WriteSyntheticSave(spec, first_root);
        const auto second = WriteSyntheticSave(spec, second_root);
        ASSERT_TRUE(first.ok) << first.error;
        ASSERT_TRUE(second.ok) << second.error;
        const auto first_bytes = DiskBytes(first.save_dir);
        EXPECT_FALSE(first_bytes.empty());
        EXPECT_EQ(first_bytes, DiskBytes(second.save_dir))
            << "payload " << static_cast<int>(payload);
    }
}

TEST_F(SyntheticSaveFixture, SeedChangesBytes) {
    const auto noise_one_root = NewRoot("seed_noise_1");
    const auto noise_two_root = NewRoot("seed_noise_2");
    SyntheticSaveSpec noise_one = Spec("seeded", 8);
    SyntheticSaveSpec noise_two = Spec("seeded", 8);
    noise_one.seed = 1;
    noise_two.seed = 2;
    const auto a = WriteSyntheticSave(noise_one, noise_one_root);
    const auto b = WriteSyntheticSave(noise_two, noise_two_root);
    ASSERT_TRUE(a.ok) << a.error;
    ASSERT_TRUE(b.ok) << b.error;
    EXPECT_NE(RegionBytes(a.save_dir), RegionBytes(b.save_dir));

    const auto flat_one_root = NewRoot("seed_flat_1");
    const auto flat_two_root = NewRoot("seed_flat_2");
    SyntheticSaveSpec flat_one = Spec("seeded", 8);
    SyntheticSaveSpec flat_two = Spec("seeded", 8);
    flat_one.payload = FixturePayload::Flat;
    flat_two.payload = FixturePayload::Flat;
    flat_one.seed = 1;
    flat_two.seed = 2;
    const auto c = WriteSyntheticSave(flat_one, flat_one_root);
    const auto d = WriteSyntheticSave(flat_two, flat_two_root);
    ASSERT_TRUE(c.ok) << c.error;
    ASSERT_TRUE(d.ok) << d.error;
    EXPECT_EQ(RegionBytes(c.save_dir), RegionBytes(d.save_dir));
}

TEST_F(SyntheticSaveFixture, RefusesBadSpecAndExistingSave) {
    const auto bad_root = NewRoot("bad_spec");
    SyntheticSaveSpec zero_chunks = Spec("ok_id", 0);
    SyntheticSaveSpec too_many_edits = Spec("ok_id", 4);
    too_many_edits.edit_count = 5;
    SyntheticSaveSpec traversal = Spec("../x", 4);
    for (const auto& spec : {zero_chunks, too_many_edits, traversal}) {
        const auto report = WriteSyntheticSave(spec, bad_root);
        EXPECT_FALSE(report.ok);
        EXPECT_FALSE(report.error.empty());
    }

    const auto root = NewRoot("existing");
    const auto first = WriteSyntheticSave(Spec("twice", 8), root);
    ASSERT_TRUE(first.ok) << first.error;
    const auto before = DiskBytes(first.save_dir);
    SyntheticSaveSpec again = Spec("twice", 8);
    again.seed = 99;
    const auto second = WriteSyntheticSave(again, root);
    EXPECT_FALSE(second.ok);
    EXPECT_FALSE(second.error.empty());
    EXPECT_EQ(DiskBytes(first.save_dir), before);
}

TEST_F(SyntheticSaveFixture, RefusesMissingPresetSourceBeforeCreatingDirectories) {
    const auto root = NewRoot("missing_source");
    auto spec = Spec("missing_source", 1);
    spec.preset_source.clear();
    const auto report = WriteSyntheticSave(spec, root);
    EXPECT_FALSE(report.ok);
    EXPECT_NE(report.error.find("preset_source is required"), std::string::npos);
    EXPECT_FALSE(fs::exists(root));
}

TEST_F(SyntheticSaveFixture, RefusesPreExistingLeafWithoutChangingItsContents) {
    const auto root = NewRoot("pre_existing_leaf");
    const auto save_dir = root / "worlds/saves/owned_elsewhere";
    ASSERT_TRUE(fs::create_directories(save_dir / "nested"));
    {
        std::ofstream sentinel(save_dir / "nested/sentinel.txt");
        sentinel << "belongs to another writer";
        ASSERT_TRUE(sentinel.good());
    }
    const auto before = DiskBytes(root);
    SyntheticSaveSpec spec = Spec("owned_elsewhere", 1);
    spec.preset_source = root / "missing-preset.json";
    const auto report = WriteSyntheticSave(spec, root);
    EXPECT_FALSE(report.ok);
    EXPECT_NE(report.error.find("save already exists"), std::string::npos);
    EXPECT_EQ(DiskBytes(root), before);
}

TEST_F(SyntheticSaveFixture, LeafCreationErrorPreservesOtherWritersFiles) {
    const auto root = NewRoot("blocked_leaf");
    const auto save_dir = root / "worlds/saves/blocked";
    ASSERT_TRUE(fs::create_directories(save_dir.parent_path() / "other_world"));
    {
        std::ofstream blocker(save_dir);
        blocker << "existing file";
        ASSERT_TRUE(blocker.good());
        std::ofstream sentinel(save_dir.parent_path() / "other_world/sentinel.txt");
        sentinel << "existing save";
        ASSERT_TRUE(sentinel.good());
    }
    const auto before = DiskBytes(root);
    const auto report = WriteSyntheticSave(Spec("blocked", 1), root);
    EXPECT_FALSE(report.ok);
    EXPECT_FALSE(report.error.empty());
    EXPECT_EQ(DiskBytes(root), before);
}

TEST_F(SyntheticSaveFixture, RefusesChunkCountAboveLimitBeforeCreatingDirectories) {
    const auto root = NewRoot("over_limit");
    const auto report =
        WriteSyntheticSave(Spec("too_large", Persistence::kMaxSyntheticSaveChunks + 1), root);
    EXPECT_FALSE(report.ok);
    EXPECT_NE(report.error.find("chunk_count must be in [1, 65536]"), std::string::npos);
    EXPECT_FALSE(fs::exists(root));
}

TEST_F(SyntheticSaveFixture, InjectedWriteFailureRemovesOnlyTheCreatedSave) {
    const auto root = NewRoot("injected_cleanup");
    const auto other_dir = root / "worlds/saves/other_world";
    ASSERT_TRUE(fs::create_directories(other_dir));
    {
        std::ofstream sentinel(other_dir / "sentinel.txt");
        sentinel << "belongs to another writer";
        ASSERT_TRUE(sentinel.good());
    }
    const auto before = DiskBytes(root);
    WorldSaveService::set_interrupt_before_region_replace_for_testing(true);
    const auto failed = WriteSyntheticSave(Spec("interrupted", 1), root);
    WorldSaveService::set_interrupt_before_region_replace_for_testing(false);
    ASSERT_FALSE(failed.ok);
    EXPECT_NE(failed.error.find("interrupted"), std::string::npos);
    EXPECT_FALSE(fs::exists(failed.save_dir));
    EXPECT_EQ(DiskBytes(root), before);

    const auto retried = WriteSyntheticSave(Spec("interrupted", 1), root);
    EXPECT_TRUE(retried.ok) << retried.error;
}

TEST_F(SyntheticSaveFixture, FailedWriteRemovesPartialSaveAndAllowsRetry) {
    const auto root = NewRoot("cleanup");
    SyntheticSaveSpec bad_preset = Spec("retry_id", 8);
    bad_preset.preset_source = root / "does-not-exist.json";
    const auto failed = WriteSyntheticSave(bad_preset, root);
    ASSERT_FALSE(failed.ok);
    EXPECT_FALSE(fs::exists(failed.save_dir));

    const auto retried = WriteSyntheticSave(Spec("retry_id", 8), root);
    EXPECT_TRUE(retried.ok) << retried.error;
}

} // namespace

TEST_F(SyntheticSaveFixture, PresetAdmissionPrecedesEveryDestinationWrite) {
    const auto root = NewRoot("preset_admission");
    fs::create_directories(root);
    const auto source = root / "preset.json";
    auto spec = Spec("refused", 1);
    spec.preset_source = source;
    const auto depth = Persistence::SavedInputLimits::kJsonNestingDepth;
    for (const auto& bytes : {std::string("{"),
                              std::string(depth + 1, '[') + "0" + std::string(depth + 1, ']'),
                              std::string(Persistence::SavedInputLimits::kPresetBytes + 1, ' ')}) {
        ASSERT_TRUE(WorldSaveService::write_file_durably(source, bytes));
        const auto before = DiskBytes(root);
        const auto report = WriteSyntheticSave(spec, root);
        EXPECT_FALSE(report.ok);
        EXPECT_FALSE(report.error.empty());
        EXPECT_EQ(DiskBytes(root), before);
        EXPECT_FALSE(fs::exists(root / "worlds"));
    }
}
