#include "luminumbra_client/app/BushFoliage.h"
#include "luminumbra_client/rendering/GeneratedTrees.h"
#include "luminumbra_client/rendering/passes/GBufferPass.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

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

struct Look {
    double area = 0;  // covered pixels
    double edge = 0;  // outline pixels
    double light = 0; // mean brightness of the covered pixels, linear
    double flat = 0;  // share of the area in the largest patch of one shade
    std::vector<glm::vec3> image;
    std::vector<int> card; // the only card that covers a pixel, or one of the marks below
};
constexpr int kNoCard = -1, kManyCards = -2;

// The card of each triangle: triangles that share a corner are one card.
std::vector<int> CardsOf(const MeshPayload& mesh) {
    std::vector<int> first(mesh.vertices.size());
    for (std::size_t i = 0; i < first.size(); ++i)
        first[i] = static_cast<int>(i);
    const auto root = [&](std::uint32_t at) {
        auto i = static_cast<std::size_t>(at);
        while (first[i] != static_cast<int>(i))
            i = static_cast<std::size_t>(first[i]);
        return static_cast<int>(i);
    };
    for (std::size_t i = 0; i < mesh.indices.size(); i += 3)
        for (std::size_t k = 1; k < 3; ++k)
            first[static_cast<std::size_t>(root(mesh.indices[i + k]))] = root(mesh.indices[i]);
    std::vector<int> cards;
    for (std::size_t i = 0; i < mesh.indices.size(); i += 3)
        cards.push_back(root(mesh.indices[i]));
    return cards;
}

constexpr int kLookSide = 200;

