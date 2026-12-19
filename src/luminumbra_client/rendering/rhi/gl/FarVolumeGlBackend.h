#pragma once

#include "../../FarVolumeGpuBackend.h"

#include <memory>
#include <thread>

struct GLFWwindow;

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
struct FarVolumeGlPoolConfig {
    std::uint64_t vertex_pool_bytes = kFarVolumeVertexPoolBytes;
    std::uint64_t index_pool_bytes = kFarVolumeIndexPoolBytes;
    std::size_t max_tiles = 4096;
    // Driver workaround: mask the base-instance entry point on implementations
    // where it is unreliable. The per-driver probe treats it as unavailable.
    bool allow_base_instance = true;
};

// Construct on the owner thread with the exact context current, after glad was
// loaded by the client (OpenGL 4.5 minimum). This adapter never loads functions.
// Context, function table and this driver must outlive all its allocations.
class FarVolumeGlDriver final : public FarVolumeGpuDriver {
public:
    explicit FarVolumeGlDriver(const FarVolumeGlPoolConfig& config = {}) noexcept;
    ~FarVolumeGlDriver() noexcept override;
    FarVolumeGlDriver(const FarVolumeGlDriver&) = delete;
    FarVolumeGlDriver& operator=(const FarVolumeGlDriver&) = delete;
    FarVolumeGlDriver(FarVolumeGlDriver&&) = delete;
    FarVolumeGlDriver& operator=(FarVolumeGlDriver&&) = delete;
    bool ValidContext() const noexcept override;
    bool HasError() noexcept override;
    bool AcquirePooledTile(const void* vertices,
                           std::uint64_t vertex_bytes,
                           const void* indices,
                           std::uint64_t index_bytes,
                           FarVolumePoolSlot& slot) noexcept override;
    void ReleasePooledTile(const FarVolumePoolSlot& slot) noexcept override;
    bool DrawOwnedPooledTile(const FarVolumePoolSlot& slot,
                             std::int32_t index_count) noexcept override;
    bool DrawPooledTile(const FarVolumePoolSlot& slot, std::int32_t index_count) noexcept override;
    bool FarDrawRecordsAvailable() const noexcept override;
    bool BeginFarDrawRecords() noexcept override;
    bool AppendFarDrawRecord(const FarVolumePoolSlot& slot,
                             const FarDrawRecordValues& values,
                             std::int32_t index_count,
                             std::uint32_t& record_index) noexcept override;
    bool UploadFarDrawRecords() noexcept override;
    bool BindFarDrawRecordPass() noexcept override;
    bool DrawOwnedFarDrawRecords() noexcept override;
    bool DrawOwnedPooledTileRecord(const FarVolumePoolSlot& slot,
                                   std::int32_t index_count,
                                   std::uint32_t record_index) noexcept override;
    void GetVertexArrayBinding(std::uint32_t& name) noexcept override;
    void GetVertexBufferBinding(std::uint32_t& name) noexcept override;
    void CreateVertexArray(std::uint32_t& name) noexcept override;
    void CreateBuffer(std::uint32_t& name) noexcept override;
    void DeleteVertexArray(std::uint32_t name) noexcept override;
    void DeleteBuffer(std::uint32_t name) noexcept override;
    void BindVertexArray(std::uint32_t name) noexcept override;
    void BindBuffer(FarVolumeBufferKind kind, std::uint32_t name) noexcept override;
    void
    UploadBuffer(FarVolumeBufferKind kind, std::intptr_t bytes, const void* data) noexcept override;
    void GetBufferBytes(FarVolumeBufferKind kind, std::int64_t& bytes) noexcept override;
    void SetAttribute(FarVolumeVertexAttribute attribute,
                      std::int32_t stride,
                      std::size_t offset) noexcept override;
    void EnableAttribute(FarVolumeVertexAttribute attribute) noexcept override;
    bool DrawIndexed(std::int32_t index_count) noexcept override;
    bool SubmissionStateOwned() const noexcept override;
    bool DrawOwnedTile(std::uint32_t vao,
                       std::uint32_t vbo,
                       std::uint32_t ebo,
                       std::int32_t index_count) noexcept override;
    bool BindLiveOwnership(std::span<const FarWorldLiveCell> cells) noexcept override;
    void UnbindLiveOwnership() noexcept override;
    // Owned draw errors are not attributed per tile; the end-of-pass drain
    // counts them for pass diagnostics. Returns the count and resets it to zero.
    std::uint32_t TakeDrainedErrorCount() noexcept override;
    void ReleaseLiveOwnership() noexcept override;

private:
    struct TilePool;
    bool CreatePool() noexcept;
    void CreateFarDrawRecords(TilePool& created) noexcept;
    bool ValidPoolSlot(const FarVolumePoolSlot& slot, std::int32_t index_count) const noexcept;
    const FarVolumeGlPoolConfig pool_config_;
    std::unique_ptr<TilePool> pool_;
    bool pool_failed_ = false;
    struct TileBinding {
        std::int32_t buffer = 0;
        std::int64_t start = 0, size = 0;
    };
    // Exactly two indexed bindings, reserved for vertex and index stores.
    TileBinding saved_tile_bindings_[2]{};
    TileBinding saved_record_binding_{};
    bool record_pass_bound_ = false;
    std::int32_t saved_vao_ = 0, saved_indirect_buffer_ = 0;
    std::uint32_t ownership_buffer_ = 0;
    std::uint32_t drained_errors_ = 0;
    // Set when an owned draw is issued; cleared by each pre-draw error read.
    bool draw_since_error_read_ = false;
    std::int32_t saved_ssbo_ = 0, saved_indexed_ssbo_ = 0;
    std::int64_t saved_ssbo_start_ = 0, saved_ssbo_size_ = 0;
    bool ownership_bound_ = false, saved_clip_enabled_ = false;
    bool saved_depth_enabled_ = false, saved_depth_mask_ = false;
    bool saved_offset_fill_ = false, saved_offset_line_ = false, saved_offset_point_ = false;
    std::int32_t saved_depth_func_ = 0;
    std::int32_t saved_clip_origin_ = 0, saved_clip_mode_ = 0;
    double saved_depth_range_[2]{};
    GLFWwindow* const context_;
    const std::thread::id owner_;
};

} // namespace Luminumbra::Rendering
