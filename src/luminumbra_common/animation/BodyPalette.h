#pragma once

// Bone palette reduction for detail levels. A reduced palette keeps a subset of the skeleton's
// joints, collapses every other joint to its nearest retained ancestor and remaps the LMS2
// vertex influences to the retained joints, merging duplicates and renormalizing the u8 weights
// to 255 deterministically. Critical frames are protected: the bound anchors of the eye, every
// socket and every supporting effector stay retained together with their role ancestors, so a
// reduction can never move a view origin, a grip or a contact. A level that cannot fit its
// count budget after protection is drawn as a proxy instead.
//
// The palette is visual only. Authority geometry, gait phase, contact chains and the companion
// digests are never touched by a reduction.

#include "RigCompanion.h"
#include "SkinnedMeshFormat.h"

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace luminumbra::body {

enum class PaletteTier : uint8_t {
    Near = 0,
    Mid = 1,
    Far = 2
};

// Retained joint budgets per tier: palette entries near, retained joints mid and far.
inline constexpr std::array<uint32_t, 3> kPaletteBudget{256, 64, 24};

struct PaletteError {
    std::string rule;
    std::string message;
};

// A frame whose bind transform must survive the reduction unchanged.
struct PaletteAnchor {
    std::string id; // "eye", "socket:<id>", "contact:<chain id>" or "role:<id>"
    uint32_t joint = 0;
    friend bool operator==(const PaletteAnchor&, const PaletteAnchor&) = default;
};

struct BodyPalette {
    PaletteTier tier = PaletteTier::Near;
    bool proxy = false;               // over budget: draw the proxy, no palette is produced
    uint32_t retainedCount = 0;       // joints the tier would keep, also when it is a proxy
    std::vector<uint32_t> slots;      // palette slot -> skeleton joint, ascending
    std::vector<uint32_t> jointRemap; // skeleton joint -> nearest retained ancestor-or-self
    std::vector<uint8_t> jointSlot;   // skeleton joint -> palette slot of its remap
    std::vector<animation::SkinnedVertexData> vertices; // joints are palette slots
    float boundingSphere[4] = {0.0f, 0.0f, 0.0f, 0.0f}; // never smaller than the source sphere
    std::vector<PaletteAnchor> anchors;                 // protected frames, each retained
};

// Reduce a mesh to the retained joints (one flag per skeleton joint). A joint without a
// retained ancestor collapses to the lowest retained joint. Every anchor must be retained and
// keep its exact bind transform. Fails on malformed influences or a lost anchor; returns a
// proxy palette (no slots or vertices) when the retained count exceeds the tier budget.
bool ReducePalette(const animation::SkinnedMeshAsset& mesh,
                   const std::vector<bool>& retained,
                   const std::vector<PaletteAnchor>& anchors,
                   PaletteTier tier,
                   BodyPalette& out,
                   PaletteError& error);

// The protected anchors of a verified companion: eye, sockets, supporting effectors and the
// motion root, each resolved to the bound joint of its nearest non-virtual role.
std::vector<PaletteAnchor> ProtectedPaletteAnchors(const RigCompanion& companion);

// Near keeps every joint. Mid keeps the roles of the companion's finest detail level and far
// those of its coarsest (the same level when only one is authored); a companion without levels
// keeps only its protected roles. Protected anchors and their role ancestors are always added.
bool CompileBodyPalette(const animation::SkinnedMeshAsset& mesh,
                        const RigCompanion& companion,
                        PaletteTier tier,
                        BodyPalette& out,
                        PaletteError& error);

// Model-space bind transform of a joint (column-major 4x4), composed from the local TRS chain.
std::array<double, 16> JointBindGlobal(const std::vector<animation::Lms2Joint>& joints,
                                       uint32_t joint);

} // namespace luminumbra::body
