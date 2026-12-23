#pragma once

#include "../props/PropCodec.h"
#include "PropIsland.h"

namespace JPH {
class PhysicsSystem;
}

namespace Luminumbra::Systems::PropSolver {
// The immutable recipe assigns a dense, stable creation order, floor first.
// Only indices into this table cross the codec boundary.
struct Owner {
    std::uint32_t handle, solids;
};
void Save(JPH::PhysicsSystem&, std::span<const Owner>, std::size_t links, Props::Codec::Writer&);
void Validate(std::span<const Owner>, std::size_t links, Props::Codec::Reader&);
void Load(JPH::PhysicsSystem&, std::span<const Owner>, std::size_t links, Props::Codec::Reader&);
} // namespace Luminumbra::Systems::PropSolver
