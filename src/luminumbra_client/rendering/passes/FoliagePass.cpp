#include "FoliagePass.h"
#include "../FarWorldReplay.h"
#include "../FoliageGroundMesh.h"
#include "../FoliageGroundWork.h"
#include "../SurfaceWeatherFrame.h"
#include "../TraceFieldRenderMirror.h"
#include "luminumbra_common/core/CaptureContentPaths.h"
#include "luminumbra_common/core/IntegerPrimitives.h"
#include "rendering/rhi/DebugGroups.h"
#include "rendering/rhi/DrawResources.h"
#include "rendering/rhi/GraphicsDevice.h"

#include "app/FrameAttribution.h"
#include "app/RenderMeasurement.h"
#include "core/Log.h"
#include "core/Profiler.h"
#include "luminumbra/core/Types.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/world/Chunk.h"
#include "rendering/Camera.h"
#include "rendering/RenderContext.h"
#include "rendering/RenderFrameTypes.h"
#include "rendering/Shader.h"
#include <limits>

#include <glm/ext/matrix_float4x4.hpp>
#include <glm/ext/vector_float4.hpp>
#include <glm/ext/vector_int3.hpp>
#include <glm/geometric.hpp>
#include <glm/trigonometric.hpp>
#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <ratio>
#include <sstream>
#include <stdexcept>
#include <string>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Luminumbra::Rendering {
namespace Attribution = Client::Attribution;

void GpuPassTimer::begin() const {
    if (benchmark) {
        benchmark->begin_pass(pass);
    }
    if (begin_query) {
        *issued = false;
        Rhi::Timestamps::stamp(begin_query);
    }
}

void GpuPassTimer::end() const {
    if (benchmark) {
        benchmark->end_pass(pass);
    }
    if (end_query) {
        Rhi::Timestamps::stamp(end_query);
        *issued = true;
    }
}

struct FoliagePass::EvidenceQueries {
    Client::Measurement::SampleRing samples{64};
    BenchmarkGpuQueries queries{samples};
};

namespace {

// Construct before the stage timers so every early return publishes completed
// timings. A frame scope also catches callers outside the main scatter helper.
class RebuildAttributionScope {
public:
    explicit RebuildAttributionScope(const FoliagePass& pass)
        : m_pass(pass)
        , m_enabled(Attribution::foliage_frame_active())
        , m_phases_before(m_enabled ? Attribution::phase_total_ms() : 0) {
        if (m_enabled)
            m_start = std::chrono::steady_clock::now();
    }
    ~RebuildAttributionScope() {
        if (!m_enabled)
            return;
        const auto count = m_pass.frame_instance_count_known()
                               ? std::optional<std::size_t>(m_pass.frame_instance_count())
                               : std::nullopt;
        Attribution::record_foliage_rebuild(
            m_pass.rebuild_attribution(),
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - m_start)
                    .count() -
                (Attribution::phase_total_ms() - m_phases_before),
            m_pass.instance_capacity(),
            count,
            m_pass.frame_instance_count_generation());
    }
    RebuildAttributionScope(const RebuildAttributionScope&) = delete;
    RebuildAttributionScope& operator=(const RebuildAttributionScope&) = delete;

private:
    const FoliagePass& m_pass;
    bool m_enabled;
    double m_phases_before;
    std::chrono::steady_clock::time_point m_start{};
};

// The ring stores the indirect instance count followed by the blade records.
constexpr std::size_t kReadbackCountBytes = sizeof(u32);
constexpr std::ptrdiff_t kInstanceCountOffset =
    FoliagePass::kGrassDrawCommandOffsetBytes + sizeof(u32);

// splitmix64 -- the same deterministic mixer the  particle pass uses for seed
// derivation. PURE: no global RNG, no world-seed offset consumed.
uint64_t splitmix64(uint64_t x) {
    return foliage_splitmix64(x);
}

uint64_t scatter_signature(const FoliagePass::ChunkScatter& chunk) {
    uint64_t hash = Core::kFnv1a64HistoricalBasis;
    const auto mix = [&hash](const auto& value) {
        hash = Core::Fnv1a64(&value, sizeof(value), hash);
    };
    mix(chunk.chunk_xz.x);
    mix(chunk.chunk_xz.y);
    mix(chunk.origin.x);
    mix(chunk.origin.y);
    mix(chunk.origin.z);
    mix(chunk.extent_m);
    mix(chunk.biome_id);
    mix(chunk.density);
    if (chunk.climate) {
        mix(chunk.climate->signature);
    }
    if (!chunk.density_corners) {
        return hash;
    }
    mix(*chunk.density_corners);
    return hash;
}

std::uint32_t ordered_float_key(float value) {
    const auto bits = std::bit_cast<std::uint32_t>(value);
    return (bits & 0x80000000u) ? ~bits : (bits | 0x80000000u);
}

// Deterministic strict weak ordering of water sheets independent of input order or addresses.
bool water_surface_less(const std::shared_ptr<const FoliageWaterGrid>& a,
                        const std::shared_ptr<const FoliageWaterGrid>& b) {
    if (a == b)
        return false;
    if (!a || !b)
        return static_cast<bool>(a) > static_cast<bool>(b);
    const auto max_a = ordered_float_key(a->maximum);
    const auto max_b = ordered_float_key(b->maximum);
    if (max_a != max_b)
        return max_a > max_b;
    if (a->side != b->side)
        return a->side > b->side;
    if (a->quads.size() != b->quads.size())
        return a->quads.size() > b->quads.size();
    for (std::size_t i = 0; i < a->quads.size(); ++i) {
        for (std::size_t corner = 0; corner < 4; ++corner) {
            const auto& pa = a->quads[i][corner];
            const auto& pb = b->quads[i][corner];
            for (int axis = 0; axis < 3; ++axis) {
                const auto ka = ordered_float_key(pa[axis]);
                const auto kb = ordered_float_key(pb[axis]);
                if (ka != kb)
                    return ka < kb;
            }
        }
    }
    return false;
}

bool scatter_input_less(const FoliagePass::ChunkScatter& a,
                        const FoliagePass::ChunkScatter& b,
                        const glm::vec3& camera_pos) {
    const auto distance = [&](const FoliagePass::ChunkScatter& chunk) {
        const auto center =
            chunk.origin + glm::vec3(chunk.extent_m * 0.5f, 0, chunk.extent_m * 0.5f);
        const auto delta = glm::vec2(center.x - camera_pos.x, center.z - camera_pos.z);
        return glm::dot(delta, delta);
    };
    const auto da = distance(a), db = distance(b);
    if (da != db)
        return da < db; // Preserve nearby cover if the fixed pool saturates.
    if (a.chunk_xz != b.chunk_xz)
        return std::tie(a.chunk_xz.x, a.chunk_xz.y) < std::tie(b.chunk_xz.x, b.chunk_xz.y);
    const auto sa = scatter_signature(a), sb = scatter_signature(b);
    if (sa != sb)
        return sa < sb;
    return water_surface_less(a.water, b.water);
}

// Budget the closest point of each footprint. The actual roots taper from
// there, so even a completely flat, dense ring fits the instance pool.
float nearest_distance(float x, float z, float extent) {
    const float dx = std::max(std::abs(x) - extent * 0.5f, 0.0f);
    const float dz = std::max(std::abs(z) - extent * 0.5f, 0.0f);
    return std::sqrt(dx * dx + dz * dz);
}

constexpr double kMinimumWeight = 320.0;

double radial_weight(float metres) {
    constexpr double peak = FoliagePass::kMaxCandidatesPerChunk;
    return std::max(kMinimumWeight, std::round(peak * std::exp(-0.022 * metres)));
}

struct RadialBudget {
    double minimum = kMinimumWeight;
    double scale = 1.0;

    std::uint32_t quota(float metres) const {
        return static_cast<std::uint32_t>(minimum + scale * (radial_weight(metres) - minimum));
    }
};

// Reserve against the full lattice, independent of streamed columns, density
// and worker completion. Evicting a column must never repopulate its neighbours.
RadialBudget radial_budget(const glm::vec3& camera, float horizon) {
    static_assert(CHUNK_SIZE_X == CHUNK_SIZE_Z);
    constexpr float side = CHUNK_SIZE_X;
    constexpr double budget = FoliagePass::kMaxInstances;
    const float radius = std::ceil(horizon / side) + 1.0f;
    // Even the largest biased override fits inside 16 columns in each direction.
    // Beyond that, reserve the flat tail over the remaining bounding square
    // without walking an unbounded lattice for diagnostic cameras.
    const int reach = static_cast<int>(std::min(radius, 16.0f));
    const double width = 2.0 * radius + 1.0;
    const double inner = 2.0 * reach + 1.0;
    double columns = width * width - inner * inner;
    double total = columns * kMinimumWeight;
    const auto offset = [](float p) {
        return (std::floor(p / side) + 0.5f) * side - p;
    };
    const float cx = offset(camera.x), cz = offset(camera.z);
    for (int z = -reach; z <= reach; ++z) {
        for (int x = -reach; x <= reach; ++x) {
            const float d = nearest_distance(
                cx + static_cast<float>(x) * side, cz + static_cast<float>(z) * side, side);
            if (d <= horizon) {
                total += radial_weight(d);
                ++columns;
            }
        }
    }
    if (total <= budget)
        return {};
    // Scale only the excess so even the outermost columns keep their floor.
    // Only diagnostic ranges can have too many columns for the floor itself.
    const double reserved = columns * kMinimumWeight;
    if (reserved >= budget)
        return {0.0, budget / total};
    return {kMinimumWeight, (budget - reserved) / (total - reserved)};
}

// Two 12 m segments span a 16 m column's diagonal. Interpolate in fixed
// point as in grass_scatter.comp so the same accepted ordinals survive on
// CPU and GPU, without evaluating an exponential per blade.
struct ColumnQuota {
    static constexpr float spacing = 12.0f;
    std::uint32_t limit = FoliagePass::kMaxCandidatesPerChunk;
    std::uint32_t first_step = 0;
    std::uint32_t middle = 0;
    std::uint32_t last = 0;

    // Ordinals below the last sample survive anywhere in the column.
    bool accepts(std::uint32_t ordinal, float distance) const {
        if (middle == 0 || ordinal < last)
            return true;
        const auto step = static_cast<std::uint32_t>(distance * (256.0f / spacing));
        const auto t = std::min(512u, std::max(step, first_step) - first_step);
        const auto weighted =
            t <= 256u ? limit * (256u - t) + middle * t : middle * (512u - t) + last * (t - 256u);
        return ordinal < (weighted >> 8);
    }
};

ColumnQuota
column_quota(const FoliagePass::ChunkScatter& chunk, const glm::vec3& camera, RadialBudget budget) {
    const float half = chunk.extent_m * 0.5f;
    const float d = nearest_distance(
        chunk.origin.x + half - camera.x, chunk.origin.z + half - camera.z, chunk.extent_m);
    return {budget.quota(d),
            static_cast<std::uint32_t>(d * (256.0f / ColumnQuota::spacing)),
            budget.quota(d + ColumnQuota::spacing),
            budget.quota(d + 2 * ColumnQuota::spacing)};
}

// 64 high bits of a splitmix64 word -> [0,1).
float hash_unit(uint64_t h) {
    return foliage_hash_unit(h);
}

uint8_t to_unorm8(float v) {
    return static_cast<uint8_t>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f));
}

// IEEE-754 half-precision encode (truncating; deterministic, adequate for an
// angle), matching ParticlePass::encode_f16.
uint16_t encode_f16(float value) {
    uint32_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    const uint32_t sign = (bits >> 16) & 0x8000u;
    int32_t exponent = static_cast<int32_t>((bits >> 23) & 0xFFu) - 127 + 15;
    uint32_t mantissa = bits & 0x7FFFFFu;
    if (exponent <= 0) {
        return static_cast<uint16_t>(sign);
    }
    if (exponent >= 0x1F) {
        return static_cast<uint16_t>(sign | 0x7C00u);
    }
    return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exponent) << 10) | (mantissa >> 13));
}

} // namespace

FoliagePass::FoliagePass() = default;
FoliagePass::~FoliagePass() = default;

uint64_t
FoliagePass::placement_hash(int chunk_x, int chunk_z, u8 biome_id, uint32_t instance_index) {
    // PINNED placement function (documented design): a pure hash of
    // (chunk coords, biome id, instance index). Slope/moisture modulate the
    // EMIT decision downstream (not the hash) so the hash stays a stable
    // function of the world grid. NO global RNG, NO seed offset.
    return foliage_placement_hash(chunk_x, chunk_z, biome_id, instance_index);
}

void FoliagePass::init_shader(const std::filesystem::path& root_path) {
    const auto vertex = (root_path / "res/shaders/foliage.vert").string();
    const auto fragment = (root_path / "res/shaders/foliage.frag").string();
    const bool feedback = Rhi::foliage_feedback_supported();
    if (feedback) {
        m_shader = std::make_unique<Shader>(
            vertex.c_str(),
            fragment.c_str(),
            std::vector<std::string>{"VS_OUT.worldPos", "VS_OUT.heightT", "gl_Position"});
    }
    // An unavailable feedback link must not disable the ordinary raster pass.
    if (!feedback || !m_shader->IsValid()) {
        m_shader = std::make_unique<Shader>(vertex.c_str(), fragment.c_str());
    }
    m_draw.cache_draw_uniforms(m_shader->handle());
}

