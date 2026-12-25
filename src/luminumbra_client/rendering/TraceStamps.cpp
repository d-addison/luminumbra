#include "TraceStamps.h"

#include <algorithm>
#include <cmath>

namespace Luminumbra::Rendering {
namespace {

using world::SimulatedTraceCell;
using world::SimulatedTraceField;
using world::TraceActorKind;
using world::TraceCellKey;

constexpr std::uint64_t kFadeStep = 150;

std::uint32_t Mix(TraceCellKey key) {
    std::uint32_t h = static_cast<std::uint32_t>(key.x) * 0x9e3779b9u ^
                      static_cast<std::uint32_t>(key.z) * 0x85ebca6bu;
    h ^= h >> 15;
    h *= 0x2c1b3c6du;
    return h ^ (h >> 13);
}

// The box looks straight down; its +Y edge points along `forward`.
DecalWorldInstance Ground(const Materials::DecalManifest& manifest,
                          const Materials::DecalStamp& stamp,
                          glm::vec3 at,
                          glm::vec2 forward,
                          std::uint64_t id,
                          float weight) {
    DecalWorldInstance out;
    out.id = id;
    out.stamp_index = static_cast<std::uint32_t>(&stamp - manifest.Stamps().data());
    out.box_to_world[0] = glm::vec4(-forward.y * stamp.sizeM[0], 0, forward.x * stamp.sizeM[0], 0);
    out.box_to_world[1] = glm::vec4(forward.x * stamp.sizeM[1], 0, forward.y * stamp.sizeM[1], 0);
    out.box_to_world[2] = glm::vec4(0, stamp.depthM, 0, 0);
    out.box_to_world[3] = glm::vec4(at, 1);
    out.weight = weight;
    return out;
}

void Append(std::vector<DecalWorldInstance>& out,
            const Materials::DecalManifest& manifest,
            TraceCellKey key,
            const SimulatedTraceCell& cell,
            std::uint64_t tick) {
    const std::uint32_t h = Mix(key);
    const std::uint64_t id =
        ((static_cast<std::uint64_t>(static_cast<std::uint32_t>(key.x)) << 32) |
         static_cast<std::uint32_t>(key.z))
        << 1;
    const glm::vec3 middle(static_cast<float>(key.x) + 0.5f,
                           static_cast<float>(cell.height_mm) / 1000.0f,
                           static_cast<float>(key.z) + 0.5f);
    if (cell.flags & SimulatedTraceField::kScorchBit) {
        if (const auto* soot = manifest.FindStamp("scorch_soot")) {
            const float turn = static_cast<float>(h & 1023u) / 1024.0f * 6.2831853f;
            out.push_back(
                Ground(manifest, *soot, middle, {std::cos(turn), std::sin(turn)}, id, 1.0f));
        }
        return;
    }
    const bool player = cell.actor == TraceActorKind::Player;
    if ((!player && cell.actor != TraceActorKind::Creature) ||
        !(cell.flags & SimulatedTraceField::kPathWearMask))
        return;
    glm::vec2 forward(cell.dir_x_milli, cell.dir_z_milli);
    const auto* print = manifest.FindStamp(player ? "footprint_boot" : "footprint_paw");
    const std::uint64_t age = tick > cell.last_stamp_tick ? tick - cell.last_stamp_tick : 0;
    if (!print || glm::length(forward) < 1.0f ||
        age >= SimulatedTraceField::kDefaultTrackMaxAgeTicks)
        return;
    forward = glm::normalize(forward);
    const glm::vec2 side(-forward.y, forward.x);
    const float weight =
        1.0f -
        static_cast<float>(age) / static_cast<float>(SimulatedTraceField::kDefaultTrackMaxAgeTicks);
    const float half_stride = player ? 0.24f : 0.18f;
    const float half_gauge = player ? 0.10f : 0.08f;
    const float drift = (static_cast<float>(h & 255u) / 255.0f - 0.5f) * 0.12f;
    for (int foot = 0; foot < 2; ++foot) {
        const float sign = foot == 0 ? -1.0f : 1.0f;
        const glm::vec2 offset =
            forward * (sign * half_stride) + side * (sign * half_gauge + drift);
        out.push_back(Ground(manifest,
                             *print,
                             middle + glm::vec3(offset.x, 0, offset.y),
                             forward,
                             id | static_cast<std::uint64_t>(foot),
                             weight));
    }
}

glm::ivec2 CellOf(glm::vec3 eye) {
    const auto coordinate = [](float value) {
        constexpr float kLimit = static_cast<float>(SimulatedTraceField::kMaxAbsCoord);
        return std::isfinite(value)
                   ? static_cast<int>(std::floor(std::clamp(value, -kLimit, kLimit)))
                   : 0;
    };
    return {coordinate(eye.x), coordinate(eye.z)};
}

} // namespace

std::vector<DecalWorldInstance> BuildTraceStamps(const Materials::DecalManifest& manifest,
                                                 const SimulatedTraceField& field,
                                                 glm::vec3 eye,
                                                 std::uint64_t tick) {
    std::vector<DecalWorldInstance> out;
    if (field.empty())
        return out;
    const glm::ivec2 middle = CellOf(eye);
    constexpr int kRadius = TraceStamps::kRadiusCells;
    for (int dz = -kRadius; dz <= kRadius; ++dz)
        for (int dx = -kRadius; dx <= kRadius; ++dx) {
            const TraceCellKey key{middle.x + dx, middle.y + dz};
            if (dx * dx + dz * dz > kRadius * kRadius)
                continue;
            if (const auto* cell = field.find_cell(key))
                Append(out, manifest, key, *cell, tick);
        }
    return out;
}

std::optional<std::vector<DecalWorldInstance>>
TraceStamps::Update(const Materials::DecalManifest& manifest,
                    const SimulatedTraceField& field,
                    glm::vec3 eye,
                    std::uint64_t tick) {
    const View view{&field, field.generation(), tick / kFadeStep, CellOf(eye)};
    if (m_view == view)
        return std::nullopt;
    m_view = view;
    return BuildTraceStamps(manifest, field, eye, tick);
}

} // namespace Luminumbra::Rendering
