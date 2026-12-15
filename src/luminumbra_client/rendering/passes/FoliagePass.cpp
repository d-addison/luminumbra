#include "FoliagePass.h"
#include "../FarWorldReplay.h"
#include "../FoliageGroundMesh.h"
#include "../FoliageGroundWork.h"
#include "luminumbra_common/core/CaptureContentPaths.h"
#include "luminumbra_common/core/IntegerPrimitives.h"
#include "rendering/AttributedGl.h"
#include "rendering/BenchmarkGpuQueries.h"

#include "GBufferPass.h"
#include "LightingPass.h"
#include "PassGlHelpers.h"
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
#include <glm/gtc/type_ptr.hpp>
#include <glm/trigonometric.hpp>
#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>

#include <algorithm>
#include <array>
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
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Luminumbra::Rendering {
namespace Attribution = Client::Attribution;

void GpuPassTimer::begin() const {
    if (benchmark) {
        benchmark->begin_pass(pass);
    }
    if (begin_query != 0) {
        *issued = false;
        glQueryCounter(begin_query, GL_TIMESTAMP);
    }
}

void GpuPassTimer::end() const {
    if (benchmark) {
        benchmark->end_pass(pass);
    }
    if (end_query != 0) {
        glQueryCounter(end_query, GL_TIMESTAMP);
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

// the foliage async-readback ring slot layout is
// [u32 instanceCount][kMaxInstances blade records]. The count is copied from
// m_count_ssbo (DrawArraysIndirectCommand.instanceCount, at byte offset
// sizeof(GLuint)*2); the blades follow it.
constexpr std::size_t kReadbackCountBytes = sizeof(GLuint);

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
    return hash;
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
    m_shader = std::make_unique<Shader>(
        (root_path / "res/shaders/foliage.vert").string().c_str(),
        (root_path / "res/shaders/foliage.frag").string().c_str(),
        std::vector<std::string>{"VS_OUT.worldPos", "VS_OUT.heightT", "gl_Position"});
    cache_draw_uniforms();
}

void FoliagePass::cache_draw_uniforms() {
    m_draw_uniforms = {};
    m_draw_shader_generation = 0;
    if (!m_shader || !m_shader->IsValid())
        return;
    const auto program = m_shader->Id();
    m_draw_uniforms = {
        .view = glGetUniformLocation(program, "u_view"),
        .projection = glGetUniformLocation(program, "u_projection"),
        .camera_pos = glGetUniformLocation(program, "u_cameraPos"),
        .time = glGetUniformLocation(program, "u_time"),
        .sway_amplitude = glGetUniformLocation(program, "u_swayAmplitude"),
        .sway_speed = glGetUniformLocation(program, "u_swaySpeed"),
        .fade_start = glGetUniformLocation(program, "u_fadeStart"),
        .fade_end = glGetUniformLocation(program, "u_fadeEnd"),
        .sun_direction = glGetUniformLocation(program, "u_sunDirection"),
        .sun_color = glGetUniformLocation(program, "u_sunColor"),
        .sun_intensity = glGetUniformLocation(program, "u_sunIntensity"),
        .ambient_color = glGetUniformLocation(program, "u_ambientColor"),
        .moon_dir = glGetUniformLocation(program, "u_moonDir"),
        .moon_radiance = glGetUniformLocation(program, "u_moonRadiance"),
        .moon_illumination = glGetUniformLocation(program, "u_moonIllum"),
        .exposure = glGetUniformLocation(program, "u_exposure"),
        .cloud_shadow_enabled = glGetUniformLocation(program, "u_cloudShadowEnabled"),
        .cloud_scroll_offset = glGetUniformLocation(program, "u_cloudScrollOffset"),
        .cloud_coverage_amount = glGetUniformLocation(program, "u_cloudCoverageAmount"),
        .cloud_biome_variation = glGetUniformLocation(program, "u_cloudBiomeVariation"),
        .cloud_plane_height = glGetUniformLocation(program, "u_cloudPlaneHeight"),
        .cloud_shadow_strength = glGetUniformLocation(program, "u_cloudShadowStrength"),
        .cloud_sun_dir = glGetUniformLocation(program, "u_cloudSunDir"),
    };
    m_draw_shader_generation = m_shader->ProgramGeneration();
}

void FoliagePass::init_buffers() {
    m_gpu_generated_count.reset();
    m_instances.clear();
    m_instances.reserve(4096);
    m_draw_instance_limit = 0;

    glGenVertexArrays(1, &m_vao);

    glBindVertexArray(m_vao);
    PassGl::label_gl_object(GL_VERTEX_ARRAY, m_vao, "foliage.vao");

    const GLbitfield storage_flags = GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT;
    const GLsizeiptr bytes = static_cast<GLsizeiptr>(kMaxInstances * sizeof(InstanceRecord));

    for (std::size_t ring = 0; ring < kRingFrames; ++ring) {
        glGenBuffers(1, &m_instance_vbo[ring]);
        glBindBuffer(GL_ARRAY_BUFFER, m_instance_vbo[ring]);
        glBufferStorage(GL_ARRAY_BUFFER, bytes, nullptr, storage_flags);
        m_instance_ptr[ring] = static_cast<InstanceRecord*>(
            glMapBufferRange(GL_ARRAY_BUFFER, 0, bytes, storage_flags));
        PassGl::label_gl_object(
            GL_BUFFER, m_instance_vbo[ring], "foliage.instances." + std::to_string(ring));
    }

    glBindBuffer(GL_ARRAY_BUFFER, m_instance_vbo[0]);
    glVertexBindingDivisor(0, 1); // one record per instance

    // location 0: pos (vec3)
    glEnableVertexAttribArray(0);
    glVertexAttribFormat(0, 3, GL_FLOAT, GL_FALSE, offsetof(InstanceRecord, pos));
    glVertexAttribBinding(0, 0);
    // location 1: size (vec2)
    glEnableVertexAttribArray(1);
    glVertexAttribFormat(1, 2, GL_FLOAT, GL_FALSE, offsetof(InstanceRecord, size));
    glVertexAttribBinding(1, 0);
    // location 2: color (rgba8 normalized)
    glEnableVertexAttribArray(2);
    glVertexAttribFormat(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, offsetof(InstanceRecord, color));
    glVertexAttribBinding(2, 0);
    // location 3: sway (vec2)
    glEnableVertexAttribArray(3);
    glVertexAttribFormat(3, 2, GL_FLOAT, GL_FALSE, offsetof(InstanceRecord, sway));
    glVertexAttribBinding(3, 0);
    // location 4: phase (half float)
    glEnableVertexAttribArray(4);
    glVertexAttribFormat(4, 1, GL_HALF_FLOAT, GL_FALSE, offsetof(InstanceRecord, phase));
    glVertexAttribBinding(4, 0);
    // location 5: facing (half float)
    glEnableVertexAttribArray(5);
    glVertexAttribFormat(5, 1, GL_HALF_FLOAT, GL_FALSE, offsetof(InstanceRecord, facing));
    glVertexAttribBinding(5, 0);

    glBindVertexBuffer(0, m_instance_vbo[0], 0, sizeof(InstanceRecord));

    glBindVertexArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
}

void FoliagePass::destroy_buffers() {
    clear_ground_meshes();
    for (std::size_t ring = 0; ring < kRingFrames; ++ring) {
        if (m_instance_vbo[ring]) {
            glBindBuffer(GL_ARRAY_BUFFER, m_instance_vbo[ring]);
            glUnmapBuffer(GL_ARRAY_BUFFER);
            glDeleteBuffers(1, &m_instance_vbo[ring]);
            m_instance_vbo[ring] = 0;
            m_instance_ptr[ring] = nullptr;
        }
    }
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    if (m_vao) {
        glDeleteVertexArrays(1, &m_vao);
        m_vao = 0;
    }
    m_instances.clear();
    m_instances.shrink_to_fit();
    m_gpu_generated_count.reset();
    m_ring_cursor = 0;
    m_draw_instance_limit = 0;
}

void FoliagePass::reset_shader() {
    m_shader.reset();
    m_draw_uniforms = {};
    m_draw_shader_generation = 0;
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
}

void FoliagePass::clear_ground_meshes() {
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
        if (hit.valid && (!sample.valid || hit.height > sample.height)) {
            sample.valid = true;
            sample.height = hit.height;
            sample.slope = std::clamp(hit.slope, 0.0f, 1.0f);
            sample.moisture = 1.0f - sample.slope;
        }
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
                                                                    std::move(build.samples)});
        });
    if (Attribution::foliage_frame_active()) {
        const auto& stats = m_ground_queue.stats();
        m_rebuild_attribution.worker_completed = stats.completed;
        m_rebuild_attribution.worker_stale_rejected = stats.stale_rejected;
        m_rebuild_attribution.worker_queue_age_frames = stats.max_age_frames;
    }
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
    FoliageGroundRequest input{surface_key, version, chunk, {}};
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
    if (chunk.density <= 0.0f) {
        return false;
    }
    // Preserve the CPU/GPU admission arithmetic and conservative footprint.
    const glm::vec3 center =
        chunk.origin + glm::vec3(chunk.extent_m * 0.5f, 0.0f, chunk.extent_m * 0.5f);
    const float distance = std::sqrt((center.x - camera_pos.x) * (center.x - camera_pos.x) +
                                     (center.z - camera_pos.z) * (center.z - camera_pos.z));
    return !(distance - chunk.extent_m > m_fade_end_m);
}