void FoliagePass::init_buffers() {
    m_gpu_generated_count.reset();
    m_instances.clear();
    m_instances.reserve(4096);
    m_draw_instance_limit = 0;

    m_draw.init();
    if (m_shader)
        m_draw.cache_draw_uniforms(m_shader->handle());
}

void FoliagePass::destroy_buffers() {
    m_traces = {};
    clear_ground_meshes();
    m_draw.reset();
    m_instances.clear();
    m_instances.shrink_to_fit();
    m_gpu_generated_count.reset();
    m_draw_instance_limit = 0;
}

void FoliagePass::reset_shader() {
    m_shader.reset();
}

void FoliagePass::update_ground_mesh(ChunkID id,
                                     const glm::ivec3& coords,
                                     const std::vector<VoxelVertex>& vertices,
                                     const std::vector<u32>& indices) {
    const auto key = detail::pack_foliage_chunk_key(coords.x, coords.z);
    m_ground_queue.invalidate(key);
    if (const auto old = m_ground_columns.find(id);
        old != m_ground_columns.end() && old->second != key)
        remove_ground_mesh(id);
    m_ground_columns[id] = key;
    auto& column = m_ground_meshes[key];
    column.meshes.insert_or_assign(
        id,
        GroundMesh{FoliageMeshPayload::copy(
                       glm::vec3(coords * glm::ivec3(CHUNK_SIZE_X, CHUNK_SIZE_Y, CHUNK_SIZE_Z)),
                       vertices,
                       indices),
                   {}});
    column.revision = ++m_next_ground_revision;
    m_chunk_cache.erase(key);
    if (key == m_rustle_column)
        m_rustle = {};
}

void FoliagePass::clear_ground_meshes() {
    m_rustle = {};
    m_ground_queue.invalidate();
    // In-flight jobs keep their immutable snapshots, but can never publish into
    // this world's absent columns (revision zero in the initial world).
    m_ground_epoch = ++m_next_ground_revision;
    m_ground_meshes.clear();
    m_ground_columns.clear();
    m_chunk_cache.clear();
    m_surf_grid_cache.clear();
    m_surface_slots.clear();
    m_slot_revisions.fill(0);
    m_instances.clear();
    m_draw_instance_limit = 0;
    m_gpu_generated_count.reset();
    m_candidate_slots = 0;
    m_candidate_count = 0;
    m_gpu_active = false;
    m_scatter_built = false;
    m_uploaded_input_hash.reset();
    m_uploaded_chunk_count = 0;
    m_attributed_signature_valid = false;
    m_foliage_build_backlog = false;
    m_instance_generation = 0;
    m_instances_from_gpu_readback = false;
    m_readback_submitted_generation = 0;
    m_build_frame = 0;
    m_instance_available_frame = 0;
    m_build_phase = 0;
    // Old-world readbacks must never repopulate the new world's instance list.
    destroy_qualification();
    m_readback_ring.shutdown();
}

void FoliagePass::remove_ground_mesh(ChunkID id) {
    const auto it = m_ground_columns.find(id);
    if (it == m_ground_columns.end())
        return;
    const auto key = it->second;
    m_ground_queue.invalidate(key);
    auto column = m_ground_meshes.find(key);
    if (column != m_ground_meshes.end()) {
        column->second.meshes.erase(id);
        if (column->second.meshes.empty()) {
            m_ground_meshes.erase(column);
        } else {
            column->second.revision = ++m_next_ground_revision;
        }
    }
    m_ground_columns.erase(it);
    m_chunk_cache.erase(key);
    if (key == m_rustle_column)
        m_rustle = {};
}

FoliagePass::SurfaceSample FoliagePass::sample_ground(
    const ChunkScatter& chunk, SurfaceQuery query, void* query_ctx, float x, float z) {
    if (!m_use_rendered_ground)
        return query(query_ctx, x, z);
    SurfaceSample sample;
    sample.valid = false;
    const auto column =
        m_ground_meshes.find(detail::pack_foliage_chunk_key(chunk.chunk_xz.x, chunk.chunk_xz.y));
    if (column == m_ground_meshes.end())
        return sample;
    for (auto& [id, mesh] : column->second.meshes) {
        (void)id;
        if (!mesh.query) {
            mesh.query = std::make_shared<const FoliageGroundMesh>(
                mesh.payload->origin, mesh.payload->vertices, mesh.payload->indices);
            // Jobs already in flight retain their own immutable payload owner.
            mesh.payload.reset();
        }
        const auto hit = mesh.query->sample(x, z);
        sample.include(hit);
    }
    return sample;
}

FoliageGroundVersion FoliagePass::ground_version(const ChunkScatter& chunk) const {
    const auto key = detail::pack_foliage_chunk_key(chunk.chunk_xz.x, chunk.chunk_xz.y);
    const auto column = m_ground_meshes.find(key);
    return {column == m_ground_meshes.end() ? m_ground_epoch : column->second.revision,
            scatter_signature(chunk)};
}

void FoliagePass::poll_ground_builds(const std::vector<ChunkScatter>& chunks,
                                     const glm::vec3& camera_pos) {
    if (!m_ground_frame_driven)
        m_ground_queue.begin_frame();
    else
        m_ground_queue.clear_stats();
    m_worker_ground_active = false;
    m_ground_queue_available = false;
    if (m_use_rendered_ground && m_ground_jobs) {
        const auto stats = m_ground_jobs->get_runtime_stats();
        m_worker_ground_active = stats.accepting_jobs && !stats.stop_requested;
        m_ground_queue_available = stats.queue_depth < kGroundJobQueueLimit;
    }
    m_ground_queue.poll(
        [&](const FoliageGroundRequest& input) {
            if (!m_use_rendered_ground || ground_version(input.chunk) != input.version)
                return false;
            // At most eight completions: this is O(1) work per horizon entry,
            // including CPU horizons larger than the GPU's 512-column limit.
            return std::any_of(chunks.begin(), chunks.end(), [&](const ChunkScatter& chunk) {
                return detail::pack_foliage_chunk_key(chunk.chunk_xz.x, chunk.chunk_xz.y) ==
                           input.key.column &&
                       contributes_to_scatter(chunk, camera_pos) &&
                       scatter_signature(chunk) == input.version.support;
            });
        },
        [&](FoliageGroundBuild& build) {
            const auto column = m_ground_meshes.find(build.input.key.column);
            if (column != m_ground_meshes.end()) {
                for (const auto& mesh : build.queries) {
                    const auto resident = column->second.meshes.find(mesh.id);
                    if (resident != column->second.meshes.end()) {
                        resident->second.query = mesh.query;
                        resident->second.payload.reset();
                    }
                }
            }
            m_surf_grid_cache.insert_or_assign(build.input.key,
                                               CachedSurfaceSamples{build.input.version.mesh,
                                                                    ++m_next_surface_revision,
                                                                    std::move(build.samples),
                                                                    build.first_sample});
        });
    if (Attribution::foliage_frame_active()) {
        const auto& stats = m_ground_queue.stats();
        m_rebuild_attribution.worker_completed = stats.completed;
        m_rebuild_attribution.worker_stale_rejected = stats.stale_rejected;
        m_rebuild_attribution.worker_queue_age_frames = stats.max_age_frames;
    }
}

bool FoliagePass::has_finished_ground_samples(const FoliageScatterInput& chunk) const {
    const auto current = ground_version(chunk);
    const auto cached = m_surf_grid_cache.find(
        {detail::pack_foliage_chunk_key(chunk.chunk_xz.x, chunk.chunk_xz.y), current.support});
    return cached != m_surf_grid_cache.end() && cached->second.support_revision == current.mesh;
}

const std::vector<glm::vec4>* FoliagePass::finished_ground_samples(const FoliageScatterInput& chunk,
                                                                   FoliageGroundVersion& version) {
    const auto current = ground_version(chunk);
    const FoliageSurfaceSlots::Key surface_key{
        detail::pack_foliage_chunk_key(chunk.chunk_xz.x, chunk.chunk_xz.y), current.support};
    const auto cached = m_surf_grid_cache.find(surface_key);
    if (cached == m_surf_grid_cache.end() || cached->second.support_revision != current.mesh)
        return nullptr;
    if (refresh_water_mask(chunk, surface_key))
        cached->second.visibility_dirty = true;
    version = current;
    version.visibility = cached->second.revision;
    return &cached->second.samples;
}

const std::vector<glm::vec4>* FoliagePass::prepare_ground_samples(const ChunkScatter& chunk) {
    const auto version = ground_version(chunk);
    const auto key = detail::pack_foliage_chunk_key(chunk.chunk_xz.x, chunk.chunk_xz.y);
    const FoliageSurfaceSlots::Key surface_key{key, version.support};
    const auto cached = m_surf_grid_cache.find(surface_key);
    if (cached != m_surf_grid_cache.end() && cached->second.support_revision == version.mesh)
        return &cached->second.samples;
    // Admission checks combined queue depth atomically below as well. Avoid
    // allocating a snapshot when the shared executor is already flooded.
    if (!m_ground_queue_available || !m_ground_queue.can_enqueue(surface_key))
        return nullptr;
    FoliageGroundRequest input{
        surface_key, version, chunk, {}, m_cover, m_density_scale, m_landmarks};
    input.chunk.water.reset();
    const auto column = m_ground_meshes.find(key);
    if (column != m_ground_meshes.end()) {
        const auto count = column->second.meshes.size();
        if (count > input.meshes.max_size() ||
            count > std::numeric_limits<std::size_t>::max() / sizeof(FoliageQueryMesh))
            throw std::length_error("foliage column snapshot exceeds storage range");
        input.meshes.reserve(count);
        for (const auto& [id, mesh] : column->second.meshes)
            input.meshes.push_back({id, mesh.payload, mesh.query});
    }
    const auto build = m_ground_queue.enqueue(std::move(input));
    if (build &&
        !m_ground_jobs->try_dispatch(&FoliageGroundBuild::execute, build, kGroundJobQueueLimit)) {
        m_ground_queue.withdraw(build);
        m_ground_queue_available = false;
    }
    if (Attribution::foliage_frame_active())
        m_rebuild_attribution.worker_dispatched = m_ground_queue.stats().dispatched;
    return nullptr;
}

bool FoliagePass::contributes_to_scatter(const ChunkScatter& chunk,
                                         const glm::vec3& camera_pos) const {
    if (!m_cover) {
        return false;
    }
    if (const auto& ecotopes = m_cover->ecotopes; ecotopes.has_value()) {
        if (!ecotopes->contains({chunk.chunk_xz.x, chunk.chunk_xz.y})) {
            return false;
        }
    } else if (!(chunk.density > 0.0f) ||
               (!chunk.climate && m_cover->row(chunk.biome_id).keys.empty())) {
        return false;
    }
    const glm::vec3 center =
        chunk.origin + glm::vec3(chunk.extent_m * 0.5f, 0.0f, chunk.extent_m * 0.5f);
    if (m_cover->keyed) {
        return nearest_distance(center.x - camera_pos.x, center.z - camera_pos.z, chunk.extent_m) <=
               m_fade_end_m;
    }
    // Preserve the standalone palette's conservative admission and global truncation.
    const float distance = std::sqrt((center.x - camera_pos.x) * (center.x - camera_pos.x) +
                                     (center.z - camera_pos.z) * (center.z - camera_pos.z));
    return !(distance - chunk.extent_m > m_fade_end_m);
}

namespace {
// Compute-program helper over the shared cached factory. Returns 0
// on any failure so the caller can fall back to the CPU scatter path.
Rhi::Program compile_compute_program(const std::string& source) {
    auto result = CreateCachedComputeProgram(source);
    if (result.failure == ComputeProgramFailure::Compile) {
        LUMINUMBRA_CORE_WARN("FoliagePass: grass_scatter.comp compile failed: {}", result.log);
    } else if (result.failure == ComputeProgramFailure::Link) {
        LUMINUMBRA_CORE_WARN("FoliagePass: grass_scatter program link failed: {}", result.log);
    }
    return std::move(result.program);
}
} // namespace

