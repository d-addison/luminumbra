#include "FarVolumeGpuBackend.h"
#include "FarTileVisibility.h"

#include <algorithm>
#include <exception>
#include <limits>
#include <type_traits>
#include <utility>

namespace Luminumbra::Rendering {
namespace {
static_assert(sizeof(FarTileVertex) <= std::numeric_limits<std::int32_t>::max());

class RestoreBindings {
public:
    RestoreBindings(FarVolumeGpuDriver& driver, std::uint32_t vao, std::uint32_t vbo) noexcept
        : driver_(driver)
        , vao_(vao)
        , vbo_(vbo) {}
    ~RestoreBindings() {
        if (active_)
            Restore();
    }
    bool Restore() noexcept {
        active_ = false;
        driver_.BindVertexArray(vao_);
        const bool vao_ok = !driver_.HasError();
        driver_.BindBuffer(FarVolumeBufferKind::Vertex, vbo_);
        const bool vbo_ok = !driver_.HasError();
        return vao_ok && vbo_ok;
    }

private:
    FarVolumeGpuDriver& driver_;
    std::uint32_t vao_, vbo_;
    bool active_ = true;
};
} // namespace

FarSunTile BuildFarSunTile(const FarVolumeRenderMesh& mesh) noexcept {
    const auto tier = World::FarTierAt(mesh.request.key.tier);
    if (!tier || !mesh.terrain_indices || mesh.terrain_indices > mesh.indices.size() ||
        mesh.terrain_indices % 3 != 0)
        return {};
    FarSunTile tile;
    const auto& origin = mesh.origin_meters;
    tile.origin_edge = {static_cast<float>(origin.x),
                        static_cast<float>(origin.y),
                        static_cast<float>(origin.z),
                        static_cast<float>(tier->tile_edge_meters)};
    tile.columns.fill(FarSunTile::kEmpty);
    // A marching-cubes triangle fits one sample interval. Expand ceiling
    // coverage by half a sample for depth reconstruction and half-float rounding.
    constexpr int side = static_cast<int>(FarSunTile::kSide);
    constexpr int step = static_cast<int>(kFarTileHorizontalDivisor) / side;
    constexpr int guard = static_cast<int>(kFarTileHorizontalDivisor) / 256;
    for (std::size_t i = 0; i < mesh.terrain_indices; i += 3) {
        const auto ia = mesh.indices[i], ib = mesh.indices[i + 1], ic = mesh.indices[i + 2];
        if (std::max({ia, ib, ic}) >= mesh.vertices.size())
            return {};
        const auto& a = mesh.vertices[ia].position;
        const auto& b = mesh.vertices[ib].position;
        const auto& c = mesh.vertices[ic].position;
        // Use geometric winding, never smoothed normals. Even a thin ceiling
        // vetoes the entire column, independently of triangle submission order.
        const auto ny =
            std::int64_t{b[2] - a[2]} * (c[0] - a[0]) - std::int64_t{b[0] - a[0]} * (c[2] - a[2]);
        const int padding = ny <= 0 ? guard : 0;
        const auto range = [&](int axis) {
            const int lo = std::min({a[axis], b[axis], c[axis]});
            const int hi = std::max({a[axis], b[axis], c[axis]});
            return std::pair{std::max(0, lo - padding - 1) / step, (hi + padding) / step};
        };
        const auto [x0, x1] = range(0);
        const auto [z0, z1] = range(2);
        if (x1 > side || z1 > side || x1 - x0 > 1 || z1 - z0 > 1)
            return {};
        const std::uint32_t lo = std::min({a[1], b[1], c[1]});
        const std::uint32_t hi = std::max({a[1], b[1], c[1]});
        for (int z = z0; z <= z1 && z < side; ++z) {
            for (int x = x0; x <= x1 && x < side; ++x) {
                auto& cell = tile.columns[static_cast<std::size_t>(z * side + x)];
                if (ny <= 0 || cell == FarSunTile::kFold)
                    cell = FarSunTile::kFold;
                else
                    cell = std::min(cell & 0xffffu, lo) | (std::max(cell >> 16, hi) << 16);
            }
        }
    }
    return tile;
}

bool FarVolumeDrawBatch::Culled(const FarVolumeGlAllocation& allocation,
                                const FarWorldDrawCommand& command) const noexcept {
    return prepare_.visibility && allocation.UsesDriver(driver_) &&
           prepare_.visibility->Culled(command, allocation.bounds());
}

bool CheckFarVolumeGpuSizes(std::uint64_t vertices,
                            std::uint64_t indices,
                            FarVolumeGpuSizes& sizes,
                            std::uint64_t vertex_size) noexcept {
    constexpr auto maximum = std::numeric_limits<std::uint64_t>::max();
    constexpr auto store_max = std::numeric_limits<std::intptr_t>::max();
    constexpr auto count_max = std::numeric_limits<std::int32_t>::max();
    if (!vertex_size || !vertices || !indices || indices % 3 != 0 ||
        vertices > maximum / vertex_size || indices > maximum / sizeof(std::uint32_t))
        return false;
    const auto vertex_bytes = vertices * vertex_size;
    const auto index_bytes = indices * sizeof(std::uint32_t);
    if (index_bytes > maximum - vertex_bytes || vertex_bytes > std::uint64_t(store_max) ||
        index_bytes > std::uint64_t(store_max) || indices > std::uint64_t(count_max))
        return false;
    sizes = {vertex_bytes, index_bytes, vertex_bytes + index_bytes, std::int32_t(indices)};
    return true;
}

FarVolumeGlAllocation::~FarVolumeGlAllocation() noexcept {
    if (!pooled_ && !vao_ && !vbo_ && !ebo_)
        return;
    if (!driver_.ValidContext())
        std::terminate();
    if (pooled_) {
        driver_.ReleasePooledTile(slot_);
        return;
    }
    if (vao_)
        driver_.DeleteVertexArray(vao_);
    if (vbo_)
        driver_.DeleteBuffer(vbo_);
    if (ebo_)
        driver_.DeleteBuffer(ebo_);
}

std::unique_ptr<FarVolumeGpuAllocation> UploadFarVolumeGpu(const FarVolumeRenderMesh& mesh,
                                                           FarVolumeGpuDriver& driver) {
    FarVolumeGpuSizes sizes;
    if (mesh.content != World::FarVolumeContent::Mixed ||
        !CheckFarVolumeGpuSizes(mesh.vertices.size(), mesh.indices.size(), sizes))
        return nullptr;
    for (const auto index : mesh.indices)
        if (index >= mesh.vertices.size())
            return nullptr;
    if (!driver.ValidContext() || driver.HasError())
        return nullptr;
    FarVolumePoolSlot slot;
    if (driver.AcquirePooledTile(mesh.vertices.data(),
                                 sizes.vertex_bytes,
                                 mesh.indices.data(),
                                 sizes.index_bytes,
                                 slot)) {
        // The ranges are CPU-owned. Return both even when the owner context
        // changed during acquisition, before constructing a live allocation.
        if (!driver.ValidContext()) {
            driver.ReleasePooledTile(slot);
            return nullptr;
        }
        try {
            auto pooled = std::unique_ptr<FarVolumeGlAllocation>(
                new FarVolumeGlAllocation(driver, sizes, mesh));
            pooled->slot_ = slot;
            pooled->pooled_ = true;
            return pooled;
        } catch (...) {
            driver.ReleasePooledTile(slot);
            throw;
        }
    }
    if (!driver.ValidContext())
        return nullptr;
    std::uint32_t saved_vao = 0, saved_vbo = 0;
    driver.GetVertexArrayBinding(saved_vao);
    if (driver.HasError())
        return nullptr;
    driver.GetVertexBufferBinding(saved_vbo);
    if (driver.HasError())
        return nullptr;

    auto allocation =
        std::unique_ptr<FarVolumeGlAllocation>(new FarVolumeGlAllocation(driver, sizes, mesh));
    RestoreBindings restore(driver, saved_vao, saved_vbo);
    driver.CreateVertexArray(allocation->vao_);
    if (driver.HasError() || !allocation->vao_)
        return nullptr;
    driver.CreateBuffer(allocation->vbo_);
    if (driver.HasError() || !allocation->vbo_)
        return nullptr;
    driver.CreateBuffer(allocation->ebo_);
    if (driver.HasError() || !allocation->ebo_)
        return nullptr;
    driver.BindVertexArray(allocation->vao_);
    if (driver.HasError())
        return nullptr;
    driver.BindBuffer(FarVolumeBufferKind::Vertex, allocation->vbo_);
    if (driver.HasError())
        return nullptr;
    driver.UploadBuffer(
        FarVolumeBufferKind::Vertex, std::intptr_t(sizes.vertex_bytes), mesh.vertices.data());
    if (driver.HasError())
        return nullptr;
    std::int64_t actual_bytes = 0;
    driver.GetBufferBytes(FarVolumeBufferKind::Vertex, actual_bytes);
    if (driver.HasError() || actual_bytes != std::int64_t(sizes.vertex_bytes))
        return nullptr;
    driver.BindBuffer(FarVolumeBufferKind::Index, allocation->ebo_);
    if (driver.HasError())
        return nullptr;
    driver.UploadBuffer(
        FarVolumeBufferKind::Index, std::intptr_t(sizes.index_bytes), mesh.indices.data());
    if (driver.HasError())
        return nullptr;
    driver.GetBufferBytes(FarVolumeBufferKind::Index, actual_bytes);
    if (driver.HasError() || actual_bytes != std::int64_t(sizes.index_bytes))
        return nullptr;
    constexpr FarVolumeVertexAttribute attributes[] = {FarVolumeVertexAttribute::Position,
                                                       FarVolumeVertexAttribute::Normal,
                                                       FarVolumeVertexAttribute::Material};
    constexpr std::size_t offsets[] = {offsetof(FarTileVertex, position),
                                       offsetof(FarTileVertex, normal),
                                       offsetof(FarTileVertex, material)};
    for (std::size_t i = 0; i < 3; ++i) {
        driver.SetAttribute(attributes[i], std::int32_t(sizeof(FarTileVertex)), offsets[i]);
        if (driver.HasError())
            return nullptr;
        driver.EnableAttribute(attributes[i]);
        if (driver.HasError())
            return nullptr;
    }
    if (!restore.Restore())
        return nullptr;
    return allocation;
}
bool DrawFarVolumeGpu(const FarVolumeGpuAllocation& resource, FarVolumeGpuDriver& driver) noexcept {
    const auto* allocation = dynamic_cast<const FarVolumeGlAllocation*>(&resource);
    if (!allocation || !allocation->UsesDriver(driver) ||
        !(allocation->native_vao() || allocation->pooled()) ||
        (allocation->index_count() <= 0 || !driver.ValidContext()))
        return false;
    if (allocation->pooled()) {
        return driver.SubmissionStateOwned()
                   ? driver.DrawOwnedPooledTile(allocation->pool_slot(), allocation->index_count())
                   : driver.DrawPooledTile(allocation->pool_slot(), allocation->index_count());
    }
    if (driver.SubmissionStateOwned())
        return driver.DrawOwnedTile(allocation->native_vao(),
                                    allocation->native_vbo(),
                                    allocation->native_ebo(),
                                    allocation->index_count());
    if (driver.HasError())
        return false;
    std::uint32_t saved_vao = 0;
    driver.GetVertexArrayBinding(saved_vao);
    if (driver.HasError())
        return false;
    driver.BindVertexArray(allocation->native_vao());
    bool success = !driver.HasError();
    if (success) {
        success = driver.DrawIndexed(allocation->index_count());
        const bool clean = !driver.HasError();
        success = success && clean;
    }
    driver.BindVertexArray(saved_vao);
    const bool restored = !driver.HasError();
    return success && restored;
}

} // namespace Luminumbra::Rendering
