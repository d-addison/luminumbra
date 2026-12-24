#pragma once

// The trees, rocks and bushes that the client scatters. A new species or prop is
// one more ScatterPart in the .cpp.

#include "WorldScatter.h"

#include <filesystem>
#include <memory>
#include <span>

#include <glm/glm.hpp>

namespace Luminumbra::Rendering {
class RenderPipeline;
}

namespace Luminumbra::Client {

// Call on the main thread, after the rock and bush palettes are built. The tops
// hold the highest local Y of each palette mesh. `solid_rocks` are the shapes behind the
// rock field of `world`, which must outlive the result. `data` is the data/common folder;
// without usable habitat data there the world keeps its trees, rocks and bushes.
std::shared_ptr<const WorldScatter> MakeWorldScatter(const Systems::SHIELD_WorldSystem& world,
                                                     const Rendering::RenderPipeline& pipeline,
                                                     std::span<const float> rock_tops,
                                                     std::span<const float> bush_tops,
                                                     glm::vec2 spawn_anchor,
                                                     const std::filesystem::path& data,
                                                     const World::RockShapes& solid_rocks);

} // namespace Luminumbra::Client
