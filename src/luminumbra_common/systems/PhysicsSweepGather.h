#pragma once

// Sweep candidate gather over the physics system's frozen collision view.
//
// Kept out of PhysicsSystem.h so that the units including the physics system
// do not compile against the sweep layer. Only the sweep and motion callers
// include this header.

#include "../body/BodySweep.h"
#include "../body/CollisionView.h"

namespace Luminumbra::Systems {

class PhysicsSystem;

// Sweep candidates for one body from the frozen view: terrain faces and every
// explicit solid that can enter `box` this tick, as an analytic box moving by
// its descriptor. The solids stay engine values; nothing here creates a Jolt
// body. A stale lease or an unfrozen view is UnknownGeometry.
::luminumbra::body::SweepFault
gather_sweep_candidates(const PhysicsSystem& physics,
                        const ::luminumbra::body::CollisionLease& lease,
                        const ::luminumbra::body::GatherBox& box,
                        ::luminumbra::body::CandidateSet& out,
                        ::luminumbra::body::WorkBudget& budget);

} // namespace Luminumbra::Systems
