#pragma once

// Body kit staging. A body kit is one published rig generation (mesh, clips and the
// luminumbra.body_rig.v1 companion bound by its manifest) admitted against a reviewed manifest
// digest. It sits beside the closed world content kit and never goes through it: the world
// content kit v1 schema, loader and pins stay exactly as they are.
//
// Admission reads compiled outputs only. No producer GLB or glTF source is read or required.
// Everything returned is an immutable readback of the verified generation; the optional biped
// core clips are staged separately so their absence falls back to procedural motion instead of
// refusing the kit.

#include "luminumbra_common/animation/ActionSet.h"
#include "luminumbra_common/animation/BodyPalette.h"
#include "luminumbra_common/animation/RigCompanion.h"
#include "luminumbra_common/animation/SkinnedMeshFormat.h"

#include <array>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Client::App {

// Requested biped core clips, by clip name, in canonical order.
inline constexpr std::array<std::string_view, 4> kBipedCoreClips{"idle", "run", "stance", "walk"};

struct BodyKitClip {
    std::string name;   // clip name: the published file is <mesh stem>.<name>.lanim
    std::string file;   // manifest file name
    std::string sha256; // manifest digest, rechecked after the clip was read
    std::shared_ptr<const luminumbra::animation::AnimClipAsset> clip;
};

struct BodyKit {
    std::string manifestSha256;
    std::shared_ptr<const luminumbra::body::RigCompanion> companion;
    std::shared_ptr<const luminumbra::animation::SkinnedMeshAsset> mesh;
    std::vector<luminumbra::body::BakedRootPath> rootPaths;
    std::vector<BodyKitClip> clips;               // every other clip, manifest order
    std::map<std::string, BodyKitClip> coreClips; // biped core clips that are present
    std::vector<std::string> missingCoreClips;    // core clips covered by procedural motion
    std::array<luminumbra::body::BodyPalette, 3> palettes; // near, mid, far
    std::shared_ptr<const luminumbra::animation::ActionSet> actions;
};

// Admit a published rig generation. The manifest bytes must hash to the reviewed digest, the
// whole generation must verify, and every file must still match its manifest digest after it
// was read. Throws std::invalid_argument("<rule>: <message>") and returns nothing on failure.
[[nodiscard]] BodyKit LoadBodyKit(const std::filesystem::path& manifestPath,
                                  std::string_view expectedManifestSha256,
                                  const std::filesystem::path& actionsPath = {},
                                  std::string_view expectedActionsSha256 = {},
                                  luminumbra::animation::AnimDecodeBudget* budget = nullptr);

} // namespace Luminumbra::Client::App