// A small software view of a mesh with the leaf texture, lit by one sun and the sky.
Look View(const MeshPayload& mesh,
          const GeneratedTreeTexture& leaves,
          const glm::vec3& sun,
          float turn,
          float above = .24f) {
    constexpr float scale = 100; // pixels per metre
    const glm::vec3 toward(std::sin(turn) * .97f, above, std::cos(turn) * .97f);
    const glm::vec3 right = glm::normalize(glm::cross(glm::vec3(0, 1, 0), toward));
    const glm::vec3 up = glm::cross(toward, right);
    Look look;
    look.image.assign(kLookSide * kLookSide, glm::vec3(-1));
    look.card.assign(look.image.size(), kNoCard);
    const auto cards = CardsOf(mesh);
    std::vector<float> depth(look.image.size(), -1e9f);
    const auto screen = [&](const glm::vec3& p) {
        return glm::vec2(glm::dot(p, right), glm::dot(p, up)) * scale +
               glm::vec2(kLookSide * .5f, kLookSide * .3f);
    };
    for (std::size_t i = 0; i + 2 < mesh.indices.size(); i += 3) {
        const std::array v{&mesh.vertices[mesh.indices[i]],
                           &mesh.vertices[mesh.indices[i + 1]],
                           &mesh.vertices[mesh.indices[i + 2]]};
        const glm::vec2 a = screen(v[0]->pos), b = screen(v[1]->pos), c = screen(v[2]->pos);
        const float twice = (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
        if (std::abs(twice) < 1e-4f)
            continue;
        const auto lo = glm::max(glm::floor(glm::min(a, glm::min(b, c))), glm::vec2(0));
        const auto hi = glm::min(glm::ceil(glm::max(a, glm::max(b, c))), glm::vec2(kLookSide - 1));
        for (int y = static_cast<int>(lo.y); y <= static_cast<int>(hi.y); ++y)
            for (int x = static_cast<int>(lo.x); x <= static_cast<int>(hi.x); ++x) {
                const glm::vec2 p(static_cast<float>(x) + .5f, static_cast<float>(y) + .5f);
                const float wb = ((p.x - a.x) * (c.y - a.y) - (p.y - a.y) * (c.x - a.x)) / twice;
                const float wc = ((b.x - a.x) * (p.y - a.y) - (b.y - a.y) * (p.x - a.x)) / twice;
                const float wa = 1 - wb - wc;
                if (wa < 0 || wb < 0 || wc < 0)
                    continue;
                const auto at = static_cast<std::size_t>(y * kLookSide + x);
                const auto world = v[0]->pos * wa + v[1]->pos * wb + v[2]->pos * wc;
                const float near = glm::dot(world, toward);
                const auto uv = v[0]->uv * wa + v[1]->uv * wb + v[2]->uv * wc;
                const auto texel = [](float t) {
                    return std::clamp(static_cast<int>(t * GeneratedTreeTexture::side),
                                      0,
                                      GeneratedTreeTexture::side - 1);
                };
                const auto* rgba =
                    &leaves.albedo[static_cast<std::size_t>(
                                       texel(uv.y) * GeneratedTreeTexture::side + texel(uv.x)) *
                                   4];
                if (rgba[3] < 128)
                    continue;
                auto& card = look.card[at];
                card = card == kNoCard || card == cards[i / 3] ? cards[i / 3] : kManyCards;
                if (near <= depth[at])
                    continue;
                depth[at] = near;
                // Both sides show the same normal: share_leaf_texture() keeps it unturned.
                const auto normal =
                    glm::normalize(v[0]->norm * wa + v[1]->norm * wb + v[2]->norm * wc);
                const float shade =
                    .8f * std::max(0.f, glm::dot(normal, sun)) + .2f * (.5f + .5f * normal.y);
                glm::vec3 color;
                for (int k = 0; k < 3; ++k)
                    color[k] = std::pow(rgba[k] / 255.f, 2.2f) * shade;
                look.image[at] = color;
            }
    }

    const auto covered = [&](int x, int y) {
        return x >= 0 && y >= 0 && x < kLookSide && y < kLookSide &&
               look.image[static_cast<std::size_t>(y * kLookSide + x)].x >= 0;
    };
    std::vector<char> seen(look.image.size(), 0);
    std::size_t largest = 0;
    for (int y = 0; y < kLookSide; ++y)
        for (int x = 0; x < kLookSide; ++x) {
            if (!covered(x, y))
                continue;
            const auto at = static_cast<std::size_t>(y * kLookSide + x);
            ++look.area;
            look.light += look.image[at].y;
            look.edge += !covered(x - 1, y) || !covered(x + 1, y) || !covered(x, y - 1) ||
                         !covered(x, y + 1);
            if (seen[at])
                continue;
            seen[at] = 1;
            std::vector<glm::ivec2> open{{x, y}};
            std::size_t patch = 0;
            while (!open.empty()) {
                const auto q = open.back();
                open.pop_back();
                ++patch;
                const float shade = look.image[static_cast<std::size_t>(q.y * kLookSide + q.x)].y;
                for (const auto step : {glm::ivec2(1, 0), {-1, 0}, {0, 1}, {0, -1}}) {
                    const auto n = q + step;
                    if (!covered(n.x, n.y))
                        continue;
                    const auto to = static_cast<std::size_t>(n.y * kLookSide + n.x);
                    if (seen[to] || std::abs(look.image[to].y - shade) > .004f * shade)
                        continue;
                    seen[to] = 1;
                    open.push_back(n);
                }
            }
            largest = std::max(largest, patch);
        }
    if (look.area > 0) {
        look.light /= look.area;
        look.flat = static_cast<double>(largest) / look.area;
    }
    return look;
}

using Bush = std::array<MeshPayload, kBushMeshLevels>;

const std::vector<Bush>& Bushes() {
    static const auto bushes = [] {
        std::vector<Bush> all;
        for (int p = 0; p < Luminumbra::Client::App::kBushPaletteSize; ++p) {
            const auto shape = Luminumbra::Client::App::BuildBushShape(p);
            all.push_back(GenerateBush(shape.lobes, shape.lo, shape.hi, static_cast<unsigned>(p)));
        }
        return all;
    }();
    return bushes;
}

const std::array kSuns{glm::normalize(glm::vec3(.2f, 1, .15f)),     // noon
                       glm::normalize(glm::vec3(-.95f, .3f, .1f))}; // dusk

// Triangles for a bush within 20 m, 50 m, 150 m and beyond.
constexpr std::array<std::size_t, 4> kBushTriangles{1600, 400, 120, 36};

TEST(GeneratedBushes, ShadowMeshIsTheCompleteThirdLevelWithinBudget) {
    ASSERT_EQ(GBufferPass::kBushCasterLevel, 2);
    ASSERT_FALSE(Bushes().empty());
    for (const auto& bush : Bushes()) {
        const auto& mesh = bush.at(GBufferPass::kBushCasterLevel);
        ASSERT_FALSE(mesh.vertices.empty());
        ASSERT_GT(mesh.indices.size(), bush.back().indices.size());
        EXPECT_EQ(mesh.indices.size() % 3, 0u);
        EXPECT_LE(mesh.indices.size() / 3, GBufferPass::kBushCasterTriangles);
        EXPECT_LE(mesh.indices.size() / 3 * GBufferPass::kBushCasterBudget, 61440u);
        EXPECT_TRUE(std::ranges::all_of(mesh.indices,
                                        [&](auto index) { return index < mesh.vertices.size(); }));
    }
}

TEST(GeneratedBushes, KeepTheScatteredBoxAndASmallMesh) {
    // Tops of the bushes as scattered since v0.3.3. WorldScatter keeps landmarks clear by them.
    constexpr std::array tops{
        .826488435f, .813474119f, .718862653f, .683747411f, .796448946f, .729719877f};
    ASSERT_EQ(Bushes().size(), tops.size());
    for (std::size_t p = 0; p < Bushes().size(); ++p) {
        const auto shape = Luminumbra::Client::App::BuildBushShape(static_cast<int>(p));
        EXPECT_FLOAT_EQ(shape.hi.y, tops[p]) << p;
        ASSERT_EQ(kBushMeshLevels, kBushTriangles.size());
        for (std::size_t level = 0; level < kBushMeshLevels; ++level) {
            const auto& mesh = Bushes()[p][level];
            EXPECT_LE(mesh.indices.size() / 3, kBushTriangles[level]) << p << " level " << level;
            float top = -1e9f, bottom = 1e9f;
            for (const auto& v : mesh.vertices) {
                EXPECT_TRUE(std::isfinite(v.pos.x + v.pos.y + v.pos.z));
                EXPECT_NEAR(glm::length(v.norm), 1, 1e-4f);
                EXPECT_GE(v.pos.x, shape.lo.x - 1e-4f);
                EXPECT_LE(v.pos.x, shape.hi.x + 1e-4f);
                EXPECT_GE(v.pos.z, shape.lo.z - 1e-4f);
                EXPECT_LE(v.pos.z, shape.hi.z + 1e-4f);
                top = std::max(top, v.pos.y);
                bottom = std::min(bottom, v.pos.y);
            }
            EXPECT_NEAR(top, shape.hi.y, 1e-4f);
            EXPECT_LE(bottom, 1e-4f) << "the leaves float above the soil";
        }
    }
}

// Sprays that all sat on one spiral left a ragged mat with open sides.
TEST(GeneratedBushes, HaveARoundedBodyThatIsClosedOnEverySide) {
    for (std::size_t p = 0; p < Bushes().size(); ++p)
        for (std::size_t level = 0; level < kBushMeshLevels; ++level) {
            const auto& mesh = Bushes()[p][level];
            glm::vec3 lo(1e9f), hi(-1e9f);
            for (const auto& v : mesh.vertices) {
                lo = glm::min(lo, v.pos);
                hi = glm::max(hi, v.pos);
            }
            const auto size = hi - lo, middle = (lo + hi) * .5f;
            EXPECT_LT(std::max(size.x, size.z), 2.f * size.y)
                << p << " level " << level << ": a mat, not a shrub";

            // Share of the leaves in each sixth of the turn, in the lower and the upper half.
            std::array<float, 12> sector{};
            float all = 0;
            for (std::size_t i = 0; i < mesh.indices.size(); i += 3) {
                const auto a = mesh.vertices[mesh.indices[i]].pos;
                const auto b = mesh.vertices[mesh.indices[i + 1]].pos;
                const auto c = mesh.vertices[mesh.indices[i + 2]].pos;
                const float area = glm::length(glm::cross(b - a, c - a));
                const auto at = ((a + b + c) / 3.f - middle) / size;
                const float turn = std::atan2(at.z, at.x) / 6.2831854f + .5f;
                sector[std::min<std::size_t>(5, static_cast<std::size_t>(turn * 6)) +
                       (at.y > 0 ? 6u : 0u)] += area;
                all += area;
            }
            const float least = *std::min_element(sector.begin(), sector.end()) / all;
            EXPECT_GT(least, level == 0 ? .03f : .008f) << p << " level " << level << ": open side";
        }
}

// A dome fills its own hull like a clipped hedge. Shoulders, dents and loose sprays do not.
TEST(GeneratedBushes, HaveAnUnevenOutlineAndTheColoursOfTheTrees) {
    const auto turns = [](glm::vec2 a, glm::vec2 b, glm::vec2 c) {
        return (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
    };
    for (std::size_t p = 0; p < Bushes().size(); ++p) {
        const auto& mesh = Bushes()[p][0];
        float filled = 0;
        for (int view = 0; view < 8; ++view) {
            const float angle = static_cast<float>(view) * .3927f;
            std::vector<glm::vec2> points;
            glm::vec2 lo(1e9f), hi(-1e9f);
            for (const auto& v : mesh.vertices) {
                points.push_back({v.pos.x * std::cos(angle) + v.pos.z * std::sin(angle), v.pos.y});
                lo = glm::min(lo, points.back());
                hi = glm::max(hi, points.back());
            }
            constexpr int cells = 120;
            const auto cell = (hi - lo) / static_cast<float>(cells);
            int covered = 0;
            for (int at = 0; at < cells * cells; ++at) {
                const auto q = lo + cell * (glm::vec2(at % cells, at / cells) + .5f);
                for (std::size_t i = 0; i < mesh.indices.size(); i += 3) {
                    const auto a = points[mesh.indices[i]], b = points[mesh.indices[i + 1]],
                               c = points[mesh.indices[i + 2]];
                    const float e = turns(a, b, q), f = turns(b, c, q), g = turns(c, a, q);
                    if ((e >= 0 && f >= 0 && g >= 0) || (e <= 0 && f <= 0 && g <= 0)) {
                        ++covered;
                        break;
                    }
                }
            }
            std::sort(points.begin(), points.end(), [](glm::vec2 a, glm::vec2 b) {
                return a.x < b.x || (a.x == b.x && a.y < b.y);
            });
            std::vector<glm::vec2> hull;
            for (int side = 0; side < 2; ++side) {
                const auto start = hull.size();
                for (const auto& q : points) {
                    while (hull.size() >= start + 2 &&
                           turns(hull[hull.size() - 2], hull.back(), q) <= 0)
                        hull.pop_back();
                    hull.push_back(q);
                }
                hull.pop_back();
                std::reverse(points.begin(), points.end());
            }
            float area = 0;
            for (std::size_t i = 0; i < hull.size(); ++i)
                area += .5f * turns({0, 0}, hull[i], hull[(i + 1) % hull.size()]);
            filled += static_cast<float>(covered) * cell.x * cell.y / area / 8;
        }
        EXPECT_LT(filled, .89f) << p << ": as smooth as a clipped ball";
    }
    // Without the tint of the tree leaves the same texture is lime green on a bush.
    std::ifstream in(std::string(LUMINUMBRA_SOURCE_ROOT) +
                     "/src/luminumbra_client/rendering/passes/GBufferPass.cpp");
    const std::string pass(std::istreambuf_iterator<char>(in), {});
    EXPECT_NE(pass.find("endsWith(\"_leaf\", 5) || bp.starts_with(\"procgen://bush_\")"),
              std::string::npos);
}

// The normals belong to the round body: from any side, leaves face up and outwards.
TEST(GeneratedBushes, KeepEveryLeafInTheLight) {
    const auto leaves = GenerateTreeTexture("leaf_spray");
    for (std::size_t p = 0; p < Bushes().size(); ++p)
        for (const auto& mesh : Bushes()[p])
            for (const float turn : {0.f, 1.6f, 3.2f, 4.8f}) {
                const auto look = View(mesh, leaves, kSuns[0], turn);
                int dark = 0;
                for (const auto& pixel : look.image)
                    dark += pixel.x >= 0 && pixel.y < .1f * look.light;
                EXPECT_LT(dark, .02 * look.area) << p << " turned " << turn;
            }
    const auto source = [](const char* name) {
        std::ifstream in(std::string(LUMINUMBRA_SOURCE_ROOT) + "/src/luminumbra_client/rendering/" +
                         name);
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    EXPECT_NE(source("RenderPipeline.cpp").find("shared.flipBackNormals = false;"),
              std::string::npos)
        << "the back of a bush leaf turns its normal into the ground and goes black";
    EXPECT_NE(
        source("rhi/gl/GBufferDraw.cpp").find("texture->doubleSided && texture->flipBackNormals"),
        std::string::npos);
}

// What a flat leaf panel that stands clear of its bush does to the outline, seen level.
struct Gaps {
    double through = 0;  // sky inside the outline, as a share of the covered pixels
    double detached = 0; // share of the leaves more than a leaf's length off the body
    double notch = 0;    // the highest gap over the soil, as a share of the height
};

Gaps FindGaps(const std::vector<glm::vec3>& image) {
    constexpr int side = kLookSide;
    using Mask = std::vector<char>;
    const auto index = [](int x, int y) {
        return static_cast<std::size_t>(y * side + x);
    };
    // Grows the pixels that hold `value` by a disc.
    const auto grow = [&](const Mask& from, char value, int radius) {
        Mask to = from;
        for (int y = radius; y < side - radius; ++y)
            for (int x = radius; x < side - radius; ++x)
                if (from[index(x, y)] == value)
                    for (int v = -radius; v <= radius; ++v)
                        for (int u = -radius; u <= radius; ++u)
                            if (u * u + v * v <= radius * radius)
                                to[index(x + u, y + v)] = value;
        return to;
    };
    Mask leaf(image.size());
    int covered = 0, left = side, right = 0, low = side, high = 0;
    for (int y = 0; y < side; ++y)
        for (int x = 0; x < side; ++x)
            if (image[index(x, y)].x >= 0) {
                leaf[index(x, y)] = 1;
                ++covered;
                left = std::min(left, x);
                right = std::max(right, x);
                low = std::min(low, y);
                high = std::max(high, y);
            }
    Gaps gaps;
    if (!covered)
        return gaps;

    // The pinholes between single leaves are no gaps.
    const auto joined = grow(grow(leaf, 1, 2), 0, 2);
    constexpr int slot = 15; // a slit this narrow is a gap even when it is open at the top
    int sky = 0;
    for (int y = low; y <= high; ++y)
        for (int x = left; x <= right; ++x) {
            if (joined[index(x, y)])
                continue;
            int before = x, after = x, over = y;
            while (before >= left && !joined[index(before, y)])
                --before;
            while (after <= right && !joined[index(after, y)])
                ++after;
            while (over <= high && !joined[index(x, over)])
                ++over;
            if (before >= left && after <= right && (over <= high || after - before <= slot))
                ++sky;
        }
    gaps.through = static_cast<double>(sky) / covered;

    // The rounded sides may lift off the soil, the middle of the bush may not.
    const int edge = (right - left) * 3 / 20;
    for (int x = left + edge; x <= right - edge - 2; ++x) {
        int least = side;
        for (int u = 0; u < 3; ++u) {
            int y = low;
            while (y <= high && !joined[index(x + u, y)])
                ++y;
            least = std::min(least, y);
        }
        gaps.notch = std::max(gaps.notch, static_cast<double>(least - low) / (high - low + 1));
    }

    // The body is the largest part that is a hand's breadth thick. A panel seen on edge is
    // thinner than that, and one seen from its face hangs on by a thin neck.
    auto parts = grow(joined, 0, 8);
    std::vector<std::size_t> body;
    for (std::size_t at = 0; at < parts.size(); ++at) {
        if (parts[at] != 1)
            continue;
        std::vector<std::size_t> todo{at};
        parts[at] = 0;
        for (std::size_t next = 0; next < todo.size(); ++next) {
            const auto here = todo[next];
            for (const auto to : {here - 1, here + 1, here - side, here + side})
                if (to < parts.size() && parts[to] == 1) {
                    parts[to] = 0;
                    todo.push_back(to);
                }
        }
        if (todo.size() > body.size())
            body = std::move(todo);
    }
    for (const auto at : body)
        parts[at] = 1;
    parts = grow(parts, 1, 8 + 5); // and half a leaf around it
    int off = 0;
    for (std::size_t at = 0; at < leaf.size(); ++at)
        off += leaf[at] && !parts[at];
    gaps.detached = static_cast<double>(off) / covered;
    return gaps;
}

// The outline of a bush from one side, for what a few big panels do to it.
struct Outline {
    double loose = 0;    // share of the pixels that hang free in the air
    double spike = 0;    // the longest card seen on edge with nothing around it, by the height
    double boxed = 0;    // share of the bounding box inside the outline
    double straight = 0; // the longest straight piece of the outline, by the height
};

Outline FindOutline(const MeshPayload& mesh, const Look& look, float turn, float above) {
    constexpr int side = kLookSide;
    const auto index = [](int x, int y) {
        return static_cast<std::size_t>(y * side + x);
    };
    Outline outline;
    glm::ivec2 lo(side), hi(0);
    for (int y = 0; y < side; ++y)
        for (int x = 0; x < side; ++x)
            if (look.image[index(x, y)].x >= 0) {
                lo = glm::min(lo, glm::ivec2(x, y));
                hi = glm::max(hi, glm::ivec2(x, y));
            }
    const double height = hi.y - lo.y + 1;

    // Pixels joined to the largest piece, also across a corner.
    std::vector<char> open(look.image.size());
    for (std::size_t i = 0; i < open.size(); ++i)
        open[i] = look.image[i].x >= 0;
    std::size_t largest = 0, all = 0;
    for (std::size_t at = 0; at < open.size(); ++at) {
        if (!open[at])
            continue;
        std::vector<std::size_t> piece{at};
        open[at] = 0;
        for (std::size_t next = 0; next < piece.size(); ++next)
            for (int v = -1; v <= 1; ++v)
                for (int u = -1; u <= 1; ++u) {
                    const int x = static_cast<int>(piece[next] % side) + u;
                    const int y = static_cast<int>(piece[next] / side) + v;
                    if (x < 0 || y < 0 || x >= side || y >= side || !open[index(x, y)])
                        continue;
                    open[index(x, y)] = 0;
                    piece.push_back(index(x, y));
                }
        largest = std::max(largest, piece.size());
        all += piece.size();
    }
    outline.loose = 1 - static_cast<double>(largest) / static_cast<double>(all);

    // Cards that show the eye less than a sixth of their area.
    const glm::vec3 toward =
        glm::normalize(glm::vec3(std::sin(turn) * .97f, above, std::cos(turn) * .97f));
    const auto cards = CardsOf(mesh);
    std::map<int, glm::vec2> areas;
    for (std::size_t i = 0; i < mesh.indices.size(); i += 3) {
        const auto a = mesh.vertices[mesh.indices[i]].pos;
        const auto normal = glm::cross(mesh.vertices[mesh.indices[i + 1]].pos - a,
                                       mesh.vertices[mesh.indices[i + 2]].pos - a);
        areas[cards[i / 3]] += glm::vec2(std::abs(glm::dot(normal, toward)), glm::length(normal));
    }
    std::map<int, std::array<glm::ivec2, 2>> alone;
    for (int y = 0; y < side; ++y)
        for (int x = 0; x < side; ++x) {
            const int card = look.card[index(x, y)];
            if (card < 0 || areas[card].x > areas[card].y / 6)
                continue;
            const glm::ivec2 at(x, y);
            auto [box, first] = alone.try_emplace(card, std::array{at, at});
            box->second = {glm::min(box->second[0], at), glm::max(box->second[1], at)};
        }
    for (const auto& [card, box] : alone)
        outline.spike = std::max(outline.spike, glm::length(glm::dvec2(box[1] - box[0])) / height);

    // The outermost pixel of each row and column. Along a plate they lie on one line.
    std::array<std::vector<glm::dvec2>, 3> edges;
    double inside = 0;
    for (int y = lo.y; y <= hi.y; ++y) {
        int left = side, right = -1;
        for (int x = lo.x; x <= hi.x; ++x)
            if (look.image[index(x, y)].x >= 0) {
                left = std::min(left, x);
                right = std::max(right, x);
            }
        if (right < 0)
            continue;
        edges[0].push_back({left, y});
        edges[1].push_back({right, y});
        inside += right - left + 1;
    }
    for (int x = lo.x; x <= hi.x; ++x)
        for (int y = hi.y; y >= lo.y; --y)
            if (look.image[index(x, y)].x >= 0) {
                edges[2].push_back({x, y});
                break;
            }
    outline.boxed = inside / (height * (hi.x - lo.x + 1));
    for (const auto& edge : edges)
        for (std::size_t from = 0; from < edge.size(); ++from)
            for (std::size_t to = edge.size() - 1; to > from; --to) {
                const auto way = edge[to] - edge[from];
                const double length = glm::length(way);
                if (length / height <= outline.straight)
                    break;
                bool straight = true;
                for (std::size_t k = from; k <= to && straight; ++k) {
                    const auto off = edge[k] - edge[from];
                    straight = std::abs(off.x * way.y - off.y * way.x) <= 1.5 * length &&
                               (k == from || glm::length(edge[k] - edge[k - 1]) < 4);
                }
                if (straight)
                    outline.straight = length / height;
            }
    return outline;
}

// Metres of bush per unit of the leaf texture: the least and the most over a mesh.
glm::dvec2 LeafScale(const MeshPayload& mesh) {
    glm::dvec2 range(1e9, 0);
    for (std::size_t i = 0; i < mesh.indices.size(); i += 3) {
        const auto& a = mesh.vertices[mesh.indices[i]];
        const auto& b = mesh.vertices[mesh.indices[i + 1]];
        const auto& c = mesh.vertices[mesh.indices[i + 2]];
        const glm::dvec2 s = b.uv - a.uv, t = c.uv - a.uv;
        const double twice = s.x * t.y - s.y * t.x;
        if (std::abs(twice) < 1e-7)
            continue; // one colour: wood and the inside
        const glm::dvec3 p = b.pos - a.pos, q = c.pos - a.pos;
        const auto du = (p * t.y - q * s.y) / twice, dv = (q * s.x - p * t.x) / twice;
        const double sum = glm::dot(du, du) + glm::dot(dv, dv);
        const double cross = glm::length(glm::cross(du, dv));
        const double root = std::sqrt(std::max(0., sum * sum - 4 * cross * cross));
        range.x = std::min(range.x, std::sqrt(std::max(0., (sum - root) / 2)));
        range.y = std::max(range.y, std::sqrt((sum + root) / 2));
    }
    return range;
}

// One bush carried leaves of a hand's length beside others drawn out over half its height.
TEST(GeneratedBushes, NeverStretchALeaf) {
    for (std::size_t p = 0; p < Bushes().size(); ++p) {
        glm::dvec2 whole(1e9, 0);
        for (const auto& mesh : Bushes()[p]) {
            const auto scale = LeafScale(mesh);
            whole = {std::min(whole.x, scale.x), std::max(whole.y, scale.y)};
        }
        EXPECT_GT(whole.y, 0) << p;
        EXPECT_LE(whole.y / whole.x, 1.25) << p;
    }
}

// Up close a card seen on edge was a green needle, a stray one floated beside the bush, and the
// large panels gave it straight sides. The coarser meshes are too small on screen for that.
TEST(GeneratedBushes, HaveNoNeedlesStrayLeavesOrStraightSidesUpClose) {
    const auto leaves = GenerateTreeTexture("leaf_spray");
    for (std::size_t p = 0; p < Bushes().size(); ++p)
        for (int step = 0; step < 12; ++step) {
            const float turn = static_cast<float>(step) * .5236f;
            const auto look = View(Bushes()[p][0], leaves, kSuns[0], turn, 0);
            const auto outline = FindOutline(Bushes()[p][0], look, turn, 0);
            EXPECT_LT(outline.spike, .13) << p << " step " << step;
            EXPECT_LT(outline.loose, .002) << p << " step " << step;
            EXPECT_LT(outline.straight, .36) << p << " step " << step;
            EXPECT_LT(outline.boxed, .8) << p << " step " << step;
        }
}

// Seen from the height of a player on a bank, sky or soil showed between the panels of the crown.
TEST(GeneratedBushes, CloseTheCrownAgainstViewsFromAbove) {
    const auto leaves = GenerateTreeTexture("leaf_spray");
    for (std::size_t p = 0; p < Bushes().size(); ++p)
        for (int step = 0; step < 12; ++step) {
            const auto look =
                View(Bushes()[p][0], leaves, kSuns[0], static_cast<float>(step) * .5236f, .7f);
            EXPECT_LT(FindGaps(look.image).through, .08) << p << " step " << step;
        }
}

// Leaf panels that stood off the body with sky behind them, and a skirt that stood on legs.
TEST(GeneratedBushes, HoldEveryLeafOnTheBodyAndCloseTheGroundEdge) {
    const auto leaves = GenerateTreeTexture("leaf_spray");
    for (std::size_t p = 0; p < Bushes().size(); ++p)
        for (std::size_t level = 0; level < kBushMeshLevels; ++level)
            for (int step = 0; step < 12; ++step) {
                const auto look = View(
                    Bushes()[p][level], leaves, kSuns[0], static_cast<float>(step) * .5236f, 0);
                const auto gaps = FindGaps(look.image);
                EXPECT_LT(gaps.through, .08) << p << " level " << level << " step " << step;
                EXPECT_LT(gaps.detached, .02) << p << " level " << level << " step " << step;
                EXPECT_LT(gaps.notch, .2) << p << " level " << level << " step " << step;
            }
}

// The old bush was a dozen plates per lobe, each one shade from edge to edge.
TEST(GeneratedBushes, HaveALeafyOutlineAndNoFlatPlates) {
    const auto leaves = GenerateTreeTexture("leaf_spray");
    for (std::size_t p = 0; p < Bushes().size(); ++p)
        for (const auto& sun : kSuns)
            for (const float turn : {0.f, 1.3f, 2.9f, 4.4f}) {
                const auto look = View(Bushes()[p][0], leaves, sun, turn);
                EXPECT_GT(look.area, 3500) << p;
                // Outline length against that of a disc with the same area.
                EXPECT_GT(look.edge / std::sqrt(4 * 3.14159 * look.area), 2.0) << p;
                EXPECT_LT(look.flat, .05) << p;
            }
}

// Far bushes were smooth hulls in another shade; the switch showed as a change of light.
TEST(GeneratedBushes, FarMeshesKeepTheSizeAndLightOfTheNearOne) {
    const auto leaves = GenerateTreeTexture("leaf_spray");
    for (std::size_t p = 0; p < Bushes().size(); ++p)
        for (const auto& sun : kSuns) {
            std::array<double, kBushMeshLevels> area{}, light{};
            for (std::size_t level = 0; level < kBushMeshLevels; ++level)
                for (int step = 0; step < 8; ++step) {
                    const auto look =
                        View(Bushes()[p][level], leaves, sun, static_cast<float>(step) * .785f);
                    area[level] += look.area;
                    light[level] += look.light * look.area;
                }
            for (std::size_t level = 1; level < kBushMeshLevels; ++level) {
                EXPECT_NEAR(area[level] / area[0], 1, .25) << p << " level " << level;
                EXPECT_NEAR((light[level] / area[level]) / (light[0] / area[0]), 1, .15)
                    << p << " level " << level;
            }
        }
}
} // namespace
