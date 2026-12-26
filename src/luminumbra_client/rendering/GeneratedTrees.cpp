#include "GeneratedTrees.h"

#include "luminumbra_common/core/DeterministicMath.h"
#include "luminumbra_common/core/DeterministicRng.h"
#include "luminumbra_common/world/TreeTrunks.h"

#include <glm/glm.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <stdexcept>
#include <string>
#include <utility>

namespace Luminumbra::Rendering {
namespace {
namespace dm = DeterministicMath;
using Authoring::WindWeights;
using Rng = ::luminumbra::core::DeterministicRng;
using World::kTreeStream;
using World::kTrunkSegments;

constexpr std::uint64_t kBushStream = 0x4c554d42555348ULL; // "LUMBUSH"
constexpr float kGoldenAngle = 2.39996323f;
constexpr glm::vec3 kUp{0, 1, 0};
constexpr int kBoughSegments = 3;

struct Recipe {
    const char* part;
    World::TrunkRecipe trunk; // foliage reaches about 1.8 m above its line
    int boughs;
    float firstBough;  // fraction of the trunk
    float crownRadius; // reach of the widest bough
    float widest;      // fraction of the crown where the boughs are longest
    float riseLow;     // bough elevation at the crown base, radians
    float riseHigh;    // and at the top
    float sag;         // bend of a bough under its own weight
    int twigsPerBough;
    int spraysPerTwig;
    float spray; // length of a leaf spray
};

// Each recipe spends 1968-1980 of the 2000 triangles allowed in the coarsest mesh. All three are
// broadleaf: one material, and so one season ramp, covers the whole leaves role.
constexpr std::array<Recipe, 3> kRecipes{{
    {"generated_rounded",
     World::kGeneratedTrunks[0],
     15,
     .27f,
     2.05f,
     .40f,
     .20f,
     1.15f,
     .10f,
     5,
     8,
     1.02f},
    {"generated_spreading",
     World::kGeneratedTrunks[1],
     15,
     .33f,
     2.60f,
     .45f,
     .12f,
     1.00f,
     .13f,
     5,
     8,
     1.08f},
    {"generated_upright",
     World::kGeneratedTrunks[2],
     18,
     .20f,
     1.45f,
     .36f,
     .70f,
     1.25f,
     .04f,
     4,
     8,
     .96f},
}};

// Bark sides per limb kind (trunk, bough, twig) at each level.
constexpr std::array<std::array<int, 3>, 3> kSides{{{12, 7, 4}, {5, 3, 3}, {5, 3, 3}}};

struct Limb {
    std::vector<glm::vec3> line;
    std::vector<float> radius;
    std::vector<WindWeights> wind; // one per line point
    int kind;
};

struct Spray {
    std::array<glm::vec3, 4> position; // base, right, tip, left
    std::array<glm::vec3, 4> normal;
    WindWeights wind; // the attachment; the free corners add flutter
};

struct Skeleton {
    std::vector<Limb> limbs;
    std::vector<Spray> sprays;
};

// Several random draws are never made in one argument list or expression with unspecified
// order: every compiler must grow the same tree.
glm::vec3 Level(const glm::vec3& along) {
    // Horizontal and perpendicular to `along`; a vertical limb gets +X.
    const auto side = glm::cross(along, kUp);
    return glm::dot(side, side) < 1e-6f ? glm::vec3(1, 0, 0) : glm::normalize(side);
}

// Half-width of the crown, 0..1, at fraction t of its height.
float Reach(float t, float widest) {
    const float x = t < widest ? (widest - t) / widest * .75f : (t - widest) / (1 - widest) * .93f;
    return dm::Sqrt(std::max(0.f, 1 - x * x));
}

std::uint8_t Weight(float value) {
    return static_cast<std::uint8_t>(std::clamp(value, 0.f, 1.f) * 255.f + .5f);
}

// The trunk bends with the square of height and is still at the root. Half of the available
// amplitude keeps the billboard switch inside two pixels.
float Bend(float y, float height) {
    const float t = std::clamp(y / height, 0.f, 1.f);
    return .5f * t * t;
}

// One leaf spray that starts at `base` and points along `y`, away from the crown centre.
Spray MakeSpray(const glm::vec3& base,
                const glm::vec3& y,
                const glm::vec3& crown,
                float length,
                WindWeights wind,
                Rng& rng) {
    const auto outward = glm::normalize(base + y * .4f - crown);
    const float jx = rng.next_range(-.7f, .7f);
    const float jy = rng.next_range(-.2f, .8f);
    const float jz = rng.next_range(-.7f, .7f);
    auto facing = outward + glm::vec3(jx, jy, jz);
    facing -= y * glm::dot(facing, y);
    facing = glm::dot(facing, facing) < 1e-6f ? Level(y) : glm::normalize(facing);
    const auto x = glm::cross(y, facing);
    const float size = length * rng.next_range(.72f, 1.12f);

    // Two triangles folded along the midrib, with the edges and the tip drooping. The
    // texture fills this kite, so the fold costs nothing over a flat card.
    Spray spray{};
    spray.wind = wind;
    constexpr std::array<glm::vec3, 4> corner{
        glm::vec3(.5f, 0, 0), {1, .42f, -.17f}, {.5f, 1, -.05f}, {0, .42f, -.17f}};
    for (std::size_t k = 0; k < corner.size(); ++k) {
        const auto& c = corner[k];
        spray.position[k] = base + (y * c.y + x * (c.x - .5f) + facing * c.z) * size;
        spray.normal[k] =
            glm::normalize(facing * .9f + outward * .3f + kUp * .25f + x * ((c.x - .5f) * .8f));
    }
    return spray;
}

void AddSprays(Skeleton& tree,
               const Recipe& recipe,
               const glm::vec3& origin,
               const glm::vec3& along,
               float length,
               WindWeights wind,
               const glm::vec3& crown,
               Rng& rng) {
    const auto side = Level(along);
    const auto over = glm::cross(side, along);
    for (int i = 0; i < recipe.spraysPerTwig; ++i) {
        const float at = .15f + .85f * (static_cast<float>(i) + rng.next_unit()) /
                                    static_cast<float>(recipe.spraysPerTwig);
        const auto base = origin + along * (length * at);
        const float turn = static_cast<float>(i) * kGoldenAngle + rng.next_range(-.4f, .4f);
        const auto away = side * dm::Cos(turn) + over * dm::Sin(turn);
        // The last spray continues the twig; the others stand out around it.
        const float splay = i + 1 < recipe.spraysPerTwig ? rng.next_range(.55f, 1.15f) : .1f;
        const float lift = rng.next_range(-.25f, .10f);
        const auto y = glm::normalize(along * dm::Cos(splay) + away * dm::Sin(splay) + kUp * lift);
        tree.sprays.push_back(MakeSpray(base, y, crown, recipe.spray, wind, rng));
    }
}

Skeleton Grow(const Recipe& recipe) {
    auto rng = Rng::seeded(kTreeStream, recipe.trunk.seed);
    Skeleton tree;
    Limb trunk{{}, {}, {}, 0};
    const auto line = World::GrowTrunk(recipe.trunk, rng);
    trunk.line.assign(line.points.begin(), line.points.end());
    trunk.radius.assign(line.radius.begin(), line.radius.end());
    for (const auto& p : line.points)
        trunk.wind.push_back({Weight(Bend(p.y, recipe.trunk.height)), 0, 0, 0});
    const auto thickness = [&](float t) {
        return World::TrunkRadiusAt(recipe.trunk, t);
    };
    const auto trunkAt = [&](float t) {
        const float x = t * static_cast<float>(kTrunkSegments);
        const int i = std::min(static_cast<int>(x), kTrunkSegments - 1);
        const auto k = static_cast<std::size_t>(i);
        return glm::mix(trunk.line[k], trunk.line[k + 1], x - static_cast<float>(i));
    };
    const glm::vec3 crown = trunkAt(recipe.firstBough + (1 - recipe.firstBough) * .55f);

    float azimuth = rng.next_range(0, dm::kTwoPi);
    for (int b = 0; b < recipe.boughs; ++b) {
        const float u = (static_cast<float>(b) + .5f) / static_cast<float>(recipe.boughs);
        const float t = recipe.firstBough + (.96f - recipe.firstBough) * u;
        const auto start = trunkAt(t);
        azimuth += kGoldenAngle + rng.next_range(-.25f, .25f);
        const float length = std::max(.45f,
                                      recipe.crownRadius * Reach(u * .92f + .04f, recipe.widest) *
                                          rng.next_range(.86f, 1.08f));
        const float rise =
            recipe.riseLow + (recipe.riseHigh - recipe.riseLow) * u + rng.next_range(-.1f, .1f);
        glm::vec3 along(
            dm::Cos(azimuth) * dm::Cos(rise), dm::Sin(rise), dm::Sin(azimuth) * dm::Cos(rise));
        const auto side = Level(along);
        const auto phase = static_cast<std::uint8_t>(rng.next_u64() >> 56);
        const auto trunkWeight = Weight(Bend(start.y, recipe.trunk.height));
        const auto sway = [&](float f) { // The bough tip carries most of its own movement.
            return WindWeights{trunkWeight, Weight(.63f * f * f), 0, phase};
        };
        Limb bough{{start}, {std::min(thickness(t) * .62f, .018f + .022f * length)}, {sway(0)}, 1};
        for (int k = 1; k <= kBoughSegments; ++k) {
            const float lift = rng.next_range(.05f, .22f);
            const float drift = rng.next_range(-.16f, .16f);
            along = glm::normalize(along + kUp * (lift - recipe.sag * static_cast<float>(k) * .6f) +
                                   side * drift);
            const float f = static_cast<float>(k) / static_cast<float>(kBoughSegments);
            bough.line.push_back(bough.line.back() +
                                 along * (length / static_cast<float>(kBoughSegments)));
            bough.radius.push_back(bough.radius.front() * (1 - .72f * f));
            bough.wind.push_back(sway(f));
        }
        for (int k = 0; k < recipe.twigsPerBough; ++k) {
            const bool last = k + 1 == recipe.twigsPerBough;
            const float f = last ? 1.f
                                 : .34f + .66f * (static_cast<float>(k) + .5f) /
                                              static_cast<float>(recipe.twigsPerBough);
            const float x = f * static_cast<float>(kBoughSegments);
            const int i = std::min(static_cast<int>(x), kBoughSegments - 1);
            const auto s = static_cast<std::size_t>(i);
            const auto origin =
                glm::mix(bough.line[s], bough.line[s + 1], x - static_cast<float>(i));
            const auto direction = glm::normalize(bough.line[s + 1] - bough.line[s]);
            const float open = last ? 0.f : rng.next_range(.55f, 1.f);
            const float lift = rng.next_range(0, .35f);
            const auto twigSide = Level(direction) * (k % 2 ? 1.f : -1.f);
            const auto twig =
                glm::normalize(direction * dm::Cos(open) + twigSide * dm::Sin(open) + kUp * lift);
            const float twigLength =
                (.42f + .20f * length * (1 - .5f * f)) * rng.next_range(.8f, 1.15f);
            const auto wind = sway(f);
            tree.limbs.push_back({{origin, origin + twig * twigLength},
                                  {std::max(bough.radius.back() * .8f, .009f), .004f},
                                  {wind, wind},
                                  2});
            AddSprays(tree, recipe, origin, twig, twigLength, wind, crown, rng);
        }
        tree.limbs.push_back(std::move(bough));
    }
    tree.limbs.push_back(std::move(trunk));
    return tree;
}

void AddTube(MeshPayload& mesh, const Limb& limb, int sides) {
    const auto first = static_cast<unsigned>(mesh.vertices.size());
    const auto count = limb.line.size();
    const auto axis = glm::normalize(limb.line[1] - limb.line[0]);
    const glm::vec3 reference = std::abs(axis.y) > .7f ? glm::vec3(1, 0, 0) : kUp;
    float travelled = 0;
    // One bark tile spans the girth and the same distance along the limb.
    const float girth = dm::kTwoPi * std::max(.02f, limb.radius.front());
    for (std::size_t i = 0; i < count; ++i) {
        auto along =
            i == 0 && limb.kind == 0
                ? kUp // The root ring is flat on the ground.
                : glm::normalize(limb.line[std::min(i + 1, count - 1)] - limb.line[i ? i - 1 : 0]);
        if (i)
            travelled += glm::distance(limb.line[i], limb.line[i - 1]);
        const auto x = glm::normalize(glm::cross(along, reference));
        const auto y = glm::cross(along, x);
        for (int k = 0; k <= sides; ++k) {
            const float turn =
                dm::kTwoPi * static_cast<float>(k % sides) / static_cast<float>(sides);
            const auto out = x * dm::Cos(turn) + y * dm::Sin(turn);
            mesh.vertices.push_back(
                {limb.line[i] + out * limb.radius[i],
                 out,
                 {static_cast<float>(k) / static_cast<float>(sides), travelled / girth}});
            mesh.wind.push_back(limb.wind[i]);
        }
    }
    const auto stride = static_cast<unsigned>(sides + 1);
    for (unsigned i = 0; i + 1 < count; ++i) {
        for (unsigned k = 0; k + 1 < stride; ++k) {
            const unsigned a = first + i * stride + k;
            for (const unsigned index : {a, a + 1, a + stride, a + 1, a + stride + 1, a + stride})
                mesh.indices.push_back(index);
        }
    }
}

void AddSpray(MeshPayload& mesh, const Spray& spray) {
    constexpr std::array<glm::vec2, 4> uv{
        glm::vec2(.5f, 0), glm::vec2(1, .42f), glm::vec2(.5f, 1), glm::vec2(0, .42f)};
    constexpr std::array<std::uint8_t, 4> flutter{0, 180, 255, 180};
    const auto first = static_cast<unsigned>(mesh.vertices.size());
    for (std::size_t k = 0; k < uv.size(); ++k) {
        mesh.vertices.push_back({spray.position[k], spray.normal[k], uv[k]});
        auto wind = spray.wind;
        wind[2] = flutter[k];
        mesh.wind.push_back(wind);
    }
    for (const unsigned index : {0u, 1u, 2u, 0u, 2u, 3u})
        mesh.indices.push_back(first + index);
}

Canopy Build(const Recipe& recipe) {
    const auto skeleton = Grow(recipe);
    Canopy tree;
    tree.part = recipe.part;
    tree.grid = {12, 170}; // The grid of the full-size atlas tier.
    tree.windStrength = 1;
    float chord = 0;
    for (std::size_t level = 0; level < tree.meshes.size(); ++level) {
        auto& roles = tree.meshes[level];
        for (const auto& limb : skeleton.limbs) {
            const auto kind = static_cast<std::size_t>(limb.kind);
            AddTube(roles[limb.kind ? 1 : 0], limb, kSides[level][kind]);
            // A regular polygon lies within r(1 - cos(pi/n)) of its circle, so two of them on
            // one centre line are never further apart than the coarser one's error.
            chord = std::max(chord,
                             *std::max_element(limb.radius.begin(), limb.radius.end()) *
                                 (1 - dm::Cos(dm::kPi / static_cast<float>(kSides.back()[kind]))));
        }
        for (const auto& spray : skeleton.sprays)
            AddSpray(roles[2], spray);
        for (const auto& mesh : roles)
            tree.triangles[level] += mesh.indices.size() / 3;
    }
    tree.triangles[3] = 2;

    glm::vec3 low(1e9f), high(-1e9f);
    for (const auto& mesh : tree.meshes[0])
        for (const auto& v : mesh.vertices) {
            low = glm::min(low, v.pos);
            high = glm::max(high, v.pos);
        }
    tree.center = (low + high) * .5f;
    for (const auto& level : tree.meshes)
        for (const auto& mesh : level)
            for (const auto& v : mesh.vertices)
                tree.radius = std::max(tree.radius, glm::distance(v.pos, tree.center));
    tree.radius *= 1.001f;
    float sway = 0;
    for (const auto& mesh : tree.meshes[0])
        for (const auto& w : mesh.wind)
            sway = std::max(sway,
                            (.060f * static_cast<float>(w[0]) + .018f * static_cast<float>(w[1]) +
                             .007f * static_cast<float>(w[2])) /
                                255.f);
    tree.windBound = sway * 1.1662f + 1e-4f; // Z moves 0.6 times X: hypot(1, .6)
    for (auto& level : tree.meshes)
        for (auto& mesh : level)
            mesh.boundingSphere = glm::vec4(tree.center, tree.radius);

    // The billboard resolves two texels of its tile. Meshes switch by these deviations; the
    // distances below serve the qualification check and a view without a projection.
    const float texel = 2 * tree.radius / static_cast<float>(tree.grid.tileResolution);
    tree.deviation = {0, chord, chord, 2.5f * texel};
    tree.lod.lod1Distance = 75;
    tree.lod.lod2Distance = 85;
    tree.lod.lod3Distance = 100;
    tree.MeasureQuad();
    tree.CheckLevels();
    return tree;
}

// --- textures ---------------------------------------------------------------------------

constexpr int kSide = GeneratedTreeTexture::side;
constexpr std::size_t kTexels = std::size_t{GeneratedTreeTexture::side} * kSide;

struct Layer {
    std::vector<glm::vec3> color = std::vector<glm::vec3>(kTexels); // linear light
    std::vector<float> alpha = std::vector<float>(kTexels, 1.f);
    std::vector<float> height = std::vector<float>(kTexels, 0.f); // in texels
    std::vector<float> occlusion = std::vector<float>(kTexels, 1.f);
    float roughness = 1;
    bool cutout = false;
};

std::size_t At(int x, int y) {
    return static_cast<std::size_t>(y & (kSide - 1)) * kSide +
           static_cast<std::size_t>(x & (kSide - 1));
}

glm::vec3 Linear(float r, float g, float b) {
    const auto decode = [](float v) {
        v = std::clamp(v / 255.f, 0.f, 1.f);
        return v <= .04045f ? v / 12.92f : std::pow((v + .055f) / 1.055f, 2.4f);
    };
    return {decode(r), decode(g), decode(b)};
}

std::uint8_t Encode(float v) {
    v = std::clamp(v, 0.f, 1.f);
    return Weight(v <= .0031308f ? v * 12.92f : 1.055f * std::pow(v, 1.f / 2.4f) - .055f);
}

// Bark: periodic value noise stretched along the limb, folded into ridges.
Layer Bark(std::uint64_t seed, glm::vec3 tone, float relief) {
    Layer out;
    out.roughness = .93f;
    struct Octave {
        int across, along;
        float gain;
    };
    constexpr std::array<Octave, 5> octaves{
        {{6, 1, .50f}, {13, 3, .30f}, {29, 7, .20f}, {61, 23, .12f}, {128, 64, .06f}}};
    auto& h = out.height;
    for (std::size_t o = 0; o < octaves.size(); ++o) {
        const auto& octave = octaves[o];
        const auto value = [&](int i, int j) {
            const auto cell =
                static_cast<std::uint64_t>((j % octave.along) * octave.across + i % octave.across);
            return Rng::seeded(seed, o, cell).next_unit();
        };
        std::vector<float> grid(static_cast<std::size_t>(octave.across * octave.along));
        for (int j = 0; j < octave.along; ++j)
            for (int i = 0; i < octave.across; ++i)
                grid[static_cast<std::size_t>(j * octave.across + i)] = value(i, j);
        const auto lattice = [&](int i, int j) {
            return grid[static_cast<std::size_t>((j % octave.along) * octave.across +
                                                 i % octave.across)];
        };
        for (int y = 0; y < kSide; ++y) {
            for (int x = 0; x < kSide; ++x) {
                const float fx = static_cast<float>(x * octave.across) / kSide;
                const float fy = static_cast<float>(y * octave.along) / kSide;
                const int i = static_cast<int>(fx), j = static_cast<int>(fy);
                float u = fx - static_cast<float>(i), v = fy - static_cast<float>(j);
                u = u * u * (3 - 2 * u);
                v = v * v * (3 - 2 * v);
                h[At(x, y)] +=
                    octave.gain * glm::mix(glm::mix(lattice(i, j), lattice(i + 1, j), u),
                                           glm::mix(lattice(i, j + 1), lattice(i + 1, j + 1), u),
                                           v);
            }
        }
    }
    const auto [low, high] = std::minmax_element(h.begin(), h.end());
    const float base = *low, scale = 1 / std::max(1e-6f, *high - *low);
    for (std::size_t i = 0; i < kTexels; ++i) {
        const float ridge = std::pow(std::abs(2 * (h[i] - base) * scale - 1), .6f);
        out.color[i] = Linear(tone.x * (.45f + .75f * ridge),
                              tone.y * (.45f + .75f * ridge),
                              tone.z * (.45f + .75f * ridge));
        out.occlusion[i] = .55f + .45f * ridge;
        h[i] = ridge * relief;
    }
    return out;
}

// One spray: a stem, seven side shoots and their leaves, inside the kite that AddSprays
// folds. x runs across and y from the base to the tip, both 0..1.
Layer LeafSpray() {
    Layer out;
    out.roughness = .68f;
    out.cutout = true;
    std::fill(out.alpha.begin(), out.alpha.end(), 0.f);
    std::fill(out.color.begin(), out.color.end(), Linear(74, 101, 39));
    auto rng = Rng::seeded(kTreeStream, 77);
    struct Leaf {
        glm::vec2 base;
        float angle, length;
    };
    std::vector<Leaf> leaves;
    // Visit the texels around a segment; `paint` gets (along, across) as fractions of length.
    const auto visit = [](glm::vec2 from, float angle, float length, float margin, auto&& paint) {
        const glm::vec2 d(std::sin(angle), std::cos(angle));
        const auto to = from + d * length;
        const auto low = (glm::min(from, to) - margin) * static_cast<float>(kSide);
        const auto high = (glm::max(from, to) + margin) * static_cast<float>(kSide);
        for (int y = std::max(1, static_cast<int>(low.y));
             y <= std::min(kSide - 2, static_cast<int>(high.y));
             ++y) {
            for (int x = std::max(1, static_cast<int>(low.x));
                 x <= std::min(kSide - 2, static_cast<int>(high.x));
                 ++x) {
                const glm::vec2 p =
                    glm::vec2(static_cast<float>(x) + .5f, static_cast<float>(y) + .5f) /
                        static_cast<float>(kSide) -
                    from;
                paint(At(x, y), glm::dot(p, d) / length, (p.x * d.y - p.y * d.x) / length);
            }
        }
    };
    const auto shoot = [&](glm::vec2 from,
                           float angle,
                           float length,
                           float width,
                           int count,
                           float leaf,
                           float bare) {
        visit(from, angle, length, width * 2, [&](std::size_t i, float t, float w) {
            if (t >= 0 && t < 1 && std::abs(w) * length < width * (1.15f - t)) {
                out.color[i] = Linear(98, 86, 50);
                out.alpha[i] = 1;
                out.height[i] = 3;
            }
        });
        const glm::vec2 d(std::sin(angle), std::cos(angle));
        for (int k = 0; k < count; ++k) {
            const float f =
                bare + (1 - bare) * (static_cast<float>(k) + .5f) / static_cast<float>(count);
            const float turn = (1.f - .35f * f) * (k % 2 ? 1.f : -1.f);
            const float jitter = rng.next_range(-.15f, .15f);
            const float size = leaf * rng.next_range(.86f, 1.1f);
            leaves.push_back({from + d * (length * f), angle + turn + jitter, size});
        }
        const float jitter = rng.next_range(-.1f, .1f);
        leaves.push_back({from + d * (length * .96f), angle + jitter, leaf * 1.05f});
    };
    shoot({.5f, 0}, 0, .88f, .007f, 15, .135f, .10f);
    constexpr std::array<glm::vec3, 7> shoots{glm::vec3(.10f, .86f, .42f),
                                              {.17f, -.86f, .42f},
                                              {.27f, .78f, .38f},
                                              {.35f, -.76f, .36f},
                                              {.46f, .64f, .28f},
                                              {.53f, -.62f, .26f},
                                              {.65f, .50f, .18f}};
    for (const auto& s : shoots)
        shoot({.5f, s.x}, s.y, s.z, .0045f, s.z > .4f ? 9 : s.z > .27f ? 7 : 5, .125f, .16f);

    // Paint in a fixed shuffled order so that leaves overlap irregularly.
    std::vector<std::pair<std::uint64_t, std::size_t>> order;
    for (std::size_t i = 0; i < leaves.size(); ++i)
        order.emplace_back(rng.next_u64(), i);
    std::sort(order.begin(), order.end());
    float layer = 4;
    for (const auto& [key, index] : order) {
        const auto& leaf = leaves[index];
        const glm::vec2 d(std::sin(leaf.angle), std::cos(leaf.angle));
        const glm::vec2 across(d.y * .27f, -d.x * .27f);
        // Leaves that the edge of the kite would cut are left out.
        const auto cut = [&](glm::vec2 p) {
            return std::abs(p.x - .5f) > .5f * std::min(p.y / .42f, (1 - p.y) / .58f) - .004f;
        };
        const auto middle = leaf.base + d * (leaf.length * .5f);
        if (cut(leaf.base + d * leaf.length) || cut(middle + across * leaf.length) ||
            cut(middle - across * leaf.length))
            continue;
        const float tone = rng.next_range(.80f, 1.20f);
        const float warm = rng.next_range(-8, 10);
        const float lit = rng.next_u64() & 1 ? 1.f : -1.f;
        layer += .15f;
        visit(leaf.base,
              leaf.angle,
              leaf.length,
              leaf.length * .32f,
              [&](std::size_t i, float t, float w) {
                  const float a = std::abs(w);
                  if (t > 0 && t <= .15f && a < .03f) {
                      out.color[i] = Linear(92, 96, 48);
                      out.alpha[i] = 1;
                      out.height[i] = layer;
                      return;
                  }
                  if (t <= .10f || t >= 1)
                      return;
                  const float q = (t - .10f) / .90f;
                  const float half =
                      .30f * std::pow(std::max(0.f, std::sin(dm::kPi * std::pow(q, .80f))), .85f) *
                      (1 - .18f * q);
                  if (a >= half)
                      return;
                  const float rib = (t - a * .75f) * 7;
                  const bool vein = std::abs(rib - std::floor(rib) - .5f) < .09f;
                  const float edge = std::exp(-(half - a) * 22);
                  const float shade =
                      tone * (1 + .35f * w * lit - (vein ? .08f : 0.f) - .16f * edge);
                  const float mid = a < .02f ? 1.f : 0.f;
                  out.color[i] = Linear((78 + warm) * shade + 18 * mid,
                                        104 * shade + 16 * mid,
                                        42 * shade + 12 * mid);
                  out.alpha[i] = 1;
                  out.height[i] = layer + 3.f * (1 - a / half) - (vein ? .5f : 0.f) - mid;
                  out.occlusion[i] = 1 - .25f * edge;
              });
    }
    return out;
}

GeneratedTreeTexture Pack(const Layer& source) {
    GeneratedTreeTexture out;
    std::vector<glm::vec4> color(kTexels); // premultiplied
    std::vector<glm::vec4> normal(kTexels);
    std::vector<float> occlusion = source.occlusion;
    std::size_t covered = 0;
    glm::vec3 fill(0);
    for (int y = 0; y < kSide; ++y) {
        for (int x = 0; x < kSide; ++x) {
            const auto i = At(x, y);
            const float a = source.alpha[i];
            color[i] = glm::vec4(source.color[i] * a, a);
            covered += a >= .5f;
            fill += source.color[i] * a;
            // Slope only across texels of the same surface; a cutout edge is not a cliff.
            const auto slope = [&](std::size_t before, std::size_t after) {
                if (source.alpha[i] < .5f || source.alpha[before] < .5f ||
                    source.alpha[after] < .5f)
                    return 0.f;
                return std::clamp((source.height[after] - source.height[before]) * .5f, -1.f, 1.f);
            };
            normal[i] = glm::vec4(glm::normalize(glm::vec3(-slope(At(x - 1, y), At(x + 1, y)),
                                                           -slope(At(x, y - 1), At(x, y + 1)),
                                                           1)),
                                  a);
        }
    }
    fill /= static_cast<float>(std::max<std::size_t>(1, covered));
    const float coverage = static_cast<float>(covered) / static_cast<float>(kTexels);

    for (int mip = 0, side = kSide; mip < GeneratedTreeTexture::mips; ++mip, side /= 2) {
        const auto count = static_cast<std::size_t>(side) * static_cast<std::size_t>(side);
        // Averaging erodes a cutout. Scale each level so that the renderer's 0.5 test keeps
        // the coverage of level 0; otherwise distant crowns become transparent.
        float gain = 1;
        if (source.cutout && mip) {
            std::vector<float> alpha(count);
            for (std::size_t i = 0; i < count; ++i)
                alpha[i] = color[i].a;
            const auto kept = std::clamp<std::size_t>(
                static_cast<std::size_t>(coverage * static_cast<float>(count) + .5f), 1, count);
            std::nth_element(alpha.begin(),
                             alpha.begin() + static_cast<std::ptrdiff_t>(kept - 1),
                             alpha.end(),
                             std::greater<>());
            gain = .502f / std::max(1e-3f, alpha[kept - 1]);
        }
        for (std::size_t i = 0; i < count; ++i) {
            const auto& c = color[i];
            const auto rgb = c.a > 1e-4f ? glm::vec3(c) / c.a : fill;
            for (int k = 0; k < 3; ++k)
                out.albedo.push_back(Encode(rgb[k]));
            out.albedo.push_back(source.cutout ? Weight(c.a * gain) : 255);
            auto n = glm::vec3(normal[i]);
            n = glm::dot(n, n) > 1e-8f ? glm::normalize(n) : glm::vec3(0, 0, 1);
            for (int k = 0; k < 3; ++k)
                out.normal.push_back(Weight(n[k] * .5f + .5f));
            out.normal.push_back(255);
            out.surface.insert(out.surface.end(),
                               {Weight(occlusion[i]), Weight(source.roughness), 0, 255});
        }
        if (side == 1)
            break;
        const int half = side / 2;
        const auto shrink = [&](auto& values) {
            for (int y = 0; y < half; ++y)
                for (int x = 0; x < half; ++x) {
                    const auto from = static_cast<std::size_t>(2 * y * side + 2 * x);
                    const auto row = static_cast<std::size_t>(side);
                    values[static_cast<std::size_t>(y * half + x)] =
                        (values[from] + values[from + 1] + values[from + row] +
                         values[from + row + 1]) *
                        .25f;
                }
        };
        shrink(color);
        shrink(normal);
        shrink(occlusion);
    }
    return out;
}

// One part of a bush crown: where it stands, how wide it is and where its top ends, as shares
// of half the bush's width and of its height.
struct BushPart {
    float x, z, width, top, height;
};
struct BushCrown {
    std::array<BushPart, 5> parts;
    std::size_t count;
};

// Each bush has its own habit, so that a stand of them does not repeat one outline.
constexpr std::array<BushCrown, 6> kBushCrowns{{
    // A mound with one tall heart.
    {{{{-.05f, -.09f, .58f, .95f, .44f},
       {.33f, -.34f, .50f, .63f, .34f},
       {.16f, .36f, .57f, .73f, .36f},
       {-.19f, .32f, .59f, .79f, .36f},
       {-.27f, -.52f, .42f, .56f, .32f}}},
     5},
    // Leans to one side and steps down on the other.
    {{{{.32f, .10f, .58f, .95f, .43f},
       {-.26f, -.34f, .54f, .75f, .38f},
       {-.46f, .24f, .54f, .69f, .37f},
       {.12f, .47f, .51f, .64f, .33f}}},
     4},
    // Two heads with a saddle between them.
    {{{{-.40f, .10f, .52f, .95f, .44f},
       {.44f, -.12f, .52f, .82f, .41f},
       {.02f, -.46f, .50f, .63f, .34f},
       {.04f, .46f, .50f, .61f, .33f}}},
     4},
    // Steps that wind up around the stem.
    {{{{-.04f, .02f, .51f, .95f, .38f},
       {.42f, .14f, .50f, .76f, .34f},
       {-.02f, .50f, .48f, .62f, .32f},
       {-.46f, .02f, .50f, .58f, .31f},
       {.02f, -.48f, .50f, .58f, .32f}}},
     5},
    // An open ring of heads, lower in the middle.
    {{{{.44f, .22f, .50f, .95f, .42f},
       {-.24f, .46f, .50f, .70f, .37f},
       {-.46f, -.24f, .52f, .84f, .42f},
       {.24f, -.46f, .50f, .63f, .34f},
       {.0f, .0f, .46f, .58f, .32f}}},
     5},
    // One broad head over two shoulders.
    {{{{-.20f, .02f, .64f, .95f, .46f},
       {.46f, .28f, .50f, .66f, .36f},
       {.30f, -.46f, .51f, .72f, .38f}}},
     3},
}};

// A cluster of leaves cut out of the leaf texture: where it hangs on its twig and which way it
// grows there. Every card shows its cut at one scale, so no leaf is stretched.
struct LeafCut {
    std::array<glm::vec2, 4> corner;
    glm::vec2 stem, growth;
};
constexpr std::array<LeafCut, 3> kTwigCuts{{
    {{{{.320f, .624f}, {.748f, .624f}, {.619f, .990f}, {.440f, .990f}}}, {.510f, .624f}, {0, 1}},
    {{{{.511f, .442f}, {.725f, .211f}, {.972f, .401f}, {.794f, .656f}}},
     {.600f, .345f},
     {.970f, .243f}},
    {{{{.483f, .398f}, {.215f, .625f}, {.024f, .478f}, {.301f, .168f}}},
     {.400f, .290f},
     {-.930f, .368f}},
}};
// Seen from afar one card carries the whole spray, with leaves of the same size.
constexpr LeafCut kSprayCut{
    {{{.01f, .15f}, {.99f, .15f}, {.99f, .995f}, {.01f, .995f}}}, {.5f, .55f}, {0, 1}};
constexpr glm::vec2 kLeafMiddle{.506f, .488f}; // where the leaves of the texture are densest
constexpr glm::vec2 kShade{.2646f, .3018f};    // a texel of a leaf in the shade
constexpr glm::vec2 kLeaf{.3838f, .3173f};     // and one in the mean colour of all leaves
constexpr glm::vec2 kTwigBark{.5f, .05f};
constexpr float kLeafTexture = .337f; // side of the texture, as a share of the bush's height

// What one mesh level is made of. The coarser ones have no wood and fewer, larger cards, so more
// of their closed body shows between the leaves.
struct BushDetail {
    std::size_t triangles; // the most the level may have
    bool is_near, leaves;
    float body; // closed inside, as a share of each crown part
    unsigned bodyAround;
    float bodyShade; // turns the light of the body from the sky to the ground
};
constexpr std::array<BushDetail, kBushMeshLevels> kBushDetails{{
    {1600, true, true, .58f, 5, 0},
    {400, false, true, .64f, 4, .35f},
    {120, false, true, 1.02f, 4, .35f},
    {36, false, false, 1.04f, 7, .30f},
}};
constexpr std::size_t kBushTwigs = 96;     // branch ends with a tuft of leaves
constexpr std::size_t kBushBareTwigs = 24; // those that show their wood
constexpr float kInnerLeaves = .72f;       // how far out the leaves over the near body lie

std::size_t Triangles(const MeshPayload& mesh) {
    return mesh.indices.size() / 3;
}

// Leaves turn to the sky: a normal levels off smoothly before it points down into the dark.
glm::vec3 LeafNormal(const glm::vec3& out, const glm::vec3& facing, float shade) {
    constexpr float least = .25f;
    auto normal = out + facing * .30f + kUp * .42f;
    normal.y =
        .5f * (normal.y + least + dm::Sqrt((normal.y - least) * (normal.y - least) + .04f)) - shade;
    return glm::normalize(normal);
}

void AddQuad(MeshPayload& mesh, const std::array<Vertex, 4>& corners) {
    const auto first = static_cast<std::uint32_t>(mesh.vertices.size());
    mesh.vertices.insert(mesh.vertices.end(), corners.begin(), corners.end());
    for (const unsigned index : {0u, 1u, 2u, 0u, 2u, 3u})
        mesh.indices.push_back(first + index);
}

struct LeafCard {
    glm::vec3 base, along, facing; // where it hangs, where it grows and where it looks
    glm::vec3 out;                 // away from the middle of its part of the crown
    float scale;                   // metres per side of the texture
    float shade;                   // deeper cards are darker
    bool mirrored;
};

void AddCard(MeshPayload& mesh, const LeafCard& card, const LeafCut& cut, float floor) {
    auto facing = card.facing - card.along * glm::dot(card.facing, card.along);
    facing = glm::dot(facing, facing) < 1e-5f ? Level(card.along) : glm::normalize(facing);
    const auto x = glm::cross(card.along, facing) * (card.mirrored ? -1.f : 1.f);
    std::array<Vertex, 4> corners;
    float lowest = floor;
    for (std::size_t k = 0; k < corners.size(); ++k) {
        const auto q = cut.corner[k] - cut.stem;
        const float up = glm::dot(q, cut.growth);
        const float over = q.x * cut.growth.y - q.y * cut.growth.x;
        // Folded along one diagonal, so that a card seen on edge is still a tuft.
        const float fold = k % 2 ? .055f : 0.f;
        const auto at = card.base + (card.along * up + x * over - facing * fold) * card.scale;
        lowest = std::min(lowest, at.y);
        corners[k] = {at, LeafNormal(card.out, facing, card.shade), cut.corner[k]};
    }
    for (auto& corner : corners) // lies on the soil instead of growing into it
        corner.pos.y += floor - lowest;
    AddQuad(mesh, corners);
}

// Bare wood as one or two crossed strips.
void AddStrips(MeshPayload& mesh,
               const glm::vec3& from,
               const glm::vec3& to,
               float thick,
               float thin,
               bool crossed,
               const glm::vec2& bark) {
    const auto side = Level(glm::normalize(to - from));
    const auto over = glm::cross(side, glm::normalize(to - from));
    const auto normal = glm::normalize(over + kUp * .05f);
    const auto strip = [&](const glm::vec3& w) {
        AddQuad(mesh,
                {{{from - w * thick, normal, bark},
                  {from + w * thick, normal, bark},
                  {to + w * thin, normal, bark},
                  {to - w * thin, normal, bark}}});
    };
    strip(side);
    if (crossed)
        strip(over);
}

struct CrownPart {
    glm::vec3 center, radius;

