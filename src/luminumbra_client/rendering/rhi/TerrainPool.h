#pragma once

#include "../DrawHistory.h"
#include "../RenderResourceHandles.h"
#include "../TerrainStreamRing.h"
#include "../TerrainSubmit.h"
#include <cstddef>
#include <filesystem>
#include <memory>
#include <span>
#include <utility>
#include <vector>

namespace Luminumbra {
struct VoxelVertex;

namespace Rendering {
class RenderResourceRegistry;
}

namespace Rendering::Rhi {
namespace Gl {
class Resources;
}

// Context-thread owner of the vertex and index stores for terrain buckets.
// Each block has one geometry generation. Its suballocations have independent
// upload generations, including when pressure permits an in-place replacement.
class TerrainPool {
public:
    static constexpr u32 kInvalid = 0xFFFFFFFFu;
    static constexpr std::size_t kMaxStorageBytes = 512u * 1024u * 1024u;
    static constexpr std::size_t kMaxBlocks = 16;
    static constexpr std::size_t kMaxAllocations = 65536;

    struct AllocationHandle {
        GeometryHandle geometry;
        u32 index = kInvalid;
        u64 generation = 0;
    };

    // All offsets, counts and slot sizes are in elements, including firstIndex.
    struct Allocation {
        u32 block_index = 0;
        u32 vertex_offset = 0;
        u32 vertex_count = 0;
        u32 vertex_slot = 0;
        u32 index_offset = 0;
        u32 index_count = 0;
        u32 index_slot = 0;
        u64 geometry_generation = 0;
        bool live = false;
        Vec3 minimum{}, maximum{}; // Local bounds include seams and refined vertices.
    };

    struct Block {
        GeometryHandle geometry;
        u32 vertex_capacity = 0;
        u32 index_capacity = 0;
        u32 vertex_high_water = 0;
        u32 index_high_water = 0;
        // Includes pending and quarantined slices. Only zero permits reset.
        std::size_t allocation_count = 0;
        bool submitted = false;
        std::vector<std::pair<u32, u32>> free_vertex_slices;
        std::vector<std::pair<u32, u32>> free_index_slices;
    };

    TerrainPool();
    ~TerrainPool();
    TerrainPool(const TerrainPool&) = delete;
    TerrainPool& operator=(const TerrainPool&) = delete;

    u32 allocate(const VoxelVertex* vertices,
                 u32 vertex_count,
                 const u32* indices,
                 u32 index_count,
                 const char* label_seed);
    // Stage elsewhere first. Reuse a resident only after the final consumer
    // has completed and both stores fit. Refusal preserves the old upload.
    u32 update(AllocationHandle resident,
               const VoxelVertex* vertices,
               u32 vertex_count,
               const u32* indices,
               u32 index_count,
               const char* label_seed);
    void free(AllocationHandle resident);
    // Call immediately after every consuming draw, including replay and shadows.
    void mark_submitted(u32 block_index);
    void reclaim();
    // World swaps retain storage and retirement caps. Destroy is final teardown.
    void clear();
    void destroy();

