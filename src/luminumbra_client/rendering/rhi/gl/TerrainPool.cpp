#include "../TerrainPool.h"
#include "../../AttributedGl.h"
#include "../../FarWorldReplay.h"
#include "../../UploadBudget.h"
#include "../GraphicsDevice.h"
#include "../PassResources.h"
#include "../TerrainCulling.h"
#include "LegacyLabels.h"
#include "Resources.h"
#include "luminumbra_common/world/Chunk.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <deque>
#include <glad/glad.h>
#include <limits>
#include <stdexcept>
#include <string>

namespace Luminumbra::Rendering::Rhi {
namespace {
void enclose_vertices(TerrainPool::Allocation& slice, const VoxelVertex* vertices) {
    slice.minimum = slice.maximum = vertices->position;
    for (const auto& vertex : std::span(vertices, slice.vertex_count)) {
        slice.minimum = glm::min(slice.minimum, vertex.position);
        slice.maximum = glm::max(slice.maximum, vertex.position);
    }
}

// The two stores and their view are a single resource generation. This
// owner also covers partial construction, before a handle can be issued.
struct Mapping {
    GLuint vao = 0, vbo = 0, ebo = 0;
    VoxelVertex* vertex_ptr = nullptr;
    u32* index_ptr = nullptr;

    Mapping() = default;
    Mapping(const Mapping&) = delete;
    Mapping& operator=(const Mapping&) = delete;
    ~Mapping() {
        if (vao)
            glDeleteVertexArrays(1, &vao);
        if (vbo)
            glDeleteBuffers(1, &vbo);
        if (ebo)
            glDeleteBuffers(1, &ebo);
    }
};

// Pool uploads run on the GL context thread. Keep the sequence across pool
// destruction and world swaps; identical upload sequences assign identical IDs.
// Zero refuses exhaustion rather than wrapping and aliasing earlier geometry.
u64 next_geometry_generation() {
    static u64 generation = 0;
    if (generation == std::numeric_limits<u64>::max()) {
        return 0;
    }
    return ++generation;
}

// GL has a finite set of sticky error flags. Drain them before any mapped
// write; no GL operation is permitted between the two copies and publication.
bool pool_gl_error() {
    if (PassResources::current())
        return false; // Nothing of this went through OpenGL.
    bool failed = false;
    for (unsigned flag = 0; flag < 8; ++flag) {
        if (glGetError() == GL_NO_ERROR)
            break;
        failed = true;
    }
    return failed;
}

// Per-block capacities. A 16^3 marching-cubes chunk produces at most a few
// thousand vertices, so a 1M-vertex / 2M-index block (~36 MB) hosts hundreds of
// live chunks; growth includes slices awaiting completion as well as the live
// working set. Powers of two keep the bump frontier aligned.
constexpr u32 kPoolBlockVertexCapacity = 1u << 20; // 1,048,576 vertices (~28 MB)
constexpr u32 kPoolBlockIndexCapacity = 1u << 21;  // 2,097,152 indices  (~8 MB)
// Round a slot size up to keep slices loosely aligned and reduce free-list
// fragmentation when a chunk re-meshes to a slightly different size.
constexpr u32 kPoolSlotAlign = 64u;
inline u32 round_up_pool(u32 v) {
    return (v + (kPoolSlotAlign - 1u)) & ~(kPoolSlotAlign - 1u);
}

} // namespace

struct TerrainPool::Reuse {
    GLsync reuse_completion = nullptr;
    bool reuse_requested = false;
    bool reuse_quarantined = false;
};

struct TerrainPool::Storage {
    struct Retired {
        u32 handle;
        GLsync completion;
    };
    ResourcePool<ResourceKind::Geometry, Mapping> mappings;
    // Block indices never move. Pressure fences cover entire buckets, while
    // retirement fences guard individual slices across world changes.
    std::array<Reuse, kMaxBlocks> reuse{};
    std::deque<Retired> retired;

