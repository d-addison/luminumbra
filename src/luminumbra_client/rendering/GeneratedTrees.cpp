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

// Sprays per mesh level. A coarser level keeps the first sprays of the finer one and enlarges
// them, so the leaf area, and with it the colour and light of a far bush, stays the same.
constexpr std::array<std::size_t, kBushMeshLevels> kBushSprays{72, 28, 18};
// The sprays grow in rings of six. One ring stands upright inside the body.
constexpr std::size_t kBushRing = 6, kUprightRing = 2;
constexpr float kBushSpray = .501f;
// Share of the scattered box that the leaves fill sideways. The box is more than twice as wide
// as it is tall, and leaves spread over all of it lie on the ground like a mat.
constexpr float kBushWidth = .76f;

// One rounded mass of leaves. A bush is a few of them grown together, so its outline has
// shoulders and dents, not the clipped dome of a hedge.
struct BushMass {
    glm::vec3 center, radius;
};

// How far the leaves reach from the heart in one direction, and the mass that ends there.
std::pair<float, std::size_t>
BushReach(std::span<const BushMass> masses, const glm::vec3& heart, const glm::vec3& way) {
    std::pair<float, std::size_t> best{0.f, 0};
    for (std::size_t i = 0; i < masses.size(); ++i) {
        const auto d = way / masses[i].radius;
        const auto o = (heart - masses[i].center) / masses[i].radius;
        const float a = glm::dot(d, d), b = glm::dot(o, d);
        const float root = b * b - a * (glm::dot(o, o) - 1);
        if (root <= 0)
            continue;
        const float reach = (dm::Sqrt(root) - b) / a;
        if (reach > best.first)
            best = {reach, i};
    }
    return best;
}

// One spray on the body of a bush. It climbs the side with its face outwards. The normals are
// those of its rounded mass: the crown takes the sun, and the skirt and the dents stay deeper.
Spray BushSpray(const glm::vec3& middle,
                const glm::vec3& out,
                const glm::vec3& heart,
                float height,
                bool loose,
                bool skirt,
                Rng& rng) {
    const auto across = glm::normalize(glm::cross(kUp, Level(out)));
    const float splay = loose ? rng.next_range(.5f, .9f) : rng.next_range(-.10f, .34f);
    // The skirt lies along the soil: a spray that stands on its stem leaves a gap at each side.
    const float tilt = rng.next_range(-.7f, .7f);
    const float lean = skirt ? tilt * 1.741f : tilt;
    const auto y = glm::normalize(glm::cross(out, across) + across * lean + out * splay);
    const auto facing = glm::normalize(out - y * glm::dot(out, y));
    const auto x = glm::cross(y, facing);
    const float size = kBushSpray * rng.next_range(.8f, 1.15f);

    // The same folded kite as a tree spray.
    Spray spray{};
    constexpr std::array<glm::vec3, 4> corner{
        glm::vec3(0, -.5f, 0), {.5f, -.08f, -.17f}, {0, .5f, -.05f}, {-.5f, -.08f, -.17f}};
    for (std::size_t k = 0; k < corner.size(); ++k) {
        const auto& c = corner[k];
        spray.position[k] = middle + (y * c.y + x * c.x + facing * c.z) * size;
        auto normal = glm::normalize(spray.position[k] - heart) + facing * .35f +
                      kUp * glm::mix(.27f, .46f, height);
        // Below a shoulder a rounded mass faces the soil. Leaves there still turn to the sky, so
        // the normal levels off smoothly before it points down into the dark.
        const float least = .25f;
        normal.y =
            .5f * (normal.y + least + dm::Sqrt((normal.y - least) * (normal.y - least) + .04f));
        spray.normal[k] = glm::normalize(normal);
    }
    return spray;
}

} // namespace

