// What a player meets on the ground of a generated world: habitat ground cover and arranged
// scenes (GroundDressing with the shipped data) and the notice of a new place (PlaceNotice).

#include "../support/GameSessionTestWorld.h"
#include "GroundDressing.h"
#include "app/PlaceNotice.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/GameSession.h"
#include "luminumbra_common/world/PlaceDiscovery.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using namespace Luminumbra;
using namespace Luminumbra::Client;
namespace fs = std::filesystem;

constexpr std::uint32_t kFirstShrub = 8; // rocks come first
constexpr float kFlat = 20.0f;

fs::path Data() {
    return fs::path(LUMINUMBRA_SOURCE_ROOT) / "data/common";
}

GroundDressing::Parts Parts() {
    GroundDressing::Parts parts;
    for (std::uint32_t i = 0; i < 8; ++i)
        parts["rock_" + std::to_string(i)] = {i, 0.3f};
    for (std::uint32_t i = 0; i < 6; ++i)
        parts["bush_" + std::to_string(i)] = {kFirstShrub + i, 0.12f};
    return parts;
}

World::BiomeTable Biomes() {
    auto table = World::BiomeTable::Load(Data() / "atlas_biomes.json");
    EXPECT_TRUE(table.ok());
    return table;
}

std::uint8_t BiomeId(const World::BiomeTable& table, const std::string& name) {
    const auto& all = table.biomes();
    const auto it = std::ranges::find_if(all, [&](const auto& b) { return b.name == name; });
    EXPECT_NE(it, all.end()) << name;
    return it == all.end() ? World::kNoBiome : it->id;
}

// Flat dry ground of one biome.
ScatterQueries Plain(std::uint8_t biome, float vegetation) {
    ScatterQueries q;
    q.terrain_height = [](float, float) {
        return kFlat;
    };
    q.water_level = [](float, float) {
        return 0.0f;
    };
    q.density_at = [](float, float y, float) {
        return y - kFlat;
    };
    q.vegetation_density = [vegetation](float, float) {
        return vegetation;
    };
    q.biome_id = [biome](float, float) {
        return biome;
    };
    return q;
}

bool Same(const std::vector<ScatterPlacement>& a, const std::vector<ScatterPlacement>& b) {
    return std::ranges::equal(a, b, [](const auto& x, const auto& y) {
        return x.part == y.part && x.position == y.position && x.scale == y.scale &&
               x.rotation == y.rotation;
    });
}

struct Count {
    std::size_t stones = 0;
    std::size_t shrubs = 0;
};

Count CountOver(const GroundDressing& dressing, const ScatterQueries& q) {
    Count count;
    for (int z = -2; z < 2; ++z) {
        for (int x = -2; x < 2; ++x) {
            for (const auto& p : dressing.cell(7, {ScatterLayer::Dressing, x, z}, q))
                ++(p.part < kFirstShrub ? count.stones : count.shrubs);
        }
    }
    return count;
}

