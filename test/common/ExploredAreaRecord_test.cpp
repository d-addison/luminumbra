#include "../support/GameSessionTestWorld.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/persistence/ExploredAreaPersistence.h"
#include "luminumbra_common/persistence/SaveTransaction.h"
#include "luminumbra_common/persistence/WorldSaveService.h"
#include "luminumbra_common/world/GameSession.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace {

namespace fs = std::filesystem;
namespace P = Luminumbra::Persistence;
using Luminumbra::JobSystem;
using Luminumbra::Vec3;
using Luminumbra::TestSupport::HeadlessRoot;
using Luminumbra::TestSupport::ReadClockTestFile;
using Luminumbra::world::ChunkColumn;
using Luminumbra::world::ExploredAreaRecord;
using Luminumbra::world::GameSession;

constexpr std::int32_t kRadius = ExploredAreaRecord::kVisitRadiusColumns;
constexpr std::uint32_t kCurrent = P::WorldSaveService::kTerrainGenerationRevision;

bool InDisc(ChunkColumn column, ChunkColumn center) {
    const auto dx = column.x - center.x;
    const auto dz = column.z - center.z;
    return dx * dx + dz * dz <= kRadius * kRadius;
}

Vec3 Middle(ChunkColumn column) {
    return {column.x * 16.0f + 8.0f, 40.0f, column.z * 16.0f + 8.0f};
}

// Two generators that disagree everywhere, standing in for two releases.
std::int64_t Height(std::uint32_t revision, ChunkColumn column) {
    return 1000 * static_cast<std::int64_t>(revision) + 7 * column.x - 3 * column.z;
}

// Recomputes the trailing checksum so a test reaches the check behind it.
std::string Reseal(std::string bytes) {
    std::uint64_t hash = 14695981039346656037ull;
    for (std::size_t i = 0; i + 8 < bytes.size(); ++i) {
        hash ^= static_cast<std::uint8_t>(bytes[i]);
        hash *= 1099511628211ull;
    }
    for (unsigned i = 0; i < 8; ++i)
        bytes[bytes.size() - 8 + i] = static_cast<char>((hash >> (8 * i)) & 0xff);
    return bytes;
}

TEST(ExploredAreaRecordTest, FirstVisitStampsTheDiscAndIsNeverRestamped) {
    ExploredAreaRecord record;
    EXPECT_TRUE(record.empty());
    // Straddles four regions around the origin.
    const ChunkColumn center{-1, 0};
    record.visit(Middle(center), 1);
    for (std::int32_t z = -20; z <= 20; ++z) {
        for (std::int32_t x = -20; x <= 20; ++x) {
            const ChunkColumn at{x, z};
            EXPECT_EQ(record.revision_at(at).has_value(), InDisc(at, center)) << x << ',' << z;
        }
    }
    record.visit(Middle(center), 2);
    EXPECT_EQ(record.revision_at(center), 1u);
    EXPECT_FALSE(record.mark(center, 2));
    EXPECT_FALSE(record.mark({500, 500}, 0));

    const auto before = P::SerializeExploredAreas(record);
    record.visit({std::numeric_limits<float>::quiet_NaN(), 0.0f, 0.0f}, 1);
    record.visit({std::numeric_limits<float>::infinity(), 0.0f, 0.0f}, 1);
    EXPECT_EQ(P::SerializeExploredAreas(record), before);
}

// An update must keep visited land exactly as it was and use the new generator only beyond it.
TEST(ExploredAreaRecordTest, OldLandKeepsItsGeneratorUpToTheBorderAcrossAnUpdate) {
    const ChunkColumn old_center{-3, 30};
    const ChunkColumn new_center{12, 30};
    ExploredAreaRecord before_update;
    before_update.visit(Middle(old_center), 1);
    std::map<ChunkColumn, std::int64_t> old_land;
    for (std::int32_t z = 0; z < 60; ++z)
        for (std::int32_t x = -40; x < 40; ++x)
            if (InDisc({x, z}, old_center))
                old_land[{x, z}] = Height(before_update.generator_for({x, z}, 1), {x, z});

    // Save with release 1, open with release 2, then walk across the border.
    ExploredAreaRecord record;
    std::string error;
    ASSERT_TRUE(P::DecodeExploredAreas(P::SerializeExploredAreas(before_update), 2, record, error))
        << error;
    record.visit(Middle(new_center), 2);
    const auto saved_again = P::SerializeExploredAreas(record);
    ASSERT_TRUE(P::DecodeExploredAreas(saved_again, 2, record, error)) << error;
    EXPECT_EQ(P::SerializeExploredAreas(record), saved_again);

    std::set<std::pair<ChunkColumn, ChunkColumn>> expected_seams;
    for (std::int32_t z = 0; z < 60; ++z) {
        for (std::int32_t x = -40; x < 40; ++x) {
            const ChunkColumn at{x, z};
            const bool old = InDisc(at, old_center);
            const auto revision = record.generator_for(at, 2);
            EXPECT_EQ(revision, old ? 1u : 2u) << x << ',' << z;
            EXPECT_EQ(Height(revision, at), old ? old_land.at(at) : Height(2, at));
            if (!old)
                continue;
            for (const ChunkColumn next :
                 {ChunkColumn{x - 1, z}, {x + 1, z}, {x, z - 1}, {x, z + 1}}) {
                if (!InDisc(next, old_center))
                    expected_seams.insert(std::minmax(at, next));
            }
        }
    }
    std::set<std::pair<ChunkColumn, ChunkColumn>> seams;
    for (const auto& seam : record.seams(2)) {
        EXPECT_NE(seam.explored_revision, seam.neighbour_revision);
        EXPECT_EQ(record.generator_for(seam.explored, 2), seam.explored_revision);
        EXPECT_EQ(record.generator_for(seam.neighbour, 2), seam.neighbour_revision);
        EXPECT_TRUE(seams.insert(std::minmax(seam.explored, seam.neighbour)).second);
    }
    EXPECT_EQ(seams, expected_seams);
    EXPECT_TRUE(before_update.seams(1).empty());
}