void FoliagePass::init_compute(const std::filesystem::path& root_path) {
    const Attribution::PhaseScope shader_phase(Attribution::Phase::ShaderLoad);
    // Load + compile the scatter compute shader. On any failure the pass keeps
    // m_gpu_scatter=false and the CPU rebuild loop is used (graceful fallback).
    Filesystem::ContentInput in(root_path / "res/shaders/grass_scatter.comp");
    if (!in) {
        LUMINUMBRA_CORE_WARN("FoliagePass: grass_scatter.comp not found; using CPU scatter.");
        return;
    }
    std::stringstream ss;
    ss << in.rdbuf();
    m_compute_prog = compile_compute_program(ss.str());
    if (!m_compute_prog) {
        return; // CPU fallback
    }
    Filesystem::ContentInput prefix_in(root_path / "res/shaders/grass_compact_prefix.comp");
    std::stringstream prefix_source;
    prefix_source << prefix_in.rdbuf();
    m_prefix_prog = prefix_in ? compile_compute_program(prefix_source.str()) : Rhi::Program{};
    if (!m_prefix_prog) {
        m_compute_prog.reset();
        return;
    }
    using Rhi::Access;
    using Rhi::ValueType;
    constexpr auto blade_bytes = kMaxInstances * sizeof(InstanceRecord);
    constexpr auto command_bytes = 5 * sizeof(u32);
    constexpr auto scan_bytes = 512 * sizeof(u32);
    static_assert(sizeof(GpuMetadata) == kMaxGpuChunks * (sizeof(GpuChunk) + sizeof(u32)));
    m_compute_prog.label("shader.grass_scatter");
    m_prefix_prog.label("shader.grass_prefix");
    // Bindings 0 and 7 intentionally read different parts of the same metadata.
    if (!Rhi::prepare_compute(
            m_compute_prog.handle(),
            {.samples = {{"u_traceField", Rhi::ViewDimension::Image2D, true}},
             .buffers = {{0, Access::Read, sizeof(GpuMetadata)},
                         {1, Access::Read, kMaxCandidatesPerChunk * sizeof(glm::vec4)},
                         {2, Access::Write, blade_bytes},
                         {3, Access::Read, command_bytes},
                         {4, Access::Read, 8 * sizeof(float)},
                         {5, Access::ReadWrite, sizeof(u32)},
                         {6, Access::Read, sizeof(u32)},
                         {7, Access::Read, sizeof(GpuMetadata)}},
             .constants = {{"u_chunk_count", ValueType::Int},
                           {"u_archetype_count", ValueType::Int},
                           {"u_total_weight", ValueType::Float},
                           {"u_max_candidates", ValueType::Int},
                           {"u_max_instances", ValueType::Uint},
                           {"u_density_scale", ValueType::Float},
                           {"u_camera_xz", ValueType::Float2},
                           {"u_fade_end_m", ValueType::Float},
                           {"u_wind_xz", ValueType::Float2},
                           {"u_emit", ValueType::Int},
                           {"u_traces", ValueType::Int}}}) ||
        !Rhi::prepare_compute(m_prefix_prog.handle(),
                              {.buffers = {{3, Access::Write, command_bytes},
                                           {5, Access::Read, sizeof(u32)},
                                           {6, Access::ReadWrite, sizeof(u32)},
                                           {7, Access::ReadWrite, scan_bytes}},
                               .constants = {{"u_group_count", ValueType::Uint},
                                             {"u_max_instances", ValueType::Uint},
                                             {"u_pass", ValueType::Uint}}}) ||
        !m_block_scan_ssbo.allocate(scan_bytes, "foliage_pass.block_scan_ssbo") ||
        !m_chunk_ssbo.allocate(sizeof(GpuMetadata), "foliage_pass.chunk_ssbo") ||
        !m_blade_ssbo.allocate(blade_bytes, "grass.blades.ssbo", Rhi::BufferUsage::Vertex) ||
        !m_count_ssbo.allocate(
            command_bytes, "grass.count_and_draw.ssbo", Rhi::BufferUsage::Indirect)) {
        destroy_compute();
        return;
    }
    m_gpu_scatter = true;
    LUMINUMBRA_CORE_INFO("FoliagePass: GPU grass scatter active (compute + SSBO).");
}

void FoliagePass::destroy_qualification() {
    if (m_evidence_queries)
        m_evidence_queries->queries.shutdown();
    m_evidence_queries.reset();
    m_vertex_readback.shutdown();
    m_draw.reset_feedback();
    m_qualification = {};
    m_phase_query_counts = {};
    m_vertex_selection_ready = false;
    m_rebuild_reference.clear();
}

void FoliagePass::destroy_compute() {
    destroy_qualification();
    m_uploaded_input_hash.reset();
    m_uploaded_chunk_count = 0;
    m_group_storage_bytes = 0;
    m_surface_storage_slots = 0;
    m_slot_revisions.fill(0);
    m_metadata_valid = false;
    m_palette_uploaded = false;
    m_scatter_built = false;
    m_compute_prog.reset();
    m_prefix_prog.reset();
    m_chunk_ssbo.reset();
    m_surf_ssbo.reset();
    m_blade_ssbo.reset();
    m_count_ssbo.reset();
    m_arch_ssbo.reset();
    m_group_counts_ssbo.reset();
    m_group_offsets_ssbo.reset();
    m_block_scan_ssbo.reset();
    // Free the async-readback ring's GL slots HERE, under a live context, matching
    // the explicit-teardown convention of every other GL resource in this class
    // (so the ring's destructor shutdown is a safe no-op even if FoliagePass is
    // destroyed after the GL context is gone).
    m_readback_ring.shutdown();
    m_gpu_scatter = false;
    m_gpu_generated_count.reset();
    m_gpu_count_generation = 0;
    m_gpu_active = false;
    m_instances.clear();
    m_draw_instance_limit = 0;
    m_instance_generation = 0;
    m_instances_from_gpu_readback = false;
    m_readback_submitted_generation = 0;
    m_scatter_built = false;
}

void FoliagePass::set_landmark_volumes(LandmarkVolumes volumes) {
    if (volumes.empty() && !m_landmarks)
        return;
    m_landmarks =
        volumes.empty() ? nullptr : std::make_shared<const LandmarkVolumes>(std::move(volumes));
    invalidate_placement();
    m_qualification = {};
}

bool FoliagePass::load_scatter_set(const std::filesystem::path& json_path,
                                   const World::BiomeTable* biomes,
                                   int seed,
                                   std::optional<glm::vec2> spawn,
                                   const Client::App::WorldContentKit* kit,
                                   const World::EcotopeResult* ecotopes,
                                   const std::filesystem::path& bindings_path) {
    invalidate_placement();
    m_palette_dirty = true;
    m_palette_uploaded = false;
    m_qualification = {};
    const auto fail = [this]() {
        m_cover.reset();
        m_instances.clear();
        m_draw_instance_limit = 0;
        m_gpu_active = false;
        m_gpu_generated_count.reset();
        m_gpu_count_generation = 0;
        m_candidate_slots = 0;
        m_candidate_count = 0;
        m_scatter_built = false;
        m_chunk_cache.clear();
        m_foliage_build_backlog = false;
        m_uploaded_input_hash.reset();
        m_uploaded_chunk_count = 0;
        // Retire pending readbacks without deleting GL resources: loading a
        // palette does not require a context. Normal teardown owns those objects.
        ++m_build_generation;
        m_instance_generation = 0;
        m_instances_from_gpu_readback = false;
        m_readback_submitted_generation = 0;
        m_build_frame = 0;
        m_instance_available_frame = 0;
        m_build_phase = 0;
        m_qualification = {};
        m_phase_query_counts = {};
        m_vertex_selection_ready = false;
        m_rebuild_reference.clear();
        return false;
    };
    Filesystem::ContentInput in(json_path);
    if (!in) {
        LUMINUMBRA_CORE_WARN("FoliagePass: scatter set not found '{}'.", json_path.string());
        return fail();
    }
    try {
        Client::App::BiomeScatterBindings bindings;
        const bool bound = biomes && !bindings_path.empty();
        if (bound) {
            Filesystem::ContentInput mapping(bindings_path);
            if (!mapping) {
                throw std::invalid_argument("cannot open " + bindings_path.string());
            }
            const std::string bytes(std::istreambuf_iterator<char>{mapping},
                                    std::istreambuf_iterator<char>{});
            bindings = Client::App::LoadBiomeScatterBindings(bytes);
        }
        auto cover = GroundCover::Compile(
            nlohmann::json::parse(in), biomes, seed, spawn, kit, bound ? &bindings : nullptr);
        if (ecotopes) {
            cover.bindEcotopes(*ecotopes);
        }
        m_cover = std::make_shared<const GroundCover>(std::move(cover));
    } catch (const std::exception& e) {
        LUMINUMBRA_CORE_WARN(
            "FoliagePass: failed to parse scatter set '{}': {}", json_path.string(), e.what());
        return fail();
    }
    m_enabled = true;
    m_scatter_built = false;
    LUMINUMBRA_CORE_INFO("FoliagePass: loaded {} scatter archetypes from '{}'.",
                         archetype_count(),
                         json_path.string());
    return true;
}

// Update only the visibility bit of previously accepted roots. A different
// sheet with the same decisions leaves the draw and GPU slot revisions intact.
bool FoliagePass::refresh_water_mask(const ChunkScatter& chunk, FoliageSurfaceSlots::Key key) {
    bool changed = false;
    const auto mask = [&](float x, float y, float z, float& choice, glm::vec4& first) {
        if (choice == 0)
            return;
        if (chunk.submerged(x, y, z) != (choice < 0)) {
            choice = -choice;
            changed = true;
        }
        if (choice > 0 && first.w == 0)
            first = {x, y, z, choice};
    };
    const auto records = m_chunk_cache.find(key.column);
    auto* cpu = records != m_chunk_cache.end() && records->second.placement == key.placement
                    ? &records->second
                    : nullptr;
    if (auto it = m_surf_grid_cache.find(key); it != m_surf_grid_cache.end()) {
        auto& grid = it->second;
        if (grid.water != chunk.water) {
            const bool mirrored = cpu && cpu->surface_revision == grid.revision;
            grid.water = chunk.water;
            grid.first_sample = glm::vec4(0);
            for (auto& hit : grid.samples)
                mask(hit.x, hit.y, hit.z, hit.w, grid.first_sample);
            if (changed)
                grid.revision = ++m_next_surface_revision;
            if (mirrored) {
                // CPU records keep every nonzero worker hit in candidate order.
                // Reuse its visibility decisions without sampling the water twice.
                cpu->water = grid.water;
                if (changed) {
                    cpu->first_sample = grid.first_sample;
                    cpu->surface_revision = grid.revision;
                    std::size_t index = 0;
                    for (const auto& hit : grid.samples)
                        if (hit.w != 0)
                            cpu->records.at(index++).choice = hit.w;
                }
            }
        }
    }
    if (cpu && cpu->water != chunk.water) {
        cpu->water = chunk.water;
        cpu->first_sample = glm::vec4(0);
        for (auto& root : cpu->records) {
            const auto& pos = root.blade.pos;
            mask(pos[0], pos[1], pos[2], root.choice, cpu->first_sample);
        }
    }
    return changed;
}

