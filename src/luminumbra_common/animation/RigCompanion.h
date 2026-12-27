#pragma once

// Versioned rig companion (luminumbra.body_rig.v1) for a skinned character asset.
//
// An author binds semantic roles to source joints by full source-node path. The compiler
// resolves every binding once against the expanded LMS2 skeleton, derives the quantized
// authority geometry (reach, view origin, sockets, shapes, gait, capabilities) and keeps the
// visual binding (expanded indices, name hashes, masks, LOD remaps) in a separate record with its
// own digest. LMS2 and LANM bytes and readers are untouched: LMS2 stores only joint name hashes,
// so the companion pins the full source names (a digest over each joint's source path) and the
// expanded LMS2 projection (a digest over the joint records as written). Re-import verifies both;
// the runtime verifies the projection and the trusted companion.
//
// Neutral engine code: no client, renderer or gameplay header is included.

#include "../body/RigGeometry.h"
#include "BodyRootPath.h"
#include "SkinnedMeshFormat.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace luminumbra::body {

inline constexpr std::string_view kRigManifestSchema = "luminumbra.body_rig.manifest.v2";
inline constexpr uint32_t kRigManifestVersion = 2;

struct RigError {
    std::string rule;
    std::string message;
};

// One bound role: the expanded LMS2 joint it resolves to and the identity it was resolved from.
struct RigBinding {
    uint16_t role = 0; // index into RigGeometry::roles; always a bound (non-virtual) role
    uint32_t joint = 0;
    uint32_t nameHash = 0;
    std::string path; // full source-node path of the joint
    friend bool operator==(const RigBinding&, const RigBinding&) = default;
};

struct RigMask {
    std::string id;
    std::vector<uint16_t> roles; // ascending
    friend bool operator==(const RigMask&, const RigMask&) = default;
};

struct RigLod {
    uint8_t level = 0;
    std::vector<uint16_t> retainRoles; // ascending, ancestor closed, covers the protected roles
    std::vector<uint32_t> jointRemap;  // per expanded joint: nearest retained ancestor-or-self
    friend bool operator==(const RigLod&, const RigLod&) = default;
};

struct RigVisualBinding {
    uint32_t maskVersion = 1;
    uint32_t pathVersion = 1;
    std::vector<RigBinding> bindings;
    std::vector<RigMask> masks;
    std::vector<RigLod> lods;
    friend bool operator==(const RigVisualBinding&, const RigVisualBinding&) = default;
};

// What the companion pins about the skeleton it was compiled against.
struct RigPins {
    uint32_t jointCount = 0;
    uint32_t basisScalePpm = kRigUnit; // metres per source length unit, in millionths
    std::string namesSha256;           // digest over index, parent and full path of every joint
    std::string projectionSha256;      // digest over the expanded LMS2 joint records
    friend bool operator==(const RigPins&, const RigPins&) = default;
};

struct RigCompanion {
    std::shared_ptr<const RigGeometry> geometry;
    std::shared_ptr<const RigVisualBinding> visual;
    RigPins pins;
    std::string authoritySha256; // geometry only: no mesh, clip, binding or name
    std::string visualSha256;    // pins plus visual binding
    std::string bytes;           // canonical companion bytes
};

// Digest of the full source names; recomputable only from the source asset.
std::string NamesSha256(const std::vector<std::string>& jointPaths,
                        const std::vector<animation::Lms2Joint>& joints);
// Digest of the expanded LMS2 joint records exactly as LMS2 stores them.
std::string ProjectionSha256(const std::vector<animation::Lms2Joint>& joints);

// Compile an authored companion against the expanded skeleton (source paths and LMS2 joints in
// expanded order). Refuses with a rule and message; nothing is produced on failure.
bool CompileRigCompanion(std::string_view authoredJson,
                         const std::vector<std::string>& jointPaths,
                         const std::vector<animation::Lms2Joint>& joints,
                         RigCompanion& out,
                         RigError& error,
                         std::vector<RootPathSourceEntry>* rootPaths = nullptr);

// Parse and verify canonical companion bytes: strict fields, every invariant, derived values
// recomputed and both digests recomputed.
bool ReadRigCompanion(std::string_view bytes, RigCompanion& out, RigError& error);

// Runtime-side check against an LMS2 asset: joint count, projection digest, bindings, name
// hashes, role ancestry and LOD remaps. Full names are not available here.
bool VerifyRigProjection(const RigCompanion& companion,
                         const animation::SkinnedMeshAsset& mesh,
                         RigError& error);

// A published generation: mesh, sibling clips and companion bound by one manifest.
struct RigGenerationFile {
    std::string file; // name relative to the manifest directory
    uint64_t bytes = 0;
    std::string sha256;
};

struct RigRootFile {
    RootPathSourceEntry definition;
    RigGenerationFile baked;
};

std::string BuildRigManifest(const RigGenerationFile& mesh,
                             const std::vector<RigGenerationFile>& clips,
                             const RigGenerationFile& companionFile,
                             const RigCompanion& companion,
                             std::string_view sourceSha256,
                             std::string_view rigSourceSha256,
                             const std::vector<RigRootFile>& rootPaths = {});

struct RigGeneration {
    RigCompanion companion;
    animation::SkinnedMeshAsset mesh;
    size_t clipCount = 0;
    std::vector<BakedRootPath> rootPaths;
};

// Reload a complete generation: every listed file must match its digest and bytes, the mesh and
// clips must load, and the companion must verify against the mesh. Reads only; never repairs.
bool VerifyRigGeneration(const std::filesystem::path& manifestPath,
                         RigGeneration& out,
                         RigError& error,
                         animation::AnimDecodeBudget clipBudget = {});

std::string Sha256Hex(std::string_view bytes);

} // namespace luminumbra::body