    // Blocks live either in a mapping here or on another graphics device.
    bool resident(GeometryHandle block) const {
        return mappings.find(block) || PassResources::owner(block);
    }
    // Whether new meshes can go there. A mapping is of no use to another device.
    bool writable(GeometryHandle block) const {
        const auto* device = PassResources::current();
        return device ? PassResources::owner(block) == device : mappings.find(block) != nullptr;
    }
    // All fallible OpenGL work comes before this. Its coherent mapped stores run on the
    // context thread, so neither buffer can fail alone. Another device orders the copy
    // after the draws before it, and refuses only when it is lost.
    bool write(GeometryHandle block,
               u32 first_vertex,
               std::span<const VoxelVertex> vertices,
               u32 first_index,
               std::span<const u32> indices) {
        if (const auto* mapping = mappings.find(block)) {
            std::memcpy(mapping->vertex_ptr + first_vertex, vertices.data(), vertices.size_bytes());
            std::memcpy(mapping->index_ptr + first_index, indices.data(), indices.size_bytes());
            return true;
        }
        auto* device = PassResources::owner(block);
        return device && device->write(block, first_vertex, vertices, first_index, indices);
    }
};

Gl::MeshNames Gl::Resources::terrain_names(const TerrainPool& pool, GeometryHandle handle) {
    const auto* mapping = pool.m_storage->mappings.find(handle);
    return mapping ? MeshNames{mapping->vao, mapping->vbo, mapping->ebo} : MeshNames{};
}

TerrainPool::TerrainPool()
    : m_storage(std::make_unique<Storage>()) {
    m_blocks.reserve(kMaxBlocks);
}

TerrainPool::~TerrainPool() {
    if (!empty())
        destroy();
}

std::size_t TerrainPool::retired_count() const {
    return m_storage->retired.size();
}

TerrainPool::AllocationHandle TerrainPool::allocation_handle(u32 index) const {
    if (index >= m_allocations.size() || !m_allocations[index].live)
        return {};
    const auto& alloc = m_allocations[index];
    return {m_blocks[alloc.block_index].geometry, index, alloc.geometry_generation};
}

const TerrainPool::Allocation* TerrainPool::resolve(AllocationHandle resident) const {
    if (resident.index >= m_allocations.size())
        return nullptr;
    const auto& alloc = m_allocations[resident.index];
    if (!alloc.live || resident.generation != alloc.geometry_generation ||
        resident.geometry != m_blocks[alloc.block_index].geometry ||
        !m_storage->resident(resident.geometry))
        return nullptr;
    return &alloc;
}

u32 TerrainPool::acquire_handle() {
    if (!m_free_handles.empty()) {
        const u32 h = m_free_handles.back();
        m_free_handles.pop_back();
        return h;
    }
    m_allocations.emplace_back();
    return static_cast<u32>(m_allocations.size() - 1u);
}

void TerrainPool::release_handle(u32 handle) {
    m_allocations[handle] = Allocation{};
    m_free_handles.push_back(handle);
}

u32 TerrainPool::add_block(u32 min_vertices,
                           u32 min_indices,
                           const char* label_seed,
                           bool& capacity_refused) {
    Block block;
    block.vertex_capacity = std::max(kPoolBlockVertexCapacity, round_up_pool(min_vertices));
    block.index_capacity = std::max(kPoolBlockIndexCapacity, round_up_pool(min_indices));
    std::size_t checked_bytes = 0;
    if (!mesh_upload_bytes(
            block.vertex_capacity, sizeof(VoxelVertex), block.index_capacity, checked_bytes) ||
        checked_bytes > kMaxStorageBytes) {
        capacity_refused = true;
        return kInvalid;
    }

    // At most kMaxBlocks candidates. Empty blocks may be replaced in place;
    // never compact the vector or change another allocation's block index.
    u32 block_index = static_cast<u32>(m_blocks.size());
    std::size_t reclaimable_bytes = 0;
    for (u32 index = 0; index < m_blocks.size(); ++index) {
        const Block& candidate = m_blocks[index];
        if (candidate.allocation_count != 0)
            continue;
        if (block_index == m_blocks.size())
            block_index = index;
        reclaimable_bytes +=
            static_cast<std::size_t>(candidate.vertex_capacity) * sizeof(VoxelVertex) +
            static_cast<std::size_t>(candidate.index_capacity) * sizeof(u32);
    }
    if ((block_index == m_blocks.size() && m_blocks.size() >= kMaxBlocks) ||
        checked_bytes > kMaxStorageBytes - m_storage_bytes + reclaimable_bytes) {
        capacity_refused = true;
        return kInvalid;
    }
    if (block_index < m_blocks.size())
        release_block(block_index);
    for (u32 index = 0; index < m_blocks.size(); ++index) {
        if (checked_bytes <= kMaxStorageBytes - m_storage_bytes)
            break;
        if (m_blocks[index].allocation_count == 0)
            release_block(index);
    }

    const auto keep = [&] {
        if (block_index == m_blocks.size())
            m_blocks.push_back(std::move(block));
        else
            m_blocks[block_index] = std::move(block);
        m_storage_bytes += checked_bytes;
        return block_index;
    };
    if (auto* device = PassResources::current()) {
        block.geometry = device->create_ground(block.vertex_capacity, block.index_capacity);
        return block.geometry ? keep() : kInvalid;
    }

    auto mapping = std::make_unique<Mapping>();
    constexpr GLbitfield storage_flags =
        GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT;

    glGenVertexArrays(1, &mapping->vao);
    glGenBuffers(1, &mapping->vbo);
    glGenBuffers(1, &mapping->ebo);

    const std::size_t vbytes =
        static_cast<std::size_t>(block.vertex_capacity) * sizeof(VoxelVertex);
    const std::size_t ibytes = static_cast<std::size_t>(block.index_capacity) * sizeof(u32);

    glBindVertexArray(mapping->vao);

    glBindBuffer(GL_ARRAY_BUFFER, mapping->vbo);
    glBufferStorage(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(vbytes), nullptr, storage_flags);
    mapping->vertex_ptr = static_cast<VoxelVertex*>(
        glMapBufferRange(GL_ARRAY_BUFFER, 0, static_cast<GLsizeiptr>(vbytes), storage_flags));

    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, mapping->ebo);
    glBufferStorage(
        GL_ELEMENT_ARRAY_BUFFER, static_cast<GLsizeiptr>(ibytes), nullptr, storage_flags);
    mapping->index_ptr = static_cast<u32*>(glMapBufferRange(
        GL_ELEMENT_ARRAY_BUFFER, 0, static_cast<GLsizeiptr>(ibytes), storage_flags));

