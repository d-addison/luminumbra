#pragma once

// A loaded, validated fracture set: the runtime form of a fragment GLB plus its
// `luminumbra.fracture.v1` sidecar. The offline validator
// (tools/blender/validate_fracture.py) is the authoring gate; this loader is the
// runtime gate and enforces the same structural rules (ids, caps, links, support,
// collider ranges, node names, rest transforms) so a bad kit never reaches the sim.
// It does not read meshes: mesh/material/bounds checks stay offline. Contract:
// docs/destruction.md.

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "../components/DestructionComponents.h"

namespace Luminumbra::Destruction {

inline constexpr const char* kFractureSchemaId = "luminumbra.fracture.v1";
inline constexpr std::size_t kMaxSidecarBytes = 256u * 1024u;
inline constexpr std::size_t kMaxFractureGlbBytes = 16u * 1024u * 1024u;
inline constexpr std::int32_t kDefaultDensityKgM3 = 1800;

enum class FragmentStageClass : std::uint8_t {
    Crack = 0,
    Break = 1
};

struct FractureFragment {
    std::string id;
    std::string material_id;
    std::string interior_material_id; // empty when the seam faces use material_id
    FragmentStageClass stage = FragmentStageClass::Break;
    bool grounded = false;
    // Collider box, fragment-local, millimetres.
    std::int32_t collider_center_mm[3] = {0, 0, 0};
    std::int32_t collider_half_mm[3] = {0, 0, 0};
    std::uint32_t mass_g = 0;
    // Rest pose in the intact object's space (from the GLB node).
    std::int32_t rest_mm[3] = {0, 0, 0};
    std::int16_t rest_rot_q[4] = {0, 0, 0, 32767}; // xyzw * 32767
    float rest_pos[3] = {0.0f, 0.0f, 0.0f};
    float rest_rot[4] = {0.0f, 0.0f, 0.0f, 1.0f};
};

struct FractureLink {
    std::uint8_t a = 0;
    std::uint8_t b = 0;
    std::uint16_t strength = 0;
};

struct FractureCarveSphere {
    std::int32_t center_mm[3] = {0, 0, 0}; // object space
    std::int32_t radius_mm = 0;
};

struct FractureSet {
    std::string root;
    std::vector<FractureFragment> fragments; // sorted by id; index == spawn order
    std::vector<FractureLink> links;         // sorted, a < b
    std::vector<FractureCarveSphere> carve;
    // Digest of everything that affects simulation (ids, stages, colliders,
    // masses, links, carve, rest poses). Saves and replication refer to it.
    std::uint64_t digest = 0;

    // Neighbour lists derived from links, indexed by fragment.
    std::vector<std::vector<std::uint8_t>> adjacency() const;
    // Strength of link (a, b), 0 when absent.
    std::uint16_t link_strength(std::uint32_t a, std::uint32_t b) const;
};

using FractureLibrary = std::map<std::uint64_t, std::shared_ptr<const FractureSet>>;

struct FractureLoadResult {
    std::shared_ptr<const FractureSet> set;
    // Rule ids shared with the offline validator ("fracture.too_many_fragments", ...).
    std::vector<std::string> errors;
    bool ok() const {
        return set != nullptr && errors.empty();
    }
};

// Parse a sidecar and cross-check it against the GLB bytes. Never throws; every
// refusal is an entry in `errors` and leaves `set` null.
FractureLoadResult load_fracture_set(std::string_view sidecar_json,
                                     std::span<const std::uint8_t> glb_bytes);

} // namespace Luminumbra::Destruction
