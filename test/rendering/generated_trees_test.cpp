#include "luminumbra_client/rendering/GeneratedTrees.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <set>
#include <stdexcept>

namespace {
using namespace Luminumbra::Rendering;

template<class T>
bool SameBytes(const std::vector<T>& a, const std::vector<T>& b) {
    return a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size() * sizeof(T)) == 0;
}

const std::vector<Canopy>& Trees() {
    static const auto trees = GenerateTrees();
    return trees;
}

TEST(GeneratedTrees, EveryRunGrowsTheSameTrees) {
    const auto again = GenerateTrees();
    ASSERT_EQ(again.size(), Trees().size());
    for (std::size_t i = 0; i < again.size(); ++i) {
        EXPECT_EQ(again[i].part, Trees()[i].part);
        for (std::size_t level = 0; level < 3; ++level)
            for (std::size_t role = 0; role < 3; ++role) {
                const auto& a = again[i].meshes[level][role];
                const auto& b = Trees()[i].meshes[level][role];
                EXPECT_TRUE(SameBytes(a.vertices, b.vertices));
                EXPECT_TRUE(SameBytes(a.indices, b.indices));
                EXPECT_TRUE(SameBytes(a.wind, b.wind));
            }
    }
}

TEST(GeneratedTrees, WholeSetFitsTheForestDrawBudget) {
    std::vector<std::shared_ptr<const Canopy>> forest;
    std::size_t draws = 0;
    for (const auto& tree : Trees()) {
        forest.push_back(std::make_shared<const Canopy>(tree));
        draws += tree.draws();
    }
    EXPECT_GT(draws, Trees().size()); // near meshes as well as far pictures
    EXPECT_NO_THROW(Canopy::CheckForest(forest));
}

TEST(GeneratedTrees, ForestHasSeveralDistinctShapes) {
    ASSERT_GE(Trees().size(), 3u);
    std::set<std::string> parts;
    std::vector<float> slenderness;
    for (const auto& tree : Trees()) {
        parts.insert(tree.part);
        float top = 0, reach = 0;
        for (const auto& v : tree.meshes[0][2].vertices) {
            top = std::max(top, v.pos.y);
            reach = std::max(reach, std::hypot(v.pos.x, v.pos.z));
        }
        EXPECT_GT(top, 5.f);
        EXPECT_LT(top, 10.f);
        slenderness.push_back(top / reach);
        EXPECT_FLOAT_EQ(tree.impostorRange, Trees().front().impostorRange);
    }
    EXPECT_EQ(parts.size(), Trees().size());
    std::sort(slenderness.begin(), slenderness.end());
    for (std::size_t i = 1; i < slenderness.size(); ++i)
        EXPECT_GT(slenderness[i], slenderness[i - 1] * 1.1f) << "two trees share one silhouette";
}

TEST(GeneratedTrees, MeshesAreRootedClosedAndFinite) {
    for (const auto& tree : Trees()) {
        SCOPED_TRACE(tree.part);
        for (const auto& level : tree.meshes) {
            float low = 1e9f;
            for (const auto& v : level[0].vertices)
                low = std::min(low, v.pos.y);
            EXPECT_NEAR(low, 0, 1e-4f) << "the trunk must meet the ground";
            for (std::size_t role = 0; role < 3; ++role) {
                const auto& mesh = level[role];
                ASSERT_FALSE(mesh.indices.empty());
                ASSERT_EQ(mesh.indices.size() % 3, 0u);
                ASSERT_EQ(mesh.wind.size(), mesh.vertices.size());
                for (const auto& v : mesh.vertices) {
                    ASSERT_TRUE(std::isfinite(v.pos.x + v.pos.y + v.pos.z));
                    ASSERT_NEAR(glm::length(v.norm), 1, 1e-3f);
                    ASSERT_LE(glm::distance(v.pos, tree.center), tree.radius);
                }
                for (std::size_t i = 0; i < mesh.indices.size(); i += 3) {
                    ASSERT_LT(std::max({mesh.indices[i], mesh.indices[i + 1], mesh.indices[i + 2]}),
                              mesh.vertices.size());
                    const auto& a = mesh.vertices[mesh.indices[i]];
                    const auto& b = mesh.vertices[mesh.indices[i + 1]];
                    const auto& c = mesh.vertices[mesh.indices[i + 2]];
                    const auto face = glm::cross(b.pos - a.pos, c.pos - a.pos);
                    ASSERT_GT(glm::dot(face, face), 0) << "degenerate triangle";
                    // Bark is culled from behind, so its winding must agree with its normals.
                    if (role < 2) {
                        ASSERT_GT(glm::dot(face, a.norm + b.norm + c.norm), 0) << "inside out";
                    }
                }
            }
        }
    }
}

