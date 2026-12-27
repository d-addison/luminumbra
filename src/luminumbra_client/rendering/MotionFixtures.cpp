#include "MotionFixtures.h"
#include "MotionVectors.h"

#include <algorithm>
#include <array>
#include <cmath>

#include <glm/common.hpp>
#include <glm/vec4.hpp>

namespace Luminumbra::Rendering::Motion {
namespace {

void ResetScene(FrameScript& frame, HistoryReset reason, int t) {
    const bool after = t >= kResetFrame;
    if (t == kResetFrame) {
        frame.reset = reason;
    }
    if (after && reason == HistoryReset::Resize) {
        frame.output_size = frame.render_size = {48, 28};
    }
    if (after && reason == HistoryReset::RenderScaleChange) {
        frame.render_size = {30, 18};
    }
    if (!after && reason == HistoryReset::FirstVisibility) {
        return;
    }
    const int camera = after && reason == HistoryReset::CameraCut ? 6 : 0;
    const int jump = after && reason == HistoryReset::Teleport ? 12 : 0;
    frame.layers.push_back({{2 + camera, 2}, {22, 14}, 64, 80});
    Layer actor{{5 + t + camera + jump, 7}, {7, 4}, 192, 224, Material::Stripes};
    if (after && reason == HistoryReset::MeshChange) {
        actor.size = {4, 7};
    }
    if (after && reason == HistoryReset::SkeletonChange) {
        actor.axis = {0, 1};
    }
    if (after && reason == HistoryReset::Reuse) {
        actor.luma = 112;
    }
    frame.layers.push_back(actor);
}

void Populate(FrameScript& frame, Fixture fixture, int t) {
    constexpr int travel[]{0, 2, 5, 9, 12, 14, 15};
    const int x = 3 + travel[t];
    switch (fixture.scene) {
        case Scene::Quads:
            frame.layers.push_back({{x, 4}, {12, 6}, 128, 224, Material::Stripes});
            frame.layers.push_back({{28 - 1.25 * t, 16}, {7, 4}, 192, 144});
            break;
        case Scene::RunCycle:
        case Scene::Gait: {
            // Two rigidly skinned strips. The slower palette holds each pose twice.
            constexpr glm::ivec2 palette[]{{1, 0}, {0, 1}, {1, 0}, {0, -1}};
            const int pose = fixture.scene == Scene::RunCycle ? t : t / 2;
            for (int bone = 0; bone < 2; ++bone) {
                frame.layers.push_back({{10 + 12 * bone + t, 10},
                                        {2, 6},
                                        128 + 64 * bone,
                                        224 - 64 * bone,
                                        Material::Stripes,
                                        palette[(pose + 2 * bone) % 4]});
            }
            break;
        }
        case Scene::Occluder:
            frame.layers.push_back({{0, 0}, {40, 24}, 64, 192});
            // A moving shadow changes lighting on a stationary receiver. Depth rejection
            // alone cannot remove history left by the shadow.
            frame.layers.push_back({{x, 6}, {6, 12}, 0, 32, Material::Shadow});
            frame.layers.push_back({{x + 6, 6}, {5, 12}, 192, 240});
            break;
        case Scene::Foliage: {
            constexpr int wind[]{0, 3, 5, 2, -2, -4, 0};
            frame.layers.push_back({{18, 4}, {4, 16}, 128, 176, Material::Solid, {1, 0}, wind[t]});
            break;
        }
        case Scene::Water:
            frame.layers.push_back(
                {{0, 8}, {40, 16}, 128, 160, Material::Stripes, {1, 0}, 0, 2 * t});
            break;
        case Scene::Particles:
            for (int dx : {-2, 2}) {
                for (int dy : {-1, 1}) {
                    frame.layers.push_back({{19 + dx * t, 11 + dy * t},
                                            {2, 2},
                                            160 + dx + dy,
                                            240 - 20 * t,
                                            Material::Particle});
                }
            }
            break;
        case Scene::Glass:
            frame.layers.push_back({{x, 8}, {10, 6}, 128, 224, Material::Stripes});
            frame.layers.push_back({{10, 4}, {18, 16}, 0, 96, Material::Glass});
            break;
        case Scene::Reset:
            if (fixture.reset) {
                ResetScene(frame, *fixture.reset, t);
            }
            break;
    }
}

glm::dvec2 Position(const Layer& layer, glm::ivec2 local) {
    const int height = layer.size.y - 1;
    const int sway = height > 0 ? layer.tip_offset * (height - local.y) / height : 0;
    const glm::ivec2 perpendicular(-layer.axis.y, layer.axis.x);
    return layer.origin + glm::dvec2(layer.axis * local.x + perpendicular * local.y) +
           glm::dvec2(sway, 0);
}

void Draw(ReferenceFrame& frame,
          const Layer& layer,
          const Layer* prior,
          glm::dvec2 jitter,
          glm::dvec2 prior_jitter) {
    for (int y = 0; y < layer.size.y; ++y) {
        for (int x = 0; x < layer.size.x; ++x) {
            const auto position = Position(layer, {x, y});
            const glm::ivec2 p(glm::floor(position + 0.5));
            if (!frame.contains(p)) {
                continue;
            }
            auto& pixel = frame.pixels[frame.index(p)];
            if (layer.material == Material::Glass) {
                pixel.luma = (pixel.luma + layer.luma) / 2;
                pixel.composition = pixel.reactive = 128;
                continue;
            }
            if (layer.material == Material::Shadow) {
                pixel.luma = layer.luma;
                continue;
            }
            if (layer.depth <= pixel.depth) {
                continue;
            }
            pixel.depth = layer.depth;
            pixel.luma = layer.luma;
            if (layer.material == Material::Stripes && (x - layer.scroll) % 3 != 0) {
                pixel.luma /= 2;
            }
            pixel.reactive = layer.material == Material::Particle ? 255 : 0;
            if (prior) {
                const auto previous = Position(*prior, {x + prior->scroll - layer.scroll, y});
                pixel.motion = VectorPixels({position + jitter, jitter},
                                            {previous + prior_jitter, prior_jitter});
            }
        }
    }
}

} // namespace

Script MakeScript(Fixture fixture) {
    Script script;
    script.front().reset = HistoryReset::FirstVisibility;
    for (std::size_t i = 0; i < script.size(); ++i) {
        Populate(script[i], fixture, static_cast<int>(i));
    }
    return script;
}

Script MakeWorldChangeScript() {
    auto script = MakeScript(kWorldChange);
    for (std::size_t i = kResetFrame; i < script.size(); ++i) {
        script[i].layers.front().luma = 144;
    }
    return script;
}

glm::ivec2 ReferenceFrame::previous_pixel(glm::ivec2 p) const {
    // Pixel centres lie half a texel inside the top-left-inclusive bounds.
    return p + glm::ivec2(glm::floor(pixels[index(p)].motion + 0.5f));
}

bool ReferenceFrame::depth_matches(glm::ivec2 p, int previous_depth) const {
    const auto current = pixels[index(p)].depth;
    if (current == 0)
        return previous_depth == 0;
    const auto uv = (glm::vec2(p) + 0.5f) / glm::vec2(size);
    const auto prior = previous_clip * glm::vec4(2.0f * uv.x - 1.0f,
                                                 1.0f - 2.0f * uv.y,
                                                 static_cast<float>(current) / 255.0f,
                                                 1.0f);
    if (prior.w <= 0.0f)
        return false;
    const float expected = prior.z / prior.w;
    const float stored = static_cast<float>(previous_depth) / 255.0f;
    return expected > 0.0f && expected <= 1.0f &&
           std::abs(stored - expected) <= std::max(stored, expected) / 1024.0f;
}

Reference Rasterize(const Script& script) {
    Reference result;
    for (std::size_t i = 0; i < script.size(); ++i) {
        const auto& scene = script[i];
        auto& frame = result[i];
        frame.size = scene.render_size;
        frame.reset = scene.reset;
        frame.previous_clip = scene.previous_clip;
        frame.pixels.resize(static_cast<std::size_t>(frame.size.x * frame.size.y));
        const bool continuous = i > 0 && !scene.reset;
        const auto jitter = JitterPixels(i);
        const auto prior_jitter = continuous ? JitterPixels(i - 1) : glm::dvec2(0);
        for (std::size_t j = 0; j < scene.layers.size(); ++j) {
            const auto* prior = continuous ? &script[i - 1].layers.at(j) : nullptr;
            Draw(frame, scene.layers[j], prior, jitter, prior_jitter);
        }
        if (!continuous) {
            continue;
        }
        const auto& last = result[i - 1];
        for (int y = 0; y < frame.size.y; ++y) {
            for (int x = 0; x < frame.size.x; ++x) {
                auto& pixel = frame.pixels[frame.index({x, y})];
                const auto prev = frame.previous_pixel({x, y});
                pixel.disoccluded =
                    !last.contains(prev) ||
                    !frame.depth_matches({x, y}, last.pixels[last.index(prev)].depth);
            }
        }
    }
    return result;
}
} // namespace Luminumbra::Rendering::Motion