std::array<MeshPayload, kBushMeshLevels> GenerateBush(std::span<const BushLobe> lobes,
                                                      const glm::vec3& lo,
                                                      const glm::vec3& hi,
                                                      std::uint64_t seed) {
    std::array<MeshPayload, kBushMeshLevels> levels;
    if (lobes.empty())
        return levels;
    // One raised body that stands on the soil. The lobes only swell its sides.
    auto rng = Rng::seeded(kBushStream, seed);
    const float floor = std::min(lo.y, 0.f);
    const float tall = hi.y - std::max(lo.y, 0.f);
    const float wide = .5f * kBushWidth * rng.next_range(.94f, 1.f);
    const float deep = .5f * kBushWidth * rng.next_range(.94f, 1.f);
    const glm::vec3 half(wide * (hi.x - lo.x), .62f * tall, deep * (hi.z - lo.z));
    const glm::vec3 heart((lo.x + hi.x) * .5f, hi.y - half.y, (lo.z + hi.z) * .5f);

    // A core that closes every side, and smaller masses around it at uneven heights.
    std::vector<BushMass> masses{{heart - glm::vec3(0, half.y * .10f, 0), half * .641f}};
    // The foot. It is widest close to the soil, so the leaves stand on the ground all around.
    masses.push_back({glm::vec3(heart.x, floor + .10f * tall, heart.z),
                      glm::vec3(half.x * .9f, .484f * tall, half.z * .9f)});
    const std::size_t shoulders = 3 + seed % 3;
    const float first = rng.next_range(0.f, 6.2831853f);
    for (std::size_t i = 0; i < shoulders; ++i) {
        const float turn = first + (static_cast<float>(i) + rng.next_range(-.25f, .25f)) *
                                       6.2831853f / static_cast<float>(shoulders);
        const float size = rng.next_range(.352f, .585f);
        const float rise = i == 0 ? .525f : rng.next_range(-.348f, .258f);
        const float away = i == 0 ? .053f : 1.074f - size;
        masses.push_back(
            {heart + half * glm::vec3(dm::Cos(turn) * away, rise, dm::Sin(turn) * away),
             half * glm::vec3(size, size * (1 - rng.next_range(0.f, .1f)), size)});
    }

    // The masses lean to one side. The upright sprays stand around the middle of what grew.
    glm::vec3 least(heart), most(heart);
    for (const auto& body : masses) {
        least = glm::min(least, body.center - body.radius);
        most = glm::max(most, body.center + body.radius);
    }
    const glm::vec3 hub((least.x + most.x) * .5f, heart.y, (least.z + most.z) * .5f);

    struct Leaves {
        Spray spray;
        float depth, lift; // as shares of the reach: where the spray lies and where its tip ends
    };
    std::vector<Leaves> sprays;
    sprays.reserve(kBushSprays[0]);
    for (std::size_t i = 0; i < kBushSprays[0]; ++i) {
        // Rings of six, one spray in each sixth of the turn, in the skirt or in the crown. A
        // coarse level keeps only the first rings, so those must already close every side.
        constexpr std::array<int, kBushRing> sixths{0, 3, 1, 4, 2, 5};
        constexpr std::array crown{false, true, true, false};
        const std::size_t ring = i / kBushRing;
        // The first rings stay in their sixths, the crown staggered over the gaps of the skirt.
        // Later rings fill what is left.
        const float stray = ring < 3 ? .12f : .35f;
        const float stagger = ring == 0 ? -.2f : ring == 1 ? .2f : 0.f;
        const float turn = 6.2831853f / 6 *
                           (static_cast<float>(sixths[i % kBushRing]) + .5f + stagger +
                            rng.next_range(-stray, stray));
        const bool skirt = ring % 4 == 0 || ring == 3;
        const float part = (static_cast<float>(i) + .5f) * .5698403f;
        const float level = part - std::floor(part);
        const float rise = crown[ring % crown.size()]
                               ? glm::mix(.564f, .98f, level)
                               : glm::mix(skirt ? -.62f : -.48f, skirt ? -.30f : .27f, level);
        const float flat = dm::Sqrt(std::max(0.f, 1 - rise * rise));
        const glm::vec3 round(dm::Cos(turn) * flat, rise, dm::Sin(turn) * flat);
        float swell = 0;
        for (const auto& lobe : lobes) {
            const glm::vec3 to(lobe.center.x - heart.x, 0, lobe.center.z - heart.z);
            const float reach = glm::dot(to, to);
            if (reach > 1e-6f)
                swell = std::max(swell, glm::dot(round, to) / dm::Sqrt(reach));
        }
        // The tips of some sprays stand clear of the body and break its edge.
        const bool loose = !skirt && ring >= 3 && i % 3 == 1 && rise < .3f;
        const auto way = round * half;
        const auto [reach, mass] = BushReach(masses, heart, way);
        float depth = rng.next_range(.86f, 1.f), lift = 0;
        if (ring == kUprightRing) {
            // Every other upright spray grows out of the body, high or low, and breaks the
            // outline. The others stay inside and close it. Here the lift is a slope.
            depth = i % 2 == 0 ? rng.next_range(.924f, 1.26f) : rng.next_range(.783f, .837f);
            lift = rng.next_range(.369f, .7f);
        } else {
            lift = depth * (loose ? 1.272f : rng.next_range(1.f, skirt ? 1.03f : 1.12f));
        }
        const auto middle = heart + way * (reach * depth + .06f * swell);
        const auto& body = masses[mass];
        sprays.push_back({BushSpray(middle,
                                    glm::normalize((middle - body.center) / body.radius / half),
                                    body.center - glm::vec3(0, body.radius.y * .6f, 0),
                                    glm::clamp((middle.y - floor) / (hi.y - floor), 0.f, 1.f),
                                    loose,
                                    skirt,
                                    rng),
                          depth,
                          lift});
    }

    // A placed bush keeps the height it was scattered with, stays inside its box, and its
    // lowest leaves reach the soil.
    for (std::size_t level = 0; level < levels.size(); ++level) {
        const float grow =
            dm::Sqrt(static_cast<float>(kBushSprays[0]) / static_cast<float>(kBushSprays[level]));
        auto& mesh = levels[level];
        for (std::size_t i = 0; i < kBushSprays[level]; ++i) {
            auto [spray, depth, lift] = sprays[i];
            // A shell of leaves alone is hollow: a spray seen on edge has the sky behind it.
            // One ring stands upright between the stem and the shell, and fills the outline
            // from every side. It is as large as the bush at each level.
            if (i / kBushRing == kUprightRing) {
                const float turn = 6.2831853f / 6 * (static_cast<float>(i % kBushRing) + .251f);
                const glm::vec3 side(dm::Cos(turn), 0, dm::Sin(turn));
                const auto edge = [&](float along, float rise, float out) {
                    const auto way = glm::normalize(side * along + kUp * rise) * half;
                    auto at = hub + way * (BushReach(masses, hub, way).first * out);
                    at.y = std::max(at.y, floor);
                    return at;
                };
                // The bare stem starts behind the middle, inside the body.
                auto root = hub - side * half * .094f;
                auto low = glm::mix(hub, edge(1, -.62f, .92f), .884f);
                root.y = low.y = floor;
                spray.position = {root, low, edge(1, lift, depth), edge(.097f, 1, .86f)};
                for (std::size_t k = 0; k < 4; ++k)
                    spray.normal[k] =
                        glm::normalize(glm::normalize(spray.position[k] - hub) * .6f + kUp * .8f);
                AddSpray(mesh, spray);
                continue;
            }
            const auto middle = (spray.position[0] + spray.position[2]) * .5f;
            // Lay the spray around the body like a hand on a ball: every corner follows the
            // masses under it, and only the tip may lift off. A flat spray stands free of the
            // bush at its edges, with the sky behind it.
            for (std::size_t k = 0; k < spray.position.size(); ++k) {
                auto& corner = spray.position[k];
                corner = middle + (corner - middle) * grow;
                const auto from = (corner - heart) / half;
                const auto way = from / std::max(glm::length(from), 1e-3f) * half;
                const float reach = BushReach(masses, heart, way).first;
                corner = heart + way * (reach * (k == 2 ? lift : k == 0 ? depth * .701f : depth));
                // What would grow into the soil spreads over it and closes the ground edge.
                corner.y = std::max(corner.y, floor);
            }
            AddSpray(mesh, spray);
        }
        mesh.wind.clear(); // Bushes sway by height, like the ground cover around them.
        glm::vec3 from(mesh.vertices.front().pos), to(from);
        for (const auto& vertex : mesh.vertices) {
            from = glm::min(from, vertex.pos);
            to = glm::max(to, vertex.pos);
        }
        // Each level gets the same outline, or a bush would swell as it changes level.
        const glm::vec3 low(heart.x - half.x, floor, heart.z - half.z);
        const glm::vec3 high(heart.x + half.x, hi.y, heart.z + half.z);
        const auto fit = (high - low) / (to - from);
        for (auto& vertex : mesh.vertices)
            vertex.pos = glm::min(low + (vertex.pos - from) * fit, high);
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