void FoliagePass::rebuild_instances(const std::vector<ChunkScatter>& chunks,
                                    SurfaceQuery query,
                                    void* query_ctx,
                                    const glm::vec3& camera_pos,
                                    Preparation preparation) {
    const bool collect_attribution = Attribution::foliage_frame_active();
    const RebuildAttributionScope rebuild_scope(*this);
    if (collect_attribution) {
        m_rebuild_attribution = {};
        m_rebuild_attribution.rebuild_calls = 1;
        m_rebuild_attribution.path = m_gpu_active ? Attribution::FoliagePath::ReusedGpu
                                                  : Attribution::FoliagePath::ReusedCpu;
        m_rebuild_attribution.backlog = m_foliage_build_backlog;
        m_rebuild_attribution.fallback =
            m_gpu_active ? Attribution::FallbackReason::None : m_last_fallback;
    }
    Attribution::FoliageStageTimer signature_timer(
        m_rebuild_attribution, m_rebuild_attribution.signature_ms, collect_attribution);
    poll_ground_builds(chunks, camera_pos);
    if (preparation == Preparation::Complete)
        m_worker_ground_active = false;
    // Poll only after resolving this call's input revision. A completed result
    // from the previous build must not become the snapshot for changed inputs.
    poll_vertex_evidence();
    if (m_qualification.frozen_inputs) {
        signature_timer.stop();
        if (collect_attribution)
            m_rebuild_attribution.path = Attribution::FoliagePath::FrozenGpu;
        if (m_uploaded_wind != m_wind_xz) {
            if (collect_attribution)
                m_rebuild_attribution.reasons = Attribution::Config;
            rebuild_frozen_inputs();
        }
        if (m_readback_enabled && m_readback_submitted_generation != m_build_generation)
            submit_foliage_readback();
        if (m_readback_enabled && m_gpu_active)
            poll_foliage_readback();
        return;
    }

    // Scatter cache: the instance set is a pure function of the visible chunk-set,
    // the camera chunk (the per-chunk fade cull), and the wind. It is independent of the
    // frame otherwise (the sway WAVING is animated shader-side by u_time; aSway is just
    // the wind vector). So fold those inputs into a signature and skip the rebuild when
    // unchanged — most frames the camera has not crossed a cell and no chunk
    // streamed, so this elides the per-frame CPU rebuild that capped density. On a skip
    // the ring buffer + m_draw_instance_limit from the last build are reused as-is.
    {
        LUMIN_PROFILE_ZONE_N("Foliage signature");
        // Refresh long rings in smaller steps. Low and Medium retain their
        // existing cache cadence, as does the standalone palette.
        const bool long_ring = m_cover && m_cover->keyed && m_fade_end_m > 64.0f;
        const float cell_size = long_ring ? 4.0f : 16.0f;
        auto cell = [cell_size](float v) {
            return static_cast<long long>(std::floor(v / cell_size));
        };
        std::uint64_t sig = Core::kFnv1a64HistoricalBasis;
        auto mix = [&sig](std::uint64_t v) {
            sig ^= v;
            sig *= 1099511628211ull;
        };
        mix(m_enabled ? 0x9E3779B97F4A7C15ull : 0x1ull);
        // Losing or restoring the sampler changes active/inactive output even
        // when every chunk and render setting is unchanged.
        mix(query != nullptr ? 1ull : 0ull);
        mix(m_evidence_phase);
        mix(static_cast<std::uint64_t>(cell(camera_pos.x)) * 73856093ull ^
            (static_cast<std::uint64_t>(cell(camera_pos.z)) * 19349663ull));
        // wind is in the rebuild signature ONLY in gate mode
        // (m_readback_enabled). The wind field drifts every frame, so including
        // it in normal play forced a full scatter re-bake (~5-9 ms: surface
        // re-queries + SSBO re-uploads) just to refresh the baked per-instance
        // sway vector — and the visible waving is u_time-driven shader-side, so
        // a one-rebuild-stale baked sway direction is visually negligible.
        // Dropping it lets the scatter cache ELIDE on a static/slow camera.
        // The FoliageInstancing gate, however, deliberately rebuilds with calm
        // vs windy wind and compares the baked sway (its wind-bridge isolation),
        // so in gate mode (readback on) wind MUST stay in the sig or the windy
        // rebuild would elide and the sway test would see no delta..
        if (m_readback_enabled) {
            const auto wind_component =
                static_cast<std::uint64_t>(std::llround(m_wind_xz.x * 2.0f)) ^
                (static_cast<std::uint64_t>(std::llround(m_wind_xz.y * 2.0f)) << 16);
            mix(wind_component);
        }
        mix(static_cast<std::uint64_t>(std::llround(m_fade_start_m)) ^
            (static_cast<std::uint64_t>(std::llround(m_fade_end_m)) << 20));
        mix(static_cast<std::uint64_t>(std::llround(m_density_scale * 100.0f)));
        std::uint64_t chunk_acc = 0;
        std::uint64_t ground_acc = 0;
        std::uint64_t contributing_columns = 0;
        bool visibility_changed = false;
        const bool keyed = m_cover && m_cover->keyed;
        m_contributing_water.clear();
        for (const ChunkScatter& c : chunks) {
            if (!contributes_to_scatter(c, camera_pos)) {
                continue;
            }
            ++contributing_columns;
            const std::uint64_t ch = scatter_signature(c);
            chunk_acc += splitmix64(ch); // Keep duplicate dependencies, independent of input order.
            const auto key = detail::pack_foliage_chunk_key(c.chunk_xz.x, c.chunk_xz.y);
            m_contributing_water.push_back({key, ch, &c});
            if (m_use_rendered_ground) {
                const auto column = m_ground_meshes.find(key);
                const auto revision = column == m_ground_meshes.end() ? 0 : column->second.revision;
                // Include missing support, so loss/gain cannot reuse a grid of
                // present hits. Sum mixed key/revision pairs to retain duplicate
                // dependencies while remaining independent of scatter order.
                ground_acc += splitmix64(key ^ splitmix64(revision));
            }
        }
        // Select one deterministic water input per footprint before masking so
        // conflicting duplicates cannot flip visibility or dirty GPU slots in input order.
        std::sort(m_contributing_water.begin(),
                  m_contributing_water.end(),
                  [&](const ContributingWater& a, const ContributingWater& b) {
                      if (a.key != b.key)
                          return a.key < b.key;
                      if (!keyed && a.placement != b.placement)
                          return a.placement < b.placement;
                      return scatter_input_less(*a.chunk, *b.chunk, camera_pos);
                  });
        for (std::size_t i = 0; i < m_contributing_water.size(); ++i) {
            const auto& selected = m_contributing_water[i];
            if (i > 0 && selected.key == m_contributing_water[i - 1].key &&
                (keyed || selected.placement == m_contributing_water[i - 1].placement)) {
                continue;
            }
            const FoliageSurfaceSlots::Key surface_key{selected.key, selected.placement};
            visibility_changed |= refresh_water_mask(*selected.chunk, surface_key);
            if (auto it = m_surf_grid_cache.find(surface_key);
                it != m_surf_grid_cache.end() && it->second.visibility_dirty) {
                visibility_changed = true;
                it->second.visibility_dirty = false;
            }
        }
        chunk_acc ^= contributing_columns;
        mix(ground_acc);
        mix(chunk_acc);
        if (collect_attribution) {
            // Diagnostic signature work is skipped entirely without an active collector.
            Attribution::ScatterSignature components{};
            components.ground_revision = ground_acc;
            components.camera_cell = static_cast<std::uint64_t>(cell(camera_pos.x)) * 73856093ull ^
                                     (static_cast<std::uint64_t>(cell(camera_pos.z)) * 19349663ull);
            std::uint64_t config_sig = Core::kFnv1a64HistoricalBasis;
            const auto config_mix = [&config_sig](std::uint64_t value) {
                config_sig ^= value;
                config_sig *= 1099511628211ull;
            };
            config_mix(m_enabled ? 0x9E3779B97F4A7C15ull : 0x1ull);
            config_mix(query != nullptr ? 1ull : 0ull);
            config_mix(m_evidence_phase);
            if (m_readback_enabled) {
                config_mix(static_cast<std::uint64_t>(std::llround(m_wind_xz.x * 2.0f)) ^
                           (static_cast<std::uint64_t>(std::llround(m_wind_xz.y * 2.0f)) << 16));
            }
            config_mix(static_cast<std::uint64_t>(std::llround(m_fade_start_m)) ^
                       (static_cast<std::uint64_t>(std::llround(m_fade_end_m)) << 20));
            config_mix(static_cast<std::uint64_t>(std::llround(m_density_scale * 100.0f)));
            components.config = config_sig;
            components.scatter_chunks = chunk_acc;
            m_rebuild_attribution.reasons =
                Attribution::classify_rebuild(m_attributed_signature,
                                              components,
                                              m_attributed_signature_valid,
                                              m_foliage_build_backlog);
            // Settings setters also invalidate changes smaller than the quantized
            // signature. Attribute those rebuilds even when its hash is unchanged.
            if (m_attributed_signature_valid && !m_scatter_built)
                m_rebuild_attribution.reasons |= Attribution::Config;
            if (visibility_changed)
                m_rebuild_attribution.reasons |= Attribution::ScatterChunks;
            m_attributed_signature = components;
            m_attributed_signature_valid = true;
        }
        if (m_scatter_built && sig == m_last_scatter_sig && !m_foliage_build_backlog &&
            !visibility_changed) {
            if (collect_attribution)
                m_rebuild_attribution.reasons = 0u;
            signature_timer.stop();
            // Evidence can be explicitly enabled after an ordinary build. Hash
            // the retained uploaded inputs without changing that build's data.
            if (m_gpu_active && m_uploaded_chunk_count > 0)
                collect_input_hash();
            // A busy ring may have refused the first submission for this build.
            // Retry its unchanged GPU buffer instead of permanently reusing stale evidence.
            if (m_readback_enabled && m_gpu_active &&
                m_readback_submitted_generation != m_build_generation) {
                submit_foliage_readback();
            }
            if (m_readback_enabled && m_gpu_active)
                poll_foliage_readback();
            return; // unchanged -> reuse the last build (ring VBO + frame_instance_count)
        }
        m_last_scatter_sig = sig;
        m_scatter_built = true;
    }

    signature_timer.stop();
    m_rustle = {};
    m_uploaded_input_hash.reset();
    ++m_build_generation;
    // A held blade snapshot may outlive its build, but its count cannot
    // describe the new indirect command before a matching readback completes.
    m_gpu_generated_count.reset();
    m_gpu_count_generation = 0;
    if (m_readback_enabled && m_gpu_active)
        poll_foliage_readback();
    m_build_frame = m_evidence_frame;
    m_build_phase = m_evidence_phase;
    if (!m_enabled || !m_cover || query == nullptr) {
        m_uploaded_chunk_count = 0;
        if (collect_attribution)
            m_rebuild_attribution.path = Attribution::FoliagePath::Inactive;
        // No command was submitted for this generation. Do not tag the old
        // GPU command as current on a later cache-elided readback retry.
        m_gpu_active = false;
        m_instances.clear();
        m_draw_instance_limit = 0;
        m_instance_generation = m_build_generation;
        m_instances_from_gpu_readback = false;
        m_instance_available_frame = m_evidence_frame;
        m_candidate_slots = 0;
        m_candidate_count = 0;
        return;
    }

    // Stable chunk order also fixes capped membership in the CPU fallback.
    Attribution::FoliageStageTimer sort_timer(
        m_rebuild_attribution, m_rebuild_attribution.sort_ms, collect_attribution);
    auto& ordered_chunks = m_ordered_chunks;
    ordered_chunks.assign(chunks.begin(), chunks.end());
    if (collect_attribution)
        m_rebuild_attribution.copied_bytes += ordered_chunks.size() * sizeof(ChunkScatter);
    std::sort(ordered_chunks.begin(), ordered_chunks.end(), [&](const auto& a, const auto& b) {
        return scatter_input_less(a, b, camera_pos);
    });
    if (m_cover->keyed) {
        // Multiple vertical meshes share one XZ footprint and candidate budget.
        // Order conflicting inputs deterministically as well as exact duplicates.
        std::unordered_set<std::uint64_t> visited;
        visited.reserve(ordered_chunks.size());
        std::erase_if(ordered_chunks, [&](const auto& chunk) {
            return !contributes_to_scatter(chunk, camera_pos) ||
                   !visited
                        .insert(detail::pack_foliage_chunk_key(chunk.chunk_xz.x, chunk.chunk_xz.y))
                        .second;
        });
    }
    sort_timer.stop();
    //  #4: GPU scatter path. Generates the records on the GPU (compute + SSBO);
    // execute draws from the SSBO directly via glDrawArraysIndirect.
    // it submits the blade readback through the async ring, but does NOT
    // populate m_instances itself -- that is the per-frame poll_foliage_readback
    // drain above (stale-safe), so m_instances is deliberately NOT cleared here.
    if (m_gpu_scatter &&
        rebuild_instances_gpu(ordered_chunks, query, query_ctx, camera_pos, preparation)) {
        return;
    }
    m_gpu_active = false;
    m_gpu_generated_count.reset();
    if (collect_attribution)
        m_rebuild_attribution.path = Attribution::FoliagePath::Cpu;
    if (collect_attribution) {
        if (!m_gpu_scatter)
            m_rebuild_attribution.fallback = Attribution::FallbackReason::GpuDisabled;
        m_last_fallback = m_rebuild_attribution.fallback;
    }
    const Attribution::FoliageStageTimer cpu_timer(
        m_rebuild_attribution, m_rebuild_attribution.cpu_fallback_ms, collect_attribution);

    // CPU fallback path: builds m_instances directly this frame.
    m_instances.clear();
    m_draw_instance_limit = 0;
    m_candidate_slots = 0;
    m_candidate_count = 0;

    // Cache triangle hits and choices independently of the camera. Apply the
    // column quota, distance cull and wind when copying, in GPU compaction order.
    // Budget the uncached chunk BUILDS this frame (see m_foliage_build_backlog). Cached
    // chunks are free to emit; only first-time builds (the SurfaceQuery cost) are
    // rate-limited so a fast-moving streaming burst fades foliage in over a few frames instead of
    // one ~960ms hitch.
    const int kMaxChunkBuildsPerFrame =
        preparation == Preparation::Complete ? std::numeric_limits<int>::max() : 4;
    int builds_left = kMaxChunkBuildsPerFrame;
    bool deferred_any = false;
    const auto budget = m_cover->keyed ? radial_budget(camera_pos, m_fade_end_m) : RadialBudget{};
    for (const ChunkScatter& chunk : ordered_chunks) {
        // Distance cull whole chunks past the fade horizon (no per-instance work
        // for far tiles -- gate: no foliage beyond the live ring).
        if (!contributes_to_scatter(chunk, camera_pos)) {
            continue;
        }

        // Use the cached records if present+current; otherwise build at most
        // kMaxChunkBuildsPerFrame new ordered_chunks this frame and defer the rest (they fade in
        // over subsequent frames).
        const std::uint64_t key =
            (static_cast<std::uint64_t>(static_cast<std::uint32_t>(chunk.chunk_xz.x))) |
            (static_cast<std::uint64_t>(static_cast<std::uint32_t>(chunk.chunk_xz.y)) << 32);
        const CachedChunkRecords* cachedp = nullptr;
        auto cit = m_chunk_cache.find(key);
        if (cit != m_chunk_cache.end() && cit->second.placement == scatter_signature(chunk)) {
            cachedp = &cit->second;
        } else if (builds_left > 0) {
            if (m_worker_ground_active && !prepare_ground_samples(chunk)) {
                if (collect_attribution)
                    ++m_rebuild_attribution.deferred_columns;
                deferred_any = true;
                continue;
            }
            const Attribution::FoliageStageTimer timer(
                m_rebuild_attribution, m_rebuild_attribution.surface_ms, collect_attribution);
            LUMIN_PROFILE_ZONE_N("Foliage CPU surface miss");
            if (collect_attribution)
                ++m_rebuild_attribution.surface_misses;
            cachedp = &build_chunk_records(key, chunk, query, query_ctx);
            --builds_left;
        } else {
            if (collect_attribution)
                ++m_rebuild_attribution.deferred_columns;
            deferred_any = true; // over budget this frame -> build on a later frame
            continue;
        }

        if (collect_attribution)
            ++m_rebuild_attribution.admitted_columns;
        const Attribution::FoliageStageTimer repack_timer(
            m_rebuild_attribution, m_rebuild_attribution.repack_ms, collect_attribution);
        LUMIN_PROFILE_ZONE_N("Foliage CPU repack");
        const auto& cached = cachedp->records;
        m_candidate_slots += kMaxCandidatesPerChunk;
        m_candidate_count += FoliagePlacement(chunk, m_cover.get(), m_density_scale).count;
        if (m_cover->keyed && cachedp->first_sample.w > 0 && !m_rustle.sound)
            consider_rustle(key, cachedp->first_sample, camera_pos);
        const auto quota = m_cover->keyed ? column_quota(chunk, camera_pos, budget) : ColumnQuota{};
        for (const auto& [src, choice] : cached) {
            if (choice < 0)
                continue;
            const auto ordinal = (static_cast<std::uint32_t>(choice) - 1u) >> 8;
            if (ordinal >= quota.limit || m_instances.size() >= kMaxInstances) {
                break;
            }
            // Per-instance distance-fade hard cull (camera-dependent; cheap).
            const float dxc = src.pos[0] - camera_pos.x;
            const float dzc = src.pos[2] - camera_pos.z;
            const float distance = std::sqrt(dxc * dxc + dzc * dzc);
            if (distance > m_fade_end_m || !quota.accepts(ordinal, distance)) {
                continue;
            }
            InstanceRecord rec = src;
            if (m_traces.mirror) {
                const float scale =
                    m_traces.mirror->grass_scale({src.pos[0], src.pos[1], src.pos[2]});
                if (scale == 0)
                    continue;
                rec.size[1] *= scale;
            }
            // Alpha carries the tip weight. Only the live wind words are refreshed.
            if (rec.color[3] != 0) {
                rec.sway[0] = m_wind_xz.x;
                rec.sway[1] = m_wind_xz.y;
            } else {
                rec.sway[0] = 0.0f;
                rec.sway[1] = 0.0f;
            }
            m_instances.push_back(rec);
        }
        if (m_instances.size() >= kMaxInstances) {
            break;
        }
    }

    // Prune cache entries whose chunk is no longer renderable once it grows past a soft cap, so a
    // long traverse doesn't accumulate per-chunk records without bound.
    if (m_chunk_cache.size() > 768) {
        detail::prune_foliage_cache(m_chunk_cache, ordered_chunks, [](const ChunkScatter& chunk) {
            return detail::pack_foliage_chunk_key(chunk.chunk_xz.x, chunk.chunk_xz.y);
        });
    }
    if (m_surf_grid_cache.size() > 768) {
        std::unordered_set<FoliageSurfaceSlots::Key, FoliageSurfaceSlots::KeyHash> live;
        live.reserve(ordered_chunks.size());
        for (const auto& chunk : ordered_chunks)
            live.insert({detail::pack_foliage_chunk_key(chunk.chunk_xz.x, chunk.chunk_xz.y),
                         scatter_signature(chunk)});
        for (auto it = m_surf_grid_cache.begin(); it != m_surf_grid_cache.end();)
            it = live.contains(it->first) ? std::next(it) : m_surf_grid_cache.erase(it);
    }

    // Suppress scatter-cache elision next frame while builds remain pending, so the rebuild keeps
    // draining the backlog (fading the rest of the foliage in) even if the camera holds still.
    m_foliage_build_backlog = deferred_any;

    if (collect_attribution)
        m_rebuild_attribution.backlog = m_foliage_build_backlog;
    if (collect_attribution)
        m_rebuild_attribution.copied_bytes += m_instances.size() * sizeof(InstanceRecord);
    m_instance_generation = m_build_generation;
    m_instances_from_gpu_readback = false;
    m_instance_available_frame = m_evidence_frame;
    {
        const Attribution::FoliageStageTimer timer(
            m_rebuild_attribution, m_rebuild_attribution.upload_ms, collect_attribution);
        LUMIN_PROFILE_ZONE_N("Foliage mapped upload");
        m_draw_instance_limit = m_draw.upload(m_instances);
        if (collect_attribution && m_draw_instance_limit != 0) {
            m_rebuild_attribution.uploaded_bytes += m_draw_instance_limit * sizeof(InstanceRecord);
            ++m_rebuild_attribution.uploads;
            m_rebuild_attribution.copied_bytes += m_draw_instance_limit * sizeof(InstanceRecord);
        }
    }
}

