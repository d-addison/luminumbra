#pragma once

#include "FarVolumeGpuBackend.h"

#include <thread>

struct GLFWwindow;

namespace Luminumbra::Rendering {

// Construct on the owner thread with the exact context current, after glad was
// loaded by the client (OpenGL 4.5 minimum). This adapter never loads functions.
// Context, function table and this driver must outlive all its allocations.
class FarVolumeGlDriver final : public FarVolumeGpuDriver {
public:
    FarVolumeGlDriver() noexcept;
    ~FarVolumeGlDriver() noexcept override;
    FarVolumeGlDriver(const FarVolumeGlDriver&) = delete;
    FarVolumeGlDriver& operator=(const FarVolumeGlDriver&) = delete;
    FarVolumeGlDriver(FarVolumeGlDriver&&) = delete;
    FarVolumeGlDriver& operator=(FarVolumeGlDriver&&) = delete;
    bool ValidContext() const noexcept override;
    bool HasError() noexcept override;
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
    void ReleaseLiveOwnership() noexcept override;

private:
    struct TileBinding {
        std::int32_t buffer = 0;
        std::int64_t start = 0, size = 0;
    };
    // Exactly two indexed bindings, reserved for vertex and index stores.
    TileBinding saved_tile_bindings_[2]{};
    std::int32_t saved_vao_ = 0;
    std::uint32_t ownership_buffer_ = 0;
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