TEST(GeneratedTrees, LevelsKeepTheLeavesAndSwitchWithinTheLimits) {
    for (const auto& tree : Trees()) {
        SCOPED_TRACE(tree.part);
        EXPECT_NO_THROW(tree.CheckLevels());
        EXPECT_LE(tree.triangles[0], 12000u);
        EXPECT_LE(tree.triangles[1], 6000u);
        EXPECT_LE(tree.triangles[2], 2000u);
        EXPECT_GT(tree.triangles[0], tree.triangles[2]);
        for (std::size_t level = 1; level < 3; ++level)
            EXPECT_TRUE(SameBytes(tree.meshes[level][2].vertices, tree.meshes[0][2].vertices));
        // Each switch, seen from the distance where it happens, stays inside two pixels.
        EXPECT_EQ(tree.select(tree.lod.lod3Distance + 1, 1, true), 3);
        EXPECT_EQ(tree.select(tree.lod.lod3Distance + 1, 1, false), 2);
        EXPECT_EQ(tree.select(1, 1, true), 0);
    }
}

TEST(GeneratedTrees, WindBendsTheCrownAndLeavesTheRootStill) {
    for (const auto& tree : Trees()) {
        SCOPED_TRACE(tree.part);
        const auto& trunk = tree.meshes[0][0];
        std::uint8_t top = 0;
        for (std::size_t i = 0; i < trunk.vertices.size(); ++i) {
            if (trunk.vertices[i].pos.y < 1e-3f) {
                EXPECT_EQ(trunk.wind[i][0] + trunk.wind[i][1] + trunk.wind[i][2], 0);
            }
            top = std::max(top, trunk.wind[i][0]);
        }
        EXPECT_GT(top, 60);
        std::set<int> phases;
        bool flutter = false;
        for (const auto& w : tree.meshes[0][2].wind) {
            phases.insert(w[3]);
            flutter |= w[2] > 0;
        }
        EXPECT_TRUE(flutter);
        EXPECT_GT(phases.size(), 8u) << "boughs must not all sway together";
        EXPECT_GT(tree.windBound, 0);
        EXPECT_LT(tree.windBound, .1f);
    }
}

TEST(GeneratedTrees, MakesNoKitSound) {
    for (const auto& tree : Trees())
        EXPECT_EQ(tree.source(42, {}, 10, true).sound, nullptr);
}

TEST(GeneratedTrees, OwnViewsAreTheReferenceForCoarserLevels) {
    const auto& tree = Trees().front();
    EXPECT_TRUE(tree.reference.empty());
    const auto width = static_cast<std::size_t>(tree.grid.gridResolution) *
                       static_cast<std::size_t>(tree.grid.tileResolution);
    std::vector<std::uint8_t> rgba(width * width * 4), alpha(width * width);
    const auto tile = static_cast<std::size_t>(tree.grid.tileResolution);
    for (std::size_t y = 0; y < width; ++y)
        for (std::size_t x = 0; x < width; ++x)
            if (x % tile > tile / 4 && x % tile < tile * 3 / 4 && y % tile > tile / 4 &&
                y % tile < tile * 3 / 4)
                alpha[y * width + x] = rgba[(y * width + x) * 4 + 3] = 255;
    EXPECT_DOUBLE_EQ(tree.CheckViews(rgba, 1, alpha), 1.);
    // One lost view is enough to refuse the level.
    for (std::size_t y = 0; y < tile; ++y)
        for (std::size_t x = 0; x < tile; ++x)
            rgba[(y * width + x) * 4 + 3] = 0;
    EXPECT_THROW((void)tree.CheckViews(rgba, 1, alpha), std::invalid_argument);
}