// One spatial loop for the nearest supported patch. The first accepted card
// in candidate order represents its column across rebuilds, LODs and paths.
// The backend reuses a site only when the sound binding is unchanged.
void FoliagePass::consider_rustle(std::uint64_t column,
                                  const glm::vec4& sample,
                                  const glm::vec3& camera) {
    const glm::vec3 position(sample);
    if (glm::distance(position, camera) > std::min(24.0f, m_fade_end_m))
        return;
    const auto& sound = archetype(FoliagePlacement::card_index(sample.w)).sound;
    auto hash = splitmix64(0x525553544C450001ull ^ m_cover->seed);
    for (const char byte : sound.soundId)
        hash = splitmix64(hash ^ static_cast<unsigned char>(byte));
    m_rustle = {&sound, splitmix64(column ^ hash), position};
    m_rustle_column = column;
}

// Cache in candidate order. Distance culling and the current wind are applied on copy.
const FoliagePass::CachedChunkRecords& FoliagePass::build_chunk_records(std::uint64_t key,
                                                                        const ChunkScatter& chunk,
                                                                        SurfaceQuery query,
                                                                        void* query_ctx) {
    const auto placement = scatter_signature(chunk);
    CachedChunkRecords& slot = m_chunk_cache[key];
    slot.placement = placement;
    slot.records.clear();
    slot.first_sample = glm::vec4(0);
    slot.water = chunk.water;
    const std::vector<glm::vec4>* samples = nullptr;
    const auto surface = m_surf_grid_cache.find({key, placement});
    if (m_use_rendered_ground && surface != m_surf_grid_cache.end() &&
        surface->second.support_revision == ground_version(chunk).mesh)
        samples = &surface->second.samples;
    slot.surface_revision = samples ? surface->second.revision : 0;

    const FoliagePlacement placement_data(chunk, m_cover.get(), m_density_scale, m_landmarks.get());
    const bool collect_attribution = Attribution::foliage_frame_active();
    if (collect_attribution && !chunk.climate)
        m_rebuild_attribution.surface_samples += placement_data.count;
    std::uint32_t next_ordinal = 0;
    const auto probe = [&](float x, float z) {
        if (collect_attribution && chunk.climate)
            ++m_rebuild_attribution.surface_samples;
        return sample_ground(chunk, query, query_ctx, x, z);
    };
    for (std::uint32_t idx = 0; idx < placement_data.count; ++idx) {
        auto sample = samples ? (*samples)[idx]
                              : placement_data.terrain_sample(chunk, idx, probe, &next_ordinal);
        if (sample.w == 0)
            continue;
        if (!samples && chunk.submerged(sample.x, sample.y, sample.z))
            sample.w = -sample.w;
        if (sample.w > 0 && slot.first_sample.w == 0)
            slot.first_sample = sample;
        const auto& arch = archetype(FoliagePlacement::card_index(std::abs(sample.w)));
        const auto h0 = foliage_candidate_hash(placement_data.basis, idx);
        const auto h1 = splitmix64(h0 ^ 0x2545F4914F6CDD1Dull);
        const auto h2 = splitmix64(h1 ^ 0x9E3779B97F4A7C15ull);
        const auto h3 = splitmix64(h2 ^ 0xBF58476D1CE4E5B9ull);
        InstanceRecord rec;
        rec.pos[0] = sample.x;
        rec.pos[1] = sample.y;
        rec.pos[2] = sample.z;
        // Slight per-instance size jitter (deterministic).
        const float size_jit = foliage_size_jitter(h3);
        rec.size[0] = arch.half_width * size_jit;
        rec.size[1] = arch.height * size_jit;

        // Keep size, value and hue jitter in sync with grass_scatter.comp.
        const float val_jit = 0.72f + 0.42f * hash_unit(splitmix64(h2 ^ 0xC2B2AE3D27D4EB4Full));
        const float hue_jit = (hash_unit(splitmix64(h1 ^ 0x165667B19E3779F9ull)) - 0.5f) * 0.10f;
        float cr = arch.color.r * val_jit + hue_jit; // toward khaki when +
        float cg = arch.color.g * val_jit;
        float cb = arch.color.b * val_jit - 0.4f * hue_jit; // away from blue when +
        rec.color[0] = to_unorm8(cr);
        rec.color[1] = to_unorm8(cg);
        rec.color[2] = to_unorm8(cb);
        rec.color[3] = to_unorm8(arch.tip_weight); // sway-flag scale rides in alpha
        rec.sway[0] = 0.0f; // set fresh per frame by the caller from the live wind
        rec.sway[1] = 0.0f;
        rec.phase = encode_f16(hash_unit(h1) * 6.2831853f);
        rec.facing = encode_f16(hash_unit(h0) * 6.2831853f);
        rec.rampIndex = arch.rampIndex;
        slot.records.push_back({rec, sample.w});
    }

    return slot;
}