    // Per-vertex VoxelVertex attributes via separate-format buffer binding 0
    // (binding 0 = the geometry VBO). 0 = position vec3, 1 = normal vec3,
    // 2 = material_id uint -- identical layout to the legacy per-chunk VAO.
    glBindVertexBuffer(0, mapping->vbo, 0, sizeof(VoxelVertex));
    glEnableVertexAttribArray(0);
    glVertexAttribFormat(0, 3, GL_FLOAT, GL_FALSE, offsetof(VoxelVertex, position));
    glVertexAttribBinding(0, 0);
    glEnableVertexAttribArray(1);
    glVertexAttribFormat(1, 3, GL_FLOAT, GL_FALSE, offsetof(VoxelVertex, normal));
    glVertexAttribBinding(1, 0);
    glEnableVertexAttribArray(2);
    glVertexAttribIFormat(2, 1, GL_UNSIGNED_INT, offsetof(VoxelVertex, material_id));
    glVertexAttribBinding(2, 0);

    // per-DRAW chunk world origin as an instanced attribute (location 3,
    // vec3) on buffer binding 1 with divisor 1. With instanceCount==1 and a
    // per-draw baseInstance, the GL fetches origins[baseInstance] for every
    // vertex of that draw -- this is how each MDI draw gets its chunk origin
    // without a per-draw uniform, and it is portable to GL 4.3 (unlike
    // gl_BaseInstance in GLSL, which is core only in 4.6). The actual origin
    // buffer is the per-frame ring buffer, bound to binding 1 at draw time.
    glEnableVertexAttribArray(3);
    glVertexAttribFormat(3, 3, GL_FLOAT, GL_FALSE, 0);
    glVertexAttribBinding(3, 1);
    glVertexBindingDivisor(1, 1);

    glBindVertexArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);

    if (label_seed != nullptr) {
        const std::string base =
            std::string("terrain.pool.") + label_seed + "." + std::to_string(block_index);
        Gl::label_gl_object(GL_VERTEX_ARRAY, mapping->vao, base + ".vao");
        Gl::label_gl_object(GL_BUFFER, mapping->vbo, base + ".vbo");
        Gl::label_gl_object(GL_BUFFER, mapping->ebo, base + ".ebo");
    }

    // A failed mapping must never enter the pool or reach a memcpy. Release
    // successful partial mappings and all object names before retrying later.
    const auto allocation_error = glGetError();
    if (!mapping->vertex_ptr || !mapping->index_ptr || allocation_error != GL_NO_ERROR ||
        !mapping->vao || !mapping->vbo || !mapping->ebo) {
        if (mapping->vertex_ptr) {
            glBindBuffer(GL_ARRAY_BUFFER, mapping->vbo);
            glUnmapBuffer(GL_ARRAY_BUFFER);
        }
        if (mapping->index_ptr) {
            glBindVertexArray(mapping->vao);
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, mapping->ebo);
            glUnmapBuffer(GL_ELEMENT_ARRAY_BUFFER);
        }
        glBindVertexArray(0);
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        mapping.reset();
        pool_gl_error();
        return kInvalid;
    }

    const auto vao = mapping->vao;
    block.geometry = m_storage->mappings.insert(vao, std::move(mapping));
    return keep();
}

bool TerrainPool::reserve_in_block(Block& block,
                                   u32 vertex_count,
                                   u32 index_count,
                                   u32& vertex_offset,
                                   u32& vertex_slot,
                                   u32& index_offset,
                                   u32& index_slot) {
    const u32 want_v = round_up_pool(vertex_count);
    const u32 want_i = round_up_pool(index_count);

    auto find_slice = [](const std::vector<std::pair<u32, u32>>& free_slices,
                         u32 high_water,
                         u32 capacity,
                         u32 want,
                         u32& out_offset,
                         u32& out_slot,
                         std::size_t& best) -> bool {
        // Best-fit over at most kMaxAllocations returned slots. Plan both
        // reservations before changing either list/frontier.
        best = free_slices.size();
        for (std::size_t i = 0; i < free_slices.size(); ++i) {
            if (free_slices[i].second >= want &&
                (best == free_slices.size() || free_slices[i].second < free_slices[best].second)) {
                best = i;
            }
        }
        if (best != free_slices.size()) {
            out_offset = free_slices[best].first;
            out_slot = free_slices[best].second; // reuse the whole freed slot
            return true;
        }
        // Otherwise bump-allocate from the frontier.
        if (high_water <= capacity && want <= capacity - high_water) {
            out_offset = high_water;
            out_slot = want;
            return true;
        }
        return false;
    };

    u32 v_off = 0, v_slot = 0, i_off = 0, i_slot = 0;
    std::size_t vertex_slice = 0, index_slice = 0;
    if (!find_slice(block.free_vertex_slices,
                    block.vertex_high_water,
                    block.vertex_capacity,
                    want_v,
                    v_off,
                    v_slot,
                    vertex_slice)) {
        return false;
    }
    if (!find_slice(block.free_index_slices,
                    block.index_high_water,
                    block.index_capacity,
                    want_i,
                    i_off,
                    i_slot,
                    index_slice)) {
        return false;
    }
    // Commit only after both reservations succeeded; refusal leaves the block
    // unchanged, including a completely reclaimed block's empty frontier.
    if (vertex_slice < block.free_vertex_slices.size()) {
        block.free_vertex_slices[vertex_slice] = block.free_vertex_slices.back();
        block.free_vertex_slices.pop_back();
    } else {
        block.vertex_high_water += v_slot;
    }
    if (index_slice < block.free_index_slices.size()) {
        block.free_index_slices[index_slice] = block.free_index_slices.back();
        block.free_index_slices.pop_back();
    } else {
        block.index_high_water += i_slot;
    }

    vertex_offset = v_off;
    vertex_slot = v_slot;
    index_offset = i_off;
    index_slot = i_slot;
    return true;
}