    AllocationHandle allocation_handle(u32 index) const;
    // Borrowed until the next pool mutation. Reject stale and foreign handles.
    const Allocation* resolve(AllocationHandle resident) const;
    bool valid_allocation(u32 index, u32 indices) const {
        return index < m_allocations.size() && m_allocations[index].live &&
               m_allocations[index].index_count == indices && indices != 0;
    }
    const Allocation& allocation(u32 index) const {
        return m_allocations.at(index);
    }
    const std::vector<Block>& blocks() const {
        return m_blocks;
    }
    std::size_t block_count() const {
        return m_blocks.size();
    }
    bool empty() const {
        return m_blocks.empty();
    }
    std::size_t live_allocation_count() const {
        return m_live_count;
    }
    std::size_t retired_count() const;
    const std::size_t& storage_bytes() const {
        return m_storage_bytes;
    }
    void resident_capacity(std::size_t& vertices, std::size_t& indices) const;

private:
    friend class TerrainStream;
    friend class Gl::Resources;
    struct Storage;
    struct Reuse;
    std::unique_ptr<Storage> m_storage;
    u32 allocate_with_reclaim(const VoxelVertex* vertices,
                              u32 vertex_count,
                              const u32* indices,
                              u32 index_count,
                              const char* label_seed,
                              std::size_t visits,
                              bool& capacity_refused);
    u32 reuse_completed(u32 handle,
                        const VoxelVertex* vertices,
                        u32 vertex_count,
                        const u32* indices,
                        u32 index_count);
    static bool complete_for_reuse(Reuse& block, bool submitted);
    static void fence_reuse(Reuse& block);
    void reclaim(std::size_t limit);
    u32 acquire_handle();
    void release_handle(u32 handle);
    static bool reserve_in_block(Block& block,
                                 u32 vertex_count,
                                 u32 index_count,
                                 u32& vertex_offset,
                                 u32& vertex_slot,
                                 u32& index_offset,
                                 u32& index_slot);
    u32
    add_block(u32 min_vertices, u32 min_indices, const char* label_seed, bool& capacity_refused);
    void reset_reuse(u32 index);
    void release_block(u32 index);
    void recycle(u32 handle);

    std::size_t m_storage_bytes = 0;
    std::vector<Block> m_blocks;
    std::vector<Allocation> m_allocations;
    std::vector<u32> m_free_handles;
    std::size_t m_live_count = 0;
};

// One stream per pipeline. The pass keeps its framebuffer, shader, viewport,
// depth, clip and cull state. Binding 1 supplies one vec4 origin per command.
// Spans are consumed synchronously in ascending pool block order.
class TerrainStream {
public:
    struct Command {
        static constexpr HistoryClass history_class = HistoryClass::Rigid;

        u32 count;
        u32 instanceCount; // Exactly one resident per command.
        u32 firstIndex;    // Index elements from the start of the block.
        u32 baseVertex;
        u32 baseInstance; // Absolute origin index across all buckets.
    };
    struct Submission {
        static constexpr HistoryClass history_class = HistoryClass::Rigid;

        std::span<const Command> commands;
        std::span<const Vec4> origins;
        std::span<const TerrainPool::AllocationHandle> residents;
        std::span<const std::size_t> per_block_count;
        bool replay = false; // Exclude diagnostic work from production counters.
        bool frozen = false; // Paired replay also forbids growth and upload markers.
        std::span<const DiagnosticTerrainDraw> diagnostics{};
        GBufferDiagnosticCapture* capture = nullptr;
        TerrainIdentityWriter write_identity = nullptr;
        bool ladder = false;
    };

    // A camera supplies its jittered projection. Cascades select their own
    // light matrix using the layer actually attached by the shadow encoder.
    struct OcclusionView {
        const RenderResourceRegistry* resources = nullptr;
        TextureHandle depth{};
        u32 width = 0, height = 0;
        u64 frame = 0, resize = 0;
        Vec3 eye{}, forward{};
        Mat4 projection{1.f}, view{1.f};
        std::span<const Mat4> cascades{};
    };

    class Occlusion {
    public:
        virtual ~Occlusion() = default;
        virtual bool available() const = 0;
        virtual void begin(const OcclusionView& view) = 0;
        virtual void reset() = 0;
        virtual bool submit_visible(TerrainPool& pool,
                                    const Submission& submission,
                                    std::span<const u32> arrays,
                                    u32 origins) = 0;
        virtual void seed() = 0;
        virtual void bind_far() = 0;
        virtual void release_far() = 0;
        virtual bool begin_primitives() = 0;
        virtual void end_primitives() = 0; // Only after a begin that returned true.
    };
    bool prewarm_occlusion(const std::filesystem::path& root, bool enabled = true);
    // From a device that brings its own. The device must outlive the stream.
    void adopt_occlusion(std::unique_ptr<Occlusion> occlusion) {
        m_occlusion = std::move(occlusion);
    }
    void begin_occlusion(const OcclusionView& view);
    void reset_occlusion();
    // Optional, nonblocking primitive queries include the unculled baseline.
    class PrimitiveScope {
    public:
        explicit PrimitiveScope(TerrainStream& stream);
        ~PrimitiveScope();
        PrimitiveScope(const PrimitiveScope&) = delete;
        PrimitiveScope& operator=(const PrimitiveScope&) = delete;