TEST(ExploredAreaRecordTest, DecodeRefusesDamagedAndUnknownRecords) {
    ExploredAreaRecord source;
    source.mark({-1, -1}, 1);
    source.mark({4, 4}, 1);
    const auto good = P::SerializeExploredAreas(source);
    ASSERT_EQ(good.size(), P::kExploredAreaHeaderBytes + 2 * P::kExploredAreaRecordBytes + 8);

    ExploredAreaRecord out;
    out.mark({9, 9}, 1);
    const auto kept = P::SerializeExploredAreas(out);
    std::string error;
    const auto refused = [&](const std::string& bytes, std::uint32_t newest = 1) {
        return !P::DecodeExploredAreas(bytes, newest, out, error) && !error.empty() &&
               P::SerializeExploredAreas(out) == kept;
    };
    for (std::size_t i = 0; i < good.size(); ++i) {
        auto flipped = good;
        flipped[i] = static_cast<char>(flipped[i] ^ 1);
        EXPECT_TRUE(refused(flipped)) << "byte " << i;
        EXPECT_TRUE(refused(good.substr(0, i))) << "length " << i;
    }
    EXPECT_TRUE(refused(good + '\0'));
    EXPECT_TRUE(refused(good, 0));

    constexpr auto first = P::kExploredAreaHeaderBytes;
    constexpr auto second = first + P::kExploredAreaRecordBytes;
    auto swapped = good;
    std::swap_ranges(swapped.begin() + first, swapped.begin() + second, swapped.begin() + second);
    EXPECT_TRUE(refused(Reseal(swapped)));
    auto blank = good;
    std::fill(blank.begin() + first + 12, blank.begin() + second, '\0');
    EXPECT_TRUE(refused(Reseal(blank)));
    // The same column claimed by two generators.
    auto overlapping = good;
    std::copy(
        overlapping.begin() + first, overlapping.begin() + second, overlapping.begin() + second);
    overlapping[second + 8] = 2;
    EXPECT_TRUE(refused(Reseal(overlapping), 2));

    // A dropped visit stays visible after a reload.
    source.restore_incomplete(true);
    ASSERT_TRUE(P::DecodeExploredAreas(P::SerializeExploredAreas(source), 1, out, error)) << error;
    EXPECT_TRUE(out.incomplete());
}

class ExploredAreaSessionTest : public ::testing::TestWithParam<bool> {
protected:
    void SetUp() override {
        m_jobs.startup(1);
    }
    void Configure(GameSession& session) {
        session.SetRootPath(m_root.root_string());
        session.SetJobSystem(&m_jobs);
        session.SetActiveRegionsEnabled(GetParam());
        session.SetAetherStateEnabled(false);
        session.SetWeatherRainEnabled(false);
        if (GetParam())
            session.SetRegionSchedulerConfig(
                {.work_limit = 0, .hold_ticks = 8, .reduced_shift = 4});
    }
    static std::string Hash(GameSession& session) {
        const auto result = session.CaptureAuthorityHashes({}, P::AuthorityCaptureParts::Composite);
        return result.capture ? result.capture->composite : std::string{};
    }

    HeadlessRoot m_root;
    JobSystem m_jobs;
};

