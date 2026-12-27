#pragma once

#include "FoliageGroundMesh.h"
#include "FoliageSurfaceSlots.h"
#include "GroundCover.h"
#include "LandmarkVolumes.h"
#include "luminumbra_common/core/IntegerPrimitives.h"
#include "luminumbra_common/core/WaterSeedInputs.h"
#include "luminumbra_common/world/BiomeTable.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

namespace Luminumbra::Rendering {

// Interpolate continuous climate inputs before applying first-match ranges.
// Four-metre knots include both edges, shared exactly by adjacent footprints.
struct FoliageClimateGrid {
    static constexpr std::size_t cells = 4;
    static constexpr std::size_t side = cells + 1;
    std::array<World::BiomeClimateSample, side * side> knots{};
    std::uint64_t signature = Core::kFnv1a64HistoricalBasis;

    World::BiomeClimateSample at(float u, float v) const {
        const float x = std::clamp(u, 0.0f, 1.0f) * cells;
        const float z = std::clamp(v, 0.0f, 1.0f) * cells;
        const auto ix = std::min(static_cast<std::size_t>(x), cells - 1);
        const auto iz = std::min(static_cast<std::size_t>(z), cells - 1);
        const auto start = iz * side + ix;
        const float dx = x - static_cast<float>(ix);
        const float dz = z - static_cast<float>(iz);
        const auto interpolate = [&](auto member, std::size_t i) {
            const auto line = [&](std::size_t offset) {
                return std::lerp((knots[offset].*member)[i], (knots[offset + 1].*member)[i], dx);
            };
            return std::lerp(line(start), line(start + side), dz);
        };
        World::BiomeClimateSample sample;
        for (std::size_t i = 0; i < sample.values.size(); ++i) {
            sample.values[i] = interpolate(&World::BiomeClimateSample::values, i);
            sample.rates[i] = interpolate(&World::BiomeClimateSample::rates, i);
        }
        return sample;
    }
};

// Absolute elevations let the worker compare water with the actual triangle
// under each root, even where it differs from the generated heightmap.
struct FoliageWaterGrid {
    static constexpr float clearance = 0.18f;
    static constexpr std::size_t max_side = HighWaterSeedInputs::kResolution;
    std::size_t side = max_side;
    std::array<float, max_side * max_side> levels{};
    std::uint64_t signature = Core::kFnv1a64HistoricalBasis;

    float at(float u, float v) const {
        const auto cell = [&](float t) {
            const float p = std::clamp(t, 0.0f, 1.0f) * static_cast<float>(side);
            return std::min(static_cast<std::size_t>(p), side - 1);
        };
        return levels[cell(v) * side + cell(u)];
    }
};

struct FoliageScatterInput {
    glm::ivec2 chunk_xz{0, 0};
    glm::vec3 origin{0.0f};
    float extent_m = 32.0f;
    u8 biome_id = 255;
    // Uniform density, or an upper bound for candidate enumeration. Only
    // transition columns need interpolation. The immutable corner samples
    // travel with the worker request, without any world access on the worker.
    float density = 0.0f;
    std::optional<glm::vec4> density_corners{};
    std::shared_ptr<const FoliageClimateGrid> climate{};
    // Sea level is implicit, so inland dry columns need no grid.
    std::shared_ptr<const FoliageWaterGrid> water{};