u32 TerrainPool::allocate(const VoxelVertex* vertices,
                          u32 vertex_count,
                          const u32* indices,
                          u32 index_count,
                          const char* label_seed) {
    bool capacity_refused = false;
    return allocate_with_reclaim(vertices,
                                 vertex_count,
                                 indices,
                                 index_count,
                                 label_seed,
                                 kTerrainUploadLimits.count,
                                 capacity_refused);
}

u32 TerrainPool::allocate_with_reclaim(const VoxelVertex* vertices,
                                       u32 vertex_count,
                                       const u32* indices,
                                       u32 index_count,
                                       const char* label_seed,
                                       std::size_t visits,
                                       bool& capacity_refused) {
    capacity_refused = false;
    std::size_t checked_bytes = 0;
    if (!vertices || !indices || vertex_count == 0 || index_count == 0 ||
        vertex_count > std::numeric_limits<u32>::max() - (kPoolSlotAlign - 1u) ||
        index_count > std::numeric_limits<u32>::max() - (kPoolSlotAlign - 1u) ||
        !mesh_upload_bytes(vertex_count, sizeof(VoxelVertex), index_count, checked_bytes))
        return kInvalid;
    const u64 geometry_generation = next_geometry_generation();
    if (geometry_generation == 0) {
        return kInvalid;
    }
    if (pool_gl_error())
        return kInvalid;
    reclaim(visits);
    if (pool_gl_error())
        return kInvalid;
    if (m_free_handles.empty() && m_allocations.size() >= kMaxAllocations) {
        capacity_refused = true;
        return kInvalid;
    }
    // Storage and handle caps include retired slices. Pressure fails closed;
    // the caller retains its resident and retries through the upload budget.

    u32 vertex_offset = 0, vertex_slot = 0, index_offset = 0, index_slot = 0;
    u32 block_index = kInvalid;
    for (u32 b = 0; b < static_cast<u32>(m_blocks.size()); ++b) {
        if (m_storage->writable(m_blocks[b].geometry) && reserve_in_block(m_blocks[b],
                                                                          vertex_count,
                                                                          index_count,
                                                                          vertex_offset,
                                                                          vertex_slot,
                                                                          index_offset,
                                                                          index_slot)) {
            block_index = b;
            break;
        }
    }
    if (block_index == kInvalid) {
        block_index = add_block(vertex_count, index_count, label_seed, capacity_refused);
        if (block_index == kInvalid)
            return kInvalid;
        if (!reserve_in_block(m_blocks[block_index],
                              vertex_count,
                              index_count,
                              vertex_offset,
                              vertex_slot,
                              index_offset,
                              index_slot)) {
            return kInvalid; // a fresh block could not host it -> hard failure
        }
    }

    Block& block = m_blocks[block_index];
    const u32 handle = acquire_handle();
    Allocation& alloc = m_allocations[handle];
    alloc.block_index = block_index;
    alloc.vertex_offset = vertex_offset;
    alloc.vertex_count = vertex_count;
    alloc.vertex_slot = vertex_slot;
    alloc.index_offset = index_offset;
    alloc.index_count = index_count;
    alloc.index_slot = index_slot;
    ++block.allocation_count;
    if (!m_storage->write(block.geometry,
                          vertex_offset,
                          {vertices, vertex_count},
                          index_offset,
                          {indices, index_count})) {
        recycle(handle);
        return kInvalid;
    }
    alloc.geometry_generation = geometry_generation;
    enclose_vertices(alloc, vertices);
    alloc.live = true;
    ++m_live_count;
    return handle;
}

u32 TerrainPool::update(AllocationHandle resident,
                        const VoxelVertex* vertices,
                        u32 vertex_count,
                        const u32* indices,
                        u32 index_count,
                        const char* label_seed) {
    if (!resolve(resident))
        return kInvalid;
    const auto handle = resident.index;
    // Leave one of the eight zero-time polls for pressure reuse. Graphics and
    // input failures must never fall through to a mapped overwrite.
    bool capacity_refused = false;
    const u32 replacement = allocate_with_reclaim(vertices,
                                                  vertex_count,
                                                  indices,
                                                  index_count,
                                                  label_seed,
                                                  kTerrainUploadLimits.count - 1,
                                                  capacity_refused);
    if (replacement == kInvalid) {
        return capacity_refused
                   ? reuse_completed(handle, vertices, vertex_count, indices, index_count)
                   : kInvalid;
    }

    // A retirement fence is part of the transaction too. On failure, discard
    // only the unpublished slice; it has never had a GPU consumer.
    const auto block_index = m_allocations[handle].block_index;
    GLsync completion =
        m_blocks[block_index].submitted ? glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0) : nullptr;
    const bool graphics_failed = pool_gl_error();
    if (graphics_failed || (m_blocks[block_index].submitted && !completion)) {
        if (completion)
            glDeleteSync(completion);
        m_allocations[replacement].live = false;
        --m_live_count;
        recycle(replacement);
        return kInvalid;
    }
    m_allocations[handle].live = false;
    --m_live_count;
    if (completion)
        m_storage->retired.push_back({handle, completion});
    else
        recycle(handle);
    return replacement;
}