    glm::vec3 at(const glm::vec3& way, float share, float floor) const {
        auto point = center + way * radius * share;
        point.y = std::max(point.y, floor);
        return point;
    }
    // Zero in the middle and one on the surface.
    float depth(const glm::vec3& point) const {
        return glm::length((point - center) / radius);
    }
};

glm::vec3 BallPoint(unsigned ring, unsigned rings, float step, unsigned around, float spin) {
    const float tilt = dm::kPi * static_cast<float>(ring) / static_cast<float>(rings);
    const float turn = spin + dm::kTwoPi * (step + .5f * static_cast<float>(ring % 2)) /
                                  static_cast<float>(around);
    const float flat = dm::Sin(tilt);
    return {dm::Cos(turn) * flat, dm::Cos(tilt), dm::Sin(turn) * flat};
}

// The closed inside of one crown part: two staggered rings under a lid, or under a
// tip where it can be seen. No sky shows through it. Near it is only the shade between the leaves.
// Farther off it carries their light.
void AddBody(MeshPayload& mesh,
             const CrownPart& part,
             const BushDetail& detail,
             unsigned around,
             float spin,
             float floor) {
    const glm::vec2 upper = detail.is_near ? glm::vec2(.66f, .75f) : glm::vec2(.84f, .54f);
    const glm::vec2 lower = detail.is_near ? glm::vec2(.88f, -.47f) : glm::vec2(.84f, -.66f);
    const auto first = static_cast<std::uint32_t>(mesh.vertices.size());
    for (unsigned ring = 0; ring < 2; ++ring)
        for (unsigned k = 0; k < around; ++k) {
            const float turn = spin + dm::kTwoPi *
                                          (static_cast<float>(k) + .5f * static_cast<float>(ring)) /
                                          static_cast<float>(around);
            const auto rim = ring == 0 ? upper : lower;
            const glm::vec3 out(dm::Cos(turn) * rim.x, rim.y, dm::Sin(turn) * rim.x);
            mesh.vertices.push_back({part.at(out, detail.body, floor + .01f),
                                     detail.is_near ? glm::normalize(glm::vec3(out.x, .1f, out.z))
                                                    : LeafNormal(out, out, detail.bodyShade),
                                     detail.bodyShade > 0 ? kLeaf : kShade});
        }
    const auto triangle = [&](std::uint32_t a, std::uint32_t b, std::uint32_t c) {
        mesh.indices.insert(mesh.indices.end(), {first + a, first + b, first + c});
    };
    if (detail.is_near) {
        for (unsigned k = 0; k + 2 < around; ++k)
            triangle(0, k + 2, k + 1);
    } else {
        mesh.vertices.push_back({part.at(kUp, .94f * detail.body, floor), kUp, kLeaf});
        for (unsigned k = 0; k < around; ++k)
            triangle(2 * around, (k + 1) % around, k);
    }
    for (unsigned k = 0; k < around; ++k) {
        const auto next = (k + 1) % around;
        triangle(k, next, around + k);
        triangle(next, around + next, around + k);
    }
}

// One skin over the whole crown, for a bush of a few pixels: rings around the stem that follow the
// outermost part in every direction.
void AddSkin(MeshPayload& mesh,
             const std::vector<CrownPart>& crown,
             const BushDetail& detail,
             const glm::vec3& foot,
             float tall,
             float spin) {
    constexpr std::array<float, 3> rises{.9f, .28f, -.38f};
    const auto middle = foot + kUp * (.42f * tall);
    const unsigned around = detail.bodyAround;
    const auto first = static_cast<std::uint32_t>(mesh.vertices.size());
    const auto add = [&](const glm::vec3& way) {
        float reach = .2f * tall;
        for (const auto& part : crown) { // where the way leaves the part
            const auto from = (middle - part.center) / part.radius, step = way / part.radius;
            const float a = glm::dot(step, step), b = glm::dot(from, step);
            const float inside = b * b - a * (glm::dot(from, from) - 1);
            if (inside > 0)
                reach = std::max(reach, (dm::Sqrt(inside) - b) / a);
        }
        auto at = middle + way * (reach * detail.body);
        at.y = std::max(at.y, foot.y);
        mesh.vertices.push_back({at, LeafNormal(way, way, detail.bodyShade), kLeaf});
    };
    for (unsigned ring = 0; ring < rises.size(); ++ring)
        for (unsigned k = 0; k < around; ++k) {
            const float turn =
                spin + dm::kTwoPi * (static_cast<float>(k) + .5f * static_cast<float>(ring % 2)) /
                           static_cast<float>(around);
            // An uneven top ring, or the crown would end in a flat lid.
            const float uneven = ring == 0 ? (k % 2 ? .25f : -.25f) : 0.f;
            add(glm::normalize(glm::vec3(dm::Cos(turn), rises[ring] + uneven, dm::Sin(turn))));
        }
    add(kUp);
    const auto triangle = [&](unsigned a, unsigned b, unsigned c) {
        mesh.indices.insert(mesh.indices.end(), {first + a, first + b, first + c});
    };
    for (unsigned k = 0; k < around; ++k) {
        const unsigned next = (k + 1) % around;
        triangle(3 * around, next, k);
        triangle(k, next, around + k);
        triangle(next, around + next, around + k);
        triangle(around + k, around + next, 2 * around + next);
        triangle(around + k, 2 * around + next, 2 * around + k);
    }
}

// Inner leaves just over the body, at the leaf size of the twigs.
void AddShell(MeshPayload& mesh, const CrownPart& part, float scale, float floor, Rng& rng) {
    constexpr unsigned around = 6, rings = 4;
    const float spin = rng.next_range(0.f, dm::kTwoPi);
    for (unsigned ring = 0; ring < rings; ++ring)
        for (unsigned k = 0; k < around; ++k) {
            const auto step = static_cast<float>(k);
            const std::array ways{BallPoint(ring, rings, step, around, spin),
                                  BallPoint(ring, rings, step + 1, around, spin),
                                  BallPoint(ring + 1, rings, step + 1, around, spin),
                                  BallPoint(ring + 1, rings, step, around, spin)};
            std::array<glm::vec3, 4> at;
            for (std::size_t c = 0; c < at.size(); ++c)
                at[c] = part.at(ways[c], kInnerLeaves, floor + .01f);
            // The caps are triangles: two of their corners are the pole.
            const std::array<unsigned, 6> order{0, 1, 2, 0, 2, 3};
            for (unsigned half = 0; half < 2; ++half) {
                if ((ring == 0 && half == 0) || (ring + 1 == rings && half == 1))
                    continue;
                const auto a = at[order[half * 3]], b = at[order[half * 3 + 1]],
                           c = at[order[half * 3 + 2]];
                const auto across = glm::cross(b - a, c - a);
                if (glm::dot(across, across) < 1e-12f)
                    continue; // flat on the soil
                const auto middle = (a + b + c) / 3.f;
                const auto plane = glm::normalize(across);
                const auto side = Level(plane), over = glm::cross(side, plane);
                const float roll = rng.next_range(0.f, dm::kTwoPi);
                const float cosine = dm::Cos(roll) / scale, sine = dm::Sin(roll) / scale;
                for (unsigned corner = half * 3; corner < half * 3 + 3; ++corner) {
                    const auto& p = at[order[corner]];
                    const float u = glm::dot(p - middle, side), v = glm::dot(p - middle, over);
                    const auto& way = ways[order[corner]];
                    mesh.indices.push_back(static_cast<std::uint32_t>(mesh.vertices.size()));
                    mesh.vertices.push_back(
                        {p,
                         glm::normalize(glm::vec3(way.x, .22f, way.z)),
                         kLeafMiddle + glm::vec2(u * cosine - v * sine, u * sine + v * cosine)});
                }
            }
        }
}

// Grows one mesh of a bush: stems from one foot, boughs to every part of the crown, twigs to
// the light and a tuft of leaves on each of them.
class BushGrowth {
public:
    BushGrowth(const BushDetail& detail,
               const std::vector<CrownPart>& crown,
               const glm::vec3& foot,
               float tall,
               Rng rng)
        : m_detail(detail)
        , m_crown(crown)
        , m_foot(foot)
        , m_tall(tall)
        , m_rng(rng) {}

