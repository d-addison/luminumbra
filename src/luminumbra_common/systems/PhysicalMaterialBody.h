#pragma once

// Jolt requires its umbrella header before any component header.
// clang-format off
#include <Jolt/Jolt.h>
#include <Jolt/Physics/Body/BodyCreationSettings.h>
// clang-format on

#include "../materials/PhysicalMaterial.h"

#include <cstdint>

namespace Luminumbra::Systems {

// Opt-in: a body that never passes through these helpers keeps Jolt's defaults (friction 0.2,
// restitution 0), so every existing body, hash and baseline is unchanged.
//
// Jolt combines contact pairs as friction = sqrt(f1 * f2) and restitution = max(r1, r2).
// The material ID is deliberately not stored on the body. Owner-state recipes such as the
// sphere recipe persist only geometry, so a body restored from a save is rebuilt from its
// recipe; a material-bearing recipe must persist the ID and call these helpers again when it
// recreates the body. That recipe change belongs to the persistence work, not to this header.
inline void ApplyPhysicalMaterial(JPH::BodyCreationSettings& settings,
                                  const Materials::PhysicalMaterial& material) {
    settings.mFriction = material.friction;
    settings.mRestitution = material.restitution;
}

// Overrides the shape-derived mass while keeping Jolt's inertia calculation for the shape.
inline void ApplyMassKg(JPH::BodyCreationSettings& settings, float massKg) {
    settings.mOverrideMassProperties = JPH::EOverrideMassProperties::CalculateInertia;
    settings.mMassPropertiesOverride.mMass = massKg;
}

// Kit props carry an integer gram mass so the simulation never sees an authored float.
inline void ApplyMassGrams(JPH::BodyCreationSettings& settings, std::uint32_t grams) {
    ApplyMassKg(settings, static_cast<float>(grams) * 0.001f);
}

} // namespace Luminumbra::Systems
