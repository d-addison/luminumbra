#include "AcousticPaths.h"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <optional>

#include <glm/common.hpp>
#include <glm/geometric.hpp>

namespace Luminumbra::Client::Audio {
namespace {

constexpr float kSpeedOfSound = 343.0f;
constexpr std::uint16_t kUnvisited = 0xffff;
constexpr std::size_t kBuckets = 16; // More than the largest step, so a ring suffices.

struct Step {
    glm::ivec3 move;
    std::uint16_t cost;
};

// Six faces, then twelve edges, in a fixed order so equal routes always resolve
// the same way.
constexpr std::array<Step, 18> MakeSteps() {
    std::array<Step, 18> steps{};
    std::size_t count = 0;
    for (int axes = 1; axes <= 2; ++axes)
        for (int z = -1; z <= 1; ++z)
            for (int y = -1; y <= 1; ++y)
                for (int x = -1; x <= 1; ++x)
                    if (x * x + y * y + z * z == axes)
                        steps[count++] = {{x, y, z},
                                          static_cast<std::uint16_t>(axes == 1 ? 10 : 14)};
    return steps;
}
constexpr auto kSteps = MakeSteps();

glm::vec3 SpherePoint(int index, int count) {
    const float y = 1.0f - 2.0f * (static_cast<float>(index) + 0.5f) / static_cast<float>(count);
    const float ring = std::sqrt(std::max(0.0f, 1.0f - y * y));
    const float angle =
        static_cast<float>(index) * std::numbers::pi_v<float> * (3.0f - std::sqrt(5.0f));
    return {ring * std::cos(angle), y, ring * std::sin(angle)};
}

// Energy left at `hz` after a detour of `extra` metres (Kurze-Anderson barrier fit).
float DiffractedEnergy(float extra, float hz) {
    const float fresnel = 2.0f * extra * hz / kSpeedOfSound;
    const float x = std::sqrt(2.0f * std::numbers::pi_v<float> * std::max(fresnel, 0.0f));
    const float shadow = x > 1e-3f ? x / std::tanh(x) : 1.0f;
    return 1.0f / std::max(shadow * shadow, 1.0f);
}

// Cutoff of two equal one-pole filters that lose `ratio` in energy at 4 kHz.
float CutoffFor(float ratio) {
    const float root = std::sqrt(1.0f / std::clamp(ratio, 1e-6f, 1.0f));
    return std::clamp(4000.0f / std::sqrt(std::max(root - 1.0f, 1e-4f)), 80.0f, kOpenLowPassHz);
}

} // namespace

AcousticSurfaces MakeAcousticSurfaces(const AcousticMaterialTable& table) {
    // Smooth-sample values from the table become rough natural ground: sound meets
    // cracks and ledges that a one-metre cell leaves out, about three bounces' worth.
    constexpr float kRoughness = 3.0f;
    const auto rough = [](float value) {
        return 1.0f - std::pow(1.0f - std::clamp(value, 0.0f, 1.0f), kRoughness);
    };
    const auto convert = [&](const AcousticMaterial& material) {
        AcousticSurface surface;
        surface.absorption = {rough(material.absorption.low),
                              rough(material.absorption.mid),
                              rough(material.absorption.high)};
        surface.transmission = {
            material.transmission.low, material.transmission.mid, material.transmission.high};
        surface.scattering = rough(material.scattering.mid);
        return surface;
    };
    const AcousticSurface stone = convert(table.Require("stone"));
    const AcousticSurface soil = convert(table.Require("soil"));
    // Air, stone, soil, grass, sand, deepslate, lumin crystal, water.
    return {stone, stone, soil, soil, soil, stone, stone, convert(table.Require("water"))};
}

AcousticPathSolver::AcousticPathSolver()
    : cost_(AcousticGrid::kCells, kUnvisited)
    , came_from_(AcousticGrid::kCells, 0)
    , wanted_(AcousticGrid::kCells, 0)
    , buckets_(kBuckets) {
    touched_.reserve(kMaxVisits);
}

bool AcousticPathSolver::Clear(const AcousticGrid& grid,
                               const glm::vec3& from,
                               const glm::vec3& to) {
    ++work_.rays;
    const glm::vec3 offset = to - from;
    const float distance = glm::length(offset);
    // A source rests against its own surface, so the last metre does not count.
    return distance <= 1.0f || !grid.Raycast(from, offset / distance, distance - 0.9f);
}

void AcousticPathSolver::Search(const AcousticGrid& grid,
                                const glm::ivec3& start,
                                std::size_t wanted) {
    for (const std::uint32_t cell : touched_)
        cost_[cell] = kUnvisited;
    touched_.clear();
    for (auto& bucket : buckets_)
        bucket.clear();

    const auto first = static_cast<std::uint32_t>(AcousticGrid::CellIndex(start));
    cost_[first] = 0;
    touched_.push_back(first);
    buckets_[0].push_back(first);
    constexpr auto limit = static_cast<std::uint32_t>(kMaxPath * 10.0f);
    std::size_t queued = 1;
    for (std::uint32_t cost = 0; cost <= limit && queued > 0; ++cost) {
        auto& bucket = buckets_[cost % kBuckets];
        for (const std::uint32_t index : bucket) {
            --queued;
            if (cost_[index] != cost)
                continue; // Reached more cheaply since it was queued.
            if (++work_.visits > kMaxVisits)
                return;
            if (wanted_[index] != 0 && --wanted == 0)
                return;
            const int at = static_cast<int>(index);
            const glm::ivec3 cell(at % AcousticGrid::kSide,
                                  at / AcousticGrid::kSide % AcousticGrid::kSide,
                                  at / (AcousticGrid::kSide * AcousticGrid::kSide));
            for (std::size_t s = 0; s < kSteps.size(); ++s) {
                const auto& [move, price] = kSteps[s];
                const glm::ivec3 other = cell + move;
                if (!AcousticGrid::Contains(other))
                    continue;
                const auto to = static_cast<std::uint32_t>(AcousticGrid::CellIndex(other));
                const auto total = static_cast<std::uint16_t>(cost + price);
                if (cost_[to] <= total || grid.At(other) != 0)
                    continue;
                // No squeezing diagonally between two solid cells that touch.
                if (price != 10) {
                    bool open = true;
                    for (int axis = 0; axis < 3 && open; ++axis)
                        if (move[axis] != 0) {
                            glm::ivec3 beside = cell;
                            beside[axis] += move[axis];
                            open = grid.At(beside) == 0;
                        }
                    if (!open)
                        continue;
                }
                if (cost_[to] == kUnvisited)
                    touched_.push_back(to);
                cost_[to] = total;
                came_from_[to] = static_cast<std::uint8_t>(s);
                buckets_[total % kBuckets].push_back(to);
                ++queued;
            }
        }
        bucket.clear();
    }
}

std::size_t AcousticPathSolver::Solve(const AcousticGrid& grid,
                                      const AcousticSurfaces& surfaces,
                                      const glm::vec3& listener,
                                      std::span<const AcousticPathSource> sources,
                                      std::span<AcousticPath> out) {
    work_ = {};
    const std::size_t count = std::min({sources.size(), out.size(), kMaxSources});
    std::array<std::optional<glm::ivec3>, kMaxSources> cells{};
    std::size_t wanted = 0;
    const auto start = grid.OpenCellNear(listener);
    const glm::vec3 grid_origin(grid.origin);

    for (std::size_t i = 0; i < count; ++i) {
        const auto& source = sources[i];
        AcousticPath& path = out[i];
        path = {};
        path.apparent = source.position;
        path.path_m = glm::length(source.position - listener);
        if (!std::isfinite(path.path_m) || !AcousticGrid::Contains(grid.LocalCell(source.position)))
            continue; // Beyond the grid nothing is known, so nothing is claimed.
        const float spread = std::max(source.radius_m, 0.6f);
        int seen = Clear(grid, listener, source.position) ? 1 : 0;
        for (int ray = 1; ray < kSightRays; ++ray)
            seen += Clear(
                grid, listener, source.position + spread * SpherePoint(ray - 1, kSightRays - 1));
        path.visible = static_cast<float>(seen) / static_cast<float>(kSightRays);
        if (seen == kSightRays || !start)
            continue;
        cells[i] = grid.OpenCellNear(source.position);
        if (cells[i]) {
            auto& mark = wanted_[AcousticGrid::CellIndex(*cells[i])];
            wanted += mark == 0;
            mark = 1;
        }
    }
    if (wanted > 0)
        Search(grid, *start, wanted);
    for (std::size_t i = 0; i < count; ++i)
        if (cells[i])
            wanted_[AcousticGrid::CellIndex(*cells[i])] = 0;

    for (std::size_t i = 0; i < count; ++i) {
        AcousticPath& path = out[i];
        if (path.visible >= 1.0f)
            continue;
        const glm::vec3 position = sources[i].position;
        const float straight = std::max(glm::length(position - listener), 0.5f);

        // Through the ground. Each metre passes the material's fraction again.
        std::array<float, 3> through{1.0f, 1.0f, 1.0f};
        const auto solid = grid.SolidLength(listener, position);
        ++work_.rays;
        for (std::size_t id = 1; id < solid.size(); ++id)
            for (std::size_t band = 0; band < 3; ++band)
                through[band] *=
                    std::pow(std::clamp(surfaces[id].transmission[band], 1e-6f, 1.0f), solid[id]);

        // Around it: pull the cell route straight and measure what is left.
        float around_low = 0.0f;
        float around_high = 0.0f;
        glm::vec3 corner = position;
        path.path_m = 0.0f;
        if (cells[i] && cost_[AcousticGrid::CellIndex(*cells[i])] != kUnvisited) {
            glm::ivec3 cell = *cells[i];
            glm::vec3 anchor = position;
            glm::vec3 previous = position;
            float length = 0.0f;
            // At most 60 m at one metre a step.
            for (int guard = 0; guard < 61 && cell != *start; ++guard) {
                const glm::vec3 centre = glm::vec3(cell) + 0.5f + grid_origin;
                if (!Clear(grid, anchor, centre)) {
                    length += glm::length(previous - anchor);
                    anchor = previous;
                }
                previous = centre;
                cell -= kSteps[came_from_[AcousticGrid::CellIndex(cell)]].move;
            }
            if (!Clear(grid, anchor, listener)) {
                length += glm::length(previous - anchor);
                anchor = previous;
            }
            length += glm::length(listener - anchor);
            corner = anchor;
            path.path_m = std::max(length, straight);
            const float extra = path.path_m - straight;
            const float spreading = (straight / path.path_m) * (straight / path.path_m);
            around_low = DiffractedEnergy(extra, 500.0f) * spreading;
            around_high = DiffractedEnergy(extra, 4000.0f) * spreading;
        }

        const float hidden = 1.0f - path.visible;
        const float low = path.visible + hidden * std::min(around_low + through[0], 1.0f);
        const float high = path.visible + hidden * std::min(around_high + through[1], 1.0f);
        path.gain = std::sqrt(std::clamp(low, 0.0f, 1.0f));
        path.low_pass_hz = CutoffFor(low > 1e-9f ? high / low : 0.0f);
        // The room hears more of a hidden source than the ear does directly, but a
        // sealed one only leaks through the wall.
        const float open = path.path_m > 0.0f ? straight / path.path_m : 0.0f;
        path.reverb_send =
            std::max(path.gain, std::sqrt(open) * (path.path_m > 0.0f ? 0.7f : 0.0f));
        if (path.path_m > 0.0f && around_low > through[0])
            path.apparent = glm::mix(corner, position, path.visible);
    }
    return count;
}

AcousticEnclosure MeasureEnclosure(const AcousticGrid& grid,
                                   const AcousticSurfaces& surfaces,
                                   const glm::vec3& listener) {
    AcousticEnclosure room;
    if (!std::isfinite(listener.x + listener.y + listener.z))
        return room;
    std::array<float, 3> absorbed{};
    float length = 0.0f;
    int hits = 0;
    for (int ray = 0; ray < kEnclosureRays; ++ray) {
        const auto hit =
            grid.Raycast(listener, SpherePoint(ray, kEnclosureRays), AcousticGrid::kSide);
        if (!hit)
            continue;
        ++hits;
        length += hit->distance;
        const auto& surface = surfaces[std::min<std::size_t>(hit->material, surfaces.size() - 1)];
        for (std::size_t band = 0; band < 3; ++band)
            absorbed[band] += surface.absorption[band];
    }
    room.openness = 1.0f - static_cast<float>(hits) / kEnclosureRays;
    if (hits == 0)
        return room;
    // From an interior point the mean distance to the walls is close to 3/4 of the
    // mean free path 4V/S. Openings absorb everything that reaches them.
    room.mean_free_path = length / static_cast<float>(hits) * 4.0f / 3.0f;
    for (std::size_t band = 0; band < 3; ++band) {
        const float mean = std::clamp((absorbed[band] + static_cast<float>(kEnclosureRays - hits)) /
                                          kEnclosureRays,
                                      0.005f,
                                      0.99f);
        const float loss = -std::log(1.0f - mean);
        room.rt60[band] = 0.0403f * room.mean_free_path / loss;
    }
    return room;
}

} // namespace Luminumbra::Client::Audio