namespace {
// Compute-program helper over the shared cached factory. Returns 0
// on any failure so the caller can fall back to the CPU scatter path.
AttributedGl::Program compile_compute_program(const std::string& source) {
    auto result = CreateCachedComputeProgram(source);
    if (result.failure == ComputeProgramFailure::Compile) {
        LUMINUMBRA_CORE_WARN("FoliagePass: grass_scatter.comp compile failed: {}", result.log);
    } else if (result.failure == ComputeProgramFailure::Link) {
        LUMINUMBRA_CORE_WARN("FoliagePass: grass_scatter program link failed: {}", result.log);
    }
    return result.program;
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
    if (m_compute_prog == 0) {
        return; // CPU fallback
    }
    Filesystem::ContentInput prefix_in(root_path / "res/shaders/grass_compact_prefix.comp");
    std::stringstream prefix_source;
    prefix_source << prefix_in.rdbuf();
    m_prefix_prog =
        prefix_in ? compile_compute_program(prefix_source.str()) : AttributedGl::Program{};
    if (!m_prefix_prog) {
        Luminumbra::Rendering::AttributedGl::DeleteProgram(glDeleteProgram, m_compute_prog);
        m_compute_prog = {};
        return;
    }
    // Locations belong to these linked programs. Refresh after every successful
    // creation, including recreation after destroy_compute().
    m_scatter_uniforms = {
        .chunk_count = glGetUniformLocation(m_compute_prog, "u_chunk_count"),
        .archetype_count = glGetUniformLocation(m_compute_prog, "u_archetype_count"),
        .total_weight = glGetUniformLocation(m_compute_prog, "u_total_weight"),
        .max_candidates = glGetUniformLocation(m_compute_prog, "u_max_candidates"),
        .max_instances = glGetUniformLocation(m_compute_prog, "u_max_instances"),
        .density_scale = glGetUniformLocation(m_compute_prog, "u_density_scale"),
        .camera_xz = glGetUniformLocation(m_compute_prog, "u_camera_xz"),
        .fade_end_m = glGetUniformLocation(m_compute_prog, "u_fade_end_m"),
        .wind_xz = glGetUniformLocation(m_compute_prog, "u_wind_xz"),
        .emit = glGetUniformLocation(m_compute_prog, "u_emit"),
    };
    m_prefix_uniforms = {
        .group_count = glGetUniformLocation(m_prefix_prog, "u_group_count"),
        .max_instances = glGetUniformLocation(m_prefix_prog, "u_max_instances"),
        .pass = glGetUniformLocation(m_prefix_prog, "u_pass"),
    };
    PassGl::label_gl_object(GL_PROGRAM, m_compute_prog, "shader.grass_scatter");
    PassGl::label_gl_object(GL_PROGRAM, m_prefix_prog, "shader.grass_prefix");
    // glCreateBuffers materialises the objects so the labels take effect immediately.
    glCreateBuffers(1, &m_group_counts_ssbo);
    glCreateBuffers(1, &m_group_offsets_ssbo);
    PassGl::label_gl_object(GL_BUFFER, m_group_counts_ssbo, "grass.group_counts.ssbo");
    PassGl::label_gl_object(GL_BUFFER, m_group_offsets_ssbo, "grass.group_offsets.ssbo");
    glGenBuffers(1, &m_block_scan_ssbo);
    // Fixed bound: 256 block sums and 256 exclusive block bases.
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, m_block_scan_ssbo);
    Luminumbra::Rendering::PassGl::label_gl_object(
        GL_BUFFER, m_block_scan_ssbo, "foliage_pass.block_scan_ssbo");
    glBufferData(GL_SHADER_STORAGE_BUFFER, 512 * sizeof(GLuint), nullptr, GL_DYNAMIC_DRAW);

    glGenBuffers(1, &m_chunk_ssbo);
    glCreateBuffers(1, &m_surf_ssbo);
    PassGl::label_gl_object(GL_BUFFER, m_surf_ssbo, "grass.surface.ssbo");
    glGenBuffers(1, &m_blade_ssbo);
    glGenBuffers(1, &m_count_ssbo);
    glCreateBuffers(1, &m_arch_ssbo);
    PassGl::label_gl_object(GL_BUFFER, m_arch_ssbo, "grass.archetypes.ssbo");

    // Bounded metadata retains storage for all 512 logical columns and slots.
    static_assert(sizeof(GpuMetadata) ==
                  kMaxGpuChunks * (sizeof(GpuChunk) + sizeof(std::uint32_t)));
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, m_chunk_ssbo);
    Luminumbra::Rendering::PassGl::label_gl_object(
        GL_BUFFER, m_chunk_ssbo, "foliage_pass.chunk_ssbo");
    glBufferData(GL_SHADER_STORAGE_BUFFER,
                 static_cast<GLsizeiptr>(sizeof(GpuMetadata)),
                 nullptr,
                 GL_DYNAMIC_DRAW);

    // The blade SSBO is sized for the full pool and is ALSO bound as the draw's
    // instance ARRAY_BUFFER in execute (same buffer, two targets).
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, m_blade_ssbo);
    glBufferData(GL_SHADER_STORAGE_BUFFER,
                 static_cast<GLsizeiptr>(kMaxInstances * sizeof(InstanceRecord)),
                 nullptr,
                 GL_DYNAMIC_DRAW);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, m_count_ssbo);
    glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(GLuint) * 5, nullptr, GL_DYNAMIC_DRAW);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

    PassGl::label_gl_object(GL_BUFFER, m_blade_ssbo, "grass.blades.ssbo");
    PassGl::label_gl_object(GL_BUFFER, m_count_ssbo, "grass.count_and_draw.ssbo");

    m_gpu_scatter = true;
    LUMINUMBRA_CORE_INFO("FoliagePass: GPU grass scatter active (compute + SSBO).");
}