    MeshPayload grow() {
        if (!m_detail.leaves) {
            AddSkin(m_mesh, m_crown, m_detail, m_foot, m_tall, m_rng.next_range(0.f, dm::kTwoPi));
            return std::move(m_mesh);
        }
        for (const auto& part : m_crown) {
            AddBody(m_mesh,
                    part,
                    m_detail,
                    m_detail.bodyAround,
                    m_rng.next_range(0.f, dm::kTwoPi),
                    m_foot.y);
            if (m_detail.is_near)
                AddShell(m_mesh, part, leaf() * 1.08f, m_foot.y, m_rng);
        }
        if (m_detail.is_near) {
            grow_wood();
            grow_twigs();
        }
        fill();
        return std::move(m_mesh);
    }

private:
    struct Spot {
        glm::vec3 at{0}, way{0}; // the point and its direction from the middle of its part
        std::size_t part = 0;
        float share = 0; // of the part's radius
    };
    static constexpr std::size_t kBoughs = 4;

    const BushDetail& m_detail;
    const std::vector<CrownPart>& m_crown;
    glm::vec3 m_foot;
    float m_tall;
    Rng m_rng;
    MeshPayload m_mesh;
    std::vector<std::array<glm::vec3, kBoughs>> m_boughs;
    std::vector<glm::vec3> m_leaves; // the middle of every card
    std::size_t m_cuts = 0;

