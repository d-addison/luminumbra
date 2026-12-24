#pragma once

#include "FarVolumeUpload.h"
#include "FarWorldOwnership.h"
#include "FarWorldSelection.h"
#include "FarWorldTerrainCoverage.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace Luminumbra::Rendering {

// One fixed uncharged geometry store in addition to per-tile fallbacks.
// Repartition the same 96 MiB store toward indices. The surface traversal
// uses roughly 1.6 index bytes per vertex byte. Logical tier charges are unchanged.
inline constexpr std::uint64_t kFarVolumeVertexPoolBytes = 40 * 1024 * 1024;
inline constexpr std::uint64_t kFarVolumeIndexPoolBytes = 56 * 1024 * 1024;
static_assert(kFarVolumeVertexPoolBytes + kFarVolumeIndexPoolBytes == 96 * 1024 * 1024);
// All vertex shaders linked with g_buffer.frag use attributes 0..7 (the
// instanced matrix occupies 3..6). SSBOs use 0 (joints), 5/6 (geometry), 7 (live).
// Sampler binding 4 is a separate namespace from SSBO binding 4.
inline constexpr std::uint32_t kFarDrawRecordAttribute = 8;
inline constexpr std::uint32_t kFarDrawRecordBinding = 4;

enum class FarVolumeBufferKind {
    Vertex,
    Index
};
enum class FarVolumeVertexAttribute {
    Position = 0,
    Normal = 1,
    Material = 2
};

struct FarVolumePoolSlot {
    std::uint64_t vertex_offset = 0, vertex_bytes = 0, index_offset = 0, index_bytes = 0;
    std::int32_t base_vertex = 0;
    bool valid() const noexcept {
        return vertex_bytes > 0 && index_bytes > 0;
    }
};

// Per-tile and tier values uploaded by FarWorldPassUniforms::Prepare.
// Pass mode/live-cell count stay pass uniforms. Tier values use the same
// tile edge, outer radius, table-derived finer radius and ray bias as Prepare.
struct FarDrawRecordValues {
    std::array<float, 3> relative_origin{}, world_origin{};
    std::array<std::int32_t, 3> origin_chunk{};
    std::array<float, 3> origin_remainder{};
    std::array<std::array<float, 2>, 4> child_local_y_spans{};
    std::int32_t arrival_eligible = 0;
    std::array<float, 4> tier_values{};
    std::optional<FarVolumeRenderBounds> bounds{};
};

inline FarDrawRecordValues MakeFarDrawRecordValues(const FarWorldDrawCommand& command) noexcept {
    return {.relative_origin = command.relative_origin,
            .world_origin = command.world_origin,
            .origin_chunk = command.origin_chunk,
            .origin_remainder = command.origin_remainder,
            .child_local_y_spans = command.child_local_y_spans,
            .arrival_eligible = command.arrival_eligible ? 1 : 0,
            .tier_values = {command.tile_edge_meters,
                            static_cast<float>(command.horizontal_outer_clip_meters),
                            FarWorldFinerOuterRadius(command.tile_edge_meters),
                            static_cast<float>(command.view_ray_bias_meters)}};
}

// std430: 32-bit scalars align to 4, vec3/ivec3 to 16 (size 12),
// vec2 to 8 (size/array stride 8). A scalar can fill a vec3's fourth word.
// vec4 aligns to 16 (size 16). The struct aligns to 16 with array stride 112.
// Mirror these offsets in GLSL; the explicit reserved word is always zero.
struct alignas(16) FarDrawRecord {
    std::array<float, 3> relative_origin{};
    std::int32_t arrival_eligible = 0;
    std::array<float, 3> world_origin{};
    std::uint32_t vertex_word_base = 0;
    std::array<std::int32_t, 3> origin_chunk{};
    std::uint32_t index_base = 0;
    std::array<float, 3> origin_remainder{};
    std::uint32_t reserved = 0;
    std::array<std::array<float, 2>, 4> child_local_y_spans{};
    std::array<float, 4> tier_values{}; // Tile edge, outer radius, finer radius, ray bias.
};
static_assert(alignof(FarDrawRecord) == 16);
static_assert(sizeof(FarDrawRecord) == 112);
static_assert(offsetof(FarDrawRecord, relative_origin) == 0);
static_assert(offsetof(FarDrawRecord, arrival_eligible) == 12);
static_assert(offsetof(FarDrawRecord, world_origin) == 16);
static_assert(offsetof(FarDrawRecord, vertex_word_base) == 28);
static_assert(offsetof(FarDrawRecord, origin_chunk) == 32);
static_assert(offsetof(FarDrawRecord, index_base) == 44);
static_assert(offsetof(FarDrawRecord, origin_remainder) == 48);
static_assert(offsetof(FarDrawRecord, reserved) == 60);
static_assert(offsetof(FarDrawRecord, child_local_y_spans) == 64);
static_assert(offsetof(FarDrawRecord, tier_values) == 96);