void FoliagePass::destroy_qualification() {
    if (m_evidence_queries)
        m_evidence_queries->queries.shutdown();
    m_evidence_queries.reset();
    m_vertex_readback.shutdown();
    if (m_vertex_feedback_buffer)
        glDeleteBuffers(1, &m_vertex_feedback_buffer);
    if (m_vertex_feedback_object)
        glDeleteTransformFeedbacks(1, &m_vertex_feedback_object);
    m_vertex_feedback_object = 0;
    m_vertex_feedback_buffer = 0;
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
    m_scatter_uniforms = {};
    m_prefix_uniforms = {};
    if (m_compute_prog) {
        Luminumbra::Rendering::AttributedGl::DeleteProgram(glDeleteProgram, m_compute_prog);
        m_compute_prog = {};
    }
    if (m_prefix_prog)
        Luminumbra::Rendering::AttributedGl::DeleteProgram(glDeleteProgram, m_prefix_prog);
    m_prefix_prog = {};
    GLuint bufs[] = {m_chunk_ssbo,
                     m_surf_ssbo,
                     m_blade_ssbo,
                     m_count_ssbo,
                     m_arch_ssbo,
                     m_group_counts_ssbo,
                     m_group_offsets_ssbo,
                     m_block_scan_ssbo};
    for (GLuint& b : bufs) {
        if (b)
            glDeleteBuffers(1, &b);
    }
    m_chunk_ssbo = m_surf_ssbo = m_blade_ssbo = m_count_ssbo = m_arch_ssbo = 0;
    // Free the async-readback ring's GL slots HERE, under a live context, matching
    // the explicit-teardown convention of every other GL resource in this class
    // (so the ring's destructor shutdown is a safe no-op even if FoliagePass is
    // destroyed after the GL context is gone).
    m_readback_ring.shutdown();
    m_group_counts_ssbo = m_group_offsets_ssbo = m_block_scan_ssbo = 0;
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

bool FoliagePass::load_scatter_set(const std::filesystem::path& json_path) {
    const auto fail = [this]() {
        m_archetypes.clear();
        m_palette_dirty = true;
        m_palette_uploaded = false;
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
    m_archetypes.clear();
    m_palette_dirty = true;
    m_palette_uploaded = false;
    try {
        nlohmann::json doc = nlohmann::json::parse(in);
        if (!doc.contains("archetypes") || !doc["archetypes"].is_array()) {
            LUMINUMBRA_CORE_WARN("FoliagePass: scatter set '{}' missing 'archetypes' array.",
                                 json_path.string());
            return fail();
        }
        for (const auto& node : doc["archetypes"]) {
            ArchetypeData a;
            a.name = node.value("name", std::string("archetype"));
            if (node.contains("color") && node["color"].is_array() && node["color"].size() == 3) {
                a.color = glm::vec3(node["color"][0].get<float>(),
                                    node["color"][1].get<float>(),
                                    node["color"][2].get<float>());
            }
            a.half_width = node.value("half_width", a.half_width);
            a.height = node.value("height", a.height);
            a.sways = node.value("sways", a.sways);
            a.density_weight = std::max(0.0f, node.value("density_weight", 1.0f));
            a.loaded = true;
            m_archetypes.push_back(std::move(a));
        }
    } catch (const std::exception& e) {
        LUMINUMBRA_CORE_WARN(
            "FoliagePass: failed to parse scatter set '{}': {}", json_path.string(), e.what());
        return fail();
    }
    if (m_archetypes.empty()) {
        return fail();
    }
    m_enabled = true;
    m_scatter_built = false;
    ++m_chunk_cache_gen; // archetypes changed -> invalidate the per-chunk instance cache
    LUMINUMBRA_CORE_INFO("FoliagePass: loaded {} scatter archetypes from '{}'.",
                         m_archetypes.size(),
                         json_path.string());
    return true;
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
    // unchanged — most frames the camera has not crossed a ~16 m cell and no chunk
    // streamed, so this elides the per-frame CPU rebuild that capped density. On a skip
    // the ring buffer + m_draw_instance_limit from the last build are reused as-is.
    {
        LUMIN_PROFILE_ZONE_N("Foliage signature");
        auto cell = [](float v) {
            return static_cast<long long>(std::floor(v / 16.0f));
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
        for (const ChunkScatter& c : chunks) {
            if (!contributes_to_scatter(c, camera_pos)) {
                continue;
            }
            ++contributing_columns;
            const std::uint64_t ch = scatter_signature(c);
            chunk_acc ^= splitmix64(ch); // XOR fold -> order-independent over the chunk list
            if (m_use_rendered_ground) {
                const auto key = detail::pack_foliage_chunk_key(c.chunk_xz.x, c.chunk_xz.y);
                const auto column = m_ground_meshes.find(key);
                const auto revision = column == m_ground_meshes.end() ? 0 : column->second.revision;
                // Include missing support, so loss/gain cannot reuse a grid of
                // present hits. Sum mixed key/revision pairs to retain duplicate
                // dependencies while remaining independent of scatter order.
                ground_acc += splitmix64(key ^ splitmix64(revision));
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
            m_attributed_signature = components;
            m_attributed_signature_valid = true;
        }
        if (m_scatter_built && sig == m_last_scatter_sig && !m_foliage_build_backlog) {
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
    if (!m_enabled || m_archetypes.empty() || query == nullptr) {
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
        const auto distance = [&](const auto& chunk) {
            const auto center =
                chunk.origin + glm::vec3(chunk.extent_m * 0.5f, 0, chunk.extent_m * 0.5f);
            const auto delta = glm::vec2(center.x - camera_pos.x, center.z - camera_pos.z);
            return glm::dot(delta, delta);
        };
        const auto da = distance(a), db = distance(b);
        if (da != db)
            return da < db; // Preserve nearby cover if the fixed pool saturates.
        return std::tie(a.chunk_xz.x, a.chunk_xz.y) < std::tie(b.chunk_xz.x, b.chunk_xz.y);
    });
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

    //  implementation note: emit from the per-chunk CAMERA-INDEPENDENT cache. Each renderable
    //  chunk's
    // records are built once (the expensive SurfaceQuery + hashing) and reused as the camera moves;
    // this loop only applies the cheap camera distance-fade culls and a fresh wind sway. The emit
    // order (chunk order, then candidate-index order) and the global kMaxInstances truncation match
    // stable nearby-first ordering used by the GPU compaction path.
    // Budget the uncached chunk BUILDS this frame (see m_foliage_build_backlog). Cached
    // chunks are free to emit; only first-time builds (the SurfaceQuery cost) are
    // rate-limited so a fast-moving streaming burst fades foliage in over a few frames instead of
    // one ~960ms hitch.
    const int kMaxChunkBuildsPerFrame =
        preparation == Preparation::Complete ? std::numeric_limits<int>::max() : 4;
    int builds_left = kMaxChunkBuildsPerFrame;
    bool deferred_any = false;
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
        const std::vector<InstanceRecord>* cachedp = nullptr;
        auto cit = m_chunk_cache.find(key);
        if (cit != m_chunk_cache.end() && cit->second.gen == m_chunk_cache_gen &&
            cit->second.placement == scatter_signature(chunk)) {
            cachedp = &cit->second.records;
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
            cachedp = &build_or_get_chunk_records(chunk, query, query_ctx);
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
        const std::vector<InstanceRecord>& cached = *cachedp;
        m_candidate_slots += kMaxCandidatesPerChunk;
        m_candidate_count += std::min<std::size_t>(
            kMaxCandidatesPerChunk,
            static_cast<std::size_t>(std::lround(
                chunk.density * static_cast<float>(kMaxCandidatesPerChunk) * m_density_scale)));
        for (const InstanceRecord& src : cached) {
            if (m_instances.size() >= kMaxInstances) {
                break;
            }
            // Per-instance distance-fade hard cull (camera-dependent; cheap).
            const float dxc = src.pos[0] - camera_pos.x;
            const float dzc = src.pos[2] - camera_pos.z;
            if (std::sqrt(dxc * dxc + dzc * dzc) > m_fade_end_m) {
                continue;
            }
            InstanceRecord rec = src;
            // sway rides FRESH from the current wind (cached record bakes 0). sway_scale (0/1) is
            // preserved in color[3] (to_unorm8 -> 0 or 255), so sway = wind * scale reproduces the
            // uncached loop's baked vector exactly.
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
        map_instances_for_frame();
        if (m_instance_ptr[m_ring_cursor] != nullptr) {
            if (collect_attribution)
                m_rebuild_attribution.uploaded_bytes +=
                    m_draw_instance_limit * sizeof(InstanceRecord);
            if (collect_attribution && m_draw_instance_limit != 0)
                ++m_rebuild_attribution.uploads;
            if (collect_attribution)
                m_rebuild_attribution.copied_bytes +=
                    m_draw_instance_limit * sizeof(InstanceRecord);
        }
    }
}

//  implementation note: build (or fetch the cached) camera-independent instance records for one
//  chunk.
// This is the moved body of the old per-instance scatter loop, MINUS the camera distance cull
// (applied by the caller) and with sway baked as 0 (set fresh per frame at copy). Pure function of
// chunk_xz + the static terrain surface query + m_density_scale + m_archetypes (keyed by chunk_xz,
// invalidated by m_chunk_cache_gen).; produces byte-identical output to the old single-pass loop.
const std::vector<FoliagePass::InstanceRecord>& FoliagePass::build_or_get_chunk_records(
    const ChunkScatter& chunk, SurfaceQuery query, void* query_ctx) {
    const std::uint64_t key =
        (static_cast<std::uint64_t>(static_cast<std::uint32_t>(chunk.chunk_xz.x))) |
        (static_cast<std::uint64_t>(static_cast<std::uint32_t>(chunk.chunk_xz.y)) << 32);
    auto it = m_chunk_cache.find(key);
    const auto placement = scatter_signature(chunk);
    if (it != m_chunk_cache.end() && it->second.gen == m_chunk_cache_gen &&
        it->second.placement == placement) {
        return it->second.records;
    }
    CachedChunkRecords& slot = m_chunk_cache[key];
    slot.gen = m_chunk_cache_gen;
    slot.placement = placement;
    slot.records.clear();
    const std::vector<glm::vec4>* samples = nullptr;
    const auto surface = m_surf_grid_cache.find({key, placement});
    if (m_use_rendered_ground && surface != m_surf_grid_cache.end() &&
        surface->second.support_revision == ground_version(chunk).mesh)
        samples = &surface->second.samples;

    // Total archetype weight for the deterministic per-instance archetype pick.
    float total_weight = 0.0f;
    for (const auto& a : m_archetypes) {
        total_weight += a.density_weight;
    }
    if (total_weight <= 0.0f) {
        total_weight = 1.0f;
    }

    {
        // Number of candidate slots scales with density (capped). Each candidate
        // is a deterministic hash draw; slope/moisture decide the emit.
        const std::size_t candidates = std::min<std::size_t>(
            kMaxCandidatesPerChunk,
            static_cast<std::size_t>(std::lround(
                chunk.density * static_cast<float>(kMaxCandidatesPerChunk) * m_density_scale)));

        if (Attribution::foliage_frame_active())
            m_rebuild_attribution.surface_samples += candidates;

        for (uint32_t idx = 0; idx < candidates; ++idx) {
            const uint64_t h0 =
                placement_hash(chunk.chunk_xz.x, chunk.chunk_xz.y, chunk.biome_id, idx);
            const uint64_t h1 = splitmix64(h0 ^ 0x2545F4914F6CDD1Dull);
            const uint64_t h2 = splitmix64(h1 ^ 0x9E3779B97F4A7C15ull);
            const uint64_t h3 = splitmix64(h2 ^ 0xBF58476D1CE4E5B9ull);

            // Jittered position inside the chunk footprint.
            const float fx = hash_unit(h0);
            const float fz = hash_unit(h1);
            const float wx = chunk.origin.x + fx * chunk.extent_m;
            const float wz = chunk.origin.z + fz * chunk.extent_m;

            // NOTE: the per-instance distance-fade hard cull lives in the CALLER now (it depends on
            // the camera); these cached records are camera-independent. The caller skips any record
            // whose anchor is past m_fade_end_m before emitting, preserving the ring-bounded set.

            const SurfaceSample surf = samples ? SurfaceSample{(*samples)[idx].x,
                                                               (*samples)[idx].z,
                                                               (*samples)[idx].y,
                                                               (*samples)[idx].w != 0.0f}
                                               : sample_ground(chunk, query, query_ctx, wx, wz);
            if (!surf.valid) {
                continue; // underwater / no ground here
            }

            // HARD placement gates so the
            // scatter only ever lands on WALKABLE LAND. These are belt-and-braces
            // on top of the surface query (which already rejects underwater
            // columns): a card must never float on the water surface nor cling to a
            // steep cliff face.
            //   * WATER gate: skip any anchor at or below sea level. (The query
            //     marks underwater columns invalid, but a shoreline sample can sit
            //     a hair above the query's threshold yet still read as "on water";
            //     the explicit sea-level reject removes the floaters seen plastered
            //     on the water in the sweep.)
            //   * SLOPE gate: skip steep ground above kMaxFoliageSlope. The slope is
            //     a 0..1 rise-over-run estimate; cliffs/dune faces shed all foliage
            //     so cards stop appearing pasted on the conical hillsides.
            constexpr float kSeaLevel = 0.0f;         // Luminumbra::SEA_LEVEL
            constexpr float kWaterMargin = 0.4f;      // keep blades off the wet fringe
            constexpr float kMaxFoliageSlope = 0.70f; // ~35deg; steeper = bare cliff
            if (surf.height <= kSeaLevel + kWaterMargin) {
                continue; // on/at water -> no ground cover
            }
            if (surf.slope >= kMaxFoliageSlope) {
                continue; // too steep -> bare dirt/cliff
            }

            // DENSITY MODULATION (documented design): biome density modulated
            // by slope (steep ground sheds foliage) and moisture (wet ground
            // grows more). The per-candidate accept threshold is a hash draw, so
            // the placement stays a pure function of the world grid.
            // the slope falloff is now
            // sharpened (square of the remaining headroom under the cutoff) so
            // gentle ground stays FULLY covered (no bald patches) while ground
            // approaching the cutoff thins out smoothly instead of abruptly. The
            // moisture term keeps a high floor so suitable flat land reads as
            // CONTINUOUS cover rather than scattered tufts.
            const float slope_head = std::clamp(1.0f - surf.slope / kMaxFoliageSlope, 0.0f, 1.0f);
            const float slope_factor = slope_head * slope_head;
            const float moisture_factor = std::clamp(0.78f + 0.22f * surf.moisture, 0.0f, 1.0f);
            // Boost the effective density so flat, suitable ground reaches near-full
            // candidate acceptance (continuous cover), still clamped to [0,1] so the
            // per-chunk candidate budget remains the hard ceiling..
            // raised the multiplier so the
            // near-field ground reads as CONTINUOUS cover (no bald patches) in the
            // down-pitched cells across all times of day.
            const float accept =
                std::clamp(chunk.density * 2.4f * m_density_scale * slope_factor * moisture_factor,
                           0.0f,
                           1.0f);
            if (hash_unit(h2) > accept) {
                continue;
            }

            // Deterministic per-instance archetype pick (weighted).
            float pick = hash_unit(h3) * total_weight;
            std::size_t arch_index = 0;
            for (std::size_t a = 0; a < m_archetypes.size(); ++a) {
                if (pick < m_archetypes[a].density_weight) {
                    arch_index = a;
                    break;
                }
                pick -= m_archetypes[a].density_weight;
                arch_index = a;
            }
            const ArchetypeData& arch = m_archetypes[arch_index];

            // Per-archetype sway FLAG (0/1). Pebbles/clutter (sways=false) never  The actual
            // sway VECTOR is set by the caller per frame from the live wind (so a re-cached chunk
            // never carries a stale wind direction); here it bakes 0 and rides the flag in alpha.
            const float sway_scale = arch.sways ? 1.0f : 0.0f;

            InstanceRecord rec;
            rec.pos[0] = wx;
            rec.pos[1] = surf.height;
            rec.pos[2] = wz;
            // Slight per-instance size jitter (deterministic).
            const float size_jit = 0.8f + 0.4f * hash_unit(splitmix64(h3 ^ 0x123456789ABCDEFull));
            rec.size[0] = arch.half_width * size_jit;
            rec.size[1] = arch.height * size_jit;

            // per-instance TONAL variation so
            // the field is not a flat single neon hue. A deterministic value jitter
            // (darker/lighter) plus a small green<->khaki hue jitter breaks up the
            // billboard banding; the vertex/frag stage further darkens the ROOT of
            // each card so blades read with a base-to-tip gradient. The base albedo
            // is already desaturated in the JSON; here we only spread it. The result
            // stays well clear of the speckle detector's green-dominance margin.
            const float val_jit = 0.72f + 0.42f * hash_unit(splitmix64(h2 ^ 0xC2B2AE3D27D4EB4Full));
            const float hue_jit =
                (hash_unit(splitmix64(h1 ^ 0x165667B19E3779F9ull)) - 0.5f) * 0.10f;
            float cr = arch.color.r * val_jit + hue_jit; // toward khaki when +
            float cg = arch.color.g * val_jit;
            float cb = arch.color.b * val_jit - 0.4f * hue_jit; // away from blue when +
            rec.color[0] = to_unorm8(cr);
            rec.color[1] = to_unorm8(cg);
            rec.color[2] = to_unorm8(cb);
            rec.color[3] = to_unorm8(sway_scale); // sway-flag scale rides in alpha
            rec.sway[0] = 0.0f; // set fresh per frame by the caller from the live wind
            rec.sway[1] = 0.0f;
            rec.phase = encode_f16(hash_unit(h1) * 6.2831853f);
            rec.facing = encode_f16(hash_unit(h0) * 6.2831853f);
            slot.records.push_back(rec);
        }
    }

    return slot.records;
}

bool FoliagePass::rebuild_instances_gpu(const std::vector<ChunkScatter>& chunks,
                                        SurfaceQuery query,
                                        void* query_ctx,
                                        const glm::vec3& camera_pos,
                                        Preparation preparation) {
    const bool collect_attribution = Attribution::foliage_frame_active();
    if (m_compute_prog == 0 || m_blade_ssbo == 0) {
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
                  static_cast<std::size_t>(std::numeric_limits<GLsizeiptr>::max()) /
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
        m_surface_storage_slots = m_surface_slots.capacity();
        const auto bytes = m_surface_storage_slots * kMaxCandidatesPerChunk * sizeof(glm::vec4);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, m_surf_ssbo);
        glBufferData(
            GL_SHADER_STORAGE_BUFFER, static_cast<GLsizeiptr>(bytes), nullptr, GL_DYNAMIC_DRAW);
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
    for (const auto* admitted_chunk : admitted) {
        const auto& chunk = *admitted_chunk;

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
            if (collect_attribution)
                m_rebuild_attribution.surface_samples += kMaxCandidatesPerChunk;
            for (uint32_t candidate = 0; candidate < kMaxCandidatesPerChunk; ++candidate) {
                const uint64_t h0 =
                    placement_hash(chunk.chunk_xz.x, chunk.chunk_xz.y, chunk.biome_id, candidate);
                const uint64_t h1 = splitmix64(h0 ^ 0x2545F4914F6CDD1Dull);
                const float wx = chunk.origin.x + hash_unit(h0) * chunk.extent_m;
                const float wz = chunk.origin.z + hash_unit(h1) * chunk.extent_m;
                const SurfaceSample s = sample_ground(chunk, query, query_ctx, wx, wz);
                grid.emplace_back(s.height, s.moisture, s.slope, s.valid ? 1.0f : 0.0f);
            }
            auto& cached = m_surf_grid_cache[surface_key];
            cached.samples.swap(grid);
            cached.support_revision = support_revision;
            cached.revision = ++m_next_surface_revision;
            gridp = &cached.samples;
            --builds_left;
        } else {
            if (collect_attribution)
                ++m_rebuild_attribution.deferred_columns;
            deferred_any = true; // over budget this frame -> build on a later frame
            continue;
        }

        GpuChunk gc{};
        gc.origin_extent[0] = chunk.origin.x;
        gc.origin_extent[1] = chunk.origin.y;
        gc.origin_extent[2] = chunk.origin.z;
        gc.origin_extent[3] = chunk.extent_m;
        gc.id_density[0] = static_cast<float>(chunk.chunk_xz.x);
        gc.id_density[1] = static_cast<float>(chunk.chunk_xz.y);
        gc.id_density[2] = static_cast<float>(chunk.biome_id);
        gc.id_density[3] = chunk.density;
        chunk_params.push_back(gc);
        candidate_count += std::min<std::size_t>(
            kMaxCandidatesPerChunk,
            static_cast<std::size_t>(std::lround(
                chunk.density * static_cast<float>(kMaxCandidatesPerChunk) * m_density_scale)));
        const auto slot = *m_surface_slots.find(key, placement);
        m_slot_order.push_back(static_cast<std::uint32_t>(slot));
        m_surface_keys.push_back(surface_key);
        const auto revision = m_surf_grid_cache.at(surface_key).revision;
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
            m_rebuild_attribution.uploaded_bytes += 5 * sizeof(GLuint);
        if (collect_attribution)
            ++m_rebuild_attribution.uploads;
        const GLuint empty_draw[5] = {0u, 12u, 0u, 0u, 0u};
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, m_count_ssbo);
        glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(empty_draw), empty_draw);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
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
        for (const auto& a : m_archetypes)
            total_weight += a.density_weight;
        if (total_weight <= 0.0f)
            total_weight = 1.0f;
        // Check element and GL byte sizes before multiplication or allocation.
        if (m_archetypes.size() > pal.max_size() / 8 ||
            m_archetypes.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
            m_archetypes.size() > static_cast<std::size_t>(std::numeric_limits<GLsizeiptr>::max()) /
                                      sizeof(float) / 8)
            throw std::length_error("foliage palette size exceeds buffer range");
        pal.clear();
        pal.reserve(m_archetypes.size() * 8);
        for (const auto& a : m_archetypes) {
            pal.push_back(a.color.r);
            pal.push_back(a.color.g);
            pal.push_back(a.color.b);
            pal.push_back(a.density_weight);
            pal.push_back(a.half_width);
            pal.push_back(a.height);
            pal.push_back(a.sways ? 1.0f : 0.0f);
            pal.push_back(0.0f);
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
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, m_chunk_ssbo);
            glBufferSubData(GL_SHADER_STORAGE_BUFFER,
                            0,
                            static_cast<GLsizeiptr>(sizeof(GpuMetadata)),
                            &m_uploaded_metadata);
            m_metadata_count = chunk_params.size();
            m_metadata_valid = true;
            if (collect_attribution) {
                m_rebuild_attribution.uploaded_bytes += sizeof(GpuMetadata);
                m_rebuild_attribution.copied_bytes += param_bytes + slot_bytes;
                ++m_rebuild_attribution.uploads;
            }
        }
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, m_surf_ssbo);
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
            glBufferSubData(GL_SHADER_STORAGE_BUFFER,
                            static_cast<GLintptr>(m_dirty_surfaces[first].slot * surface_bytes),
                            static_cast<GLsizeiptr>(count * surface_bytes),
                            data);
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
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, m_arch_ssbo);
            glBufferData(GL_SHADER_STORAGE_BUFFER,
                         static_cast<GLsizeiptr>(pal.size() * sizeof(float)),
                         pal.data(),
                         GL_DYNAMIC_DRAW);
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
            const GLuint draw_command[5] = {0u, 12u, 0u, 0u, 0u};
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, m_count_ssbo);
            glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(draw_command), draw_command);
            if (collect_attribution) {
                m_rebuild_attribution.uploaded_bytes += sizeof(draw_command);
                ++m_rebuild_attribution.uploads;
            }
        }
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    }

    upload_timer.stop();
    Attribution::FoliageStageTimer dispatch_timer(
        m_rebuild_attribution, m_rebuild_attribution.dispatch_ms, collect_attribution);
    // --- Dispatch. ---
    Luminumbra::Rendering::AttributedGl::UseProgram(glUseProgram, m_compute_prog);
    glUniform1i(m_scatter_uniforms.chunk_count, chunk_count);
    glUniform1i(m_scatter_uniforms.archetype_count, static_cast<int>(m_archetypes.size()));
    glUniform1f(m_scatter_uniforms.total_weight, total_weight);
    glUniform1i(m_scatter_uniforms.max_candidates, static_cast<int>(kMaxCandidatesPerChunk));
    glUniform1ui(m_scatter_uniforms.max_instances, static_cast<GLuint>(kMaxInstances));
    glUniform1f(m_scatter_uniforms.density_scale, m_density_scale);
    glUniform2f(m_scatter_uniforms.camera_xz, camera_pos.x, camera_pos.z);
    glUniform1f(m_scatter_uniforms.fade_end_m, m_fade_end_m);
    glUniform2f(m_scatter_uniforms.wind_xz, m_wind_xz.x, m_wind_xz.y);

    dispatch_timer.stop();
    Attribution::FoliageStageTimer scratch_timer(
        m_rebuild_attribution, m_rebuild_attribution.palette_scratch_ms, collect_attribution);
    // At most 512 * 128 uints per buffer; count/prefix overwrite every
    // active entry before emit reads it. Retained tail entries are never read.
    constexpr std::size_t groups_per_chunk = (kMaxCandidatesPerChunk + 63) / 64;
    static_assert(kMaxGpuChunks <=
                  std::numeric_limits<std::size_t>::max() / groups_per_chunk / sizeof(GLuint));
    static_assert(kMaxGpuChunks <=
                  static_cast<std::size_t>(std::numeric_limits<GLsizeiptr>::max()) /
                      groups_per_chunk / sizeof(GLuint));
    const std::size_t group_bytes = chunk_params.size() * groups_per_chunk * sizeof(GLuint);
    for (const auto buffer : {m_group_counts_ssbo, m_group_offsets_ssbo}) {
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, buffer);
        if (group_bytes > m_group_storage_bytes)
            glBufferData(GL_SHADER_STORAGE_BUFFER,
                         static_cast<GLsizeiptr>(group_bytes),
                         nullptr,
                         GL_DYNAMIC_DRAW);
    }
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    if (collect_attribution && group_bytes > m_group_storage_bytes)
        m_rebuild_attribution.scratch_bytes += 2 * static_cast<std::uint64_t>(group_bytes);
    m_group_storage_bytes = std::max(m_group_storage_bytes, group_bytes);
    scratch_timer.stop();
    {
        const Attribution::FoliageStageTimer timer(
            m_rebuild_attribution, m_rebuild_attribution.dispatch_ms, collect_attribution);
        LUMIN_PROFILE_ZONE_N("Foliage dispatch submission");
        dispatch_scatter();
    }

    // --- Read the count + the generated blades back into m_instances. This is
    // ONLY needed by the FoliageInstancing gate's instance_hash — execute
    // draws straight from m_blade_ssbo via glDrawArraysIndirect (the count lives
    // in m_count_ssbo, GPU-resident).  : this readback used to
    // be a synchronous glGetBufferSubData that blocked the CPU on compute
    // completion (~5 ms on the dense pose). It now routes through the async
    // AsyncReadbackRing — submit issues the GPU->CPU copy + a fence and returns
    // immediately; consume yields the most-recent COMPLETED result a later frame
    // (stale-safe), never stalling. The indirect draw uses the true GPU count
    // regardless, so play/benchmark still disable the readback entirely. ---
    if (m_readback_enabled) {
        // SUBMIT this frame's blade readback into the async ring: copy
        // the count (draw_instance_count at byte offset sizeof(GLuint)*2 in
        // m_count_ssbo) + the blade buffer GPU->slot and fence. Returns immediately
        // (no glGetBufferSubData stall). The COMPLETED result is drained into
        // m_instances by poll_foliage_readback (called every frame from
        // rebuild_instances), so it survives the scatter-cache elision.
        submit_foliage_readback();
    } else {
        // Play / benchmark: no readback. m_instances is gate-only and unused in this
        // mode, so keep it empty (mirrors the prior synchronous path's else branch).
        m_instances.clear();
    }
    // GPU draws use the bounded indirect command, independently of whether a
    // CPU snapshot has completed. Public counts still require validated readback.
    m_draw_instance_limit = kMaxInstances;
    m_gpu_active = true;
    return true;
}