    float leaf() const {
        return kLeafTexture * m_tall;
    }

    bool room(std::size_t triangles) const {
        return Triangles(m_mesh) + triangles <= m_detail.triangles;
    }

    void grow_wood() {
        for (const auto& part : m_crown) {
            const float lean = m_rng.next_range(0.f, dm::kTwoPi);
            const auto root =
                m_foot + glm::vec3(dm::Cos(lean), 0, dm::Sin(lean)) * (.030f * m_tall);
            const auto fork = glm::mix(root, part.center, .62f);
            AddStrips(m_mesh, root, fork, .009f * m_tall, .006f * m_tall, true, kShade);
            const float spin = m_rng.next_range(0.f, dm::kTwoPi);
            auto& boughs = m_boughs.emplace_back();
            for (std::size_t b = 0; b < kBoughs; ++b) {
                const float stray = m_rng.next_range(-.2f, .2f);
                const float turn = spin + dm::kTwoPi * (static_cast<float>(b) + stray) / kBoughs;
                const float rise = b == 0 ? .45f : m_rng.next_range(-.25f, .3f);
                boughs[b] =
                    part.at({dm::Cos(turn) * .45f, rise, dm::Sin(turn) * .45f}, 1, m_foot.y);
                AddStrips(
                    m_mesh, fork, boughs[b], .007f * m_tall, .005f * m_tall, false, kTwigBark);
            }
        }
    }

