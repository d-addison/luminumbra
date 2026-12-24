#pragma once

#include "../../FarVolumeGpuBackend.h"
#include "FullscreenDevice.h"

#include <memory>
#include <thread>
#include <unordered_map>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {

// Keeps and draws the tiles of the distant land on Vulkan, with the rules of the OpenGL
// driver. The device, both on the thread that made this, must outlive it and its tiles.
// Tiles are drawn with the program and target of the terrain pass that is open.
//
// Positions are three 16-bit integers, a vertex format that Vulkan devices need not have.
// They are kept a second time as floats for the vertex input. The shader still reads the
// packed ones as storage.
//
// Draw records carry no identities, so they are refused while a diagnostic capture runs.
class FarVolumeVkDriver final : public FarVolumeGpuDriver {
public:
    FarVolumeVkDriver(DeviceVk& device, FullscreenDevice& draws);
    ~FarVolumeVkDriver() noexcept override;
    FarVolumeVkDriver(const FarVolumeVkDriver&) = delete;
    FarVolumeVkDriver& operator=(const FarVolumeVkDriver&) = delete;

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
    bool BindLiveOwnership(std::span<const FarWorldLiveCell> cells) noexcept override;
    void UnbindLiveOwnership() noexcept override;
    std::uint32_t TakeDrainedErrorCount() noexcept override;
    void ReleaseLiveOwnership() noexcept override;
    bool SubmissionStateOwned() const noexcept override {
        return ownership_bound_;
    }
    bool DrawOwnedTile(std::uint32_t vao,
                       std::uint32_t vbo,
                       std::uint32_t ebo,
                       std::int32_t index_count) noexcept override;
    bool DrawIndexed(std::int32_t index_count) noexcept override;

private:
    using BufferRef = Diligent::RefCntAutoPtr<Diligent::IBuffer>;
    struct Pool;
    struct Buffer {
        BufferRef data, positions;
        std::uint64_t bytes = 0;
    };
    struct VertexArray {
        std::uint32_t vertices = 0, indices = 0;
        std::uint8_t formats = 0, enabled = 0; // A bit for each attribute.
    };

    BufferRef make_buffer(const char* name,
                          std::uint64_t bytes,
                          Diligent::BIND_FLAGS use,
                          const void* data = nullptr);
    void upload(Diligent::IBuffer& buffer,
                std::uint64_t offset,
                std::uint64_t bytes,
                const void* data,
                Diligent::RESOURCE_STATE next);
    // Null until the first tile, and for good if the device has no room for it.
    Pool* pool();
    bool valid_slot(const FarVolumePoolSlot& slot, std::int32_t count) const noexcept;
    FarTiles pool_tiles() const;
    bool draw_slot(const FarVolumePoolSlot& slot, std::int32_t count, bool owned);
    bool
    draw_buffers(const Buffer& vertices, const Buffer& indices, std::int32_t count, bool owned);
    bool submit(FarTiles tiles, bool owned);
    // Runs a step that may throw. An exception counts as an error of the device.
    template<class Work>
    bool guard(const Work& work) noexcept;

    DeviceVk& device_;
    FullscreenDevice& draws_;
    const std::thread::id owner_ = std::this_thread::get_id();
    std::unique_ptr<Pool> pool_;
    bool pool_refused_ = false;
    BufferRef live_cells_, record_indices_;
    std::unordered_map<std::uint32_t, Buffer> buffers_;
    std::unordered_map<std::uint32_t, VertexArray> arrays_;
    std::uint32_t next_name_ = 1, bound_array_ = 0, bound_vertices_ = 0;
    std::uint32_t drained_errors_ = 0;
    bool failed_ = false, ownership_bound_ = false, record_pass_bound_ = false;
    bool draw_since_error_read_ = false;
};
} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