TEST(GeneratedTreeTextures, AreCompleteRepeatableAndDistinct) {
    std::size_t bytes = 0;
    for (int mip = 0, size = GeneratedTreeTexture::side; mip < GeneratedTreeTexture::mips; ++mip) {
        bytes += static_cast<std::size_t>(size) * static_cast<std::size_t>(size) * 4;
        size = std::max(1, size / 2);
    }
    std::vector<std::vector<std::uint8_t>> seen;
    for (const auto* name : {"trunk_bark", "branch_bark", "leaf_spray"}) {
        SCOPED_TRACE(name);
        const auto texture = GenerateTreeTexture(name);
        const auto again = GenerateTreeTexture(name);
        for (const auto* chain : {&texture.albedo, &texture.normal, &texture.surface})
            ASSERT_EQ(chain->size(), bytes);
        EXPECT_EQ(texture.albedo, again.albedo);
        EXPECT_EQ(texture.normal, again.normal);
        EXPECT_EQ(texture.surface, again.surface);
        for (const auto& other : seen)
            EXPECT_NE(texture.albedo, other);
        seen.push_back(texture.albedo);
        for (std::size_t i = 0; i < bytes; i += 4) {
            ASSERT_GT(texture.normal[i + 2], 127) << "normals face out of the surface";
            ASSERT_EQ(texture.surface[i + 2], 0) << "bark and leaves are not metal";
        }
    }
    EXPECT_THROW(GenerateTreeTexture("tree_trunk"), std::invalid_argument);
}

// test/fixtures/world_content/world_kit.py maps its solid crowns to this patch (LEAF), and
// startup refuses a kit tree whose leaves have holes that its reference views lack.
TEST(GeneratedTreeTextures, KitFixtureLeafPatchHasNoHoles) {
    const auto leaf = GenerateTreeTexture("leaf_spray");
    constexpr double side = GeneratedTreeTexture::side;
    // One texel more on each side, for bilinear filtering.
    for (int y = static_cast<int>(.04 * side) - 1; y <= static_cast<int>(.06 * side) + 1; ++y) {
        for (int x = static_cast<int>(.495 * side) - 1; x <= static_cast<int>(.505 * side) + 1; ++x)
            EXPECT_EQ(
                leaf.albedo[static_cast<std::size_t>((y * GeneratedTreeTexture::side + x) * 4 + 3)],
                255)
                << x << ", " << y;
    }
}

TEST(GeneratedTreeTextures, LeafCutoutKeepsItsCoverageInTheMips) {
    const auto coverage = [](const GeneratedTreeTexture& texture, int level) {
        std::size_t offset = 0;
        int size = GeneratedTreeTexture::side;
        for (int mip = 0; mip < level; ++mip, size /= 2)
            offset += static_cast<std::size_t>(size) * static_cast<std::size_t>(size) * 4;
        const auto count = static_cast<std::size_t>(size) * static_cast<std::size_t>(size);
        std::size_t solid = 0;
        for (std::size_t i = 0; i < count; ++i)
            solid += texture.albedo[offset + i * 4 + 3] >= 128;
        return static_cast<double>(solid) / static_cast<double>(count);
    };
    const auto leaf = GenerateTreeTexture("leaf_spray");
    const double full = coverage(leaf, 0);
    EXPECT_GT(full, .15);
    EXPECT_LT(full, .85);
    for (int level = 1; level <= 5; ++level)
        EXPECT_NEAR(coverage(leaf, level), full, .05) << level;
    EXPECT_DOUBLE_EQ(coverage(GenerateTreeTexture("trunk_bark"), 0), 1.);
}
} // namespace