    // The open spot of the crown that is farthest from everything in `taken`.
    Spot widest_gap(const std::vector<glm::vec3>& taken, float inner, float outer, int tries) {
        float area = 0;
        for (const auto& part : m_crown)
            area += part.radius.x * part.radius.y;
        Spot best;
        float widest = -1;
        for (int attempt = 0; attempt < tries; ++attempt) {
            Spot spot;
            float pick = m_rng.next_range(0.f, area);
            for (; spot.part + 1 < m_crown.size(); ++spot.part)
                if ((pick -= m_crown[spot.part].radius.x * m_crown[spot.part].radius.y) < 0)
                    break;
            const auto& part = m_crown[spot.part];
            const float rise = m_rng.next_range(-.97f, 1.f);
            const float turn = m_rng.next_range(0.f, dm::kTwoPi);
            const float flat = dm::Sqrt(1 - rise * rise);
            const float soil = m_rng.next_range(.05f, .12f) * m_tall;
            spot.share = m_rng.next_range(inner, outer);
            spot.way = {dm::Cos(turn) * flat, rise, dm::Sin(turn) * flat};
            spot.at = part.center + spot.way * part.radius * spot.share;
            if (spot.at.y < m_foot.y + .06f * m_tall) {
                if (flat < .35f)
                    continue; // under the bush
                spot.at.y = m_foot.y + soil;
            }
            bool buried = false;
            for (std::size_t other = 0; other < m_crown.size(); ++other)
                buried |= other != spot.part && m_crown[other].depth(spot.at) < inner - .03f;
            if (buried)
                continue;
            float gap = 1e9f;
            for (const auto& there : taken)
                gap = std::min(gap, glm::distance(there, spot.at));
            if (gap > widest) {
                widest = gap;
                best = spot;
            }
        }
        return best;
    }