bool FoliagePass::rebuild_instances_gpu(const std::vector<ChunkScatter>& chunks,
                                        SurfaceQuery query,
                                        void* query_ctx,
                                        const glm::vec3& camera_pos,
                                        Preparation preparation) {
    const bool collect_attribution = Attribution::foliage_frame_active();
    if (!m_compute_prog || !m_blade_ssbo.handle()) {
        if (collect_attribution)
            m_rebuild_attribution.fallback = Attribution::FallbackReason::MissingResources;
        return false;
    }

    // Cache exact surface hits for deterministic candidate positions. A coarse
    // bilinear height grid can float above valleys and bridge edited-away ground.
    // Capacity applies to uploaded columns, after the same density/distance
    // cull used by scatter. The live surface can contain more than 512 columns
    // while the foliage horizon fits; counting it first silently forced CPU
    // fallback and made GPU qualification impossible. Admit before sampling or
    // allocating per-candidate surface data, retaining the existing hard cap.
    auto& admitted = m_admitted_chunks;
    admitted.clear();
    admitted.reserve(std::min(chunks.size(), kMaxGpuChunks));
    for (const ChunkScatter& chunk : chunks) {
        if (!contributes_to_scatter(chunk, camera_pos)) {
            continue;
        }
        if (admitted.size() == kMaxGpuChunks) {
            m_surface_slots.clear();
            m_slot_revisions.fill(0);
            if (collect_attribution)
                m_rebuild_attribution.fallback = Attribution::FallbackReason::ColumnCapacity;
            return false;
        }
        admitted.push_back(&chunk);
    }

    std::uint64_t candidate_count = 0;
    // At most kMaxGpuChunks columns of kMaxCandidatesPerChunk vec4 samples.
    static_assert(kMaxGpuChunks <= std::numeric_limits<std::size_t>::max() /
                                       kMaxCandidatesPerChunk / sizeof(glm::vec4));
    static_assert(kMaxGpuChunks <=
                  static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max()) /
                      kMaxCandidatesPerChunk / sizeof(glm::vec4));
    if (collect_attribution)
        m_rebuild_attribution.path = Attribution::FoliagePath::Gpu;
    if (collect_attribution)
        m_rebuild_attribution.fallback = Attribution::FallbackReason::None;
    Attribution::FoliageStageTimer repack_timer(
        m_rebuild_attribution, m_rebuild_attribution.repack_ms, collect_attribution);
    auto& chunk_params = m_chunk_params;
    chunk_params.clear();
    m_slot_order.clear();
    m_surface_keys.clear();
    m_dirty_surfaces.clear();
    chunk_params.reserve(admitted.size());
    m_slot_order.reserve(admitted.size());
    m_surface_keys.reserve(admitted.size());
    m_dirty_surfaces.reserve(admitted.size());

    m_surface_slots.begin_frame();
    for (const auto* chunk : admitted)
        m_surface_slots.retain(detail::pack_foliage_chunk_key(chunk->chunk_xz.x, chunk->chunk_xz.y),
                               scatter_signature(*chunk));
    m_surface_slots.release_unretained();
    for (const auto* chunk : admitted) {
        const auto key = detail::pack_foliage_chunk_key(chunk->chunk_xz.x, chunk->chunk_xz.y);
        const auto placement = scatter_signature(*chunk);
        const bool existing = m_surface_slots.find(key, placement).has_value();
        const auto slot = m_surface_slots.acquire(key, placement);
        if (!slot) {
            if (collect_attribution)
                m_rebuild_attribution.fallback = Attribution::FallbackReason::ColumnCapacity;
            return false;
        }
        if (!existing)
            m_slot_revisions[*slot] = 0;
    }
    // Growth discards GL storage, then repopulates every referenced slot from
    // CPU authority. No old GPU bytes are ever read or copied back to the CPU.
    if (m_surface_slots.capacity() > m_surface_storage_slots) {
        const Attribution::FoliageStageTimer timer(
            m_rebuild_attribution, m_rebuild_attribution.palette_scratch_ms, collect_attribution);
        const auto bytes = m_surface_slots.capacity() * kMaxCandidatesPerChunk * sizeof(glm::vec4);
        if (!m_surf_ssbo.allocate(bytes, "grass.surface.ssbo"))
            return false;
        m_surface_storage_slots = m_surface_slots.capacity();
        m_slot_revisions.fill(0);
        if (collect_attribution)
            m_rebuild_attribution.scratch_bytes += bytes;
    }
    const int kMaxSurfBuildsPerFrame = m_readback_enabled || preparation == Preparation::Complete
                                           ? std::numeric_limits<int>::max()
                                           : 4;
    int builds_left = kMaxSurfBuildsPerFrame;
    bool deferred_any = false;
    std::array<bool, kMaxGpuChunks> dirty_slots{};
    const auto budget = m_cover->keyed ? radial_budget(camera_pos, m_fade_end_m) : RadialBudget{};
    for (const auto* admitted_chunk : admitted) {
        const auto& chunk = *admitted_chunk;
        const FoliagePlacement placement_data(
            chunk, m_cover.get(), m_density_scale, m_landmarks.get());

        const std::uint64_t key =
            detail::pack_foliage_chunk_key(chunk.chunk_xz.x, chunk.chunk_xz.y);
        const std::vector<glm::vec4>* gridp = nullptr;
        const auto placement = scatter_signature(chunk);
        const FoliageSurfaceSlots::Key surface_key{key, placement};
        const auto support_revision = m_use_rendered_ground ? ground_version(chunk).mesh : 0;
        auto git = m_surf_grid_cache.find(surface_key);
        if (git != m_surf_grid_cache.end() && git->second.support_revision == support_revision) {
            gridp = &git->second.samples;
        } else if (m_worker_ground_active) {
            gridp = prepare_ground_samples(chunk);
            if (!gridp) {
                if (collect_attribution)
                    ++m_rebuild_attribution.deferred_columns;
                deferred_any = true;
                continue;
            }
        } else if (builds_left > 0) {
            const Attribution::FoliageStageTimer timer(
                m_rebuild_attribution, m_rebuild_attribution.surface_ms, collect_attribution);
            LUMIN_PROFILE_ZONE_N("Foliage GPU surface miss");
            if (collect_attribution)
                ++m_rebuild_attribution.surface_misses;
            auto& grid = m_surface_build_scratch;
            if (grid.capacity() < kMaxCandidatesPerChunk) {
                grid.reserve(kMaxCandidatesPerChunk);
                ++m_surface_scratch_allocations;
            }
            grid.clear();
            if (collect_attribution && !chunk.climate)
                m_rebuild_attribution.surface_samples +=
                    m_cover->keyed ? placement_data.count : kMaxCandidatesPerChunk;
            auto& cached = m_surf_grid_cache[surface_key];
            cached.first_sample = placement_data.fill(grid, chunk, [&](float x, float z) {
                if (collect_attribution && chunk.climate) {
                    ++m_rebuild_attribution.surface_samples;
                }
                return sample_ground(chunk, query, query_ctx, x, z);
            });
            cached.samples.swap(grid);
            cached.support_revision = support_revision;
            cached.revision = ++m_next_surface_revision;
            cached.water.reset();
            cached.visibility_dirty = false;
            if (chunk.water)
                refresh_water_mask(chunk, surface_key);
            gridp = &cached.samples;
            --builds_left;
        } else {
            if (collect_attribution)
                ++m_rebuild_attribution.deferred_columns;
            deferred_any = true; // over budget this frame -> build on a later frame
            continue;
        }

        const auto& surface = m_surf_grid_cache.at(surface_key);
        if (m_cover->keyed && !m_rustle.sound && surface.first_sample.w > 0)
            consider_rustle(key, surface.first_sample, camera_pos);
        GpuChunk gc{};
        const auto quota = m_cover->keyed ? column_quota(chunk, camera_pos, budget) : ColumnQuota{};
        gc.count_step = placement_data.count | (quota.first_step << 16);
        gc.quota_middle = quota.limit | (quota.middle << 16);
        gc.column_x = static_cast<float>(chunk.chunk_xz.x);
        gc.column_z = static_cast<float>(chunk.chunk_xz.y);
        gc.biome_last = static_cast<std::uint32_t>(chunk.biome_id) | (quota.last << 16);
        gc.density = placement_data.anchors ? 1.0f : chunk.density;
        gc.hash_low = static_cast<std::uint32_t>(placement_data.basis);
        gc.hash_high = static_cast<std::uint32_t>(placement_data.basis >> 32);
        chunk_params.push_back(gc);
        candidate_count += placement_data.count;
        const auto slot = *m_surface_slots.find(key, placement);
        m_slot_order.push_back(static_cast<std::uint32_t>(slot));
        m_surface_keys.push_back(surface_key);
        const auto revision = surface.revision;
        if (m_slot_revisions[slot] != revision && !dirty_slots[slot]) {
            m_dirty_surfaces.push_back({slot, gridp, revision});
            dirty_slots[slot] = true;
        }
    }

    if (collect_attribution)
        m_rebuild_attribution.admitted_columns = chunk_params.size();
    if (collect_attribution)
        m_rebuild_attribution.copied_bytes +=
            chunk_params.size() * (sizeof(GpuChunk) + sizeof(std::uint32_t));
    repack_timer.stop();
    if (collect_attribution)
        m_rebuild_attribution.backlog = deferred_any;
    // Suppress scatter-cache elision next frame while builds remain pending (drain the backlog even
    // if the camera holds still); prune cache entries for chunks no longer renderable past a soft
    // cap.
    m_foliage_build_backlog = deferred_any;
    if (m_surf_grid_cache.size() > 768) {
        for (auto it = m_surf_grid_cache.begin(); it != m_surf_grid_cache.end();) {
            if (!m_surface_slots.find(it->first.column, it->first.placement))
                it = m_surf_grid_cache.erase(it);
            else
                ++it;
        }
    }

    if (chunk_params.size() > kMaxGpuChunks) {
        if (collect_attribution)
            m_rebuild_attribution.fallback = Attribution::FallbackReason::ColumnCapacity;
        return false;
    }
    const int chunk_count = static_cast<int>(chunk_params.size());
    m_uploaded_chunk_count = chunk_count;
    m_candidate_count = candidate_count;
    // GPU admission is bounded to kMaxGpuChunks; each dispatch has this many
    // slots per column, including slots rejected by density and surface gates.
    m_candidate_slots = static_cast<std::uint64_t>(chunk_count) * kMaxCandidatesPerChunk;
    if (chunk_count == 0) {
        // Nothing to scatter (all chunks culled). Empty build; gate sees 0.
        const Attribution::FoliageStageTimer timer(
            m_rebuild_attribution, m_rebuild_attribution.upload_ms, collect_attribution);
        LUMIN_PROFILE_ZONE_N("Foliage empty upload");
        if (collect_attribution)
            m_rebuild_attribution.uploaded_bytes += 5 * sizeof(u32);
        if (collect_attribution)
            ++m_rebuild_attribution.uploads;
        const u32 empty_draw[5] = {0u, 12u, 0u, 0u, 0u};
        if (!m_count_ssbo.update(0, sizeof(empty_draw), empty_draw))
            return false;
        m_instances.clear();
        m_draw_instance_limit = 0;
        if (m_readback_enabled) {
            m_gpu_generated_count = 0;
            m_gpu_count_generation = m_build_generation;
        } else {
            m_gpu_generated_count.reset();
        }
        m_gpu_active = true;
        return true;
    }

    Attribution::FoliageStageTimer palette_timer(
        m_rebuild_attribution, m_rebuild_attribution.palette_scratch_ms, collect_attribution);
    // Archetype palette: 2 vec4 per archetype.
    auto& pal = m_palette;
    if (m_palette_dirty) {
        float total_weight = 0.0f;
        for (const auto& a : m_cover->cards)
            total_weight += a.density_weight;
        if (total_weight <= 0.0f)
            total_weight = 1.0f;
        // Check element and GL byte sizes before multiplication or allocation.
        if (archetype_count() > pal.max_size() / 8 ||
            archetype_count() > static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
            archetype_count() >
                static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max()) /
                    sizeof(float) / 8)
            throw std::length_error("foliage palette size exceeds buffer range");
        pal.clear();
        pal.reserve(archetype_count() * 8);
        for (const auto& a : m_cover->cards) {
            pal.push_back(a.color.r);
            pal.push_back(a.color.g);
            pal.push_back(a.color.b);
            pal.push_back(a.density_weight);
            pal.push_back(a.half_width);
            pal.push_back(a.height);
            pal.push_back(a.tip_weight);
            pal.push_back(a.rampIndex);
        }
        m_palette_total_weight = total_weight;
        m_palette_dirty = false;
    }
    const float total_weight = m_palette_total_weight;

    palette_timer.stop();
    m_uploaded_camera = camera_pos;
    m_uploaded_hash_settings = {
        camera_pos.x, camera_pos.z, m_density_scale, m_fade_end_m, total_weight};
    collect_input_hash();
    m_uploaded_wind = m_wind_xz;

    Attribution::FoliageStageTimer upload_timer(
        m_rebuild_attribution, m_rebuild_attribution.upload_ms, collect_attribution);
    {
        LUMIN_PROFILE_ZONE_N("Foliage dirty slot upload");
        const auto param_bytes = chunk_params.size() * sizeof(GpuChunk);
        const auto slot_bytes = m_slot_order.size() * sizeof(std::uint32_t);
        const bool initialize_command = !m_metadata_valid;
        const bool metadata_changed =
            !m_metadata_valid || m_metadata_count != chunk_params.size() ||
            std::memcmp(m_uploaded_metadata.params.data(), chunk_params.data(), param_bytes) != 0 ||
            std::memcmp(m_uploaded_metadata.slots.data(), m_slot_order.data(), slot_bytes) != 0;
        if (metadata_changed) {
            Attribution::FoliageStageTimer metadata_timer(
                m_rebuild_attribution, m_rebuild_attribution.repack_ms, collect_attribution);
            std::copy(chunk_params.begin(), chunk_params.end(), m_uploaded_metadata.params.begin());
            std::copy(m_slot_order.begin(), m_slot_order.end(), m_uploaded_metadata.slots.begin());
            metadata_timer.stop();
            if (!m_chunk_ssbo.update(0, sizeof(GpuMetadata), &m_uploaded_metadata))
                return false;
            m_metadata_count = chunk_params.size();
            m_metadata_valid = true;
            if (collect_attribution) {
                m_rebuild_attribution.uploaded_bytes += sizeof(GpuMetadata);
                m_rebuild_attribution.copied_bytes += param_bytes + slot_bytes;
                ++m_rebuild_attribution.uploads;
            }
        }
        constexpr auto surface_bytes = kMaxCandidatesPerChunk * sizeof(glm::vec4);
        // Sorting only the bounded dirty descriptors leaves logical scatter order
        // unchanged. Batch runs of three or more to retain the four-transfer
        // budget for the four-column admission workload, without copying clean slots.
        Attribution::FoliageStageTimer dirty_sort_timer(
            m_rebuild_attribution, m_rebuild_attribution.sort_ms, collect_attribution);
        std::sort(m_dirty_surfaces.begin(),
                  m_dirty_surfaces.end(),
                  [](const auto& a, const auto& b) { return a.slot < b.slot; });
        dirty_sort_timer.stop();
        for (std::size_t first = 0; first < m_dirty_surfaces.size();) {
            std::size_t end = first + 1;
            while (end < m_dirty_surfaces.size() &&
                   m_dirty_surfaces[end].slot == m_dirty_surfaces[end - 1].slot + 1)
                ++end;
            if (end - first < 3)
                end = first + 1;
            const auto count = end - first;
            const auto* data = m_dirty_surfaces[first].samples->data();
            if (count > 1) {
                const Attribution::FoliageStageTimer scratch_copy_timer(
                    m_rebuild_attribution, m_rebuild_attribution.repack_ms, collect_attribution);
                m_dirty_surface_scratch.clear();
                m_dirty_surface_scratch.reserve(count * kMaxCandidatesPerChunk);
                for (std::size_t index = first; index < end; ++index) {
                    const auto& samples = *m_dirty_surfaces[index].samples;
                    m_dirty_surface_scratch.insert(
                        m_dirty_surface_scratch.end(), samples.begin(), samples.end());
                }
                data = m_dirty_surface_scratch.data();
                if (collect_attribution)
                    m_rebuild_attribution.copied_bytes += count * surface_bytes;
            }
            if (!m_surf_ssbo.update(
                    m_dirty_surfaces[first].slot * surface_bytes, count * surface_bytes, data))
                return false;
            for (std::size_t index = first; index < end; ++index)
                m_slot_revisions[m_dirty_surfaces[index].slot] = m_dirty_surfaces[index].revision;
            if (collect_attribution)
                ++m_rebuild_attribution.uploads;
            first = end;
        }
        if (collect_attribution) {
            m_rebuild_attribution.dirty_columns += m_dirty_surfaces.size();
            m_rebuild_attribution.uploaded_bytes += m_dirty_surfaces.size() * surface_bytes;
        }
        if (!m_palette_uploaded) {
            if (!m_arch_ssbo.allocate(pal.size() * sizeof(float),
                                      "grass.archetypes.ssbo",
                                      Rhi::BufferUsage::Storage,
                                      pal.data()))
                return false;
            m_palette_uploaded = true;
            if (collect_attribution) {
                m_rebuild_attribution.uploaded_bytes += pal.size() * sizeof(float);
                ++m_rebuild_attribution.uploads;
            }
        }
        // A camera reorder really changes metadata, but needs no second transfer
        // to reset a prior command: the count kernel never reads it, and prefix
        // overwrites all five words before emit/draw. Retain first-build command
        // initialization and the command-only submission for unchanged metadata.
        if (initialize_command || !metadata_changed) {
            const u32 draw_command[5] = {0u, 12u, 0u, 0u, 0u};
            if (!m_count_ssbo.update(0, sizeof(draw_command), draw_command))
                return false;
            if (collect_attribution) {
                m_rebuild_attribution.uploaded_bytes += sizeof(draw_command);
                ++m_rebuild_attribution.uploads;
            }
        }
    }

    upload_timer.stop();
    Attribution::FoliageStageTimer scratch_timer(
        m_rebuild_attribution, m_rebuild_attribution.palette_scratch_ms, collect_attribution);
    // At most 512 * 128 uints per buffer; count/prefix overwrite every
    // active entry before emit reads it. Retained tail entries are never read.
    constexpr std::size_t groups_per_chunk = (kMaxCandidatesPerChunk + 63) / 64;
    static_assert(kMaxGpuChunks <=
                  std::numeric_limits<std::size_t>::max() / groups_per_chunk / sizeof(u32));
    static_assert(kMaxGpuChunks <=
                  static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max()) /
                      groups_per_chunk / sizeof(u32));
    const std::size_t group_bytes = chunk_params.size() * groups_per_chunk * sizeof(u32);
    if (group_bytes > m_group_storage_bytes &&
        (!m_group_counts_ssbo.allocate(group_bytes, "grass.group_counts.ssbo") ||
         !m_group_offsets_ssbo.allocate(group_bytes, "grass.group_offsets.ssbo")))
        return false;
    if (collect_attribution && group_bytes > m_group_storage_bytes)
        m_rebuild_attribution.scratch_bytes += 2 * static_cast<std::uint64_t>(group_bytes);
    m_group_storage_bytes = std::max(m_group_storage_bytes, group_bytes);
    scratch_timer.stop();
    {
        const Attribution::FoliageStageTimer timer(
            m_rebuild_attribution, m_rebuild_attribution.dispatch_ms, collect_attribution);
        LUMIN_PROFILE_ZONE_N("Foliage dispatch submission");
        if (!dispatch_scatter())
            return false;
    }

    // Only qualification consumes the full set of blades. Window counters
    // have a separate one-word snapshot and never depend on this publication.
    if (m_readback_enabled)
        submit_foliage_readback();
    else
        m_instances.clear();
    // GPU draws use the bounded indirect command, independently of whether a
    // CPU snapshot has completed. Public counts still require validated readback.
    m_draw_instance_limit = kMaxInstances;
    m_gpu_active = true;
    return true;
}