// Only the operations used by the uploader. Attribute formats are fixed:
// 0 position = 3 unsigned shorts (unnormalised float input), 1 normal =
// 2 normalised signed bytes, 2 material = 1 unsigned integer; stride 12.
// Driver and exact context outlive every allocation. All methods, including
// allocation access/destruction, belong to the context's owner thread.
class FarVolumeGpuDriver {
public:
    virtual ~FarVolumeGpuDriver() = default;
    virtual bool ValidContext() const noexcept = 0;
    // Reads one error only. An earlier error is consumed and causes refusal;
    // the uploader never drains or silently continues past unknown errors.
    virtual bool HasError() noexcept = 0;
    // Owner thread only. Uploads both stores and returns their slot on success.
    // On false nothing is retained; the uploader uses per-tile objects instead.
    virtual bool AcquirePooledTile(const void* vertices,
                                   std::uint64_t vertex_bytes,
                                   const void* indices,
                                   std::uint64_t index_bytes,
                                   FarVolumePoolSlot& slot) noexcept {
        (void)vertices;
        (void)vertex_bytes;
        (void)indices;
        (void)index_bytes;
        (void)slot;
        return false;
    }
    // Owner thread only. CPU-only rollback is valid even after context loss.
    virtual void ReleasePooledTile(const FarVolumePoolSlot& slot) noexcept {
        (void)slot;
    }
    // Owner thread only; submission owns state until UnbindLiveOwnership.
    virtual bool DrawOwnedPooledTile(const FarVolumePoolSlot& slot,
                                     std::int32_t index_count) noexcept {
        (void)slot;
        (void)index_count;
        return false;
    }
    // Owner thread only; owns error checking and binding save/restore itself.
    virtual bool DrawPooledTile(const FarVolumePoolSlot& slot, std::int32_t index_count) noexcept {
        (void)slot;
        (void)index_count;
        return false;
    }
    // Owner thread/current context only. Optional pooled record submission.
    // Never use the record route while GBufferDiagnosticCapture::Current() is set;
    // the renderer must select the per-tile route to preserve capture identities.
    virtual bool FarDrawRecordsAvailable() const noexcept {
        return false;
    }
    // Begin resets staging; append atomically stages the record and its indirect
    // command, or refuses without changing the staged prefix or output index.
    virtual bool BeginFarDrawRecords() noexcept {
        return false;
    }
    virtual bool AppendFarDrawRecord(const FarVolumePoolSlot& slot,
                                     const FarDrawRecordValues& values,
                                     std::int32_t index_count,
                                     std::uint32_t& record_index) noexcept {
        (void)slot;
        (void)values;
        (void)index_count;
        (void)record_index;
        return false;
    }
    virtual bool DrawOwnedFarDrawRecords() noexcept {
        return false;
    }
    virtual bool UploadFarDrawRecords() noexcept {
        return false;
    }
    // After BindLiveOwnership and upload: bind whole stores once. Ownership
    // unbind restores all bindings, including the record SSBO, once per pass.
    // Submit the record group before per-tile fallbacks change the VAO or 5/6.
    virtual bool BindFarDrawRecordPass() noexcept {
        return false;
    }
    // Single-record oracle; production uses DrawOwnedFarDrawRecords multi-draw.
    // Requires an uploaded record for this slot and an owned record pass.
    // Tile errors belong to the end-of-pass drain.
    virtual bool DrawOwnedPooledTileRecord(const FarVolumePoolSlot& slot,
                                           std::int32_t index_count,
                                           std::uint32_t record_index) noexcept {
        (void)slot;
        (void)index_count;
        (void)record_index;
        return false;
    }
    virtual void GetVertexArrayBinding(std::uint32_t& name) noexcept = 0;
    virtual void GetVertexBufferBinding(std::uint32_t& name) noexcept = 0;
    virtual void CreateVertexArray(std::uint32_t& name) noexcept = 0;
    virtual void CreateBuffer(std::uint32_t& name) noexcept = 0;
    virtual void DeleteVertexArray(std::uint32_t name) noexcept = 0;
    virtual void DeleteBuffer(std::uint32_t name) noexcept = 0;
    virtual void BindVertexArray(std::uint32_t name) noexcept = 0;
    virtual void BindBuffer(FarVolumeBufferKind kind, std::uint32_t name) noexcept = 0;
    virtual void
    UploadBuffer(FarVolumeBufferKind kind, std::intptr_t bytes, const void* data) noexcept = 0;
    virtual void GetBufferBytes(FarVolumeBufferKind kind, std::int64_t& bytes) noexcept = 0;
    virtual void SetAttribute(FarVolumeVertexAttribute attribute,
                              std::int32_t stride,
                              std::size_t offset) noexcept = 0;
    virtual void EnableAttribute(FarVolumeVertexAttribute attribute) noexcept = 0;
    // Fixed indexed GL_TRIANGLES / GL_UNSIGNED_INT, offset zero. Upload-only
    // drivers refuse by default; the renderer never assumes a draw capability.
    // Owner reserves the fixed logical store before entry. Empty-only fake
    // drivers need no GL; nonempty masks require an explicit backend.
    virtual bool BindLiveOwnership(std::span<const FarWorldLiveCell> cells) noexcept {
        return cells.empty();
    }
    virtual void UnbindLiveOwnership() noexcept {}
    // Consume pass errors after unbinding. Drivers without deferred error reporting return zero;
    // a nonzero count invalidates the whole pass.
    virtual std::uint32_t TakeDrainedErrorCount() noexcept {
        return 0;
    }
    virtual void ReleaseLiveOwnership() noexcept {}
    // True only while a submission snapshot owns the draw state; tiles may then
    // skip all state and error queries until UnbindLiveOwnership.
    virtual bool SubmissionStateOwned() const noexcept {
        return false;
    }
    virtual bool DrawOwnedTile(std::uint32_t vao,
                               std::uint32_t vbo,
                               std::uint32_t ebo,
                               std::int32_t index_count) noexcept {
        (void)vao;
        (void)vbo;
        (void)ebo;
        (void)index_count;
        return false;
    }
    virtual bool DrawIndexed(std::int32_t index_count) noexcept {
        (void)index_count;
        return false;
    }
};