void TerrainPool::fence_reuse(Reuse& block) {
    if (block.reuse_completion)
        glDeleteSync(block.reuse_completion);
    block.reuse_completion = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    const bool graphics_failed = pool_gl_error();
    block.reuse_quarantined = graphics_failed || !block.reuse_completion;
}

bool TerrainPool::complete_for_reuse(Reuse& block, bool submitted) {
    if (block.reuse_quarantined)
        return false;
    if (!submitted)
        return !pool_gl_error();
    if (!block.reuse_requested) {
        block.reuse_requested = true;
        fence_reuse(block);
    }
    if (block.reuse_quarantined)
        return false;
    const GLenum status = glClientWaitSync(block.reuse_completion, GL_SYNC_FLUSH_COMMANDS_BIT, 0);
    const bool graphics_failed = pool_gl_error();
    if (graphics_failed || status == GL_WAIT_FAILED) {
        block.reuse_quarantined = true;
        return false;
    }
    if (status != GL_ALREADY_SIGNALED && status != GL_CONDITION_SATISFIED)
        return false;
    glDeleteSync(block.reuse_completion);
    block.reuse_completion = nullptr;
    block.reuse_requested = false;
    if (pool_gl_error()) {
        block.reuse_quarantined = true;
        return false;
    }
    return true;
}

u32 TerrainPool::reuse_completed(u32 handle,
                                 const VoxelVertex* vertices,
                                 u32 vertex_count,
                                 const u32* indices,
                                 u32 index_count) {
    const u64 geometry_generation = next_geometry_generation();
    if (geometry_generation == 0) {
        return kInvalid;
    }
    Allocation& alloc = m_allocations[handle];
    Block& block = m_blocks[alloc.block_index];
    const u32 vertex_slot = std::max(alloc.vertex_slot, round_up_pool(vertex_count));
    const u32 index_slot = std::max(alloc.index_slot, round_up_pool(index_count));
    // A slot can extend only into its adjacent unused bump tail. Plan BOTH
    // capacities before polling or writing; no other live/retired slot moves.
    const auto fits = [](u32 offset, u32 old_slot, u32 new_slot, u32 frontier, u32 capacity) {
        return new_slot == old_slot ||
               (offset <= capacity && old_slot <= capacity - offset &&
                offset + old_slot == frontier && new_slot <= capacity - offset);
    };
    if (!m_storage->writable(block.geometry) ||
        !fits(alloc.vertex_offset,
              alloc.vertex_slot,
              vertex_slot,
              block.vertex_high_water,
              block.vertex_capacity) ||
        !fits(alloc.index_offset,
              alloc.index_slot,
              index_slot,
              block.index_high_water,
              block.index_capacity) ||
        !complete_for_reuse(m_storage->reuse[alloc.block_index], block.submitted) ||
        !m_storage->write(block.geometry,
                          alloc.vertex_offset,
                          {vertices, vertex_count},
                          alloc.index_offset,
                          {indices, index_count}))
        return kInvalid;

    block.vertex_high_water += vertex_slot - alloc.vertex_slot;
    block.index_high_water += index_slot - alloc.index_slot;
    alloc.vertex_slot = vertex_slot;
    alloc.index_slot = index_slot;
    alloc.vertex_count = vertex_count;
    alloc.index_count = index_count;
    alloc.geometry_generation = geometry_generation;
    enclose_vertices(alloc, vertices);
    return handle;
}

void TerrainPool::free(AllocationHandle resident) {
    if (!resolve(resident))
        return;
    const auto handle = resident.index;
    Allocation& alloc = m_allocations[handle];
    alloc.live = false;
    --m_live_count;
    if (!m_blocks[alloc.block_index].submitted) {
        recycle(handle);
        return;
    }
    // Insert after the final submitted consumer, never at upload time. A null
    // fence remains quarantined, as does GL_WAIT_FAILED in reclaim().
    m_storage->retired.push_back({handle, glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0)});
}

void TerrainPool::mark_submitted(u32 block_index) {
    if (block_index >= m_blocks.size() || !m_blocks[block_index].geometry)
        return;
    if (!m_storage->mappings.find(m_blocks[block_index].geometry))
        return; // Other devices order their own copies, so there is nothing to wait for.
    m_blocks[block_index].submitted = true;
    auto& block = m_storage->reuse[block_index];
    // Replay/shadow/MDI consumers arriving after a refused update invalidate
    // its earlier completion. Keep only the final consumer's fence (<=16).
    if (block.reuse_requested && !block.reuse_quarantined)
        fence_reuse(block);
}

void TerrainPool::reclaim() {
    reclaim(kTerrainUploadLimits.count);
}

void TerrainPool::reclaim(std::size_t limit) {
    // <= eight zero-time polls per upload attempt, charged to its existing
    // preparation/work budget; no wait, world scan or unbounded retirement pass.
    const auto visits = std::min(limit, m_storage->retired.size());
    for (std::size_t count = 0; count < visits; ++count) {
        const auto retired = m_storage->retired.front();
        m_storage->retired.pop_front();
        if (!retired.completion) {
            m_storage->retired.push_back(retired);
            continue;
        }
        const GLenum status = glClientWaitSync(retired.completion, GL_SYNC_FLUSH_COMMANDS_BIT, 0);
        if (status != GL_ALREADY_SIGNALED && status != GL_CONDITION_SATISFIED) {
            m_storage->retired.push_back(retired);
            continue;
        }
        glDeleteSync(retired.completion);
        recycle(retired.handle);
    }
}