    template<class Level>
    void sample_water(Level level, int resolution = HighWaterSeedInputs::kResolution) {
        // BankWaterAt continues the sheet one cell in all eight directions.
        // Include the neighbouring cell centres even across chunk boundaries.
        constexpr auto max_pitch = FoliageWaterGrid::max_side + 2;
        const std::size_t side = resolution == 8 ? 8 : FoliageWaterGrid::max_side;
        const auto pitch = side + 2;
        const float step = extent_m / static_cast<float>(side);
        const auto surface = [&](float x, float z) {
            if (side == FoliageWaterGrid::max_side)
                return level(x, z);
            // Medium remaps river depths from four one-metre samples. Protect
            // the highest of these and the cell centre used for lakes.
            const float d = step * 0.25f;
            return std::max({level(x, z),
                             level(x - d, z - d),
                             level(x + d, z - d),
                             level(x - d, z + d),
                             level(x + d, z + d)});
        };
        std::array<float, max_pitch * max_pitch> samples;
        float highest = SEA_LEVEL;
        for (std::size_t z = 0; z < pitch; ++z) {
            for (std::size_t x = 0; x < pitch; ++x) {
                const float h = surface(origin.x + (static_cast<float>(x) - 0.5f) * step,
                                        origin.z + (static_cast<float>(z) - 0.5f) * step);
                samples[z * pitch + x] = h;
                highest = std::max(highest, h);
            }
        }
        water.reset();
        if (highest <= SEA_LEVEL)
            return;
        auto grid = std::make_shared<FoliageWaterGrid>();
        grid->side = side;
        for (std::size_t z = 0; z < side; ++z) {
            for (std::size_t x = 0; x < side; ++x) {
                float bank = SEA_LEVEL;
                for (std::size_t dz = 0; dz < 3; ++dz) {
                    const auto i = (z + dz) * pitch + x;
                    bank = std::max({bank, samples[i], samples[i + 1], samples[i + 2]});
                }
                grid->levels[z * side + x] = bank;
            }
        }
        grid->signature =
            Core::Fnv1a64(grid->levels.data(), side * side * sizeof(float), grid->signature);
        water = std::move(grid);
    }

    template<class Sample>
    void sample_climate(const World::BiomeTable& table, Sample sample) {
        auto grid = std::make_shared<FoliageClimateGrid>();
        const float step = extent_m / FoliageClimateGrid::cells;
        for (std::size_t i = 0; i < grid->knots.size(); ++i) {
            auto& knot = grid->knots[i];
            knot = sample(origin.x + step * static_cast<float>(i % FoliageClimateGrid::side),
                          origin.z + step * static_cast<float>(i / FoliageClimateGrid::side));
            for (const auto* field : {&knot.values, &knot.rates}) {
                grid->signature = Core::Fnv1a64(field->data(), sizeof(*field), grid->signature);
            }
        }
        climate = std::move(grid);
        density_corners.reset();
        // A narrow biome can lie entirely between knots. Bound the enumeration
        // by the table maximum and apply the actual cutoff at the candidate.
        density = 0;
        for (const auto& biome : table.biomes()) {
            density = std::max(density, biome.vegetation.density);
        }
    }

    template<class Sample>
    void sample_density(Sample sample) {
        climate.reset();
        const float x = origin.x + extent_m;
        const float z = origin.z + extent_m;
        const glm::vec4 corners{
            sample(origin.x, origin.z), sample(x, origin.z), sample(origin.x, z), sample(x, z)};
        density = std::max({corners.x, corners.y, corners.z, corners.w});
        if (corners == glm::vec4(density))
            density_corners.reset();
        else
            density_corners = corners;
    }

    float density_at(float x, float z) const {
        if (!density_corners.has_value())
            return density;
        // Adjacent columns use the same two endpoints and the same blend
        // along their common edge. Ease to zero slope across that edge.
        const auto& c = *density_corners;
        const float u = glm::smoothstep(0.f, extent_m, x - origin.x);
        const float v = glm::smoothstep(0.f, extent_m, z - origin.z);
        return std::lerp(std::lerp(c.x, c.y, u), std::lerp(c.z, c.w, u), v);
    }
};

struct FoliageGroundSample {
    float height = 0.0f;
    float slope = 0.0f;
    float moisture = 0.0f;
    bool valid = true;

