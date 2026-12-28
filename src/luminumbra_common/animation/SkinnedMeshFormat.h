#pragma once

// Skinned .lmesh (magic "LMS2") and sibling .lanim (magic "LANM") binary formats.
//
// v1.lmesh files (magic "LMSH") are untouched by this header: the v1 layout
// is unchanged. LMS2 is a separate, additive format for
// skinned meshes produced by tools/asset_processor.cpp.
//
// Format constraints:
//   - joints/weights are u8x4 per vertex (weights normalized so they sum to
//     255 exactly; deterministic largest-remainder quantization),
//   - at most 256 joints per skeleton (joint indices fit in a u8),
//   - LANM tracks use 32-bit FNV-1a over the joint name or ordered morph names.

#include "../core/CaptureContentPaths.h"
#include "SkinLod.h"
#include "SkinnedMorph.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <ios>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace luminumbra::animation {

inline constexpr uint32_t kLms2Magic =
    static_cast<uint32_t>('L') | (static_cast<uint32_t>('M') << 8) |
    (static_cast<uint32_t>('S') << 16) | (static_cast<uint32_t>('2') << 24);

inline constexpr uint32_t kLanimMagic =
    static_cast<uint32_t>('L') | (static_cast<uint32_t>('A') << 8) |
    (static_cast<uint32_t>('N') << 16) | (static_cast<uint32_t>('M') << 24);

inline constexpr uint32_t kLms2Version = 1;
inline constexpr uint32_t kLms2LodVersion = 2;
inline constexpr uint32_t kLms2MorphVersion = 3;
inline constexpr uint32_t kLanimMorphVersion = 3;
inline constexpr uint32_t kLanimLegacyVersion = 1;
inline constexpr uint32_t kLanimVersion = 2;
inline constexpr uint32_t kMaxJointsPerSkeleton = 256;

// FNV-1a 32-bit hash used to key.lanim tracks by joint name.
inline constexpr uint32_t HashJointName(std::string_view name) {
    uint32_t hash = 2166136261u;
    for (const char c : name) {
        hash ^= static_cast<uint8_t>(c);
        hash *= 16777619u;
    }
    return hash;
}

#pragma pack(push, 1)

struct Lms2Header {
    uint32_t magic = kLms2Magic;
    uint32_t version = kLms2Version;
    uint32_t vertexCount = 0;
    uint32_t indexCount = 0;
    uint32_t jointCount = 0;
    float boundingSphere[4] = {0.0f, 0.0f, 0.0f, 0.0f};
};

// 40-byte skinned vertex: v1 layout (pos/norm/uv) + u8x4 joints + u8x4 weights.
struct SkinnedVertexData {
    float pos[3];
    float norm[3];
    float uv[2];
    uint8_t joints[4];
    uint8_t weights[4];
};