void FoliagePass::observe_counts(CountReadback& snapshot) const {
    if (snapshot.m_pending)
        snapshot.m_ring.shutdown();
    snapshot.m_pending = false;
    snapshot.m_counts = observe_foliage_counts(
        m_enabled,
        m_scatter_built,
        m_gpu_active,
        m_draw_instance_limit,
        m_candidate_slots,
        m_candidate_count,
        [&]() -> std::size_t {
            snapshot.m_pending = true;
            auto& ring = snapshot.m_ring;
            if (ring.ensure(sizeof(u32), 2) && ring.begin()) {
                ring.copy_region(m_count_ssbo.handle(), kInstanceCountOffset, 0, sizeof(u32));
                ring.submit();
            }
            return 0; // Private until consume resolves the actual command.
        });
}

std::optional<FoliagePass::CountObservation> FoliagePass::CountReadback::consume() {
    if (m_pending) {
        const void* data = nullptr;
        std::size_t bytes = 0;
        if (!m_ring.consume(&data, &bytes) || bytes != sizeof(u32))
            return std::nullopt;
        u32 instances = 0;
        std::memcpy(&instances, data, sizeof(instances));
        if (instances > kMaxInstances)
            return std::nullopt;
        m_counts.instances = instances;
        m_pending = false;
    }
    return m_counts;
}

void FoliagePass::collect_input_hash() {
    if (!m_evidence_enabled || m_uploaded_input_hash)
        return;
    const bool collect_attribution = Attribution::foliage_frame_active();
    const Attribution::FoliageStageTimer timer(
        m_rebuild_attribution, m_rebuild_attribution.hash_ms, collect_attribution);
    LUMIN_PROFILE_ZONE_N("Foliage evidence hash");
    if (collect_attribution)
        m_rebuild_attribution.hashed_bytes +=
            m_chunk_params.size() * sizeof(GpuChunk) +
            m_surface_keys.size() * kMaxCandidatesPerChunk * sizeof(glm::vec4) +
            m_palette.size() * sizeof(float) + 5 * sizeof(float);
    auto hash = Core::Fnv1a64(m_chunk_params.data(),
                              m_chunk_params.size() * sizeof(GpuChunk),
                              Core::kFnv1a64HistoricalBasis);
    // Hash the canonical logical stream, independent of slot layout and unused
    // capacity. This is the original full-build recipe without concatenation.
    for (const auto key : m_surface_keys) {
        const auto& samples = m_surf_grid_cache.at(key).samples;
        hash = Core::Fnv1a64(samples.data(), samples.size() * sizeof(glm::vec4), hash);
    }
    hash = Core::Fnv1a64(m_palette.data(), m_palette.size() * sizeof(float), hash);
    for (const float value : m_uploaded_hash_settings)
        hash = Core::Fnv1a64(&value, sizeof(value), hash);
    m_uploaded_input_hash = hash;
}

void FoliagePass::set_traces(Rhi::TraceView traces) {
    if (traces.mirror != m_traces.mirror || (traces.mirror && !traces.mirror->updates().empty()))
        m_scatter_built = false;
    m_traces = traces;
}

bool FoliagePass::dispatch_scatter() {
    Rhi::ScopedDebugGroup scatter_group("foliage");
    using Rhi::NextUse;
    auto& encoder = Rhi::current_device().graphics();
    constexpr u32 groups_x = (kMaxCandidatesPerChunk + 63) / 64;
    const auto chunks = static_cast<u32>(m_uploaded_chunk_count);
    // Use the uploaded settings again for frozen qualification. Only wind
    // changes between the two builds, independent of program binding state.
    const auto& [camera_x, camera_z, density, fade_end, total_weight] = m_uploaded_hash_settings;
    Rhi::ComputeValue scatter_constants[]{m_uploaded_chunk_count,
                                          static_cast<int>(archetype_count()),
                                          total_weight,
                                          static_cast<int>(kMaxCandidatesPerChunk),
                                          static_cast<u32>(kMaxInstances),
                                          density,
                                          glm::vec2(camera_x, camera_z),
                                          fade_end,
                                          m_uploaded_wind,
                                          0,
                                          m_traces.texture ? 1 : 0};
    const Rhi::SampleView samples[]{{m_traces.texture}};
    // Both modes share a layout. Keep its writable buffers visible to storage
    // even when the selected branch only writes one of them.
    Rhi::BufferView scatter[]{{m_chunk_ssbo.handle()},
                              {m_surf_ssbo.handle()},
                              {m_blade_ssbo.handle(), NextUse::Storage},
                              {m_count_ssbo.handle()},
                              {m_arch_ssbo.handle()},
                              {m_group_counts_ssbo.handle(), NextUse::Storage},
                              {m_group_offsets_ssbo.handle()},
                              {m_chunk_ssbo.handle()}};
    bool submitted = false;
    {
        Rhi::ScopedDebugGroup group("foliage_count");
        m_scatter_gpu_timers[0].begin();
        submitted = encoder.dispatch({.program = m_compute_prog.handle(),
                                      .x = groups_x,
                                      .y = chunks,
                                      .resources = m_traces.resources,
                                      .samples = samples,
                                      .buffers = scatter,
                                      .constants = scatter_constants});
        m_scatter_gpu_timers[0].end();
    }
    if (!submitted)
        return false;
    {
        Rhi::ScopedDebugGroup group("foliage_prefix");
        m_scatter_gpu_timers[1].begin();
        const u32 group_count = groups_x * chunks;
        constexpr u32 scan_width = 256;
        static_assert(kMaxGpuChunks * groups_x <= scan_width * scan_width);
        const u32 block_count = (group_count + scan_width - 1) / scan_width;
        const Rhi::BufferView prefix[]{{m_count_ssbo.handle(), NextUse::Storage},
                                       {m_group_counts_ssbo.handle()},
                                       {m_group_offsets_ssbo.handle(), NextUse::Storage},
                                       {m_block_scan_ssbo.handle(), NextUse::Storage}};
        for (u32 pass = 0; pass < 3 && submitted; ++pass) {
            const Rhi::ComputeValue constants[]{group_count, static_cast<u32>(kMaxInstances), pass};
            submitted = encoder.dispatch({.program = m_prefix_prog.handle(),
                                          .x = pass == 1 ? 1u : block_count,
                                          .buffers = prefix,
                                          .constants = constants});
        }
        m_scatter_gpu_timers[1].end();
    }
    if (!submitted)
        return false;
    {
        Rhi::ScopedDebugGroup group("foliage_emit");
        m_scatter_gpu_timers[2].begin();
        scatter_constants[9] = 1;
        scatter[2].after = NextUse::Storage | NextUse::CopySource | NextUse::Vertex;
        scatter[3].after = NextUse::CopySource | NextUse::Indirect;
        submitted = encoder.dispatch({.program = m_compute_prog.handle(),
                                      .x = groups_x,
                                      .y = chunks,
                                      .resources = m_traces.resources,
                                      .samples = samples,
                                      .buffers = scatter,
                                      .constants = scatter_constants});
        m_scatter_gpu_timers[2].end();
    }
    return submitted;
}

void FoliagePass::submit_foliage_readback() {
    constexpr std::size_t kSlotBytes = kReadbackCountBytes + kMaxInstances * sizeof(InstanceRecord);
    if (m_readback_ring.ensure(kSlotBytes, 3) && m_readback_ring.begin()) {
        m_readback_ring.copy_region(
            m_count_ssbo.handle(), kInstanceCountOffset, 0, kReadbackCountBytes);
        m_readback_ring.copy_region(m_blade_ssbo.handle(),
                                    0,
                                    static_cast<std::ptrdiff_t>(kReadbackCountBytes),
                                    kMaxInstances * sizeof(InstanceRecord));
        m_readback_ring.submit(m_build_generation);
        m_readback_submitted_generation = m_build_generation;
    }
}

void FoliagePass::poll_foliage_readback() {
    const bool collect_attribution = Attribution::foliage_frame_active();
    // Adopt a completed blade readback only for the current build generation.
    // Keep the held snapshot when no matching result is available, including
    // across cache-elided frames.
    const void* slot = nullptr;
    std::size_t slot_bytes = 0;
    std::uint64_t generation = 0;
    if (!m_readback_ring.consume(&slot, &slot_bytes, &generation) || slot == nullptr) {
        return; // no newer completed result this frame -> keep the held set
    }
    if (generation != m_build_generation) {
        if (collect_attribution)
            ++m_rebuild_attribution.stale_results;
        return;
    }
    if (slot_bytes < kReadbackCountBytes)
        return;
    u32 count = 0;
    std::memcpy(&count, slot, kReadbackCountBytes);
    count = std::min<u32>(count, static_cast<u32>(kMaxInstances));
    // The ring is bounded to kMaxInstances records. Check by division before
    // allocating/copying so malformed sizes cannot overflow a byte product.
    if (count > (slot_bytes - kReadbackCountBytes) / sizeof(InstanceRecord))
        return;
    const InstanceRecord* blades = reinterpret_cast<const InstanceRecord*>(
        static_cast<const char*>(slot) + kReadbackCountBytes);
    m_instances.assign(blades, blades + count);
    m_gpu_generated_count = count;
    m_gpu_count_generation = generation;
    if (collect_attribution)
        m_rebuild_attribution.copied_bytes +=
            static_cast<std::uint64_t>(count) * sizeof(InstanceRecord);
    if (m_qualification.frozen_inputs && generation == m_qualification.rebuild.second_generation &&
        !m_qualification.rebuild.completed) {
        auto& proof = m_qualification.rebuild;
        proof.second_count = m_instances.size();
        proof.second_hash = instance_hash();
        proof.byte_equal = m_rebuild_reference.size() == m_instances.size() &&
                           !m_instances.empty() &&
                           std::memcmp(m_rebuild_reference.data(),
                                       m_instances.data(),
                                       m_instances.size() * sizeof(InstanceRecord)) == 0;
        proof.completed = true;
        m_rebuild_reference.clear();
    }
    m_instance_generation = generation;
    m_instances_from_gpu_readback = true;
    m_instance_available_frame = m_evidence_frame;
}

FoliagePass::CallerState FoliagePass::CallerState::QueryExternal() {
    return {.cull_enabled = Rhi::culling_enabled()};
}

std::size_t FoliagePass::execute_external(const RenderContext& ctx, const Camera& camera) {
    LUMIN_PROFILE_ZONE_N("GL FoliagePass.execute_external");
    Rhi::ScopedDebugMarker group("foliage");
    return execute(ctx, camera, CallerState::QueryExternal());
}