    // Prefer the flatter face on a shared edge, independent of mesh publication order.
    void include(const FoliageGroundMesh::Hit& hit) {
        if (hit.valid &&
            (!valid || hit.height > height || (hit.height == height && hit.slope < slope))) {
            valid = true;
            height = hit.height;
            slope = std::clamp(hit.slope, 0.0f, 1.0f);
            moisture = 1.0f - slope;
        }
    }
};

inline std::uint64_t foliage_splitmix64(std::uint64_t value) {
    value += 0x9E3779B97F4A7C15ull;
    value = (value ^ (value >> 30)) * 0xBF58476D1CE4E5B9ull;
    value = (value ^ (value >> 27)) * 0x94D049BB133111EBull;
    return value ^ (value >> 31);
}

inline std::uint64_t foliage_column_hash(int x, int z, u8 biome, std::uint64_t seed) {
    auto hash = foliage_splitmix64(static_cast<std::uint64_t>(static_cast<std::uint32_t>(x)) ^
                                   0x51AF7C3D9E0B12A7ull);
    hash = foliage_splitmix64(
        hash ^ (static_cast<std::uint64_t>(static_cast<std::uint32_t>(z)) * 0xD1B54A32D192ED03ull));
    hash = foliage_splitmix64(hash ^ (static_cast<std::uint64_t>(biome) * 0x9E3779B97F4A7C15ull));
    return seed == 0 ? hash
                     : foliage_splitmix64(hash ^ foliage_splitmix64(seed ^ 0x434F564552763100ull));
}

inline std::uint64_t foliage_candidate_hash(std::uint64_t hash, std::uint32_t candidate) {
    return foliage_splitmix64(hash ^
                              (static_cast<std::uint64_t>(candidate) * 0xA24BAED4963EE407ull));
}

inline std::uint64_t foliage_placement_hash(int x, int z, u8 biome, std::uint32_t candidate) {
    return foliage_candidate_hash(foliage_column_hash(x, z, biome, 0), candidate);
}

inline float foliage_hash_unit(std::uint64_t hash) {
    return static_cast<float>(hash >> 40) / 16777216.0f;
}

// Keep protection and CPU packing in sync with grass_scatter.comp.
inline float foliage_size_jitter(std::uint64_t variant_hash) {
    return 0.8f + 0.4f * foliage_hash_unit(foliage_splitmix64(variant_hash ^ 0x123456789ABCDEFull));
}

// A footprint has one immutable set of candidate coordinates and choices.
// The fourth word is zero for rejection. Positive values encode one plus
// (ordinal before bank and landmark masks * 256 + card index). At most 21 bits, exactly
// representable in the existing 16-byte surface slot.
struct FoliagePlacement {
    static constexpr std::uint32_t kCandidates = 8192;
    std::uint64_t basis;
    std::uint32_t count;
    float density_scale;
    const GroundCover* cover;
    const CoverRow* row;
    const LandmarkVolumes* landmarks;
    const std::vector<GroundCover::Anchor>* anchors = nullptr;

    FoliagePlacement(const FoliageScatterInput& chunk,
                     const GroundCover* table,
                     float scale,
                     const LandmarkVolumes* volumes = nullptr)
        : basis(foliage_column_hash(chunk.chunk_xz.x,
                                    chunk.chunk_xz.y,
                                    chunk.climate ? World::kNoBiome : chunk.biome_id,
                                    table ? table->seed : 0))
        , count(static_cast<std::uint32_t>(
              std::lround(std::clamp(chunk.density * scale, 0.0f, 1.0f) * kCandidates)))
        , density_scale(scale)
        , cover(table)
        , row(table ? &table->row(chunk.biome_id) : nullptr)
        , landmarks(volumes) {
        if (cover && cover->ecotopes.has_value()) {
            const auto& columns = *cover->ecotopes;
            const auto it = columns.find({chunk.chunk_xz.x, chunk.chunk_xz.y});
            anchors = it == columns.end() ? nullptr : &it->second;
            count = anchors ? static_cast<std::uint32_t>(anchors->size()) : 0;
        }
    }

    static std::size_t card_index(float word) {
        return (static_cast<std::uint32_t>(word) - 1u) & 255u;
    }

    // Store the ordinal before camera culling. Moving the camera can change
    // a column's quota without invalidating or re-uploading its surface.
    template<typename Query>
    glm::vec4
    fill(std::vector<glm::vec4>& grid, const FoliageScatterInput& chunk, Query query) const {
        grid.resize(kCandidates);
        glm::vec4 first{0};
        std::uint32_t next_ordinal = 0;
        for (std::uint32_t i = 0; i < kCandidates; ++i) {
            auto& hit = grid[i];
            hit = sample(chunk, i, query, &next_ordinal);
            if (cover && hit.w > 0 && first.w == 0)
                first = hit;
        }
        return first;
    }

    std::size_t select(std::uint64_t hash) const {
        return select(hash, *row);
    }