    void grow_twigs() {
        std::vector<glm::vec3> tips;
        std::vector<Spot> spots;
        const float first = m_rng.next_range(0.f, dm::kTwoPi);
        constexpr std::size_t low = 7;
        for (std::size_t i = 0; i < kBushTwigs; ++i) {
            Spot spot;
            if (i < low) { // around the foot, down to the soil
                const float stray = m_rng.next_range(-.3f, .3f);
                const float turn = first + dm::kTwoPi * (static_cast<float>(i) + stray) / low;
                const float away = m_rng.next_range(.12f, .20f);
                const float up = m_rng.next_range(.07f, .16f);
                spot.way = {dm::Cos(turn), 0, dm::Sin(turn)};
                spot.at = m_foot + glm::vec3(spot.way.x * away, up, spot.way.z * away) * m_tall;
                spot.share = .9f;
                for (std::size_t p = 1; p < m_crown.size(); ++p)
                    if (m_crown[p].depth(spot.at) < m_crown[spot.part].depth(spot.at))
                        spot.part = p;
            } else {
                spot = widest_gap(tips, .86f, 1.02f, 40);
            }
            tips.push_back(spot.at);
            spots.push_back(spot);
        }
        // The wood shows where a twig stands alone.
        std::vector<std::pair<float, std::size_t>> alone;
        for (std::size_t i = 0; i < tips.size(); ++i) {
            std::vector<float> apart;
            for (const auto& other : tips)
                apart.push_back(glm::distance(other, tips[i]));
            std::nth_element(apart.begin(), apart.begin() + 3, apart.end()); // the third nearest
            alone.push_back({-apart[3], i});
        }
        std::sort(alone.begin(), alone.end());
        std::vector<bool> bare(tips.size());
        for (std::size_t i = 0; i < std::min(kBushBareTwigs, alone.size()); ++i)
            bare[alone[i].second] = true;
        for (std::size_t i = 0; i < spots.size(); ++i)
            grow_tuft(spots[i], bare[i]);
    }

