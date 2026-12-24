#pragma once

// How sound gets from each source to the listener through a one-metre grid:
// straight, around corners, or through the ground. Worker thread only.

#include "AcousticGrid.h"
#include "AcousticMaterialTable.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include <glm/vec3.hpp>

namespace Luminumbra::Client::Audio {

// Low, mid and high bands as in data/audio/acoustic_materials.json.
struct AcousticSurface {
    std::array<float, 3> absorption{0.02f, 0.03f, 0.04f};
    std::array<float, 3> transmission{0.02f, 0.01f, 0.005f}; // Energy, through one metre.
    float scattering = 0.15f;
};
// Indexed by MaterialType id; entry 0 (air) is unused.
using AcousticSurfaces = std::array<AcousticSurface, AcousticGrid::kMaterials>;

[[nodiscard]] AcousticSurfaces MakeAcousticSurfaces(const AcousticMaterialTable& table);

inline constexpr float kOpenLowPassHz = 20'000.0f;

struct AcousticPath {
    float gain = 1.0f; // Amplitude, on top of the mixer's straight-line distance gain.
    float low_pass_hz = kOpenLowPassHz;
    // World point the sound seems to come from: the source, or the last corner.
    glm::vec3 apparent{0.0f};
    float reverb_send = 1.0f; // How much of it excites the listener's space.
    float visible = 1.0f;     // [0, 1] share of the source in plain sight.
    float path_m = 0.0f;      // Length of the open route; 0 when there is none.
};

struct AcousticPathSource {
    glm::vec3 position{0.0f};
    float radius_m = 0.0f;
};

// The space around the listener, estimated from 128 rays.
struct AcousticEnclosure {
    float openness = 1.0f;       // [0, 1] share of directions that meet no surface.
    float mean_free_path = 0.0f; // Metres.
    std::array<float, 3> rt60{0.0f, 0.0f, 0.0f};
};

inline constexpr int kEnclosureRays = 128;
[[nodiscard]] AcousticEnclosure MeasureEnclosure(const AcousticGrid& grid,
                                                 const AcousticSurfaces& surfaces,
                                                 const glm::vec3& listener);

class AcousticPathSolver {
public:
    static constexpr std::size_t kMaxSources = 96;
    static constexpr int kSightRays = 9;
    // Cells one search may settle, whatever the terrain looks like.
    static constexpr std::size_t kMaxVisits = 120'000;
    static constexpr float kMaxPath = 60.0f;

    struct Work {
        std::size_t rays = 0;
        std::size_t visits = 0;
    };

    AcousticPathSolver();

    // Fills `out` for the first min(sources, kMaxSources) sources; returns that count.
    std::size_t Solve(const AcousticGrid& grid,
                      const AcousticSurfaces& surfaces,
                      const glm::vec3& listener,
                      std::span<const AcousticPathSource> sources,
                      std::span<AcousticPath> out);

    [[nodiscard]] const Work& last_work() const {
        return work_;
    }

private:
    [[nodiscard]] bool Clear(const AcousticGrid& grid, const glm::vec3& from, const glm::vec3& to);
    void Search(const AcousticGrid& grid, const glm::ivec3& start, std::size_t wanted);

    std::vector<std::uint16_t> cost_;     // Tenths of a metre; 0xffff unvisited.
    std::vector<std::uint8_t> came_from_; // Step that reached the cell.
    std::vector<std::uint8_t> wanted_;    // Cells some hidden source sits in.
    std::vector<std::uint32_t> touched_;
    std::vector<std::vector<std::uint32_t>> buckets_;
    Work work_{};
};

} // namespace Luminumbra::Client::Audio