std::size_t
FoliagePass::execute(const RenderContext& ctx, const Camera& camera, const CallerState& caller) {
    LUMIN_PROFILE_ZONE_N("GL FoliagePass.execute");
    Rhi::ScopedDebugGroup draw_group("foliage_draw");
    const auto saved_draws = m_last_draw_calls;
    const auto saved_time = m_last_draw_shader_time;
    ReplayRollback rollback([this, &ctx, saved_draws, saved_time]() noexcept {
        if (ctx.frozen_replay) {
            m_last_draw_calls = saved_draws;
            m_last_draw_shader_time = saved_time;
        }
    });
    m_last_draw_calls = 0;
    if (!m_enabled || !m_cover || !m_shader || !m_shader->IsValid() || m_draw_instance_limit == 0 ||
        !m_draw.handle()) {
        return 0;
    }

    if (!ctx.fullscreen.scene.target || !ctx.screen_width || !ctx.screen_height) {
        return 0;
    }

    const bool evidence_fresh = FarReplayEffects{ctx.frozen_replay}.Evidence() &&
                                m_qualification.rebuild.completed &&
                                m_instance_generation == m_build_generation &&
                                m_evidence_phase >= 1 && m_evidence_phase <= 2;
    const bool vertex_due = evidence_fresh && m_phase_query_counts[m_evidence_phase - 1] >= 32 &&
                            m_qualification.vertices[m_evidence_phase - 1].source_frame == 0;
    const bool query_due =
        evidence_fresh && !vertex_due && m_phase_query_counts[m_evidence_phase - 1] < 32;
    if (query_due && m_evidence_queries) {
        const auto id = m_qualification.gpu.size() + 1;
        m_evidence_queries->samples.append(id);
        m_qualification.gpu.push_back({id,
                                       m_evidence_frame,
                                       m_build_generation,
                                       m_instance_generation,
                                       m_evidence_phase,
                                       m_instances.size(),
                                       -1,
                                       1.0f});
        ++m_phase_query_counts[m_evidence_phase - 1];
        m_evidence_queries->queries.begin_frame(id);
        m_evidence_queries->queries.begin_pass(8); // Foliage pass timestamp index.
    }

    glm::mat4 projection = ctx.gbuffer_projection;
    if (!ctx.far_world_ladder) {
        projection = ReversedZPerspective(glm::radians(camera.Zoom),
                                          static_cast<float>(ctx.screen_width) /
                                              static_cast<float>(ctx.screen_height),
                                          camera.GetNearPlane(),
                                          camera.GetFarPlane());
        projection[2][0] += ctx.taau_jitter_ndc.x;
        projection[2][1] += ctx.taau_jitter_ndc.y;
    }
    const glm::mat4 view = camera.GetViewMatrix();
    const float draw_time = m_qualification.frozen_inputs ? 1.0f : ctx.time_seconds;
    const float prev_time = m_qualification.frozen_inputs ? draw_time : ctx.prev_time;
    auto& resources = ctx.registry ? *ctx.registry : m_external;
    Rhi::FoliageDraw draw{.resources = resources,
                          .inputs = Rhi::foliage_inputs(ctx, resources),
                          .extent = {ctx.internal_w(), ctx.internal_h()},
                          .program = m_shader->handle(),
                          .geometry = m_draw.handle(),
                          .view = view,
                          .projection = projection,
                          .camera = camera.Position,
                          .time = draw_time,
                          .sway_amplitude = m_sway_amplitude,
                          .sway_speed = m_sway_speed,
                          .fade_start = m_fade_start_m,
                          .fade_end = m_fade_end_m,
                          .cull_enabled = caller.cull_enabled != 0,
                          .instance_limit = m_draw_instance_limit,
                          .surface_weather = ctx.surface_weather,
                          .season_phase = ctx.season_phase,
                          .packed_ramps = m_cover->packedRamps,
                          .prev_camera = ctx.prev_eye.value_or(camera.Position),
                          .prev_view_proj = ctx.prev_view_proj,
                          .jitter_ndc = ctx.taau_jitter_ndc,
                          .prev_time = prev_time,
                          .sway_motion_enabled = m_sway_motion_enabled,
                          .cover = {m_cover_maps, m_cover_pages}};
    if (m_gpu_active) {
        draw.indirect = Rhi::FoliageIndirect{
            m_blade_ssbo.handle(), m_count_ssbo.handle(), kGrassDrawCommandOffsetBytes};
        if (vertex_due && select_feedback_range(projection * view))
            draw.feedback.emplace(
                m_vertex_readback, m_evidence_frame, m_vertex_first_instance, m_instances.size());
    }
    const auto result = Rhi::current_device().graphics().draw_foliage(draw);
    m_last_draw_calls = result.draws;
    if (result.draws)
        m_last_draw_shader_time = draw.time;
    if (result.captured)
        record_feedback(projection * view);

    if (query_due && m_evidence_queries) {
        m_evidence_queries->queries.end_pass(8);
        m_evidence_queries->queries.end_frame();
    }
    return result.draws ? frame_instance_count() : 0;
}

bool FoliagePass::begin_qualification() {
    if (m_qualification.frozen_inputs)
        return true;
    if (qualification_blocker() != nullptr)
        return false;
    const auto input_hash = m_uploaded_input_hash;
    if (!input_hash)
        return false;
    m_qualification.frozen_inputs = true;
    Rhi::foliage_identity(m_qualification);
    auto& proof = m_qualification.rebuild;
    proof.input_hash = Core::Fnv1a64(&m_wind_xz[0], sizeof(float) * 2, *input_hash);
    proof.first_generation = m_build_generation;
    proof.first_frame = m_build_frame;
    proof.first_hash = instance_hash();
    proof.first_count = m_instances.size();
    m_rebuild_reference = m_instances;
    m_evidence_queries = std::make_unique<EvidenceQueries>();
    m_evidence_queries->queries.initialize();
    {
        const bool collect_attribution = Attribution::foliage_frame_active();
        const RebuildAttributionScope rebuild_scope(*this);
        if (collect_attribution) {
            m_rebuild_attribution = {};
            m_rebuild_attribution.rebuild_calls = 1;
            m_rebuild_attribution.reasons = Attribution::Initial;
        }
        rebuild_frozen_inputs();
    }
    proof.second_generation = m_build_generation;
    proof.second_frame = m_build_frame;
    proof.output_cleared = true;
    return true;
}

const char* FoliagePass::qualification_blocker() const {
    if (m_qualification.frozen_inputs)
        return nullptr;
    if (!m_gpu_active)
        return "gpu_path_inactive";
    if (!m_readback_enabled)
        return "readback_disabled";
    if (!m_evidence_enabled || !m_uploaded_input_hash)
        return "input_evidence_not_collected";
    if (m_instance_generation != m_build_generation)
        return "instance_generation_stale";
    if (m_instances.empty())
        return "instances_empty";
    if (m_uploaded_chunk_count <= 0)
        return "uploaded_columns_empty";
    if (m_foliage_build_backlog)
        return "surface_build_backlog";
    if (m_wind_xz != glm::vec2(0.0f))
        return "wind_not_calm";
    if (m_evidence_phase != 1)
        return "phase_not_calm";
    return nullptr;
}

void FoliagePass::rebuild_frozen_inputs() {
    const bool collect_attribution = Attribution::foliage_frame_active();
    if (collect_attribution)
        m_rebuild_attribution.path = Attribution::FoliagePath::FrozenGpu;
    if (collect_attribution)
        m_rebuild_attribution.admitted_columns = static_cast<std::uint64_t>(m_uploaded_chunk_count);
    const Attribution::FoliageStageTimer timer(
        m_rebuild_attribution, m_rebuild_attribution.dispatch_ms, collect_attribution);
    LUMIN_PROFILE_ZONE_N("Foliage frozen submission");
    // Reuse only the immutable INPUT buffers. Clear all prior OUTPUT bytes and
    // counters; both count and emit kernels execute again with a fresh generation.
    m_blade_ssbo.clear();
    m_count_ssbo.clear();
    ++m_build_generation;
    m_gpu_generated_count.reset();
    m_gpu_count_generation = 0;
    m_build_frame = m_evidence_frame;
    m_build_phase = m_evidence_phase;
    m_uploaded_wind = m_wind_xz;
    if (!dispatch_scatter()) {
        m_gpu_active = false;
        m_draw_instance_limit = 0;
        return;
    }
    if (m_readback_enabled)
        submit_foliage_readback();
}

bool FoliagePass::select_feedback_range(const glm::mat4& view_projection) {
    constexpr auto sample_count = Rhi::FoliageFeedback::samples;
    if (!m_vertex_selection_ready) {
        // Search once, in bounded linear time, for a contiguous real draw range
        // with visible swaying blades and a non-swaying control. No injected grass.
        for (std::size_t first = 0; first + sample_count <= m_instances.size();
             first += sample_count) {
            std::size_t visible_sway = 0, controls = 0, unfaded = 0;
            for (std::size_t i = first; i < first + sample_count; ++i) {
                const auto& blade = m_instances[i];
                const glm::vec4 clip =
                    view_projection *
                    glm::vec4(blade.pos[0], blade.pos[1] + blade.size[1], blade.pos[2], 1.0f);
                const bool visible = clip.w > 0 && std::abs(clip.x) < clip.w * 0.95f &&
                                     std::abs(clip.y) < clip.w * 0.95f && clip.z > 0 &&
                                     clip.z < clip.w;
                if (glm::distance(glm::vec3(blade.pos[0], blade.pos[1], blade.pos[2]),
                                  m_uploaded_camera) < m_fade_start_m)
                    ++unfaded;
                if (visible && blade.color[3])
                    ++visible_sway;
                if (!blade.color[3])
                    ++controls;
            }
            if (visible_sway >= 8 && controls && unfaded == sample_count) {
                m_vertex_first_instance = static_cast<std::uint32_t>(first);
                m_vertex_selection_ready = true;
                break;
            }
        }
    }
    return m_vertex_selection_ready && m_vertex_first_instance + sample_count <= m_instances.size();
}

void FoliagePass::record_feedback(const glm::mat4& view_projection) {
    const auto first = m_vertex_first_instance;
    const auto after = first + Rhi::FoliageFeedback::samples;
    auto& result = m_qualification.vertices[m_evidence_phase - 1];
    result.source_frame = m_evidence_frame;
    result.generation = m_build_generation;
    result.instance_hash = instance_hash();
    result.phase = m_evidence_phase;
    result.first_instance = first;
    result.shader_time = m_last_draw_shader_time;
    std::memcpy(result.view_projection.data(), &view_projection[0][0], sizeof(view_projection));
    for (std::size_t i = first; i < after; ++i) {
        result.blade_heights.push_back(m_instances[i].size[1]);
        result.sways.push_back(m_instances[i].color[3] != 0);
    }
}

void FoliagePass::poll_vertex_evidence() {
    const void* bytes = nullptr;
    std::size_t count = 0;
    std::uint64_t frame = 0;
    if (!m_vertex_readback.consume(&bytes, &count, &frame) || !bytes)
        return;
    for (auto& phase : m_qualification.vertices) {
        if (phase.source_frame != frame || !phase.vertices.empty() ||
            count != Rhi::FoliageFeedback::bytes)
            continue;
        phase.vertices.resize(Rhi::FoliageFeedback::samples * 12);
        std::memcpy(phase.vertices.data(), bytes, count);
        phase.available_frame = m_evidence_frame;
    }
}

FoliageQualificationEvidence FoliagePass::qualification_evidence() {
    // At most eight outstanding timestamp pairs. Drain only when writing
    // the final diagnostic report. Timestamp slot reuse follows the bounded
    // drain policy; instance/vertex buffers themselves use only async copies.
    if (m_evidence_queries)
        m_evidence_queries->queries.drain();
    for (auto& item : m_qualification.gpu) {
        const auto& sample = m_evidence_queries->samples.at(item.query_id);
        item.milliseconds = sample.passes[8].value_or(-1.0);
    }
    return m_qualification;
}

uint64_t FoliagePass::instance_hash() const {
    if (m_instances.empty()) {
        return Core::Fnv1a64(nullptr, 0, Core::kFnv1a64HistoricalBasis);
    }
    return Core::Fnv1a64(m_instances.data(),
                         m_instances.size() * sizeof(InstanceRecord),
                         Core::kFnv1a64HistoricalBasis);
}

std::size_t FoliagePass::instances_within(const glm::vec3& center, float radius_m) const {
    const float r2 = radius_m * radius_m;
    std::size_t count = 0;
    for (const auto& rec : m_instances) {
        const float dx = rec.pos[0] - center.x;
        const float dz = rec.pos[2] - center.z;
        if (dx * dx + dz * dz <= r2) {
            ++count;
        }
    }
    return count;
}

std::size_t FoliagePass::instances_beyond(const glm::vec3& center, float radius_m) const {
    const float r2 = radius_m * radius_m;
    std::size_t count = 0;
    for (const auto& rec : m_instances) {
        const float dx = rec.pos[0] - center.x;
        const float dz = rec.pos[2] - center.z;
        if (dx * dx + dz * dz > r2) {
            ++count;
        }
    }
    return count;
}

float FoliagePass::max_instance_wind_magnitude() const {
    float max_mag = 0.0f;
    for (const auto& rec : m_instances) {
        const float mag = std::sqrt(rec.sway[0] * rec.sway[0] + rec.sway[1] * rec.sway[1]);
        max_mag = std::max(max_mag, mag);
    }
    return max_mag;
}

} // namespace Luminumbra::Rendering