    // A few leaf clusters laid around a twig end like shingles, and a pair of crossed ones that
    // go on where the twig ends.
    void grow_tuft(const Spot& spot, bool wood) {
        const auto& part = m_crown[spot.part];
        const auto& boughs = m_boughs[spot.part];
        const auto from = *std::min_element(
            boughs.begin(), boughs.end(), [&](const glm::vec3& a, const glm::vec3& b) {
                return glm::distance(a, spot.at) < glm::distance(b, spot.at);
            });
        const auto out = glm::normalize(spot.way / part.radius);
        const auto twig = glm::normalize(spot.at - from);
        if (wood)
            AddStrips(m_mesh, from, spot.at, .008f * m_tall, .007f * m_tall, true, kTwigBark);
        const auto side = Level(out), over = glm::cross(side, out);
        const float spin = m_rng.next_range(0.f, dm::kTwoPi);
        const float low = glm::clamp(1 - (spot.at.y - m_foot.y) / (.30f * m_tall), 0.f, 1.f);
        constexpr int shingles = 3;
        for (int c = 0; c < shingles; ++c) {
            const float stray = m_rng.next_range(-.25f, .25f);
            const float turn = spin + dm::kTwoPi * (static_cast<float>(c) + stray) / shingles;
            const auto sideways = side * dm::Cos(turn) + over * dm::Sin(turn);
            const float open = m_rng.next_range(.15f, .50f);
            const float rise = m_rng.next_range(.15f, .6f) * (1 - 1.7f * low);
            const float back = m_rng.next_range(.1f, .5f);
            const auto along = glm::normalize(sideways + out * open + kUp * rise);
            add_leaves(spot,
                       spot.at + (sideways * .07f - twig * (back * .33f) - along * .05f) * leaf(),
                       along,
                       out + jitter(.45f));
        }
        const float open = m_rng.next_range(1.1f, 1.8f);
        const float rise = m_rng.next_range(.15f, .6f) * (1 - 1.7f * low);
        const auto along =
            glm::normalize(side * dm::Cos(spin) + over * dm::Sin(spin) + out * open + kUp * rise);
        const auto base = spot.at - twig * (leaf() * .12f);
        const auto face = Level(along);
        const float roll = m_rng.next_range(0.f, dm::kPi);
        const auto facing = face * dm::Cos(roll) + glm::cross(face, along) * dm::Sin(roll);
        add_leaves(spot, base, along, facing);
        add_leaves(spot, base, along, glm::cross(facing, along));
    }