TEST_P(ExploredAreaSessionTest, PlayersExploreLandAndSavesKeepIt) {
    ASSERT_TRUE(P::member_path_allowed(P::kExploredAreaPath));
    GameSession session;
    Configure(session);
    ASSERT_TRUE(session.CreateWorld("Explored", "4242", "default"));
    EXPECT_TRUE(session.GetExploredAreas().empty());
    const auto unvisited = m_root.path() / "unvisited";
    ASSERT_TRUE(session.SaveWorldStateTo(unvisited, nullptr, true));
    EXPECT_FALSE(fs::exists(unvisited / P::kExploredAreaPath));

    // Flying keeps the walking anchor still, but the land has been seen.
    const auto hash = Hash(session);
    ASSERT_FALSE(hash.empty());
    session.SetLocalPlayerSimulationPosition(Middle({100, -100}), false);
    EXPECT_EQ(session.GetExploredAreas().revision_at({100, -100}), kCurrent);
    EXPECT_EQ(Hash(session), hash);
    session.SetReplicatedSimulationAnchors({Middle({-70, 5})});
    EXPECT_EQ(session.GetExploredAreas().revision_at({-70, 5}), kCurrent);
    EXPECT_FALSE(session.GetExploredAreas().revision_at({-70, 40}));
    const auto expected = P::SerializeExploredAreas(session.GetExploredAreas());

    const auto save = m_root.path() / "visited";
    ASSERT_TRUE(session.SaveWorldStateTo(save, nullptr, true));
    EXPECT_EQ(ReadClockTestFile(save / P::kExploredAreaPath), expected);
    EXPECT_TRUE(P::WorldSaveService::validate_save(save));

    GameSession reopened;
    Configure(reopened);
    ASSERT_TRUE(reopened.CreateWorld("Explored", "4242", "default"));
    ASSERT_TRUE(reopened.LoadWorldStateFrom(save));
    EXPECT_EQ(P::SerializeExploredAreas(reopened.GetExploredAreas()), expected);

    // A save without the member has unknown history. Writing it over a visited save must not
    // leave the other world's history behind.
    ASSERT_TRUE(reopened.LoadWorldStateFrom(unvisited));
    EXPECT_TRUE(reopened.GetExploredAreas().empty());
    ASSERT_TRUE(reopened.SaveWorldStateTo(save, nullptr, true));
    EXPECT_FALSE(fs::exists(save / P::kExploredAreaPath));
}

// What a later release with a second generator does: open an older save and ask the session which
// generator makes each column. The second generator is fake; only the lookup is real.
TEST_P(ExploredAreaSessionTest, SecondGeneratorLeavesVisitedLandUnchanged) {
    constexpr std::uint32_t kNext = kCurrent + 1;
    const auto generate = [](std::uint32_t revision, ChunkColumn column) {
        return static_cast<int>(revision) * 1000 + column.x * 7 + column.z;
    };
    const ChunkColumn home{-5, 8};
    const auto save = m_root.path() / "older";
    {
        GameSession older;
        Configure(older);
        ASSERT_TRUE(older.CreateWorld("Older", "4242", "default"));
        older.SetLocalPlayerSimulationPosition(Middle(home), false);
        ASSERT_TRUE(older.SaveWorldStateTo(save, nullptr, true));
    }
    GameSession session;
    Configure(session);
    ASSERT_TRUE(session.CreateWorld("Older", "4242", "default"));
    ASSERT_TRUE(session.LoadWorldStateFrom(save));

    const auto expect_land = [&] {
        for (int z = home.z - kRadius - 2; z <= home.z + kRadius + 2; ++z) {
            for (int x = home.x - kRadius - 2; x <= home.x + kRadius + 2; ++x) {
                const ChunkColumn column{x, z};
                SCOPED_TRACE(::testing::Message() << x << ", " << z);
                const auto made_by = InDisc(column, home) ? kCurrent : kNext;
                EXPECT_EQ(session.TerrainGeneratorFor(column, kNext), made_by);
                EXPECT_EQ(generate(session.TerrainGeneratorFor(column, kNext), column),
                          generate(made_by, column));
            }
        }
    };
    expect_land();
    // Asking must not stamp anything.
    expect_land();
    EXPECT_EQ(session.TerrainGeneratorFor({4000, 4000}, kNext), kNext);
}

TEST_P(ExploredAreaSessionTest, DamagedHistoryRefusesTheLoad) {
    GameSession session;
    Configure(session);
    ASSERT_TRUE(session.CreateWorld("Damaged", "4242", "default"));
    session.SetLocalPlayerSimulationPosition(Middle({3, 3}), false);
    const auto save = m_root.path() / "damaged";
    ASSERT_TRUE(session.SaveWorldStateTo(save, nullptr, true));
    auto bytes = ReadClockTestFile(save / P::kExploredAreaPath);
    ASSERT_FALSE(bytes.empty());
    bytes[bytes.size() / 2] = static_cast<char>(bytes[bytes.size() / 2] ^ 0x10);
    std::ofstream(save / P::kExploredAreaPath, std::ios::binary | std::ios::trunc) << bytes;
    EXPECT_FALSE(P::WorldSaveService::validate_save(save));
    EXPECT_FALSE(session.LoadWorldStateFrom(save));
}

INSTANTIATE_TEST_SUITE_P(Regions, ExploredAreaSessionTest, ::testing::Bool());

} // namespace