    std::size_t select(std::uint64_t hash, const CoverRow& choices) const {
        float pick = foliage_hash_unit(hash) * choices.total;
        const CoverKey* chosen = &choices.keys.back();
        for (const auto& key : choices.keys) {
            if (pick < key.weight) {
                chosen = &key;
                break;
            }
            pick -= key.weight;
        }
        const auto& cards = chosen->variants(hash);
        auto index = cards.first;
        if (cards.meshVariants)
            return index + Client::App::SpeciesVariantIndex(hash, cards.count);
        if (cards.count > 1) {
            float variant = foliage_hash_unit(foliage_splitmix64(hash ^ 0x56415249414E5401ull)) *
                            cards.variant_weight;
            while (index + 1 < cards.first + cards.count &&
                   variant >= cover->cards[index].density_weight) {
                variant -= cover->cards[index++].density_weight;
            }
        }
        return index;
    }

    template<typename Query>
    glm::vec4 sample(const FoliageScatterInput& chunk,
                     std::uint32_t candidate,
                     Query query,
                     std::uint32_t* next_ordinal = nullptr) const {
        if (cover && cover->keyed && candidate >= count) {
            return {};
        }
        const auto h0 = foliage_candidate_hash(basis, candidate);
        const auto h1 = foliage_splitmix64(h0 ^ 0x2545F4914F6CDD1Dull);
        const float x = anchors ? anchors->at(candidate).x
                                : chunk.origin.x + foliage_hash_unit(h0) * chunk.extent_m;
        const float z = anchors ? anchors->at(candidate).z
                                : chunk.origin.z + foliage_hash_unit(h1) * chunk.extent_m;
        if (!cover) {
            // Standalone support queries return raw terrain data without a palette.
            const auto hit = query(x, z);
            return {hit.height, hit.moisture, hit.slope, hit.valid ? 1.0f : 0.0f};
        }
        const CoverRow* choices = row;
        float local = chunk.density_at(x, z);
        if (!anchors && chunk.climate && cover->blend_table) {
            const auto climate = chunk.climate->at((x - chunk.origin.x) / chunk.extent_m,
                                                   (z - chunk.origin.z) / chunk.extent_m);
            const auto mix = cover->blend_table->blend(climate);
            local = mix.density;
            // Independent of position, thinning, species and variant draws.
            const auto draw = foliage_hash_unit(foliage_splitmix64(h1 ^ 0x42494F4D454D4958ull));
            choices = &cover->row(mix.choose(draw));
        }
        // Reject against local density before an expensive ground probe. Legacy
        // support queries still visit every slot in the standalone palette.
        const float cutoff = std::clamp(local * density_scale, 0.0f, 1.0f) * kCandidates;
        const bool rejected =
            !anchors && (choices->keys.empty() || static_cast<float>(candidate) + 0.5f > cutoff);
        if (chunk.climate && rejected) {
            return {};
        }
        const auto hit = query(x, z);
        if (candidate >= count || rejected || !hit.valid || !std::isfinite(hit.height) ||
            hit.height <= 0.4f || !(hit.slope >= 0 && hit.slope < 0.70f) ||
            !(hit.moisture >= 0 && hit.moisture <= 1)) {
            return {};
        }
        const auto h2 = foliage_splitmix64(h1 ^ 0x9E3779B97F4A7C15ull);
        const float head = 1.0f - hit.slope / 0.70f;
        const float accept =
            local * 2.4f * density_scale * (head * head) * (0.78f + 0.22f * hit.moisture);
        // The ecotope scheduler has already applied biome density and field falloff.
        if (!anchors && foliage_hash_unit(h2) > accept) {
            return {};
        }
        const auto h3 = foliage_splitmix64(h2 ^ 0xBF58476D1CE4E5B9ull);
        const auto index = anchors ? anchors->at(candidate).card : select(h3, *choices);
        const auto& card = cover->cards[index];
        if (cover->spawn) {
            // Clear a 5 m square and a capsule-width exit along the default
            // camera's -Z heading. Include room for card width and tip bend.
            const auto d = glm::vec2{x, z} - *cover->spawn;
            const float margin = card.route_clearance;
            if ((std::abs(d.x) <= 2.5f + margin && std::abs(d.y) <= 2.5f + margin) ||
                (std::abs(d.x) <= 1.0f + margin && d.y >= -16 - margin && d.y <= 0))
                return {};
        }
        if (hit.slope >= card.max_slope || hit.moisture < card.wetness.x ||
            hit.moisture > card.wetness.y)
            return {};
        // Removing a tuft must not promote an unrelated root elsewhere in
        // the column through the radial cutoff. Masks leave holes in the order.
        const auto ordinal = next_ordinal ? (*next_ordinal)++ : 0u;
        if (chunk.water) {
            const float level = chunk.water->at((x - chunk.origin.x) / chunk.extent_m,
                                                (z - chunk.origin.z) / chunk.extent_m);
            if (hit.height <= level + FoliageWaterGrid::clearance)
                return {};
        }
        if (landmarks && !landmarks->allows({x, z}, card.height * foliage_size_jitter(h3), h0))
            return {};
        return {x, hit.height, z, static_cast<float>(256u * ordinal + index + 1)};
    }
};

// Copied once at mesh publication. Jobs retain const owners, never Chunk/GL
// storage. A remesh replaces the owner rather than modifying this payload.
struct FoliageMeshPayload {
    glm::vec3 origin;
    std::vector<VoxelVertex> vertices;
    std::vector<u32> indices;

