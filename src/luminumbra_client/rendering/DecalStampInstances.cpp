#include "DecalStampInstances.h"

#include "rhi/DecalBoxDraw.h"

#include <algorithm>
#include <cmath>
#include <glm/gtc/matrix_inverse.hpp>
#include <glm/gtc/type_ptr.hpp>

namespace Luminumbra::Rendering {
namespace {
constexpr float kDegToRad = 0.017453292519943295f;

std::array<float, 16> Flatten(const glm::mat4& m) {
    std::array<float, 16> out{};
    std::copy_n(glm::value_ptr(m), 16, out.begin());
    return out;
}
} // namespace

glm::mat4 StampBoxToWorld(const Materials::PlacedStamp& placed, const glm::mat4& part_to_world) {
    const glm::vec3 normal =
        glm::normalize(glm::vec3(placed.normal[0], placed.normal[1], placed.normal[2]));
    // The same tangent frame PlaceStamps jitters along, so roll and jitter share an origin.
    const glm::vec3 helper = std::fabs(normal.y) < 0.9f ? glm::vec3(0, 1, 0) : glm::vec3(1, 0, 0);
    const glm::vec3 tangent = glm::normalize(glm::cross(helper, normal));
    const glm::vec3 bitangent = glm::cross(normal, tangent);
    const float c = std::cos(placed.rollRad);
    const float s = std::sin(placed.rollRad);
    const glm::vec3 x = tangent * c + bitangent * s;
    const glm::vec3 y = bitangent * c - tangent * s;

    glm::mat4 local(1.0f);
    local[0] = glm::vec4(x * placed.sizeM[0], 0.0f);
    local[1] = glm::vec4(y * placed.sizeM[1], 0.0f);
    local[2] = glm::vec4(normal * placed.depthM, 0.0f);
    local[3] = glm::vec4(placed.position[0], placed.position[1], placed.position[2], 1.0f);
    return part_to_world * local;
}

void AppendPartDecals(std::vector<DecalWorldInstance>& out,
                      const Materials::DecalManifest& manifest,
                      std::string_view role,
                      std::uint64_t seed,
                      std::span<const std::string_view> active_states,
                      const glm::mat4& part_to_world,
                      std::uint64_t id_base,
                      Props::StoryState story) {
    std::uint64_t ordinal = 0;
    for (const auto& placed : Materials::PlaceStamps(manifest, role, seed, active_states, story)) {
        DecalWorldInstance instance;
        instance.id = id_base * 16u + ordinal++;
        instance.stamp_index = placed.stampIndex;
        instance.weight = placed.weight;
        instance.box_to_world = StampBoxToWorld(placed, part_to_world);
        out.push_back(instance);
    }
}

Materials::DecalCandidate DecalCandidateFor(const DecalWorldInstance& instance) {
    const glm::mat4& m = instance.box_to_world;
    const glm::vec3 half_diagonal = 0.5f * (glm::vec3(m[0]) + glm::vec3(m[1]) + glm::vec3(m[2]));
    // Longest of the four corner diagonals bounds every corner from the centre.
    const glm::vec3 alt1 = 0.5f * (glm::vec3(m[0]) + glm::vec3(m[1]) - glm::vec3(m[2]));
    const glm::vec3 alt2 = 0.5f * (glm::vec3(m[0]) - glm::vec3(m[1]) + glm::vec3(m[2]));
    const glm::vec3 alt3 = 0.5f * (-glm::vec3(m[0]) + glm::vec3(m[1]) + glm::vec3(m[2]));
    const float radius = std::max(std::max(glm::length(half_diagonal), glm::length(alt1)),
                                  std::max(glm::length(alt2), glm::length(alt3)));
    Materials::DecalCandidate candidate;
    candidate.id = instance.id;
    candidate.center = {m[3].x, m[3].y, m[3].z};
    candidate.radius = radius;
    return candidate;
}

Rhi::DecalBoxInstance MakeDecalBoxInstance(const Materials::DecalManifest& manifest,
                                           const DecalWorldInstance& instance,
                                           const glm::mat4& view) {
    const auto stamps = manifest.Stamps();
    const Materials::DecalStamp& stamp =
        stamps[std::min<std::size_t>(instance.stamp_index, stamps.size() - 1)];
    const glm::mat4 box_to_view = view * instance.box_to_world;
    Rhi::DecalBoxInstance out;
    out.box_to_view = Flatten(box_to_view);
    out.view_to_box = Flatten(glm::inverse(box_to_view));
    out.atlas_rect = Materials::AtlasRect(manifest, stamp);
    out.tint_opacity = {
        stamp.tint[0], stamp.tint[1], stamp.tint[2], stamp.opacity * instance.weight};
    out.shape = {stamp.normalStrength, stamp.roughnessDelta, stamp.edgeFade, 0.0f};
    out.angle = {std::cos(stamp.angleFadeStartDeg * kDegToRad),
                 std::cos(stamp.angleFadeEndDeg * kDegToRad),
                 0.0f,
                 0.0f};
    out.ids = {stamp.receiverMask, 0u, 0u, 0u};
    return out;
}

} // namespace Luminumbra::Rendering
