#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "RegionCache.h"

namespace Luminumbra::World {

// Cache salt for lake changes that TerrainGenParams does not show. Raising it discards
// generated far ground; worlds without lakes keep theirs.
inline constexpr std::uint32_t kLakeWorldgenVersion = 2u;

// Lakes that the ground holds. A lake has one flat level, below every point of the ground along
// its shore, and its shore is one closed contour of the lake noise. The result is a pure function
// of the two samplers and the parameters, whichever column is asked first.
class LakeField {
public:
    // Both samplers must be pure and callable from any thread.
    using NoiseSampler = std::function<void(
        std::span<const float> xs, std::span<const float> zs, std::span<float> noise)>;
    // bed: the finished ground without lakes. hold: the height that keeps a lake in, which is the
    // water surface in a river and the bed elsewhere.
    using GroundSampler = std::function<void(std::span<const float> xs,
                                             std::span<const float> zs,
                                             std::span<float> bed,
                                             std::span<float> hold)>;

    // The level stays at least this far under the lowest ground along the shore.
    static constexpr float kFreeboardM = 0.5f;
    static constexpr std::size_t kDefaultCacheCells = 1024;
    static constexpr std::size_t kMaxCacheCells = 4096;

    struct Params {
        float depth_m = 6.0f;
        float max_carve_m = 30.0f;
        float threshold = 0.45f;    // lake noise below this never holds a lake
        float floor_level_m = 0.0f; // the sea: no lake at or below it
        float bank_m = kFreeboardM; // how far the shore stands above the water, at least
        std::size_t cache_cells = kDefaultCacheCells;
    };

    // All lakes share one world lattice, so two of them can be compared node by node.
    static constexpr int kPitchM = 12;
    static constexpr int kCellNodes = 64;
    static constexpr int kCellM = kPitchM * kCellNodes;
    // The furthest node of a lake from its peak on either axis, and the bank around it.
    static constexpr int kReachNodes = 62;
    static constexpr int kBankNodes = 1;
    static constexpr int kReachM = (kReachNodes + kBankNodes) * kPitchM;
    // A column looks at the lakes of the cells around its own; a lake looks at every cell whose
    // lake could touch it.
    static constexpr int kColumnCells = 1;
    static constexpr int kRivalCells = 2;
    static_assert(kReachM <= kColumnCells * kCellM);
    static_assert(2 * kReachM <= kRivalCells * kCellM);
    struct Lake {
        std::int64_t peak_x = 0; // lattice node
        std::int64_t peak_z = 0;
        float peak = 0.0f;
        float contour = 0.0f;
        float level = 0.0f;
        std::int64_t min_x = 0; // lattice rectangle: the lake and its bank
        std::int64_t min_z = 0;
        int width = 0;
        int height = 0;
        std::vector<float> field; // at or above the contour inside the lake, below it outside

        bool holds(std::int64_t node_x, std::int64_t node_z) const;
    };
    using Lakes = std::vector<std::shared_ptr<const Lake>>;

    struct Column {
        float level = 0.0f;
        float weight = 0.0f; // 0 at the shore, 1 at the peak
    };

    struct Work {
        std::size_t noise_samples = 0;
        std::size_t ground_samples = 0;
        std::size_t waits = 0; // times a thread had to wait for another one's lake
    };
    struct Memory {
        std::size_t shapes = 0, candidates = 0, cells = 0;
        std::size_t bytes = 0;
    };

    struct TableStats {
        std::size_t limit = 0;
        std::size_t entries = 0;
        std::uint64_t built = 0;
    };
    struct CacheStats {
        TableStats shapes;
        TableStats candidates;
        TableStats neighborhoods;
        std::size_t shape_bytes = 0;
        std::size_t lake_bytes = 0;
        std::size_t neighborhood_bytes = 0;
        std::size_t payload_bytes = 0;
    };

    // A warm field shares caches with a sampler over the same noise, ground and parameters.
    LakeField(const Params& params,
              NoiseSampler noise,
              GroundSampler ground,
              const LakeField* warm = nullptr);
    ~LakeField();
    LakeField(const LakeField&) = delete;
    LakeField& operator=(const LakeField&) = delete;

    static std::int64_t CellOf(float world);
    // Every lake that reaches a column of this cell. Cached; the cache is bounded.
    std::shared_ptr<const Lakes> LakesNear(std::int64_t cell_x, std::int64_t cell_z) const;
    bool known(std::int64_t cell_x, std::int64_t cell_z) const;
    static std::optional<Column> At(const Lakes& lakes, float world_x, float world_z);
    // How far the bed is lowered in a lake column whose ground stands at `bed` metres.
    float Carve(const Column& column, float bed) const;
    // A river surface where the river runs into the lake. surface: what it is without the lake.
    float RiverSurface(const Column& column, float surface) const;
    // Two lakes, or one lake and the bank of the other, share ground.
    static bool Touch(const Lake& a, const Lake& b);
    Work work() const;
    Memory memory() const;
    // Walks the retained values for a memory report. Sample after workers have drained.
    CacheStats cache_stats() const;

private:
    struct Cache;
    struct Shape;
    using Key = std::pair<std::int64_t, std::int64_t>;

    // Without `wait` these give up instead of waiting for an entry another thread is building:
    // an empty answer, or a busy decision.
    std::shared_ptr<const Shape> shape(Key cell, bool wait) const;
    std::shared_ptr<const std::shared_ptr<const Lake>> candidate(Key cell, bool wait) const;
    struct Decision {
        bool busy = false;
        std::shared_ptr<const Lake> lake;
    };
    Decision lake(Key cell, bool wait) const;
    Shape build_shape(Key cell) const;
    std::shared_ptr<const Lake> build_candidate(const Shape& shape) const;

    Params m_params;
    NoiseSampler m_noise;
    GroundSampler m_ground;
    // One thread works out a missing entry. Shapes need no other entry and candidates need only
    // shapes, so nobody waits in a circle.
    struct Caches;
    std::shared_ptr<Caches> m_caches;
    mutable std::mutex m_work_mutex;
    mutable Work m_work;
};

} // namespace Luminumbra::World