void TerrainPool::recycle(u32 handle) {
    const Allocation& alloc = m_allocations[handle];
    Block& block = m_blocks[alloc.block_index];
    if (--block.allocation_count == 0) {
        block.vertex_high_water = 0;
        block.index_high_water = 0;
        block.free_vertex_slices.clear();
        block.free_index_slices.clear();
        reset_reuse(alloc.block_index);
    } else {
        block.free_vertex_slices.emplace_back(alloc.vertex_offset, alloc.vertex_slot);
        block.free_index_slices.emplace_back(alloc.index_offset, alloc.index_slot);
    }
    release_handle(handle);
}

void TerrainPool::reset_reuse(u32 index) {
    auto& block = m_storage->reuse[index];
    if (block.reuse_completion)
        glDeleteSync(block.reuse_completion);
    block = {};
}

void TerrainPool::release_block(u32 index) {
    // Keep vector indices stable. GL retains backing storage for any queued
    // consumers at teardown. Never write or explicitly unmap those stores.
    Block& block = m_blocks[index];
    m_storage_bytes -= static_cast<std::size_t>(block.vertex_capacity) * sizeof(VoxelVertex) +
                       static_cast<std::size_t>(block.index_capacity) * sizeof(u32);
    reset_reuse(index);
    if (m_storage->mappings.find(block.geometry)) {
        glBindVertexArray(0);
        m_storage->mappings.retire(block.geometry);
    } else if (auto* device = PassResources::owner(block.geometry)) {
        device->release(block.geometry);
    }
    block = Block{};
}

void TerrainPool::resident_capacity(std::size_t& vertices, std::size_t& indices) const {
    for (const Allocation& alloc : m_allocations) {
        if (alloc.live) {
            vertices += alloc.vertex_slot;
            indices += alloc.index_slot;
        }
    }
}

void TerrainPool::clear() {
    // World-swap work is bounded by kMaxAllocations, including retired handles.
    // Keep pending storage charged to the same caps across successive worlds.
    for (u32 handle = 0; handle < m_allocations.size(); ++handle)
        free(allocation_handle(handle));
}

void TerrainPool::destroy() {
    for (const auto& retired : m_storage->retired) {
        if (retired.completion)
            glDeleteSync(retired.completion);
    }
    m_storage->retired.clear();
    // Delete objects without writing their mappings. GL retains backing stores
    // referenced by queued draws; world swaps never recycle those stores.
    const bool mapped = std::ranges::any_of(m_blocks, [&](const Block& block) {
        return m_storage->mappings.find(block.geometry) != nullptr;
    });
    for (u32 index = 0; index < m_blocks.size(); ++index)
        release_block(index);
    if (mapped) {
        glBindVertexArray(0);
        glBindBuffer(GL_ARRAY_BUFFER, 0);
    }
    m_blocks.clear();
    m_allocations.clear();
    m_free_handles.clear();
    m_live_count = 0;
    m_storage_bytes = 0;
}

// One offset-zero pair per submission. Replacing a busy store preserves
// both its name (VAOs and replay) and the backing store of pending draws.
struct TerrainStream::Storage {
    struct MdiFrameBuffers {
        GLuint indirect_buffer = 0;
        GLuint origin_buffer = 0;
        std::size_t command_capacity = 0;
        GLsync completion = nullptr;
    };
    std::array<MdiFrameBuffers, TerrainStreamRing::kSlotCount> frames{};

    void ensure_mdi_capacity(MdiFrameBuffers& frame, std::size_t commands, bool orphan);
};

TerrainStream::TerrainStream()
    : m_storage(std::make_unique<Storage>()) {}

TerrainStream::~TerrainStream() {
    destroy_mdi_buffers();
}

std::size_t TerrainStream::buffer_count() const {
    std::size_t count = 0;
    for (const auto& frame : m_storage->frames) {
        count += frame.indirect_buffer != 0 ? 1u : 0u;
        count += frame.origin_buffer != 0 ? 1u : 0u;
    }
    return count;
}

void TerrainStream::destroy_mdi_buffers() {
    m_occlusion.reset();
    for (auto& frame : m_storage->frames) {
        if (frame.completion)
            glDeleteSync(frame.completion);
        if (frame.indirect_buffer)
            glDeleteBuffers(1, &frame.indirect_buffer);
        if (frame.origin_buffer)
            glDeleteBuffers(1, &frame.origin_buffer);
        frame = {};
    }
    m_ring = {};
}