// 112-byte joint record: name hash, parent index (-1 = root), inverse bind
// matrix (column-major, 16 floats) and the local bind TRS pose.
struct Lms2Joint {
    uint32_t nameHash = 0;
    int32_t parentIndex = -1;
    float inverseBind[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    float localTranslation[3] = {0.0f, 0.0f, 0.0f};
    float localRotation[4] = {0.0f, 0.0f, 0.0f, 1.0f}; // x, y, z, w
    float localScale[3] = {1.0f, 1.0f, 1.0f};
};

struct LanimHeader {
    uint32_t magic = kLanimMagic;
    uint32_t version = kLanimVersion;
    uint32_t trackCount = 0;
    float duration = 0.0f;
};

enum class AnimTargetType : uint32_t {
    Translation = 0,
    Rotation = 1,
    Scale = 2,
    Weights = 3,
};

enum class AnimInterpolation : uint32_t {
    LegacyLinear = 0, // LANM v1: vector lerp and quaternion nlerp.
    Step = 1,
    Linear = 2,      // glTF: vector lerp and shortest-arc quaternion slerp.
    CubicSpline = 3, // glTF Hermite triples: in tangent, value, out tangent.
};

struct LanimTrackHeader {
    uint32_t jointNameHash = 0;
    uint32_t targetType = 0; // AnimTargetType
    uint32_t keyCount = 0;
    uint32_t componentCount = 0; // 3 for T/S, 4 for R, target count for weights
};

struct LanimTrackHeaderV2 {
    LanimTrackHeader track;
    uint32_t interpolation = static_cast<uint32_t>(AnimInterpolation::Linear);
};

#pragma pack(pop)

static_assert(sizeof(Lms2Header) == 36, "LMS2 header is 36 bytes");
static_assert(sizeof(SkinnedVertexData) == 40, "LMS2 vertex is 40 bytes");
static_assert(sizeof(Lms2Joint) == 112, "LMS2 joint record is 112 bytes");
static_assert(sizeof(LanimHeader) == 16, "LANM header is 16 bytes");
static_assert(sizeof(LanimTrackHeader) == 16, "LANM track header is 16 bytes");
static_assert(sizeof(LanimTrackHeaderV2) == 20, "LANM v2 track header is 20 bytes");

struct SkinLod {
    std::vector<uint32_t> slots; // compact slot -> original skeleton joint
    std::vector<SkinnedVertexData> vertices;
    std::vector<uint32_t> indices;
    std::vector<MorphDelta> morphDeltas; // same targets as LOD0, in this level's vertex order
};

struct SkinnedMeshAsset {
    Lms2Header header;
    std::vector<SkinnedVertexData> vertices;
    std::vector<uint32_t> indices;
    std::vector<Lms2Joint> joints;
    uint32_t role = UINT32_MAX; // single-level meshes have no role
    std::vector<SkinLod> lods;  // LOD1 onward
    std::vector<SkinMorphTarget> morphTargets;
    std::vector<MorphDelta> morphDeltas; // target-major in vertex order
};

struct AnimTrack {
    LanimTrackHeader header;
    AnimInterpolation interpolation = AnimInterpolation::LegacyLinear;
    std::vector<float> times;  // keyCount entries, ascending
    std::vector<float> values; // keyCount * componentCount, times three for cubic
};

struct AnimClipAsset {
    LanimHeader header;
    std::vector<AnimTrack> tracks;
};

inline bool ValidTrackShape(uint32_t type, uint32_t components) {
    if (type == static_cast<uint32_t>(AnimTargetType::Weights)) {
        return components > 0 && components <= kMaxSkinMorphs;
    }
    return type <= static_cast<uint32_t>(AnimTargetType::Scale) &&
           components == (type == static_cast<uint32_t>(AnimTargetType::Rotation) ? 4u : 3u);
}

inline bool ValidateAnimTrack(const AnimTrack& track, float duration) {
    const auto& h = track.header;
    if (!ValidTrackShape(h.targetType, h.componentCount) || h.keyCount == 0 ||
        static_cast<uint32_t>(track.interpolation) >
            static_cast<uint32_t>(AnimInterpolation::CubicSpline) ||
        !std::isfinite(duration) || duration < 0) {
        return false;
    }
    const bool weights = h.targetType == static_cast<uint32_t>(AnimTargetType::Weights);
    if (weights && track.interpolation != AnimInterpolation::Linear &&
        track.interpolation != AnimInterpolation::Step) {
        return false;
    }
    const bool cubic = track.interpolation == AnimInterpolation::CubicSpline;
    const uint64_t stride = h.componentCount * (cubic ? 3u : 1u);
    if ((cubic && h.keyCount < 2) || track.times.size() != h.keyCount ||
        track.values.size() != uint64_t(h.keyCount) * stride)
        return false;
    for (size_t i = 0; i < track.times.size(); ++i) {
        const float time = track.times[i];
        if (!std::isfinite(time) || time < 0 || time > duration ||
            (i && time <= track.times[i - 1]))
            return false;
        if (h.targetType == static_cast<uint32_t>(AnimTargetType::Rotation)) {
            double norm = 0;
            const size_t at = i * static_cast<size_t>(stride) + (cubic ? h.componentCount : 0);
            for (size_t c = 0; c < 4; ++c)
                norm += double(track.values[at + c]) * track.values[at + c];
            if (!std::isfinite(norm) || norm == 0 ||
                (track.interpolation != AnimInterpolation::LegacyLinear &&
                 std::abs(norm - 1.0) > 1e-3))
                return false;
        }
    }
    if (weights) {
        return std::ranges::all_of(track.values, ValidMorphWeight);
    }
    return std::all_of(
        track.values.begin(), track.values.end(), [](float value) { return std::isfinite(value); });
}

// The importer and reader must agree even for singular matrices whose
// determinant has a small rounding residual. Test relative to column lengths
// so that changing units or mirroring an axis doesn't change admission.
inline bool ValidInverseBind(std::span<const float, 16> matrix) {
    for (const float value : matrix)
        if (!std::isfinite(value))
            return false;
    if (matrix[3] != 0 || matrix[7] != 0 || matrix[11] != 0 || matrix[15] != 1)
        return false;
    const double a = matrix[0], b = matrix[1], c = matrix[2];
    const double d = matrix[4], e = matrix[5], f = matrix[6];
    const double g = matrix[8], h = matrix[9], i = matrix[10];
    const double determinant = a * (e * i - f * h) + b * (f * g - d * i) + c * (d * h - e * g);
    const double scale = std::hypot(a, b, c) * std::hypot(d, e, f) * std::hypot(g, h, i);
    return std::abs(determinant) > 1e-12 * scale;
}

inline bool ValidSkinGeometry(std::span<const SkinnedVertexData> vertices,
                              std::span<const uint32_t> indices,
                              uint32_t jointCount,
                              size_t influences) {
    for (const auto& vertex : vertices) {
        unsigned sum = 0;
        size_t used = 0;
        for (size_t lane = 0; lane < 4; ++lane) {
            if (vertex.joints[lane] >= jointCount) {
                return false;
            }
            sum += vertex.weights[lane];
            if (vertex.weights[lane]) {
                ++used;
            }
        }
        if (sum != 255 || used > influences) {
            return false;
        }
        const auto finite = [](float value) {
            return std::isfinite(value);
        };
        if (!std::ranges::all_of(vertex.pos, finite) || !std::ranges::all_of(vertex.norm, finite) ||
            !std::ranges::all_of(vertex.uv, finite)) {
            return false;
        }
    }
    return std::ranges::all_of(indices, [&](uint32_t index) { return index < vertices.size(); });
}

inline bool ValidSkinLodBase(const Lms2Header& header) {
    return header.jointCount <= kSkinBoneCaps.front() && header.indexCount <= 150000 &&
           header.vertexCount <= header.indexCount;
}

// The extension follows the ordinary skeleton. Validate counts before allocation and
// require successively nested, parent-closed palettes in original joint order.
inline bool ReadSkinLods(std::istream& in, SkinnedMeshAsset& mesh) {
    const auto read = [&in](auto& values) {
        in.read(reinterpret_cast<char*>(values.data()),
                static_cast<std::streamsize>(values.size() * sizeof(*values.data())));
        return static_cast<bool>(in);
    };
    std::array<uint32_t, 2> chain{};
    if (!read(chain)) {
        return false;
    }
    if (mesh.header.version == kLms2MorphVersion && chain[0] == UINT32_MAX && chain[1] == 1) {
        return true;
    }
    if (chain[0] >= kSkinRoles.size() || chain[1] < 4 || chain[1] > 5 ||
        !ValidSkinLodBase(mesh.header)) {
        return false;
    }
    mesh.role = chain[0];
    std::vector<uint32_t> triangles{mesh.header.indexCount / 3};
    std::vector<bool> retained(mesh.joints.size(), true);
    for (size_t level = 1; level < chain[1]; ++level) {
        std::array<uint32_t, 3> counts{};
        if (!read(counts)) {
            return false;
        }
        const auto [bones, vertices, indices] = counts;
        if (!bones || bones > kSkinBoneCaps[level] || !vertices || vertices > indices ||
            indices > mesh.header.indexCount || indices % 3 != 0) {
            return false;
        }
        triangles.push_back(indices / 3);
        auto& lod = mesh.lods.emplace_back();
        lod.slots.resize(bones);
        lod.vertices.resize(vertices);
        lod.indices.resize(indices);
        if (!read(lod.slots) || !read(lod.vertices) || !read(lod.indices) ||
            !ValidSkinGeometry(lod.vertices, lod.indices, bones, kSkinInfluences[level])) {
            return false;
        }
        std::vector<bool> next(retained.size(), false);
        for (size_t i = 0; i < lod.slots.size(); ++i) {
            const auto joint = lod.slots[i];
            if (joint >= retained.size() || !retained[joint] || (i && joint <= lod.slots[i - 1])) {
                return false;
            }
            const auto parent = mesh.joints[joint].parentIndex;
            if (parent >= 0 && !next[static_cast<size_t>(parent)]) {
                return false;
            }
            next[joint] = true;
        }
        retained = std::move(next);
    }
    return ValidSkinChain(mesh.role, triangles);
}

// LMS2 v3 appends one shared target table and a dense target-major block per level.
inline bool ReadSkinMorphs(std::istream& in, SkinnedMeshAsset& mesh, std::streampos end) {
    uint32_t count = 0;
    in.read(reinterpret_cast<char*>(&count), sizeof(count));
    if (!in || !count || count > kMaxSkinMorphs) {
        return false;
    }
    uint64_t vertices = mesh.vertices.size();
    for (const auto& lod : mesh.lods) {
        vertices += lod.vertices.size();
    }
    const uint64_t bytes = count * (sizeof(SkinMorphTarget) + vertices * sizeof(MorphDelta));
    if (end - in.tellg() != static_cast<std::streamoff>(bytes)) {
        return false;
    }
    mesh.morphTargets.resize(count);
    in.read(reinterpret_cast<char*>(mesh.morphTargets.data()),
            static_cast<std::streamsize>(count * sizeof(SkinMorphTarget)));
    if (!in || !ValidMorphTargets(mesh.morphTargets)) {
        return false;
    }
    const auto readDeltas = [&](auto& level) {
        auto& deltas = level.morphDeltas;
        deltas.resize(count * level.vertices.size());
        in.read(reinterpret_cast<char*>(deltas.data()),
                static_cast<std::streamsize>(deltas.size() * sizeof(MorphDelta)));
        return in && std::ranges::all_of(deltas, ValidMorphDelta);
    };
    if (!readDeltas(mesh)) {
        return false;
    }
    for (auto& lod : mesh.lods) {
        if (!readDeltas(lod)) {
            return false;
        }
    }
    return true;
}

inline bool LoadSkinnedMeshAsset(const std::filesystem::path& path, SkinnedMeshAsset& out) {
    Luminumbra::Filesystem::ContentInput in(path, std::ios::binary | std::ios::ate);
    if (!in) {
        return false;
    }
    const auto size = in.tellg();
    if (size < static_cast<std::streamoff>(sizeof(Lms2Header))) {
        return false;
    }
    in.seekg(0);
    SkinnedMeshAsset candidate;
    auto& h = candidate.header;
    in.read(reinterpret_cast<char*>(&h), sizeof(h));
    const bool morph = h.version == kLms2MorphVersion;
    const bool extended = morph || h.version == kLms2LodVersion;
    if (!in || h.magic != kLms2Magic || (!extended && h.version != kLms2Version) ||
        h.jointCount == 0 || h.jointCount > kMaxJointsPerSkeleton || h.vertexCount == 0 ||
        h.indexCount == 0 || h.indexCount % 3 != 0 || h.boundingSphere[3] < 0) {
        return false;
    }
    for (const float value : h.boundingSphere) {
        if (!std::isfinite(value)) {
            return false;
        }
    }
    const uint64_t expected =
        sizeof(Lms2Header) + uint64_t(h.vertexCount) * sizeof(SkinnedVertexData) +
        uint64_t(h.indexCount) * sizeof(uint32_t) + uint64_t(h.jointCount) * sizeof(Lms2Joint);
    if (expected > static_cast<uint64_t>(size) ||
        (!extended && expected != static_cast<uint64_t>(size)) ||
        (morph && (h.vertexCount > kMorphMaxVertices || h.indexCount > kMorphMaxIndices)) ||
        (h.version == kLms2LodVersion && !ValidSkinLodBase(h))) {
        return false;
    }
    candidate.vertices.resize(h.vertexCount);
    candidate.indices.resize(h.indexCount);
    candidate.joints.resize(h.jointCount);
    in.read(reinterpret_cast<char*>(candidate.vertices.data()),
            static_cast<std::streamsize>(candidate.vertices.size() * sizeof(SkinnedVertexData)));
    in.read(reinterpret_cast<char*>(candidate.indices.data()),
            static_cast<std::streamsize>(candidate.indices.size() * sizeof(uint32_t)));
    in.read(reinterpret_cast<char*>(candidate.joints.data()),
            static_cast<std::streamsize>(candidate.joints.size() * sizeof(Lms2Joint)));
    if (!in) {
        return false;
    }
    if (!ValidSkinGeometry(candidate.vertices, candidate.indices, h.jointCount, 4)) {
        return false;
    }
    std::unordered_set<uint32_t> identities;
    for (size_t j = 0; j < candidate.joints.size(); ++j) {
        const auto& joint = candidate.joints[j];
        if (joint.parentIndex < (j == 0 ? -1 : 0) || joint.parentIndex >= static_cast<int32_t>(j) ||
            !identities.insert(joint.nameHash).second || !ValidInverseBind(joint.inverseBind)) {
            return false;
        }
        for (const float value : joint.localTranslation) {
            if (!std::isfinite(value)) {
                return false;
            }
        }
        for (const float value : joint.localScale) {
            if (!std::isfinite(value)) {
                return false;
            }
        }
        double norm = 0;
        for (const float value : joint.localRotation) {
            norm += double(value) * value;
        }
        if (!std::isfinite(norm) || norm == 0) {
            return false;
        }
    }
    if ((extended && !ReadSkinLods(in, candidate)) ||
        (morph && !ReadSkinMorphs(in, candidate, size)) || in.tellg() != size) {
        return false;
    }
    out = std::move(candidate);
    return true;
}

inline constexpr uint64_t kMaxDecodedClipBytes = 256u << 20;

struct AnimDecodeBudget {
    uint64_t remaining = kMaxDecodedClipBytes;
};

inline bool LoadAnimClipAsset(const std::filesystem::path& path,
                              AnimClipAsset& out,
                              size_t jointCount = kMaxJointsPerSkeleton,
                              AnimDecodeBudget* budget = nullptr,
                              uint32_t copies = 1) {
    Luminumbra::Filesystem::ContentInput in(path, std::ios::binary | std::ios::ate);
    if (!in)
        return false;
    const auto size = in.tellg();
    if (size < static_cast<std::streamoff>(sizeof(LanimHeader)))
        return false;
    uint64_t remaining = static_cast<uint64_t>(size) - sizeof(LanimHeader);
    in.seekg(0);
    AnimClipAsset candidate;
    in.read(reinterpret_cast<char*>(&candidate.header), sizeof(candidate.header));
    if (!in || candidate.header.magic != kLanimMagic ||
        (candidate.header.version != kLanimMorphVersion &&
         candidate.header.version != kLanimVersion &&
         candidate.header.version != kLanimLegacyVersion) ||
        !std::isfinite(candidate.header.duration) || candidate.header.duration < 0) {
        return false;
    }
    const bool current = candidate.header.version != kLanimLegacyVersion;
    bool hasWeights = false;
    const size_t headerSize = current ? sizeof(LanimTrackHeaderV2) : sizeof(LanimTrackHeader);
    const uint64_t count = candidate.header.trackCount;
    const uint64_t morph = candidate.header.version == kLanimMorphVersion ? 1u : 0u;
    if (jointCount > kMaxJointsPerSkeleton || count < morph || count > 3 * jointCount + morph ||
        count > remaining / headerSize || remaining > kMaxDecodedClipBytes || !copies) {
        return false;
    }
    // Times and values occupy exactly their wire size. Charge the decoded track
    // objects and all retained copies before either reserve or any key allocation.
    const uint64_t decoded =
        sizeof(AnimClipAsset) + count * sizeof(AnimTrack) + (remaining - count * headerSize);
    const auto available = budget ? budget->remaining : kMaxDecodedClipBytes;
    if (decoded > available / copies) {
        return false;
    }
    candidate.tracks.reserve(candidate.header.trackCount);
    std::unordered_set<uint64_t> targets;
    for (uint32_t t = 0; t < candidate.header.trackCount; ++t) {
        if (remaining < headerSize)
            return false;
        remaining -= headerSize;
        AnimTrack track;
        in.read(reinterpret_cast<char*>(&track.header), sizeof(track.header));
        if (current) {
            uint32_t mode = 0;
            in.read(reinterpret_cast<char*>(&mode), sizeof(mode));
            if (mode < static_cast<uint32_t>(AnimInterpolation::Step) ||
                mode > static_cast<uint32_t>(AnimInterpolation::CubicSpline))
                return false;
            track.interpolation = static_cast<AnimInterpolation>(mode);
        }
        if (!in || !ValidTrackShape(track.header.targetType, track.header.componentCount)) {
            return false;
        }
        if (track.header.targetType == static_cast<uint32_t>(AnimTargetType::Weights)) {
            if (hasWeights || candidate.header.version != kLanimMorphVersion) {
                return false;
            }
            hasWeights = true;
        }
        const uint64_t values = uint64_t(track.header.keyCount) * track.header.componentCount *
                                (track.interpolation == AnimInterpolation::CubicSpline ? 3u : 1u);
        const uint64_t bytes = (uint64_t(track.header.keyCount) + values) * sizeof(float);
        if (bytes > remaining ||
            !targets.insert((uint64_t(track.header.jointNameHash) << 32) | track.header.targetType)
                 .second)
            return false;
        remaining -= bytes;
        track.times.resize(track.header.keyCount);
        track.values.resize(static_cast<size_t>(values));
        in.read(reinterpret_cast<char*>(track.times.data()),
                static_cast<std::streamsize>(track.times.size() * sizeof(float)));
        in.read(reinterpret_cast<char*>(track.values.data()),
                static_cast<std::streamsize>(track.values.size() * sizeof(float)));
        if (!in || !ValidateAnimTrack(track, candidate.header.duration))
            return false;
        candidate.tracks.push_back(std::move(track));
    }
    if (remaining != 0 || (candidate.header.version == kLanimMorphVersion && !hasWeights) ||
        in.peek() != std::char_traits<char>::eof() || in.bad()) {
        return false;
    }
    if (budget) {
        budget->remaining -= decoded * copies;
    }
    out = std::move(candidate);
    return true;
}

} // namespace luminumbra::animation