struct FarVolumeGpuSizes {
    std::uint64_t vertex_bytes = 0, index_bytes = 0, total_bytes = 0;
    std::int32_t index_count = 0;
};

// Pure count validation, also usable without constructing giant vectors.
bool CheckFarVolumeGpuSizes(std::uint64_t vertex_count,
                            std::uint64_t index_count,
                            FarVolumeGpuSizes& sizes,
                            std::uint64_t vertex_size = sizeof(FarTileVertex)) noexcept;

FarSunTile BuildFarSunTile(const FarVolumeRenderMesh& mesh) noexcept;

// A pool slot or one VAO, VBO and EBO, owned even on partial creation.
// bytes() reports logical buffer stores, excluding driver overhead/physical VRAM.
// Pool alignment padding is uncharged: the pool is one fixed, bounded,
// separately sized store. Residency still charges unaligned logical tile bytes.
// Resources MUST be unbound before retirement/replacement by the renderer.
// Destruction on the wrong thread/context terminates so the upstream charge
// cannot be released while GPU objects still exist. No deferred deletion.
class FarVolumeGlAllocation final : public FarVolumeGpuAllocation {
public:
    ~FarVolumeGlAllocation() noexcept override;
    FarVolumeGlAllocation(const FarVolumeGlAllocation&) = delete;
    FarVolumeGlAllocation& operator=(const FarVolumeGlAllocation&) = delete;
    FarVolumeGlAllocation(FarVolumeGlAllocation&&) = delete;
    FarVolumeGlAllocation& operator=(FarVolumeGlAllocation&&) = delete;
    std::uint64_t bytes() const noexcept override {
        return sizes_.total_bytes;
    }
    bool UsesDriver(const FarVolumeGpuDriver& driver) const noexcept {
        return &driver_ == &driver;
    }
    std::uint32_t native_vao() const noexcept {
        return vao_;
    }
    std::uint32_t native_vbo() const noexcept {
        return vbo_;
    }
    std::uint32_t native_ebo() const noexcept {
        return ebo_;
    }
    std::int32_t index_count() const noexcept {
        return sizes_.index_count;
    }
    const auto& bounds() const noexcept {
        return bounds_;
    }
    const std::shared_ptr<const FarSunTile>& sun_tile() const noexcept {
        return sun_tile_;
    }
    bool pooled() const noexcept {
        return pooled_;
    }
    const FarVolumePoolSlot& pool_slot() const noexcept {
        return slot_;
    }

private:
    friend std::unique_ptr<FarVolumeGpuAllocation> UploadFarVolumeGpu(const FarVolumeRenderMesh&,
                                                                      FarVolumeGpuDriver&);
    FarVolumeGlAllocation(FarVolumeGpuDriver& driver,
                          FarVolumeGpuSizes sizes,
                          const FarVolumeRenderMesh& mesh)
        : driver_(driver)
        , sizes_(sizes)
        , bounds_(mesh.bounds)
        , sun_tile_(mesh.terrain_indices ? std::make_shared<const FarSunTile>(BuildFarSunTile(mesh))
                                         : nullptr) {}