void TerrainStream::Storage::ensure_mdi_capacity(MdiFrameBuffers& frame,
                                                 std::size_t commands,
                                                 bool orphan) {
    const bool grow =
        commands > frame.command_capacity || frame.indirect_buffer == 0 || frame.origin_buffer == 0;
    if (!grow && !orphan)
        return;
    const std::size_t new_capacity =
        grow ? TerrainStreamRing::capacity(commands) : frame.command_capacity;
    // Check both exact sizes before any GL storage mutation. At most 65,536
    // commands per pair, 15 current stores: 33.75 MiB for commands + origins.
    // The driver retains orphaned stores until their previous consumers retire.
    static_assert(TerrainStreamRing::kMaxCommands == TerrainPool::kMaxAllocations);
    static_assert(sizeof(Command) == 20 && sizeof(glm::vec4) == 16);
    const auto byte_limit = static_cast<std::size_t>(std::numeric_limits<GLsizeiptr>::max());
    const auto command_bytes =
        TerrainStreamRing::storage_bytes(new_capacity, sizeof(Command), byte_limit);
    const auto origin_bytes =
        TerrainStreamRing::storage_bytes(new_capacity, sizeof(glm::vec4), byte_limit);

    // Keep names stable for VAOs and replay state restoration. glBufferData with
    // null data replaces the store; previous draws retain the old backing store.
    if (!frame.indirect_buffer)
        glGenBuffers(1, &frame.indirect_buffer);
    glBindBuffer(GL_DRAW_INDIRECT_BUFFER, frame.indirect_buffer);
    glBufferData(
        GL_DRAW_INDIRECT_BUFFER, static_cast<GLsizeiptr>(command_bytes), nullptr, GL_STREAM_DRAW);
    if (!frame.origin_buffer)
        glGenBuffers(1, &frame.origin_buffer);
    glBindBuffer(GL_ARRAY_BUFFER, frame.origin_buffer);
    glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(origin_bytes), nullptr, GL_STREAM_DRAW);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0);

    if (grow) {
        const std::size_t slot = static_cast<std::size_t>(&frame - frames.data());
        const std::string base = "terrain.mdi." + std::to_string(slot);
        Gl::label_gl_object(GL_BUFFER, frame.indirect_buffer, base + ".indirect");
        Gl::label_gl_object(GL_BUFFER, frame.origin_buffer, base + ".origins");
    }
    frame.command_capacity = new_capacity;
}

void SubmitDiagnosticTerrainBucket(GBufferDiagnosticCapture*& capture,
                                   std::span<const DiagnosticTerrainDraw> draws,
                                   std::size_t first,
                                   std::size_t command_stride,
                                   bool ladder,
                                   TerrainPool& pool,
                                   u32 bucket,
                                   TerrainIdentityWriter write_identity) {
    if (command_stride != sizeof(TerrainStream::Command) || bucket >= pool.block_count() ||
        first > TerrainStreamRing::kMaxCommands ||
        draws.size() > TerrainStreamRing::kMaxCommands - first || (capture && !write_identity))
        throw std::invalid_argument("Invalid diagnostic bucket");
    const std::size_t count = draws.size();
    std::size_t mdi_first = first;
    // One retirement per bucket covers its individual and batched draws, and
    // still covers consumed draws if an identity write throws.
    struct BucketRetirement {
        TerrainPool& pool;
        u32 bucket;
        bool submitted = false;
        ~BucketRetirement() {
            if (submitted) {
                pool.mark_submitted(bucket);
            }
        }
    } retirement{pool, bucket};
    if (capture) {
        // Submit each original indirect command once, preserving its index,
        // base vertex and base instance, in the same pool-bucket order.
        for (std::size_t draw = first; draw < first + count; ++draw, mdi_first = draw) {
            const auto& resident = draws[draw - first];
            write_identity(capture, resident, ladder);
            if (!capture)
                break;
            Luminumbra::Rendering::AttributedGl::Submit(
                glDrawElementsIndirect,
                GLenum{GL_TRIANGLES},
                GLenum{GL_UNSIGNED_INT},
                reinterpret_cast<const void*>(draw * command_stride));
            retirement.submitted = true;
        }
    }
    if (mdi_first < first + count) {
        Luminumbra::Rendering::AttributedGl::Submit(
            glMultiDrawElementsIndirect,
            GLenum{GL_TRIANGLES},
            GLenum{GL_UNSIGNED_INT},
            reinterpret_cast<const void*>(mdi_first * command_stride),
            static_cast<GLsizei>(first + count - mdi_first),
            static_cast<GLsizei>(command_stride));
        retirement.submitted = true;
    }
}