    glm::vec3 jitter(float most) {
        const float x = m_rng.next_range(-most, most);
        const float y = m_rng.next_range(0.f, most);
        return {x, y, m_rng.next_range(-most, most)};
    }

    void add_leaves(const Spot& spot,
                    const glm::vec3& base,
                    const glm::vec3& along,
                    const glm::vec3& facing) {
        const float scale = leaf() * m_rng.next_range(.94f, 1.f);
        const bool mirrored = m_rng.next_unit() < .5f;
        const auto& cut = m_detail.is_near ? kTwigCuts[m_cuts++ % kTwigCuts.size()] : kSprayCut;
        AddCard(m_mesh,
                {base,
                 along,
                 facing,
                 glm::normalize(spot.way / m_crown[spot.part].radius),
                 scale,
                 std::max(0.f, .73f * (1.04f - spot.share)),
                 mirrored},
                cut,
                m_foot.y);
        m_leaves.push_back(base + along * (m_detail.is_near ? .2f * leaf() : 0));
    }

    // Single cards over the widest gaps left, until the level is as fine as it may be. Far cards
    // are the whole crown: every other one stands out of it for a leafy outline, or every one
    // where there are few.
    void fill() {
        const bool sparse = m_detail.triangles < 200; // too few cards to hide the body
        for (int card = 0; room(2); ++card) {
            const bool stands = !m_detail.is_near && (sparse || card % 2);
            const auto spot = m_detail.is_near ? widest_gap(m_leaves, .72f, .86f, 90)
                              : sparse         ? widest_gap(m_leaves, .84f, .96f, 40)
                                               : widest_gap(m_leaves, .80f, .92f, 40);
            const auto out = glm::normalize(spot.way / m_crown[spot.part].radius);
            const auto side = Level(out), over = glm::cross(side, out);
            const float turn = m_rng.next_range(0.f, dm::kTwoPi);
            const float open = stands ? m_rng.next_range(.8f, 1.4f) : m_rng.next_range(.05f, .2f);
            const auto along =
                glm::normalize(side * dm::Cos(turn) + over * dm::Sin(turn) + out * open);
            const auto facing = out + jitter(.18f);
            add_leaves(
                spot, spot.at - along * (m_detail.is_near ? .2f * leaf() : 0), along, facing);
        }
    }
};

} // namespace

std::array<MeshPayload, kBushMeshLevels> GenerateBush(std::span<const BushLobe> lobes,
                                                      const glm::vec3& lo,
                                                      const glm::vec3& hi,
                                                      std::uint64_t seed) {
    std::array<MeshPayload, kBushMeshLevels> levels;
    if (lobes.empty())
        return levels;
    // Leaves over the whole scattered box, which is about twice as wide as it is tall, would lie
    // on the ground like a mat.
    constexpr float width = .72f;
    const glm::vec3 foot((lo.x + hi.x) * .5f, std::min(lo.y, 0.f), (lo.z + hi.z) * .5f);
    const float tall = hi.y - foot.y;
    const auto half = (hi - lo) * (.5f * width);
    const auto& habit = kBushCrowns[seed % kBushCrowns.size()];
    std::vector<CrownPart> crown;
    for (const auto& part : std::span(habit.parts).first(habit.count))
        crown.push_back(
            {foot + glm::vec3(part.x * half.x, (part.top - part.height) * tall, part.z * half.z),
             {part.width * half.x, part.height * tall, part.width * half.z}});

    for (std::size_t level = 0; level < levels.size(); ++level) {
        auto& mesh = levels[level];
        mesh = BushGrowth(kBushDetails[level],
                          crown,
                          foot,
                          tall,
                          Rng::seeded(kBushStream, seed * kBushMeshLevels + level))
                   .grow();
        // A placed bush keeps the height it was scattered with and stays inside its box.
        float from = 1e9f, to = -1e9f;
        for (const auto& vertex : mesh.vertices) {
            from = std::min(from, vertex.pos.y);
            to = std::max(to, vertex.pos.y);
        }
        for (auto& vertex : mesh.vertices) {
            vertex.pos.y = foot.y + (vertex.pos.y - from) * (tall / (to - from));
            vertex.pos = glm::clamp(vertex.pos, glm::min(lo, foot), hi);
        }
    }
    return levels;
}

std::vector<Canopy> GenerateTrees() {
    std::vector<Canopy> trees;
    trees.reserve(kRecipes.size());
    for (const auto& recipe : kRecipes)
        trees.push_back(Build(recipe));
    return trees;
}

GeneratedTreeTexture GenerateTreeTexture(std::string_view name) {
    if (name == "trunk_bark")
        return Pack(Bark(5, {88, 76, 62}, 5));
    if (name == "branch_bark")
        return Pack(Bark(9, {96, 82, 64}, 3));
    if (name == "leaf_spray")
        return Pack(LeafSpray());
    throw std::invalid_argument("unknown generated tree texture " + std::string(name));
}

} // namespace Luminumbra::Rendering