    FarVolumeGpuDriver& driver_;
    FarVolumeGpuSizes sizes_;
    std::optional<FarVolumeRenderBounds> bounds_;
    std::shared_ptr<const FarSunTile> sun_tile_;
    FarVolumePoolSlot slot_;
    bool pooled_ = false;
    std::uint32_t vao_ = 0, vbo_ = 0, ebo_ = 0;
};

// Call only after UploadFarVolume's exact-byte admission. No extra reservation,
// staging stores or residency charge. Invalid geometry makes no driver calls.
// Saves/restores VAO and ARRAY_BUFFER (the saved VAO owns its EBO binding).
// Restoration is checked before success; guarantees require a functioning
// context. Allocation failure may throw before any object creation.
std::unique_ptr<FarVolumeGpuAllocation> UploadFarVolumeGpu(const FarVolumeRenderMesh& mesh,
                                                           FarVolumeGpuDriver& driver);

// Checked backend-specific adapter: rejects foreign allocation implementations
// and allocations from another driver/context. Legacy draws restore the VAO;
// owned submissions restore it once in the driver's UnbindLiveOwnership.
bool DrawFarVolumeGpu(const FarVolumeGpuAllocation& allocation,
                      FarVolumeGpuDriver& driver) noexcept;

// Synchronous, ordered submission for both residency owners. A mixed pass
// flushes its pooled prefix before the first immediate draw. Once the VAO and
// tile-local SSBO ranges change, the remainder must use immediate draws too.
// Counts are provisional until Finish and the owner's pass error drain succeed.
class FarVolumeDrawBatch {
public:
    FarVolumeDrawBatch(FarVolumeGpuDriver& driver, const FarWorldPrepareDraw& prepare) noexcept
        : driver_(driver)
        , prepare_(prepare)
        , staging_(prepare.allow_records && driver.SubmissionStateOwned() &&
                   driver.BeginFarDrawRecords()) {}

    bool Culled(const FarVolumeGlAllocation& allocation,
                const FarWorldDrawCommand& command) const noexcept;

    bool Prepare(const FarVolumeGlAllocation& allocation, FarWorldDrawCommand& command) {
        if (failed_ || !allocation.UsesDriver(driver_))
            return false;
        if (staging_ && allocation.pooled() && count_ < kFarDrawRecordCapacity) {
            command.use_draw_record = true;
            if (!prepare_(command))
                return false;
            std::uint32_t index = 0;
            auto values = MakeFarDrawRecordValues(command);
            values.bounds = allocation.bounds();
            if (!driver_.AppendFarDrawRecord(
                    allocation.pool_slot(), values, command.index_count, index))
                return false;
            ++count_;
            return true;
        }
        return Finish() && prepare_(command);
    }

    bool Finish() noexcept {
        if (staging_ && count_ != 0) {
            failed_ = !driver_.UploadFarDrawRecords() || !driver_.BindFarDrawRecordPass() ||
                      !driver_.DrawOwnedFarDrawRecords();
        }
        staging_ = false;
        return !failed_;
    }

private:
    FarVolumeGpuDriver& driver_;
    const FarWorldPrepareDraw& prepare_;
    bool staging_, failed_ = false;
    std::size_t count_ = 0;
};

} // namespace Luminumbra::Rendering