FoliagePass::CountObservation FoliagePass::observe_counts() const {
    return observe_foliage_counts(
        m_enabled,
        m_scatter_built,
        m_gpu_active,
        m_draw_instance_limit,
        m_candidate_slots,
        m_candidate_count,
        [&]() {
            GLint previous = 0;
            glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &previous);
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, m_count_ssbo);
            GLuint count = 0;
            glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 2 * sizeof(GLuint), sizeof(count), &count);
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, static_cast<GLuint>(previous));
            return static_cast<std::size_t>(count);
        });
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

void FoliagePass::dispatch_scatter() {
    PassGl::ScopedDebugGroup scatter_group("foliage");
    constexpr GLuint groups_x = (kMaxCandidatesPerChunk + 63) / 64;
    {
        PassGl::ScopedDebugGroup group("foliage_count");
        m_scatter_gpu_timers[0].begin();
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, m_chunk_ssbo);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, m_surf_ssbo);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, m_blade_ssbo);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, m_count_ssbo);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 4, m_arch_ssbo);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 5, m_group_counts_ssbo);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 6, m_group_offsets_ssbo);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 7, m_chunk_ssbo);
        Luminumbra::Rendering::AttributedGl::UseProgram(glUseProgram, m_compute_prog);
        glUniform1i(m_scatter_uniforms.emit, GL_FALSE);
        Luminumbra::Rendering::AttributedGl::Submit(
            glDispatchCompute, groups_x, static_cast<GLuint>(m_uploaded_chunk_count), 1u);
        glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
        m_scatter_gpu_timers[0].end();
    }
    {
        PassGl::ScopedDebugGroup group("foliage_prefix");
        m_scatter_gpu_timers[1].begin();
        Luminumbra::Rendering::AttributedGl::UseProgram(glUseProgram, m_prefix_prog);
        const GLuint group_count = groups_x * static_cast<GLuint>(m_uploaded_chunk_count);
        constexpr GLuint scan_width = 256;
        static_assert(kMaxGpuChunks * groups_x <= scan_width * scan_width);
        const GLuint block_count = (group_count + scan_width - 1) / scan_width;
        glUniform1ui(m_prefix_uniforms.group_count, group_count);
        glUniform1ui(m_prefix_uniforms.max_instances, kMaxInstances);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 7, m_block_scan_ssbo);
        for (GLuint pass = 0; pass < 3; ++pass) {
            glUniform1ui(m_prefix_uniforms.pass, pass);
            Luminumbra::Rendering::AttributedGl::Submit(
                glDispatchCompute, pass == 1 ? 1u : block_count, 1u, 1u);
            glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
        }
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 7, m_chunk_ssbo);
        m_scatter_gpu_timers[1].end();
    }
    {
        PassGl::ScopedDebugGroup group("foliage_emit");
        m_scatter_gpu_timers[2].begin();
        Luminumbra::Rendering::AttributedGl::UseProgram(glUseProgram, m_compute_prog);
        glUniform1i(m_scatter_uniforms.emit, GL_TRUE);
        glUniform2f(m_scatter_uniforms.wind_xz, m_wind_xz.x, m_wind_xz.y);
        Luminumbra::Rendering::AttributedGl::Submit(
            glDispatchCompute, groups_x, static_cast<GLuint>(m_uploaded_chunk_count), 1u);
        glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT |
                        GL_VERTEX_ATTRIB_ARRAY_BARRIER_BIT | GL_COMMAND_BARRIER_BIT);
        Luminumbra::Rendering::AttributedGl::UseProgram(glUseProgram, 0);
        m_scatter_gpu_timers[2].end();
    }
}