    static std::shared_ptr<const FoliageMeshPayload>
    copy(const glm::vec3& mesh_origin,
         const std::vector<VoxelVertex>& mesh_vertices,
         const std::vector<u32>& mesh_indices) {
        if (mesh_vertices.size() > std::numeric_limits<std::size_t>::max() / sizeof(VoxelVertex) ||
            mesh_indices.size() > std::numeric_limits<std::size_t>::max() / sizeof(u32) ||
            mesh_indices.size() / 3 > std::numeric_limits<u32>::max())
            throw std::length_error("foliage mesh exceeds query index range");
        const auto vertex_bytes = mesh_vertices.size() * sizeof(VoxelVertex);
        const auto index_bytes = mesh_indices.size() * sizeof(u32);
        if (vertex_bytes > std::numeric_limits<std::size_t>::max() - index_bytes)
            throw std::length_error("foliage mesh exceeds payload byte range");
        return std::make_shared<const FoliageMeshPayload>(
            FoliageMeshPayload{mesh_origin, mesh_vertices, mesh_indices});
    }
};

struct FoliageGroundVersion {
    std::uint64_t mesh = 0;    // Column mesh revision (world epoch when absent).
    std::uint64_t support = 0; // Exact scatter footprint signature.
    bool operator==(const FoliageGroundVersion&) const = default;
};

struct FoliageQueryMesh {
    ChunkID id;
    std::shared_ptr<const FoliageMeshPayload> payload;
    std::shared_ptr<const FoliageGroundMesh> query;
};

struct FoliageGroundRequest {
    FoliageSurfaceSlots::Key key;
    FoliageGroundVersion version;
    FoliageScatterInput chunk;
    // Synchronous and scheduled queries share the same highest-hit tie break.
    std::vector<FoliageQueryMesh> meshes;
    std::shared_ptr<const GroundCover> cover{};
    float density_scale = 1;
    std::shared_ptr<const LandmarkVolumes> landmarks{};
};

// Public executor-independent work item: run once on an executor, then consume
// after ready(). The request is immutable; result publication is release/acquire.
class FoliageGroundBuild {
public:
    static constexpr std::size_t kCandidates = FoliagePlacement::kCandidates;
    explicit FoliageGroundBuild(FoliageGroundRequest request)
        : input(std::move(request)) {}

    const FoliageGroundRequest input;
    std::vector<FoliageQueryMesh> queries;
    std::vector<glm::vec4> samples;
    glm::vec4 first_sample{0};
    bool failed = false; // Read only after ready().