void TerrainStream::submit(TerrainPool& pool, const Submission& submission) {
    const auto running = submission.commands.size();
    const auto per_block_count = submission.per_block_count;
    const auto block_count = pool.block_count();
    const auto diagnostic_chunks = submission.diagnostics;
    auto* diagnostic_capture = submission.capture;
    if (running > TerrainStreamRing::kMaxCommands || submission.origins.size() != running ||
        submission.residents.size() != running || per_block_count.size() != block_count ||
        (diagnostic_capture &&
         (!submission.write_identity || diagnostic_chunks.size() != running)) ||
        (!diagnostic_capture && !diagnostic_chunks.empty()))
        throw std::invalid_argument("Invalid terrain submission spans");

    // Validate every slice before advancing the ring, polling a fence or
    // touching GL. Resolve each nonempty block generation exactly once.
    const bool opengl = current_device().capabilities().backend == Backend::Gl;
    std::array<GLuint, TerrainPool::kMaxBlocks> arrays{};
    std::size_t end = 0;
    for (std::size_t b = 0; b < block_count; ++b) {
        const auto count = per_block_count[b];
        if (!count)
            continue;
        if (count > running - end)
            throw std::invalid_argument("Terrain bucket exceeds command range");
        const auto& block = pool.m_blocks[b];
        const auto* mapping = pool.m_storage->mappings.find(block.geometry);
        if (opengl ? !mapping : !pool.m_storage->resident(block.geometry))
            throw std::invalid_argument("Missing terrain bucket");
        arrays[b] = mapping ? mapping->vao : 0;
        const auto first = end;
        end += count;
        for (auto i = first; i < end; ++i) {
            const auto& resident = submission.residents[i];
            const auto& cmd = submission.commands[i];
            if (resident.geometry != block.geometry ||
                !pool.valid_allocation(resident.index, cmd.count))
                throw std::invalid_argument("Invalid terrain resident");
            const auto& slice = pool.m_allocations[resident.index];
            if (slice.block_index != b || slice.geometry_generation != resident.generation ||
                cmd.firstIndex != slice.index_offset || cmd.baseVertex != slice.vertex_offset ||
                cmd.instanceCount != 1 || cmd.baseInstance != i ||
                (diagnostic_capture &&
                 diagnostic_chunks[i].geometry_generation != resident.generation))
                throw std::invalid_argument("Stale or mismatched terrain command");
        }
    }
    if (end != running)
        throw std::invalid_argument("Incomplete terrain buckets");
    auto* cull = m_occlusion.get();
    if (cull && (submission.replay || submission.frozen || diagnostic_capture)) {
        cull->reset();
        cull = nullptr;
    }
    if (!running)
        return;
    if (!opengl) {
        if (cull && cull->submit_visible(pool, submission, {}, 0))
            return;
        const auto buckets = terrain_buckets(pool, submission);
        if (!current_device().graphics().draw_terrain(
                {.buckets = std::span(buckets).first(block_count),
                 .origins = submission.origins,
                 .diagnostics = submission.diagnostics,
                 .capture = submission.capture,
                 .write_identity = submission.write_identity,
                 .ladder = submission.ladder}))
            throw std::runtime_error("The graphics device refused the terrain");
        if (cull)
            cull->seed();
        return;
    }

    auto& frame = m_storage->frames[m_ring.cursor()];
    if (submission.frozen && (frame.command_capacity < running || frame.indirect_buffer == 0 ||
                              frame.origin_buffer == 0))
        throw std::logic_error("Replay cannot allocate submission buffers");
    {
        // Native captures attribute CPU driver work in uploads separately from draws.
        const bool marker = glPushDebugGroup && glPopDebugGroup && !submission.frozen;
        if (marker)
            glPushDebugGroup(GL_DEBUG_SOURCE_APPLICATION, 0u, -1, "Terrain upload");
        ReplayRollback end_upload_marker([marker]() noexcept {
            if (marker)
                glPopDebugGroup();
        });
        bool completed = false;
        if (frame.completion) {
            // Exactly one poll, zero timeout/flags: never block the render thread.
            const GLenum status = glClientWaitSync(frame.completion, 0, 0);
            completed = status == GL_ALREADY_SIGNALED || status == GL_CONDITION_SATISFIED;
            glDeleteSync(frame.completion);
            frame.completion = nullptr;
        }
        // Parity/scale captures suppress timers while redispatching prepared
        // frames. Like debug/far replays, they do not count as production submits.
        const auto allocation = m_ring.acquire(completed, submission.replay || submission.frozen);
        m_storage->ensure_mdi_capacity(frame, running, allocation.orphan);

        glBindBuffer(GL_DRAW_INDIRECT_BUFFER, frame.indirect_buffer);
        glBufferSubData(GL_DRAW_INDIRECT_BUFFER,
                        0,
                        static_cast<GLsizeiptr>(running * sizeof(Command)),
                        submission.commands.data());
        // Same bytes, including baseInstance: each pair has its own offset-zero range.
        glBindBuffer(GL_ARRAY_BUFFER, frame.origin_buffer);
        glBufferSubData(GL_ARRAY_BUFFER,
                        0,
                        static_cast<GLsizeiptr>(running * sizeof(glm::vec4)),
                        submission.origins.data());
        glBindBuffer(GL_ARRAY_BUFFER, 0);
    }
    // Also retire partial submissions if diagnostic identity staging throws.
    // A failed fence leaves null, so the next acquire must orphan this pair.
    ReplayRollback retire_stream(
        [&frame]() noexcept { frame.completion = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0); });

    if (cull && cull->submit_visible(
                    pool, submission, std::span(arrays).first(block_count), frame.origin_buffer)) {
        glBindVertexArray(0);
        glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0);
        return;
    }

    std::size_t first = 0;
    for (std::size_t b = 0; b < block_count; ++b) {
        const std::size_t count = per_block_count[b];
        if (count == 0)
            continue;

        glBindVertexArray(arrays[b]);
        // Bind this frame's origin buffer to the VAO's instanced binding (1).
        // baseInstance is absolute into this buffer, so offset 0 is correct.
        PreserveReplayObject(ReplayObjectKind::VertexArray, arrays[b]);
        glBindVertexBuffer(1, frame.origin_buffer, 0, sizeof(glm::vec4));
        glBindBuffer(GL_DRAW_INDIRECT_BUFFER, frame.indirect_buffer);
        if (!diagnostic_chunks.empty()) {
            SubmitDiagnosticTerrainBucket(diagnostic_capture,
                                          diagnostic_chunks.subspan(first, count),
                                          first,
                                          sizeof(Command),
                                          submission.ladder,
                                          pool,
                                          static_cast<u32>(b),
                                          submission.write_identity);
        } else {
            Luminumbra::Rendering::AttributedGl::Submit(
                glMultiDrawElementsIndirect,
                GLenum{GL_TRIANGLES},
                GLenum{GL_UNSIGNED_INT},
                reinterpret_cast<const void*>(first * sizeof(Command)),
                static_cast<GLsizei>(count),
                static_cast<GLsizei>(sizeof(Command)));
            pool.mark_submitted(static_cast<u32>(b));
        }
        first += count;
    }

    glBindVertexArray(0);
    glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0);
    if (cull)
        cull->seed();
}

} // namespace Luminumbra::Rendering::Rhi