void FoliagePass::submit_foliage_readback() {
    constexpr std::size_t kSlotBytes = kReadbackCountBytes + kMaxInstances * sizeof(InstanceRecord);
    if (m_readback_ring.ensure(kSlotBytes, 3) && m_readback_ring.begin()) {
        m_readback_ring.copy_region(m_count_ssbo, sizeof(GLuint) * 2, 0, kReadbackCountBytes);
        m_readback_ring.copy_region(m_blade_ssbo,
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
    GLuint count = 0;
    std::memcpy(&count, slot, kReadbackCountBytes);
    count = std::min<GLuint>(count, static_cast<GLuint>(kMaxInstances));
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

void FoliagePass::map_instances_for_frame() {
    m_ring_cursor = (m_ring_cursor + 1) % kRingFrames;
    InstanceRecord* dst = m_instance_ptr[m_ring_cursor];
    if (dst == nullptr) {
        m_draw_instance_limit = 0;
        return;
    }
    const std::size_t count = std::min(m_instances.size(), kMaxInstances);
    if (count > 0) {
        std::memcpy(dst, m_instances.data(), count * sizeof(InstanceRecord));
    }
    m_draw_instance_limit = count;
}

static_assert(std::is_same_v<GLboolean, unsigned char>);

FoliagePass::CallerState FoliagePass::CallerState::QueryExternal() {
    return {.cull_enabled = glIsEnabled(GL_CULL_FACE)};
}

std::size_t FoliagePass::execute_external(const RenderContext& ctx, const Camera& camera) {
    LUMIN_PROFILE_ZONE_N("GL FoliagePass.execute_external");
    PassGl::ScopedDebugMarker group("foliage");
    return execute(ctx, camera, CallerState::QueryExternal());
}

std::size_t
FoliagePass::execute(const RenderContext& ctx, const Camera& camera, const CallerState& caller) {
    LUMIN_PROFILE_ZONE_N("GL FoliagePass.execute");
    PassGl::ScopedDebugGroup draw_group("foliage_draw");
    const auto saved_draws = m_last_draw_calls;
    const auto saved_time = m_last_draw_shader_time;
    ReplayRollback rollback([this, &ctx, saved_draws, saved_time]() noexcept {
        if (ctx.frozen_replay) {
            m_last_draw_calls = saved_draws;
            m_last_draw_shader_time = saved_time;
        }
    });
    m_last_draw_calls = 0;
    if (!m_enabled || !m_shader || !m_shader->IsValid() || m_draw_instance_limit == 0 ||
        m_vao == 0) {
        return 0;
    }

    if (!ctx.lit_scene.id) {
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

    glBindFramebuffer(GL_FRAMEBUFFER, ctx.lit_scene.id);
    glViewport(0,
               0,
               static_cast<GLsizei>(ctx.internal_w()),
               static_cast<GLsizei>(ctx.internal_h())); // forward foliage into the internal scene

    // Opaque-ish ground cover: depth test AND write against the scene depth so
    // the cards occlude correctly, alpha-tested in the frag shader. Blend on for
    // soft edges.
    glEnable(GL_DEPTH_TEST);
    glDepthMask(GL_TRUE);
    glDepthFunc(GL_GEQUAL);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    const GLboolean cull_was_enabled = caller.cull_enabled;
    if (cull_was_enabled) {
        glDisable(GL_CULL_FACE); // two-sided cards
    }

    m_shader->use();
    if (m_draw_shader_generation != m_shader->ProgramGeneration())
        cache_draw_uniforms();
    const glm::mat4 projection = ReversedZPerspective(glm::radians(camera.Zoom),
                                                      static_cast<float>(ctx.screen_width) /
                                                          static_cast<float>(ctx.screen_height),
                                                      camera.GetNearPlane(),
                                                      camera.GetFarPlane());
    const glm::mat4 view = camera.GetViewMatrix();
    glUniformMatrix4fv(m_draw_uniforms.view, 1, GL_FALSE, glm::value_ptr(view));
    glUniformMatrix4fv(m_draw_uniforms.projection, 1, GL_FALSE, glm::value_ptr(projection));
    glUniform3fv(m_draw_uniforms.camera_pos, 1, glm::value_ptr(camera.Position));
    m_last_draw_shader_time = m_qualification.frozen_inputs ? 1.0f : ctx.time_seconds;
    glUniform1f(m_draw_uniforms.time, m_last_draw_shader_time);
    glUniform1f(m_draw_uniforms.sway_amplitude, m_sway_amplitude);
    glUniform1f(m_draw_uniforms.sway_speed, m_sway_speed);
    glUniform1f(m_draw_uniforms.fade_start, m_fade_start_m);
    glUniform1f(m_draw_uniforms.fade_end, m_fade_end_m);

    glUniform3fv(m_draw_uniforms.sun_direction, 1, glm::value_ptr(ctx.sun.direction));
    glUniform3fv(m_draw_uniforms.sun_color, 1, glm::value_ptr(ctx.sun.color));
    glUniform1f(m_draw_uniforms.sun_intensity, ctx.sun.intensity);
    glUniform3fv(m_draw_uniforms.ambient_color, 1, glm::value_ptr(ctx.sky_ambient_color));
    // foliage-night: feed the SAME moon toward-light direction the deferred lighting
    // pass keys its moon term off (moon-shadows workstream), so night blades pick up
    // the identical cool moonlit tone as the terrain instead of glowing.
    glUniform3fv(m_draw_uniforms.moon_dir, 1, glm::value_ptr(ctx.moon_light_dir));
    glUniform3fv(m_draw_uniforms.moon_radiance, 1, glm::value_ptr(ctx.moon_radiance));
    glUniform1f(m_draw_uniforms.moon_illumination, ctx.moon_illumination);
    glUniform1f(m_draw_uniforms.exposure, ctx.exposure);

    //  feed the SAME projected cloud cast-shadow state the
    // lighting pass uses, so storm-overcast cells drive the blades DARK like the
    // terrain (no more teal glow under storm). Cleanly disabled when clouds are
    // off (enabled==0 -> the shader's cloud term is a no-op).
    const Luminumbra::Rendering::CloudRenderState& cloud = ctx.cloud_state;
    const bool cloud_on = cloud.enabled && cloud.shadow_enabled;
    glUniform1i(m_draw_uniforms.cloud_shadow_enabled, cloud_on ? 1 : 0);
    glUniform2fv(m_draw_uniforms.cloud_scroll_offset, 1, glm::value_ptr(cloud.scroll_offset));
    glUniform1f(m_draw_uniforms.cloud_coverage_amount, cloud.coverage_amount);
    glUniform1f(m_draw_uniforms.cloud_biome_variation, cloud.biome_variation);
    glUniform1f(m_draw_uniforms.cloud_plane_height, cloud.plane_height);
    glUniform1f(m_draw_uniforms.cloud_shadow_strength, cloud.shadow_strength);
    glUniform3fv(m_draw_uniforms.cloud_sun_dir, 1, glm::value_ptr(cloud.sun_travel_dir));

    glBindVertexArray(m_vao);
    PreserveReplayObject(ReplayObjectKind::VertexArray, m_vao);
    //  #4/: when the GPU scatter path built this frame, draw straight
    // from the blade SSBO using the compute-written indirect command. The CPU
    // fallback path still uses the persistent-mapped ring buffer.
    if (m_gpu_active && m_count_ssbo != 0) {
        glBindVertexBuffer(0, m_blade_ssbo, 0, sizeof(InstanceRecord));
        if (!vertex_due || !capture_vertices(projection * view)) {
            glBindBuffer(GL_DRAW_INDIRECT_BUFFER, m_count_ssbo);
            Luminumbra::Rendering::AttributedGl::Submit(
                glDrawArraysIndirect,
                GLenum{GL_TRIANGLES},
                reinterpret_cast<const void*>(kGrassDrawCommandOffsetBytes));
            glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0);
            m_last_draw_calls = 1;
        }
    } else {
        glBindVertexBuffer(0, m_instance_vbo[m_ring_cursor], 0, sizeof(InstanceRecord));
        //  12 verts/instance = two crossed quads (6 verts
        // each) so a blade reads as upright cover from any angle, not a flat decal.
        Luminumbra::Rendering::AttributedGl::Submit(glDrawArraysInstanced,
                                                    GLenum{GL_TRIANGLES},
                                                    0,
                                                    12,
                                                    static_cast<GLsizei>(m_draw_instance_limit));
        m_last_draw_calls = 1;
    }
    glBindVertexArray(0);

    if (cull_was_enabled) {
        glEnable(GL_CULL_FACE);
    }
    glDisable(GL_BLEND);
    glDepthMask(GL_TRUE);
    glDepthFunc(GL_GREATER);

    if (query_due && m_evidence_queries) {
        m_evidence_queries->queries.end_pass(8);
        m_evidence_queries->queries.end_frame();
    }
    return frame_instance_count();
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
    const auto identity = [](GLenum name) {
        const auto* value = glGetString(name);
        return value ? std::string(reinterpret_cast<const char*>(value)) : std::string();
    };
    m_qualification.gl_vendor = identity(GL_VENDOR);
    m_qualification.gl_renderer = identity(GL_RENDERER);
    m_qualification.gl_version = identity(GL_VERSION);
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
    const GLuint zero = 0;
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, m_blade_ssbo);
    glClearBufferData(GL_SHADER_STORAGE_BUFFER, GL_R32UI, GL_RED_INTEGER, GL_UNSIGNED_INT, &zero);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, m_count_ssbo);
    glClearBufferData(GL_SHADER_STORAGE_BUFFER, GL_R32UI, GL_RED_INTEGER, GL_UNSIGNED_INT, &zero);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    ++m_build_generation;
    m_gpu_generated_count.reset();
    m_gpu_count_generation = 0;
    m_build_frame = m_evidence_frame;
    m_build_phase = m_evidence_phase;
    m_uploaded_wind = m_wind_xz;
    dispatch_scatter();
    if (m_readback_enabled)
        submit_foliage_readback();
}

bool FoliagePass::capture_vertices(const glm::mat4& view_projection) {
    if (glIsEnabled(GL_RASTERIZER_DISCARD))
        return false;
    GLboolean feedback_active = GL_FALSE;
    glGetBooleanv(GL_TRANSFORM_FEEDBACK_ACTIVE, &feedback_active);
    if (feedback_active)
        return false;
    constexpr std::size_t sample_count = 64;
    static_assert(kMaxInstances <= static_cast<std::size_t>(std::numeric_limits<GLsizei>::max()));
    constexpr std::size_t vertex_bytes = sample_count * 12 * sizeof(std::array<float, 8>);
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
    if (!m_vertex_selection_ready || m_vertex_first_instance + sample_count > m_instances.size() ||
        !m_vertex_readback.ensure(vertex_bytes, 2) || !m_vertex_readback.begin())
        return false;
    if (!m_vertex_feedback_buffer) {
        glGenBuffers(1, &m_vertex_feedback_buffer);
        glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, m_vertex_feedback_buffer);
        Luminumbra::Rendering::PassGl::label_gl_object(
            GL_BUFFER, m_vertex_feedback_buffer, "foliage_pass.vertex_feedback_buffer");
        glBufferData(GL_TRANSFORM_FEEDBACK_BUFFER, vertex_bytes, nullptr, GL_STREAM_READ);
        glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, 0);
        glGenTransformFeedbacks(1, &m_vertex_feedback_object);
    }
    GLint previous_feedback = 0, previous_buffer = 0;
    glGetIntegerv(GL_TRANSFORM_FEEDBACK_BINDING, &previous_feedback);
    glGetIntegerv(GL_TRANSFORM_FEEDBACK_BUFFER_BINDING, &previous_buffer);
    glBindTransformFeedback(GL_TRANSFORM_FEEDBACK, m_vertex_feedback_object);
    glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, m_vertex_feedback_buffer);
    const auto first = m_vertex_first_instance;
    // These three ranges partition the ORIGINAL draw. Rasterization remains ON;
    // there is no replacement shader, duplicate draw, or synthetic geometry.
    if (first) {
        Luminumbra::Rendering::AttributedGl::Submit(glDrawArraysInstancedBaseInstance,
                                                    GLenum{GL_TRIANGLES},
                                                    0,
                                                    12,
                                                    static_cast<GLsizei>(first),
                                                    0u);
        ++m_last_draw_calls;
    }
    glBeginTransformFeedback(GL_TRIANGLES);
    Luminumbra::Rendering::AttributedGl::Submit(glDrawArraysInstancedBaseInstance,
                                                GLenum{GL_TRIANGLES},
                                                0,
                                                12,
                                                static_cast<GLsizei>(sample_count),
                                                first);
    glEndTransformFeedback();
    ++m_last_draw_calls;
    const auto after = first + sample_count;
    if (after < m_instances.size()) {
        Luminumbra::Rendering::AttributedGl::Submit(
            glDrawArraysInstancedBaseInstance,
            GLenum{GL_TRIANGLES},
            0,
            12,
            static_cast<GLsizei>(m_instances.size() - after),
            static_cast<GLuint>(after));
        ++m_last_draw_calls;
    }
    glBindTransformFeedback(GL_TRANSFORM_FEEDBACK, static_cast<GLuint>(previous_feedback));
    glBindBuffer(GL_TRANSFORM_FEEDBACK_BUFFER, static_cast<GLuint>(previous_buffer));
    glMemoryBarrier(GL_TRANSFORM_FEEDBACK_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT);
    m_vertex_readback.copy_region(m_vertex_feedback_buffer, 0, 0, vertex_bytes);
    m_vertex_readback.submit(m_evidence_frame);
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
    return true;
}

void FoliagePass::poll_vertex_evidence() {
    const void* bytes = nullptr;
    std::size_t count = 0;
    std::uint64_t frame = 0;
    if (!m_vertex_readback.consume(&bytes, &count, &frame) || !bytes)
        return;
    for (auto& phase : m_qualification.vertices) {
        if (phase.source_frame != frame || !phase.vertices.empty() ||
            count != 64 * 12 * sizeof(std::array<float, 8>))
            continue;
        phase.vertices.resize(64 * 12);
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