TEST(GroundDressing, HabitatDecidesWhatLiesOnTheGround) {
    const auto biomes = Biomes();
    const auto dressing = GroundDressing::Load(Data(), biomes, Parts(), {});
    std::map<std::string, Count> counts;
    for (const auto& biome : biomes.biomes()) {
        counts[biome.name] = CountOver(dressing, Plain(biome.id, 0.8f));
        const auto& count = counts[biome.name];
        EXPECT_GT(count.stones + count.shrubs, 0u) << biome.name;
    }
    EXPECT_GT(counts["woodland"].shrubs, 2 * counts["alpine"].shrubs);
    EXPECT_GT(counts["woodland"].shrubs, 2 * counts["badlands"].shrubs);

    // Bare ground of the same biome grows less.
    const auto woodland = BiomeId(biomes, "woodland");
    EXPECT_LT(CountOver(dressing, Plain(woodland, 0.1f)).shrubs, counts["woodland"].shrubs / 2);
    // No biome, no habitat.
    const auto none = CountOver(dressing, Plain(World::kNoBiome, 0.8f));
    EXPECT_EQ(none.stones + none.shrubs, 0u);
    // Nothing lies under water.
    auto flooded = Plain(woodland, 0.8f);
    flooded.water_level = [](float, float) {
        return kFlat + 1.0f;
    };
    const auto wet = CountOver(dressing, flooded);
    EXPECT_EQ(wet.stones + wet.shrubs, 0u);

    // Wetland shrubs lie both on open mud and among stones, and the split spends the same
    // attempts as one rule did.
    const auto wetland = BiomeId(biomes, "wetland");
    const auto stones = [](const auto& placements) {
        std::vector<glm::vec3> found;
        for (const auto& p : placements) {
            if (p.part < kFirstShrub)
                found.push_back(p.position);
        }
        return found;
    };
    // Four attempts are free of stones and three need a stone within 10 m. So a shrub that has no
    // stone near it can only come from the four free attempts: no cell holds more than four of
    // them, where seven free attempts would put five or more in many cells. The three attempts
    // that need a stone must still place shrubs, or no cell holds more than four in all.
    std::size_t most_open = 0, most_all = 0;
    for (int z = -6; z < 6; ++z) {
        for (int x = -6; x < 6; ++x) {
            // A shrub is judged against stones of its own and the cells around it.
            std::vector<glm::vec3> stones_near;
            for (int dz = -1; dz <= 1; ++dz) {
                for (int dx = -1; dx <= 1; ++dx) {
                    const auto around = stones(dressing.cell(
                        7, {ScatterLayer::Dressing, x + dx, z + dz}, Plain(wetland, 0.8f)));
                    stones_near.insert(stones_near.end(), around.begin(), around.end());
                }
            }
            std::size_t open = 0, all = 0;
            for (const auto& p :
                 dressing.cell(7, {ScatterLayer::Dressing, x, z}, Plain(wetland, 0.8f))) {
                if (p.part < kFirstShrub)
                    continue;
                ++all;
                open += !std::ranges::any_of(stones_near, [&](const glm::vec3& stone) {
                    return glm::distance(glm::vec2(stone.x, stone.z),
                                         glm::vec2(p.position.x, p.position.z)) <= 10.0f;
                });
            }
            most_open = std::max(most_open, open);
            most_all = std::max(most_all, all);
        }
    }
    EXPECT_LE(most_open, 4u) << "shrubs far from every stone come from the four free attempts";
    EXPECT_GT(most_all, 4u) << "the attempts that need a stone place shrubs too";
    std::ifstream file(Data() / "ecotopes/ground.json");
    ASSERT_TRUE(file.good());
    unsigned attempts = 0, dependent = 0;
    for (const auto& ecotope : nlohmann::json::parse(file).at("ecotopes")) {
        if (ecotope.at("biome") != "wetland")
            continue;
        for (const auto& rule : ecotope.at("rules")) {
            if (rule.at("pool") != "low_shrubs")
                continue;
            attempts += rule.at("attempts").get<unsigned>();
            dependent += rule.at("requires").empty() ? 0 : rule.at("attempts").get<unsigned>();
        }
    }
    EXPECT_EQ(attempts, 7u);
    EXPECT_GT(dependent, 0u);
    EXPECT_LT(dependent, attempts);
}