    void run() noexcept {
        try {
            if (input.meshes.size() > queries.max_size() ||
                input.meshes.size() >
                    std::numeric_limits<std::size_t>::max() / sizeof(FoliageQueryMesh))
                throw std::length_error("foliage query snapshot exceeds storage range");
            queries.reserve(input.meshes.size());
            for (const auto& mesh : input.meshes) {
                auto query = mesh.query;
                if (!query)
                    query = std::make_shared<const FoliageGroundMesh>(
                        mesh.payload->origin, mesh.payload->vertices, mesh.payload->indices);
                // Results need only queries. The immutable input owns payloads
                // until the in-flight work item is consumed or discarded.
                queries.push_back({mesh.id, {}, std::move(query)});
            }
            // Exactly 8192 vec4s (128 KiB) per work item, independent of density.
            static_assert(kCandidates <=
                          std::numeric_limits<std::size_t>::max() / sizeof(glm::vec4));
            const FoliagePlacement placement(
                input.chunk, input.cover.get(), input.density_scale, input.landmarks.get());
            first_sample = placement.fill(samples, input.chunk, [&](float x, float z) {
                return sample_queries(queries, x, z);
            });
        } catch (...) {
            failed = true;
            samples.clear();
            queries.clear();
        }
        m_ready.store(true, std::memory_order_release);
    }
    bool ready() const {
        return m_ready.load(std::memory_order_acquire);
    }
    static void execute(void* payload) {
        static_cast<FoliageGroundBuild*>(payload)->run();
    }
    static FoliageGroundSample
    sample_queries(const std::vector<FoliageQueryMesh>& meshes, float x, float z) {
        FoliageGroundSample sample{};
        sample.valid = false;
        for (const auto& mesh : meshes) {
            const auto hit = mesh.query->sample(x, z);
            sample.include(hit);
        }
        return sample;
    }

private:
    std::atomic<bool> m_ready{false};
};

// Owner-thread admission and completion ledger. At most eight outstanding
// items (1 MiB of candidate output), four new items per frame. Payload/query
// owners are shared with resident terrain; no mesh arrays are copied on enqueue.
// Destroying the ledger never waits: executors retain each item's lifetime.
class FoliageGroundQueue {
public:
    static constexpr std::size_t kInFlight = 8;
    static constexpr std::size_t kPerFrame = 4;
    struct Stats {
        std::uint64_t dispatched = 0;
        std::uint64_t completed = 0;
        std::uint64_t stale_rejected = 0;
        std::uint64_t max_age_frames = 0;
    };
    void begin_frame() {
        ++m_frame;
        m_submitted = 0;
        clear_stats();
    }
    void clear_stats() {
        m_stats = {};
    }
    bool can_enqueue(FoliageSurfaceSlots::Key key) const {
        if (m_submitted == kPerFrame)
            return false;
        bool free = false;
        for (const auto& slot : m_slots) {
            if (slot.build && slot.build->input.key == key)
                return false;
            free = free || !slot.build;
        }
        return free;
    }
    std::shared_ptr<FoliageGroundBuild> enqueue(FoliageGroundRequest input) {
        if (!can_enqueue(input.key))
            return {};
        for (auto& slot : m_slots) {
            if (!slot.build) {
                slot.build = std::make_shared<FoliageGroundBuild>(std::move(input));
                slot.frame = m_frame;
                slot.invalidated = false;
                ++m_submitted;
                ++m_stats.dispatched;
                return slot.build;
            }
        }
        return {};
    }
    // Edits invalidate even an absent -> present -> absent transition while a
    // job is running. Retain its slot until completion, so edits cannot flood
    // the executor with replacement jobs or free snapshots still in use.
    void invalidate(std::optional<std::uint64_t> column = std::nullopt) {
        for (auto& slot : m_slots)
            if (slot.build && (!column || slot.build->input.key.column == *column))
                slot.invalidated = true;
    }
    // Only for executor admission rejection: the item has never been run.
    void withdraw(const std::shared_ptr<FoliageGroundBuild>& build) {
        if (!build)
            return;
        for (auto& slot : m_slots) {
            if (slot.build == build) {
                slot.build.reset();
                if (m_stats.dispatched != 0)
                    --m_stats.dispatched;
                return;
            }
        }
    }
    template<typename Validate, typename Consume>
    void poll(Validate validate, Consume consume) {
        for (auto& slot : m_slots) {
            if (!slot.build)
                continue;
            m_stats.max_age_frames = std::max(m_stats.max_age_frames, m_frame - slot.frame);
            if (!slot.build->ready())
                continue;
            ++m_stats.completed;
            if (slot.invalidated || !validate(slot.build->input))
                ++m_stats.stale_rejected;
            else if (!slot.build->failed)
                consume(*slot.build);
            slot.build.reset();
        }
    }
    const Stats& stats() const {
        return m_stats;
    }

private:
    struct Slot {
        std::shared_ptr<FoliageGroundBuild> build;
        std::uint64_t frame = 0;
        bool invalidated = false;
    };
    std::array<Slot, kInFlight> m_slots{};
    std::uint64_t m_frame = 0;
    std::size_t m_submitted = 0;
    Stats m_stats{};
};

} // namespace Luminumbra::Rendering