    private:
        Occlusion* m_counting;
    };

    // Only the synchronous ladder submission may borrow the camera pyramid.
    class FarScope {
    public:
        explicit FarScope(TerrainStream& stream);
        ~FarScope();
        FarScope(const FarScope&) = delete;
        FarScope& operator=(const FarScope&) = delete;

    private:
        Occlusion* m_lent;
    };

    // The culler's history belongs to the camera and the sun. Any other view submits
    // through this scope, which draws every command and leaves that history alone.
    class WithoutOcclusion {
    public:
        explicit WithoutOcclusion(TerrainStream& stream)
            : m_stream(stream)
            , m_held(std::move(stream.m_occlusion)) {}
        ~WithoutOcclusion() {
            m_stream.m_occlusion = std::move(m_held);
        }
        WithoutOcclusion(const WithoutOcclusion&) = delete;
        WithoutOcclusion& operator=(const WithoutOcclusion&) = delete;

    private:
        TerrainStream& m_stream;
        std::unique_ptr<Occlusion> m_held;
    };

    TerrainStream();
    ~TerrainStream();
    TerrainStream(const TerrainStream&) = delete;
    TerrainStream& operator=(const TerrainStream&) = delete;
    void submit(TerrainPool& pool, const Submission& submission);
    void destroy_mdi_buffers();
    std::size_t buffer_count() const;

    void begin_frame() {
        m_ring.begin_frame();
    }
    std::size_t cursor() const {
        return m_ring.cursor();
    }
    void restore_cursor(std::size_t cursor) {
        m_ring.restore_cursor(cursor);
    }
    const TerrainStreamRing::Diagnostics& diagnostics() const {
        return m_ring.diagnostics();
    }

private:
    struct Storage;
    std::unique_ptr<Storage> m_storage;
    TerrainStreamRing m_ring;
    std::unique_ptr<Occlusion> m_occlusion;
};

// Capture-only submission of one pool bucket, including its unattributed tail.
// The caller binds the bucket VAO, origin buffer and original indirect buffer.
// draws is in command order, bounded by 65,536 records; first is its buffer index.
// A refusal clears the current identity and disables attribution in later buckets.
void SubmitDiagnosticTerrainBucket(GBufferDiagnosticCapture*& capture,
                                   std::span<const DiagnosticTerrainDraw> draws,
                                   std::size_t first,
                                   std::size_t command_stride,
                                   bool ladder,
                                   TerrainPool& pool,
                                   u32 bucket,
                                   TerrainIdentityWriter write_identity);

// The chunks of one submission that lie in the same block of the pool.
struct TerrainBucket {
    GeometryHandle geometry;
    std::span<const TerrainStream::Command> commands;
};
// Draws with the program, images and target that the current pass chose for its terrain.
// OpenGL submits from the stream itself and does not use this.
struct TerrainDraw {
    static constexpr HistoryClass history_class = HistoryClass::Rigid;

    std::span<const TerrainBucket> buckets;
    std::span<const Vec4> origins;
    // Under a diagnostic capture each chunk is drawn alone, after its identity is written.
    // The writer clears the capture when it can no longer be used.
    std::span<const DiagnosticTerrainDraw> diagnostics{};
    GBufferDiagnosticCapture* capture = nullptr;
    TerrainIdentityWriter write_identity = nullptr;
    bool ladder = false;
};

} // namespace Rendering::Rhi
} // namespace Luminumbra