TEST(GroundDressing, CellsArePureAndBounded) {
    const auto biomes = Biomes();
    const auto first = GroundDressing::Load(Data(), biomes, Parts(), {});
    const auto second = GroundDressing::Load(Data(), biomes, Parts(), {});
    const auto limit = static_cast<std::size_t>(ScatterRule(ScatterLayer::Dressing).max_per_cell);
    // Splitting a rule must not widen what a cell may hold or how far it is wanted.
    EXPECT_EQ(limit, 240u);
    EXPECT_FLOAT_EQ(ScatterRule(ScatterLayer::Dressing).reach_m, 160.0f);
    for (const auto& biome : biomes.biomes()) {
        auto q = Plain(biome.id, 1.0f);
        std::size_t reads = 0;
        q.biome_id = [&reads, id = biome.id](float, float) {
            ++reads;
            return id;
        };
        const ScatterCell cell{ScatterLayer::Dressing, -3, 5};
        const auto a = first.cell(99, cell, q);
        // Six by six ecotope cells, each four habitat squares.
        EXPECT_LE(reads, 144u) << biome.name;
        EXPECT_LE(a.size(), limit);
        EXPECT_TRUE(Same(a, second.cell(99, cell, q))) << biome.name;
        EXPECT_FALSE(Same(a, first.cell(100, cell, q))) << biome.name;
    }
    EXPECT_TRUE(first.cell(99, {ScatterLayer::Dressing, 2'000'000'000, 0}, Plain(0, 1.0f)).empty());
}

TEST(GroundDressing, ASceneIsArrangedAroundEveryPlace) {
    const auto biomes = Biomes();
    const IVec3 at{70, 20, -50};
    const auto dressing = GroundDressing::Load(
        Data(), biomes, Parts(), [&](int min_x, int min_z, int max_x, int max_z) {
            std::vector<world::DiscoveredPlace> places;
            if (at.x >= min_x && at.x < max_x && at.z >= min_z && at.z < max_z)
                places.push_back({"ruin", at, 0});
            return places;
        });
    const auto bare = GroundDressing::Load(Data(), biomes, Parts(), {});
    // Without a biome only the scene is left.
    const auto q = Plain(World::kNoBiome, 0.0f);
    const auto scene = dressing.cell(7, {ScatterLayer::Dressing, 0, -1}, q);
    EXPECT_GE(scene.size(), 5u);
    for (const auto& piece : scene) {
        EXPECT_NEAR(piece.position.x, static_cast<float>(at.x), 11.0f);
        EXPECT_NEAR(piece.position.z, static_cast<float>(at.z), 11.0f);
        EXPECT_NEAR(piece.position.y + piece.settle, kFlat, 0.01f);
    }
    EXPECT_TRUE(dressing.cell(7, {ScatterLayer::Dressing, 1, -1}, q).empty());
    EXPECT_TRUE(bare.cell(7, {ScatterLayer::Dressing, 0, -1}, q).empty());
}

TEST(GroundDressing, UnknownPartsAndMissingFilesAreRefused) {
    const auto biomes = Biomes();
    auto parts = Parts();
    parts.erase("rock_7");
    EXPECT_THROW(GroundDressing::Load(Data(), biomes, parts, {}), std::invalid_argument);
    EXPECT_THROW(GroundDressing::Load(Data() / "absent", biomes, Parts(), {}),
                 std::invalid_argument);
}

TEST(PlaceNotice, TextNamesEveryKindOnce) {
    using App::PlaceNoticeText;
    EXPECT_EQ(PlaceNoticeText({{"cairn", {}, 0}}), "You found a cairn.");
    EXPECT_EQ(PlaceNoticeText({{"old_gate", {}, 0}, {"ruin", {}, 0}}),
              "You found an old gate and a ruin.");
}

class PlacesInWorld : public ::testing::Test {
protected:
    void SetUp() override {
        m_jobs.startup(1);
    }
    void Create(world::GameSession& session) {
        session.SetRootPath(m_root.root_string());
        session.SetJobSystem(&m_jobs);
        ASSERT_TRUE(session.CreateWorld("Places", "4242", "default"));
        ASSERT_TRUE(session.GetWorldSystem()->biomes_enabled());
    }
    static GroundDressing Dressing(const Systems::SHIELD_WorldSystem& world) {
        return GroundDressing::Load(
            Data(), world.biome_table(), Parts(), [&world](int a, int b, int c, int d) {
                return world::PlacesInArea(world, a, b, c, d);
            });
    }

    TestSupport::HeadlessRoot m_root;
    JobSystem m_jobs;
};

TEST_F(PlacesInWorld, HostAndVisitorSeeTheSameDressedPlaces) {
    world::GameSession host;
    world::GameSession visitor;
    Create(host);
    Create(visitor);
    const auto& here = *host.GetWorldSystem();
    const auto& there = *visitor.GetWorldSystem();
    const auto places = world::PlacesInArea(here, -1024, -1024, 1024, 1024);
    ASSERT_FALSE(places.empty());
    EXPECT_EQ(places, world::PlacesInArea(there, -1024, -1024, 1024, 1024));

    const auto host_ground = Dressing(here);
    const auto visitor_ground = Dressing(there);
    const auto host_reads = ScatterWorldQueries(here);
    const auto visitor_reads = ScatterWorldQueries(there);
    std::size_t dressed = 0;
    const std::size_t looked_at = std::min<std::size_t>(places.size(), 8);
    for (std::size_t i = 0; i < looked_at; ++i) {
        const auto cell_of = [](int v) {
            return static_cast<std::int32_t>(
                std::floor(static_cast<float>(v) / World::kScatterCellSize));
        };
        const auto& at = places[i].position;
        const ScatterCell cell{ScatterLayer::Dressing, cell_of(at.x), cell_of(at.z)};
        const auto seed = static_cast<std::uint64_t>(here.get_seed());
        const auto ground = host_ground.cell(seed, cell, host_reads);
        EXPECT_TRUE(Same(ground, visitor_ground.cell(seed, cell, visitor_reads)));
        dressed += std::ranges::any_of(ground, [&](const auto& p) {
            return std::hypot(p.position.x - static_cast<float>(at.x),
                              p.position.z - static_cast<float>(at.z)) < 12.0f;
        });
    }
    EXPECT_GT(dressed, looked_at / 2);
}

TEST_F(PlacesInWorld, APlaceIsAnnouncedOnceAndNeverAgainAfterALoad) {
    world::GameSession session;
    Create(session);
    const auto& world = *session.GetWorldSystem();
    const auto places = world::PlacesInArea(world, -1024, -1024, 1024, 1024);
    ASSERT_FALSE(places.empty());
    const auto& at = places.front().position;
    const Vec3 beside{
        static_cast<float>(at.x) + 3.0f, static_cast<float>(at.y) + 1.0f, static_cast<float>(at.z)};

    App::PlaceNotice notice;
    notice.enter(session.GetDiscoveredPlaces());
    // Silent until the HUD is up, without losing the place.
    EXPECT_FALSE(notice.update(world, beside, App::PlaceNotice::kSettleSeconds));
    const auto text = notice.update(world, beside, 0.02);
    if (!text)
        FAIL() << "no notice";
    EXPECT_NE(text->find(places.front().kind), std::string::npos);
    EXPECT_FALSE(notice.update(world, beside, 0.02));

    // The session has the same place on its list, so the next load stays quiet.
    session.SetLocalPlayerSimulationPosition(beside, false);
    App::PlaceNotice later;
    later.enter(session.GetDiscoveredPlaces());
    EXPECT_FALSE(later.update(world, beside, App::PlaceNotice::kSettleSeconds));
    EXPECT_FALSE(later.update(world, beside, 0.02));
}

} // namespace
