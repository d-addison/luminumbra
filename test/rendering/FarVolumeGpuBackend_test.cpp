#include "luminumbra_client/rendering/FarVolumeGpuBackend.h"
#include "luminumbra_client/rendering/FarVolumeTilePool.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <gtest/gtest.h>
#include <limits>
#include <thread>
#include <type_traits>
#include <utility>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::Rendering;

enum class Call {
    SnapshotVao,
    SnapshotVbo,
    CreateVao,
    CreateBuffer,
    BindVao,
    BindVertex,
    BindIndex,
    UploadVertex,
    UploadIndex,
    QueryVertex,
    QueryIndex,
    Attribute,
    Draw,
    Enable
};

// Fixed storage keeps every driver operation noexcept without allocations.
// EBO binding belongs to each VAO; attribute pointers capture ARRAY_BUFFER.
struct FakeDriver : FarVolumeGpuDriver {
    struct Attribute {
        std::uint32_t vbo = 0;
        std::int32_t stride = 0;
        std::size_t offset = 0;
        int components = 0;
        bool integer = false, enabled = false;
    };
    struct Vao {
        bool live = false;
        std::uint32_t ebo = 0;
        std::array<Attribute, 3> attributes{};
    };
    struct Buffer {
        bool live = false;
        std::int64_t bytes = 0;
        std::array<unsigned char, 1024> data{};
    };
    std::array<Vao, 64> vaos{};
    std::array<Buffer, 64> buffers{};
    std::array<unsigned, 64> vao_deletes{}, buffer_deletes{};
    std::array<bool, 64> acquired_vaos{}, acquired_buffers{};
    std::array<Call, 64> calls{};
    std::uint32_t vao = 1, vbo = 2, next_name = 8;
    const std::thread::id owner = std::this_thread::get_id();
    const int context = 1;
    int current_context = 1;
    bool loaded = true, error = false, bad_call = false, delete_error = false;
    bool fail_draw = false;
    mutable unsigned validity_calls = 0;
    unsigned operation_count = 0, error_reads = 0;
    unsigned fail_at = 0, zero_at = 0, wrong_size_at = 0;
    std::int64_t wrong_size = -1;

    FakeDriver() {
        vaos[1].live = true;
        vaos[1].ebo = 3;
        vaos[1].attributes[0] = {4, 28, 0, 3, false, true};
        buffers[2].live = buffers[3].live = buffers[4].live = true;
        buffers[2].bytes = 17;
        buffers[3].bytes = 19;
    }
    ~FakeDriver() override {
        ExpectBalanced();
    }
    void ExpectBalanced() const {
        EXPECT_FALSE(bad_call);
        for (std::size_t i = 8; i < vaos.size(); ++i) {
            EXPECT_FALSE(vaos[i].live) << i;
            EXPECT_FALSE(buffers[i].live) << i;
            EXPECT_EQ(vao_deletes[i], acquired_vaos[i] ? 1u : 0u) << i;
            EXPECT_EQ(buffer_deletes[i], acquired_buffers[i] ? 1u : 0u) << i;
        }
        EXPECT_EQ(vao_deletes[1], 0u);
        EXPECT_EQ(buffer_deletes[2], 0u);
        EXPECT_EQ(buffer_deletes[3], 0u);
        EXPECT_EQ(buffer_deletes[4], 0u);
    }
    void ExpectOldBindings() const {
        EXPECT_EQ(vao, 1u);
        EXPECT_EQ(vbo, 2u);
        EXPECT_TRUE(vaos[1].live);
        EXPECT_EQ(vaos[1].ebo, 3u);
        EXPECT_EQ(vaos[1].attributes[0].vbo, 4u);
        EXPECT_EQ(buffers[2].bytes, 17);
        EXPECT_EQ(buffers[3].bytes, 19);
    }
    void Step(Call call) noexcept {
        if (operation_count >= calls.size()) {
            bad_call = true;
            return;
        }
        calls[operation_count++] = call;
        if (operation_count == fail_at)
            error = true;
    }
    bool ValidContext() const noexcept override {
        ++validity_calls;
        return loaded && current_context == context && owner == std::this_thread::get_id();
    }
    bool HasError() noexcept override {
        ++error_reads;
        const bool previous = error;
        error = false;
        return previous;
    }
    void GetVertexArrayBinding(std::uint32_t& name) noexcept override {
        Step(Call::SnapshotVao);
        name = vao;
    }
    void GetVertexBufferBinding(std::uint32_t& name) noexcept override {
        Step(Call::SnapshotVbo);
        name = vbo;
    }
    void CreateVertexArray(std::uint32_t& name) noexcept override {
        Step(Call::CreateVao);
        if (operation_count == zero_at) {
            name = 0;
            return;
        }
        name = next_name++;
        vaos[name].live = acquired_vaos[name] = true;
    }
    void CreateBuffer(std::uint32_t& name) noexcept override {
        Step(Call::CreateBuffer);
        if (operation_count == zero_at) {
            name = 0;
            return;
        }
        name = next_name++;
        buffers[name].live = acquired_buffers[name] = true;
    }
    void DeleteVertexArray(std::uint32_t name) noexcept override {
        if (!name || !vaos[name].live)
            bad_call = true;
        ++vao_deletes[name];
        vaos[name].live = false;
        if (vao == name)
            vao = 0;
        if (delete_error)
            error = true;
    }
    void DeleteBuffer(std::uint32_t name) noexcept override {
        if (!name || !buffers[name].live)
            bad_call = true;
        ++buffer_deletes[name];
        buffers[name].live = false;
        if (vbo == name)
            vbo = 0;
        for (auto& state : vaos) {
            if (state.ebo == name)
                state.ebo = 0;
            for (auto& attribute : state.attributes)
                if (attribute.vbo == name)
                    attribute.vbo = 0;
        }
        if (delete_error)
            error = true;
    }
    void BindVertexArray(std::uint32_t name) noexcept override {
        Step(Call::BindVao);
        if (name && !vaos[name].live)
            bad_call = true;
        vao = name;
    }
    void BindBuffer(FarVolumeBufferKind kind, std::uint32_t name) noexcept override {
        Step(kind == FarVolumeBufferKind::Vertex ? Call::BindVertex : Call::BindIndex);
        if (name && !buffers[name].live)
            bad_call = true;
        if (kind == FarVolumeBufferKind::Vertex)
            vbo = name;
        else {
            if (!vao)
                bad_call = true;
            vaos[vao].ebo = name;
        }
    }
    std::uint32_t Bound(FarVolumeBufferKind kind) const noexcept {
        return kind == FarVolumeBufferKind::Vertex ? vbo : vaos[vao].ebo;
    }
    void UploadBuffer(FarVolumeBufferKind kind,
                      std::intptr_t bytes,
                      const void* data) noexcept override {
        Step(kind == FarVolumeBufferKind::Vertex ? Call::UploadVertex : Call::UploadIndex);
        auto& buffer = buffers[Bound(kind)];
        if (!buffer.live || bytes < 0 || std::size_t(bytes) > buffer.data.size()) {
            bad_call = true;
            return;
        }
        buffer.bytes = bytes;
        std::memcpy(buffer.data.data(), data, std::size_t(bytes));
    }
    void GetBufferBytes(FarVolumeBufferKind kind, std::int64_t& bytes) noexcept override {
        Step(kind == FarVolumeBufferKind::Vertex ? Call::QueryVertex : Call::QueryIndex);
        const auto& buffer = buffers[Bound(kind)];
        if (!buffer.live)
            bad_call = true;
        bytes = operation_count == wrong_size_at ? wrong_size : buffer.bytes;
    }
    void SetAttribute(FarVolumeVertexAttribute attribute,
                      std::int32_t stride,
                      std::size_t offset) noexcept override {
        Step(Call::Attribute);
        if (!vao || !vbo || !buffers[vbo].live)
            bad_call = true;
        const bool integer = attribute == FarVolumeVertexAttribute::Material;
        vaos[vao].attributes[std::size_t(attribute)] = {
            vbo,
            stride,
            offset,
            integer ? 1 : (attribute == FarVolumeVertexAttribute::Normal ? 2 : 3),
            integer,
            false};
    }
    bool DrawIndexed(std::int32_t count) noexcept override {
        Step(Call::Draw);
        if (count <= 0 || !vao || !vaos[vao].live)
            bad_call = true;
        return !fail_draw;
    }
    void EnableAttribute(FarVolumeVertexAttribute attribute) noexcept override {
        Step(Call::Enable);
        if (!vao)
            bad_call = true;
        vaos[vao].attributes[std::size_t(attribute)].enabled = true;
    }
};

struct OwnedDriver final : FakeDriver {
    unsigned owned_draws = 0;
    std::array<std::uint32_t, 3> submitted_buffers{};
    std::int32_t submitted_count = 0;
    bool owned_result = true;

    bool SubmissionStateOwned() const noexcept override {
        return true;
    }
    bool DrawOwnedTile(std::uint32_t tile_vao,
                       std::uint32_t tile_vbo,
                       std::uint32_t tile_ebo,
                       std::int32_t index_count) noexcept override {
        ++owned_draws;
        submitted_buffers = {tile_vao, tile_vbo, tile_ebo};
        submitted_count = index_count;
        return owned_result;
    }
};

struct PooledDriver : FakeDriver {
    FarTilePoolAllocator geometry;
    unsigned acquired = 0, released = 0, owned_draws = 0, legacy_draws = 0, object_draws = 0;
    bool owned = true, enabled = true, draw_result = true, detach_after_acquire = false;
    FarVolumePoolSlot submitted;
    std::int32_t submitted_count = 0;
    explicit PooledDriver(std::uint64_t vertex_capacity = 768 * 8,
                          std::uint64_t index_capacity = 256 * 8)
        : geometry(vertex_capacity, index_capacity, 256, 8) {}
    bool AcquirePooledTile(const void*,
                           std::uint64_t vertex_bytes,
                           const void*,
                           std::uint64_t index_bytes,
                           FarVolumePoolSlot& slot) noexcept override {
        if (!enabled || !geometry.Allocate(vertex_bytes, index_bytes, slot))
            return false;
        ++acquired;
        if (detach_after_acquire)
            current_context = 0;
        return true;
    }
    void ReleasePooledTile(const FarVolumePoolSlot& slot) noexcept override {
        if (geometry.Release(slot))
            ++released;
    }
    bool SubmissionStateOwned() const noexcept override {
        return owned;
    }
    bool DrawOwnedPooledTile(const FarVolumePoolSlot& slot, std::int32_t count) noexcept override {
        ++owned_draws;
        submitted = slot;
        submitted_count = count;
        return draw_result;
    }
    bool DrawPooledTile(const FarVolumePoolSlot& slot, std::int32_t count) noexcept override {
        ++legacy_draws;
        submitted = slot;
        submitted_count = count;
        return draw_result;
    }
    bool
    DrawOwnedTile(std::uint32_t, std::uint32_t, std::uint32_t, std::int32_t) noexcept override {
        ++object_draws;
        return false;
    }
};

FarVolumeRenderMesh Mesh() {
    FarVolumeRenderMesh mesh;
    mesh.content = World::FarVolumeContent::Mixed;
    mesh.vertices = {{{0, 0, 0}, {0, 0}, 7},
                     {{1, 0, 0}, {0, 0}, 11},
                     {{1, 0, 1}, {0, 0}, 13},
                     {{0, 0, 1}, {0, 0}, 17}};
    mesh.indices = {0, 1, 2, 0, 2, 3};
    // Spare CPU capacity must not be counted or uploaded.
    mesh.vertices.reserve(32);
    mesh.indices.reserve(32);
    return mesh;
}

void ExpectSameInput(const FarVolumeRenderMesh& mesh, const FarVolumeRenderMesh& before) {
    EXPECT_EQ(mesh.content, before.content);
    EXPECT_EQ(mesh.indices, before.indices);
    ASSERT_EQ(mesh.vertices.size(), before.vertices.size());
    for (std::size_t i = 0; i < mesh.vertices.size(); ++i) {
        EXPECT_EQ(mesh.vertices[i], before.vertices[i]);
    }
}

static_assert(!std::is_copy_constructible_v<FarVolumeGlAllocation>);
static_assert(!std::is_move_constructible_v<FarVolumeGlAllocation>);
static_assert(!std::is_copy_assignable_v<FarVolumeGlAllocation>);
static_assert(!std::is_move_assignable_v<FarVolumeGlAllocation>);
static_assert(std::is_same_v<decltype(UploadFarVolumeGpu(std::declval<const FarVolumeRenderMesh&>(),
                                                         std::declval<FarVolumeGpuDriver&>())),
                             std::unique_ptr<FarVolumeGpuAllocation>>);
} // namespace

TEST(FarVolumeGpuBackend, ExactStoresLayoutIndicesAndUniqueOwnership) {
    FakeDriver driver;
    const auto mesh = Mesh();
    const auto before = mesh;
    auto resource = UploadFarVolumeGpu(mesh, driver);
    ASSERT_TRUE(resource);
    const auto* allocation = dynamic_cast<const FarVolumeGlAllocation*>(resource.get());
    ASSERT_NE(allocation, nullptr);
    EXPECT_EQ(resource->bytes(), 4 * sizeof(FarTileVertex) + 6 * sizeof(std::uint32_t));
    EXPECT_EQ(allocation->index_count(), 6);
    const auto vao = allocation->native_vao();
    const auto& state = driver.vaos[vao];
    const auto vbo = state.attributes[0].vbo;
    const auto ebo = state.ebo;
    ASSERT_NE(vao, 0u);
    ASSERT_NE(vbo, 0u);
    ASSERT_NE(ebo, 0u);
    EXPECT_NE(vbo, ebo);
    EXPECT_EQ(driver.buffers[vbo].bytes, 4 * sizeof(FarTileVertex));
    EXPECT_EQ(driver.buffers[ebo].bytes, 6 * sizeof(std::uint32_t));
    EXPECT_EQ(std::memcmp(driver.buffers[vbo].data.data(),
                          mesh.vertices.data(),
                          mesh.vertices.size() * sizeof(FarTileVertex)),
              0);
    EXPECT_EQ(std::memcmp(driver.buffers[ebo].data.data(),
                          mesh.indices.data(),
                          mesh.indices.size() * sizeof(std::uint32_t)),
              0);
    const std::array<std::size_t, 3> offsets = {offsetof(FarTileVertex, position),
                                                offsetof(FarTileVertex, normal),
                                                offsetof(FarTileVertex, material)};
    for (std::size_t i = 0; i < 3; ++i) {
        const auto& attribute = state.attributes[i];
        EXPECT_EQ(attribute.vbo, vbo);
        EXPECT_EQ(attribute.stride, sizeof(FarTileVertex));
        EXPECT_EQ(attribute.offset, offsets[i]);
        EXPECT_EQ(attribute.components, i == 2 ? 1 : (i == 1 ? 2 : 3));
        EXPECT_EQ(attribute.integer, i == 2);
        EXPECT_TRUE(attribute.enabled);
    }
    driver.ExpectOldBindings();
    ExpectSameInput(mesh, before);
    auto moved = std::move(resource);
    EXPECT_FALSE(resource);
    EXPECT_EQ(moved.get(), allocation);
    moved.reset(); // Objects die before the fixture driver.
    driver.ExpectOldBindings();
    driver.ExpectBalanced();
}

TEST(FarVolumeGpuBackend, EveryOperationErrorRestoresStateAndDeletesAllAdoptedNames) {
    unsigned stages = 0;
    {
        FakeDriver baseline;
        auto resource = UploadFarVolumeGpu(Mesh(), baseline);
        ASSERT_TRUE(resource);
        stages = baseline.operation_count;
    }
    // Includes both snapshots, nonzero names returned with errors, every bind,
    // upload, size query, attribute operation, and both explicit restorations.
    for (unsigned stage = 1; stage <= stages; ++stage) {
        SCOPED_TRACE(stage);
        FakeDriver driver;
        driver.fail_at = stage;
        const auto mesh = Mesh();
        const auto before = mesh;
        EXPECT_FALSE(UploadFarVolumeGpu(mesh, driver));
        driver.ExpectOldBindings();
        driver.ExpectBalanced();
        ExpectSameInput(mesh, before);
        EXPECT_LE(driver.error_reads, stages + 1);
    }
}

TEST(FarVolumeGpuBackend, ZeroNamesAndWrongStorageSizesRefuseWithoutLeaks) {
    std::array<Call, 64> calls;
    unsigned stages = 0;
    {
        FakeDriver baseline;
        auto resource = UploadFarVolumeGpu(Mesh(), baseline);
        ASSERT_TRUE(resource);
        calls = baseline.calls;
        stages = baseline.operation_count;
    }
    for (unsigned i = 0; i < stages; ++i) {
        const auto call = calls[i];
        if (call == Call::CreateVao || call == Call::CreateBuffer) {
            SCOPED_TRACE(i + 1);
            FakeDriver driver;
            driver.zero_at = i + 1;
            EXPECT_FALSE(UploadFarVolumeGpu(Mesh(), driver));
            driver.ExpectOldBindings();
            driver.ExpectBalanced();
        }
        if (call == Call::QueryVertex || call == Call::QueryIndex) {
            for (const auto wrong : {-1, 0, 1, 1024}) {
                SCOPED_TRACE(i + 1);
                SCOPED_TRACE(wrong);
                FakeDriver driver;
                driver.wrong_size_at = i + 1;
                driver.wrong_size = wrong;
                EXPECT_FALSE(UploadFarVolumeGpu(Mesh(), driver));
                driver.ExpectOldBindings();
                driver.ExpectBalanced();
            }
        }
    }
}

TEST(FarVolumeGpuBackend, BoundPreviousAllocationSurvivesFailedReplacement) {
    // Resource/charge pairing is covered by FarVolumeUpload_test.cpp. Here the
    // previous resource is actually bound while a later backend upload fails.
    FakeDriver driver;
    auto previous = UploadFarVolumeGpu(Mesh(), driver);
    ASSERT_TRUE(previous);
    const auto* allocation = static_cast<const FarVolumeGlAllocation*>(previous.get());
    const auto old_vao = allocation->native_vao();
    const auto old_vbo = driver.vaos[old_vao].attributes[0].vbo;
    const auto old_ebo = driver.vaos[old_vao].ebo;
    const auto old_bytes = previous->bytes();
    driver.vao = old_vao;
    driver.vbo = old_vbo;
    // Fail after creating and uploading both new stores.
    driver.wrong_size_at = driver.operation_count + 12;
    EXPECT_FALSE(UploadFarVolumeGpu(Mesh(), driver));
    EXPECT_EQ(driver.vao, old_vao);
    EXPECT_EQ(driver.vbo, old_vbo);
    EXPECT_EQ(driver.vaos[old_vao].ebo, old_ebo);
    EXPECT_TRUE(driver.vaos[old_vao].live);
    EXPECT_TRUE(driver.buffers[old_vbo].live);
    EXPECT_TRUE(driver.buffers[old_ebo].live);
    EXPECT_EQ(driver.vao_deletes[old_vao], 0u);
    EXPECT_EQ(driver.buffer_deletes[old_vbo], 0u);
    EXPECT_EQ(driver.buffer_deletes[old_ebo], 0u);
    EXPECT_EQ(previous->bytes(), old_bytes);
    // The external renderer must unbind resources before retirement.
    driver.vao = 1;
    driver.vbo = 2;
    previous.reset();
    driver.ExpectOldBindings();
    driver.ExpectBalanced();
}

TEST(FarVolumeGpuBackend, ZeroOriginalBindingsAreRestoredWithoutElementBindOnDefaultVao) {
    FakeDriver driver;
    driver.vao = 0;
    driver.vbo = 0;
    auto resource = UploadFarVolumeGpu(Mesh(), driver);
    ASSERT_TRUE(resource);
    EXPECT_EQ(driver.vao, 0u);
    EXPECT_EQ(driver.vbo, 0u);
    EXPECT_EQ(driver.vaos[0].ebo, 0u);
    resource.reset();
    driver.ExpectBalanced();
}

TEST(FarVolumeGpuBackend, InvalidGeometryDoesNotEvenQueryDriver) {
    for (int invalid = 0; invalid < 6; ++invalid) {
        FakeDriver driver;
        auto mesh = Mesh();
        switch (invalid) {
            case 0:
                mesh.vertices.clear();
                break;
            case 1:
                mesh.indices.clear();
                break;
            case 2:
                mesh.indices.pop_back();
                break;
            case 3:
                mesh.indices[0] = std::uint32_t(mesh.vertices.size());
                break;
            case 4:
                mesh.content = World::FarVolumeContent::Air;
                break;
            case 5:
                mesh.content = World::FarVolumeContent::Solid;
                break;
        }
        const auto before = mesh;
        EXPECT_FALSE(UploadFarVolumeGpu(mesh, driver));
        EXPECT_EQ(driver.validity_calls, 0u);
        EXPECT_EQ(driver.error_reads, 0u);
        EXPECT_EQ(driver.operation_count, 0u);
        ExpectSameInput(mesh, before);
        driver.ExpectOldBindings();
    }
}

TEST(FarVolumeGpuBackend, ChunkWaterKeepsFloatStrideAndInvalidStridePreservesOutput) {
    FarVolumeGpuSizes sizes;
    ASSERT_TRUE(CheckFarVolumeGpuSizes(4, 6, sizes, sizeof(VoxelVertex)));
    EXPECT_EQ(sizes.vertex_bytes, 112u);
    EXPECT_EQ(sizes.total_bytes, 136u);
    EXPECT_FALSE(CheckFarVolumeGpuSizes(4, 6, sizes, 0));
    EXPECT_EQ(sizes.vertex_bytes, 112u);
    EXPECT_EQ(sizes.total_bytes, 136u);
    EXPECT_FALSE(CheckFarVolumeGpuSizes(4, 6, sizes, std::numeric_limits<std::uint64_t>::max()));
    EXPECT_EQ(sizes.total_bytes, 136u);
    ASSERT_TRUE(CheckFarVolumeGpuSizes(4, 6, sizes));
    EXPECT_EQ(sizes.vertex_bytes, 48u);
    EXPECT_EQ(sizes.total_bytes, 72u);
}

TEST(FarVolumeGpuBackend, PureCountChecksCoverOverflowSignedLimitsAndTriangles) {
    FarVolumeGpuSizes sizes;
    ASSERT_TRUE(CheckFarVolumeGpuSizes(4, 6, sizes));
    EXPECT_EQ(sizes.vertex_bytes, 4 * sizeof(FarTileVertex));
    EXPECT_EQ(sizes.index_bytes, 6 * sizeof(std::uint32_t));
    EXPECT_EQ(sizes.total_bytes, sizes.vertex_bytes + sizes.index_bytes);
    const auto maximum = std::numeric_limits<std::uint64_t>::max();
    const auto store_max = std::uint64_t(std::numeric_limits<std::intptr_t>::max());
    const auto count_max = std::uint64_t(std::numeric_limits<std::int32_t>::max());
    EXPECT_FALSE(CheckFarVolumeGpuSizes(0, 3, sizes));
    EXPECT_FALSE(CheckFarVolumeGpuSizes(3, 0, sizes));
    EXPECT_FALSE(CheckFarVolumeGpuSizes(3, 4, sizes));
    EXPECT_FALSE(CheckFarVolumeGpuSizes(maximum / sizeof(FarTileVertex) + 1, 3, sizes));
    EXPECT_FALSE(CheckFarVolumeGpuSizes(3, maximum, sizes));
    const auto largest_indices = maximum / sizeof(std::uint32_t);
    EXPECT_FALSE(CheckFarVolumeGpuSizes(
        maximum / sizeof(FarTileVertex), largest_indices - largest_indices % 3, sizes));
    EXPECT_FALSE(CheckFarVolumeGpuSizes(store_max / sizeof(FarTileVertex) + 1, 3, sizes));
    const auto oversized_indices = store_max / sizeof(std::uint32_t) + 1;
    EXPECT_FALSE(
        CheckFarVolumeGpuSizes(3, oversized_indices + (3 - oversized_indices % 3) % 3, sizes));
    FarVolumeGpuSizes large_vertices;
    EXPECT_EQ(CheckFarVolumeGpuSizes(count_max + 1, 3, large_vertices),
              count_max + 1 <= store_max / sizeof(FarTileVertex));
    EXPECT_FALSE(CheckFarVolumeGpuSizes(3, count_max + 2, sizes));
    // Refusal leaves the previous checked result unchanged.
    EXPECT_EQ(sizes.index_count, 6);
}

TEST(FarVolumeGpuBackend, PriorErrorIsReadOnceAndRefusesBeforeSnapshotOrCreation) {
    FakeDriver driver;
    driver.error = true;
    EXPECT_FALSE(UploadFarVolumeGpu(Mesh(), driver));
    EXPECT_EQ(driver.error_reads, 1u);
    EXPECT_EQ(driver.operation_count, 0u);
    driver.ExpectOldBindings();
}

TEST(FarVolumeGpuBackend, UnavailableContextFunctionsOrOwnerRefuseBeforeHandles) {
    for (int invalid = 0; invalid < 3; ++invalid) {
        FakeDriver driver;
        if (invalid == 0)
            driver.current_context = 2;
        if (invalid == 1)
            driver.loaded = false;
        if (invalid == 2) {
            std::thread wrong_owner([&] { EXPECT_FALSE(UploadFarVolumeGpu(Mesh(), driver)); });
            wrong_owner.join();
        } else
            EXPECT_FALSE(UploadFarVolumeGpu(Mesh(), driver));
        EXPECT_EQ(driver.error_reads, 0u);
        EXPECT_EQ(driver.operation_count, 0u);
        driver.ExpectOldBindings();
    }
}

TEST(FarVolumeGpuBackend, CleanupContinuesAfterDeletionErrorWithoutDraining) {
    FakeDriver driver;
    auto resource = UploadFarVolumeGpu(Mesh(), driver);
    ASSERT_TRUE(resource);
    const auto reads = driver.error_reads;
    driver.delete_error = true;
    resource.reset();
    EXPECT_TRUE(driver.error);
    EXPECT_EQ(driver.error_reads, reads);
    driver.ExpectOldBindings();
    driver.ExpectBalanced();
}

TEST(FarVolumeGpuBackend, WrongContextDestructionTerminatesBeforeChargeCouldRelease) {
    FakeDriver driver;
    auto resource = UploadFarVolumeGpu(Mesh(), driver);
    ASSERT_TRUE(resource);
    EXPECT_DEATH(
        {
            driver.current_context = 2;
            resource.reset();
        },
        "");
    // The parent still owns and retires its allocation on the correct context.
    resource.reset();
    driver.ExpectBalanced();
}

TEST(FarVolumeGpuBackend, WrongOwnerDestructionTerminates) {
    FakeDriver driver;
    auto resource = UploadFarVolumeGpu(Mesh(), driver);
    ASSERT_TRUE(resource);
    EXPECT_DEATH(
        {
            std::thread wrong_owner([&] { resource.reset(); });
            wrong_owner.join();
        },
        "");
    resource.reset();
    driver.ExpectBalanced();
}

TEST(FarVolumeGpuBackend, FailedIndexedSubmissionRestoresBindings) {
    for (const bool failed : {false, true}) {
        FakeDriver driver;
        auto allocation = UploadFarVolumeGpu(Mesh(), driver);
        ASSERT_TRUE(allocation);
        driver.fail_draw = failed;
        const auto reads = driver.error_reads;
        const auto operations = driver.operation_count;
        EXPECT_FALSE(driver.SubmissionStateOwned());
        EXPECT_EQ(DrawFarVolumeGpu(*allocation, driver), !failed);
        EXPECT_EQ(driver.error_reads - reads, 5u);
        ASSERT_EQ(driver.operation_count - operations, 4u);
        EXPECT_EQ(driver.calls[operations], Call::SnapshotVao);
        EXPECT_EQ(driver.calls[operations + 1], Call::BindVao);
        EXPECT_EQ(driver.calls[operations + 2], Call::Draw);
        EXPECT_EQ(driver.calls[operations + 3], Call::BindVao);
        driver.ExpectOldBindings();
    }
    FakeDriver driver;
    auto allocation = UploadFarVolumeGpu(Mesh(), driver);
    ASSERT_TRUE(allocation);
    // Snapshot, bind, draw: an actual driver error also refuses after restoration.
    driver.fail_at = driver.operation_count + 3;
    EXPECT_FALSE(DrawFarVolumeGpu(*allocation, driver));
    driver.ExpectOldBindings();
}

TEST(FarVolumeGpuBackend, OwnedSubmissionUsesAllocationHandlesWithoutQueriesOrErrorReads) {
    OwnedDriver driver;
    auto resource = UploadFarVolumeGpu(Mesh(), driver);
    ASSERT_TRUE(resource);
    const auto* allocation = dynamic_cast<const FarVolumeGlAllocation*>(resource.get());
    ASSERT_NE(allocation, nullptr);
    const auto reads = driver.error_reads;
    const auto operations = driver.operation_count;
    driver.error = true;
    EXPECT_TRUE(DrawFarVolumeGpu(*resource, driver));
    EXPECT_EQ(driver.owned_draws, 1u);
    EXPECT_EQ(driver.submitted_buffers,
              (std::array<std::uint32_t, 3>{
                  allocation->native_vao(), allocation->native_vbo(), allocation->native_ebo()}));
    EXPECT_EQ(driver.submitted_count, allocation->index_count());
    EXPECT_EQ(driver.error_reads, reads);
    // Snapshot, bind and legacy draw operations are all recorded by the fake.
    EXPECT_EQ(driver.operation_count, operations);
    EXPECT_TRUE(driver.error);
}

TEST(FarVolumeGpuBackend, OwnedSubmissionRefusesForeignResourcesDriversAndInvalidContext) {
    struct ForeignAllocation final : FarVolumeGpuAllocation {
        std::uint64_t bytes() const noexcept override {
            return 0;
        }
    } foreign;
    OwnedDriver driver;
    OwnedDriver other;
    auto resource = UploadFarVolumeGpu(Mesh(), driver);
    ASSERT_TRUE(resource);
    const auto reads = driver.error_reads;
    const auto operations = driver.operation_count;
    EXPECT_FALSE(DrawFarVolumeGpu(foreign, driver));
    EXPECT_FALSE(DrawFarVolumeGpu(*resource, other));
    driver.current_context = 2;
    EXPECT_FALSE(DrawFarVolumeGpu(*resource, driver));
    driver.current_context = 1;
    EXPECT_EQ(driver.owned_draws, 0u);
    EXPECT_EQ(other.owned_draws, 0u);
    EXPECT_EQ(driver.error_reads, reads);
    EXPECT_EQ(driver.operation_count, operations);
    driver.owned_result = false;
    EXPECT_FALSE(DrawFarVolumeGpu(*resource, driver));
    EXPECT_EQ(driver.owned_draws, 1u);
    EXPECT_EQ(driver.error_reads, reads);
    EXPECT_EQ(driver.operation_count, operations);
}

TEST(FarVolumeGpuBackend, OwnedSubmissionCannotAcquireZeroCountAllocation) {
    OwnedDriver driver;
    auto mesh = Mesh();
    mesh.indices.clear();
    EXPECT_FALSE(UploadFarVolumeGpu(mesh, driver));
    EXPECT_EQ(driver.owned_draws, 0u);
    EXPECT_EQ(driver.validity_calls, 0u);
    EXPECT_EQ(driver.error_reads, 0u);
    EXPECT_EQ(driver.operation_count, 0u);
}

TEST(FarTileRangeAllocator, GranulesCapacityRoundingAndRefusals) {
    EXPECT_EQ(FarTilePoolGranule(sizeof(FarTileVertex), 256), 768u);
    EXPECT_EQ(FarTilePoolGranule(4, 256), 256u);
    EXPECT_EQ(FarTilePoolGranule(0, 256), 0u);
    EXPECT_EQ(FarTilePoolGranule(sizeof(FarTileVertex), 0), 0u);
    const auto maximum = std::numeric_limits<std::uint64_t>::max();
    EXPECT_EQ(FarTilePoolGranule(maximum, 2), 0u);
    FarTileRangeAllocator allocator(768 * 3 + 1, 768, 8);
    EXPECT_EQ(allocator.capacity_bytes(), 768u * 3);
    FarTileRange unchanged{99, 77};
    EXPECT_FALSE(allocator.Allocate(0, unchanged));
    EXPECT_FALSE(allocator.Allocate(768 * 3 + 1, unchanged));
    EXPECT_FALSE(allocator.Allocate(maximum, unchanged));
    EXPECT_EQ(unchanged.offset, 99u);
    EXPECT_EQ(unchanged.bytes, 77u);
    std::array<FarTileRange, 3> ranges{};
    for (auto& range : ranges) {
        ASSERT_TRUE(allocator.Allocate(sizeof(FarTileVertex), range));
        EXPECT_EQ(range.offset % 768, 0u);
        EXPECT_EQ(range.bytes, sizeof(FarTileVertex));
    }
    EXPECT_EQ(allocator.used_bytes(), allocator.capacity_bytes());
    EXPECT_EQ(allocator.largest_free_bytes(), 0u);
    EXPECT_FALSE(allocator.Allocate(1, unchanged));
    for (const auto& range : ranges) {
        EXPECT_TRUE(allocator.Release(range));
    }
    EXPECT_EQ(allocator.free_range_count(), 1u);
    EXPECT_EQ(allocator.largest_free_bytes(), allocator.capacity_bytes());
    for (const auto& config :
         std::array<std::array<std::uint64_t, 3>, 3>{{{100, 0, 4}, {100, 4, 0}, {3, 4, 4}}}) {
        FarTileRangeAllocator disabled(config[0], config[1], static_cast<std::size_t>(config[2]));
        EXPECT_FALSE(disabled.Allocate(1, unchanged));
        EXPECT_FALSE(disabled.Release({0, 1}));
    }
    FarTileRangeAllocator metadata_limit(256, 256, std::numeric_limits<std::size_t>::max());
    EXPECT_FALSE(metadata_limit.Allocate(1, unchanged));
    FarTileRangeAllocator boundary(maximum, 2, 1);
    ASSERT_TRUE(boundary.Allocate(maximum - 1, unchanged));
    EXPECT_EQ(boundary.used_bytes(), maximum - 1);
    EXPECT_TRUE(boundary.Release(unchanged));
}

TEST(FarTileRangeAllocator, CoalescesBothNeighboursAndRejectsInvalidReleases) {
    FarTileRangeAllocator allocator(1024, 256, 3);
    FarTileRange a, b, c, out;
    ASSERT_TRUE(allocator.Allocate(1, a));
    ASSERT_TRUE(allocator.Allocate(257, b));
    ASSERT_TRUE(allocator.Allocate(256, c));
    for (const auto& invalid :
         std::array<FarTileRange, 6>{{{1, 1}, {1024, 1}, {0, 0}, {256, 1}, {512, 256}, {0, 257}}}) {
        EXPECT_FALSE(allocator.Release(invalid));
        EXPECT_EQ(allocator.used_bytes(), 1024u);
        EXPECT_EQ(allocator.live_count(), 3u);
        EXPECT_EQ(allocator.free_range_count(), 0u);
    }
    ASSERT_TRUE(allocator.Release(a));
    EXPECT_FALSE(allocator.Release(a));
    ASSERT_TRUE(allocator.Release(c));
    EXPECT_EQ(allocator.free_range_count(), 2u);
    EXPECT_FALSE(allocator.Allocate(512, out));
    ASSERT_TRUE(allocator.Release(b));
    EXPECT_EQ(allocator.free_range_count(), 1u);
    EXPECT_EQ(allocator.largest_free_bytes(), 1024u);
    ASSERT_TRUE(allocator.Allocate(1024, out));
    EXPECT_EQ(out.offset, 0u);
    EXPECT_TRUE(allocator.Release(out));
    EXPECT_EQ(allocator.free_range_count(), 1u);
    FarTileRangeAllocator bounded(4096, 256, 1);
    ASSERT_TRUE(bounded.Allocate(1, a));
    EXPECT_FALSE(bounded.Allocate(1, b));
    EXPECT_EQ(bounded.largest_free_bytes(), 3840u);
    EXPECT_TRUE(bounded.Release(a));
}

TEST(FarTileRangeAllocator, DeterministicStressConservesFreeAndLiveRanges) {
    constexpr std::size_t max_live = 16;
    constexpr std::uint64_t granule = 256;
    FarTileRangeAllocator allocator(32 * granule, granule, max_live);
    std::vector<FarTileRange> live;
    std::uint32_t seed = 0x4915;
    for (unsigned step = 0; step < 4096; ++step) {
        seed = seed * 1664525u + 1013904223u;
        if (!live.empty() && (seed & 3u) == 0) {
            const auto index = (seed >> 8u) % live.size();
            ASSERT_TRUE(allocator.Release(live[index]));
            live.erase(live.begin() + static_cast<std::ptrdiff_t>(index));
        } else {
            FarTileRange range;
            if (allocator.Allocate(1 + ((seed >> 8u) % 1024), range)) {
                live.push_back(range);
            }
        }
        auto sorted = live;
        std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) {
            return a.offset < b.offset;
        });
        std::uint64_t cursor = 0, free_bytes = 0, largest = 0;
        std::size_t holes = 0;
        for (const auto& range : sorted) {
            ASSERT_EQ(range.offset % granule, 0u);
            ASSERT_GE(range.offset, cursor);
            const auto hole = range.offset - cursor;
            free_bytes += hole;
            largest = std::max(largest, hole);
            holes += hole ? 1u : 0u;
            cursor = range.offset + (range.bytes + granule - 1) / granule * granule;
        }
        const auto tail = allocator.capacity_bytes() - cursor;
        free_bytes += tail;
        largest = std::max(largest, tail);
        holes += tail ? 1u : 0u;
        EXPECT_EQ(allocator.used_bytes() + free_bytes, allocator.capacity_bytes());
        EXPECT_EQ(allocator.largest_free_bytes(), largest);
        EXPECT_EQ(allocator.free_range_count(), holes);
        EXPECT_LE(allocator.free_range_count(), max_live + 1);
        EXPECT_EQ(allocator.live_count(), live.size());
    }
}

TEST(FarTileRangeAllocator, OtherThreadCannotAllocateOrRelease) {
    FarTileRangeAllocator allocator(1024, 256, 4);
    FarTileRange range, untouched{42, 43};
    ASSERT_TRUE(allocator.Allocate(12, range));
    bool allocated = true, released = true;
    std::thread worker([&] {
        allocated = allocator.Allocate(12, untouched);
        released = allocator.Release(range);
    });
    worker.join();
    EXPECT_FALSE(allocated);
    EXPECT_FALSE(released);
    EXPECT_EQ(untouched.offset, 42u);
    EXPECT_EQ(untouched.bytes, 43u);
    EXPECT_EQ(allocator.used_bytes(), 256u);
    EXPECT_EQ(allocator.live_count(), 1u);
    EXPECT_EQ(allocator.free_range_count(), 1u);
    EXPECT_TRUE(allocator.Release(range));
}

TEST(FarTilePoolAllocator, RetiresOnlyCompleteOwnerPairsAndCoalescesBothStores) {
    FarTilePoolAllocator pool(3 * 768, 3 * 256, 256, 3);
    FarVolumePoolSlot first, middle, last, spare;
    ASSERT_TRUE(pool.Allocate(36, 12, first));
    bool allocated = true, released = true;
    std::thread worker([&] {
        allocated = pool.Allocate(36, 12, spare);
        released = pool.Release(first);
    });
    worker.join();
    EXPECT_FALSE(allocated);
    EXPECT_FALSE(released);
    EXPECT_FALSE(spare.valid());
    EXPECT_FALSE(pool.Allocate(36, 516, spare));
    EXPECT_FALSE(spare.valid());
    EXPECT_EQ(pool.vertices().used_bytes(), 768u);
    EXPECT_EQ(pool.indices().used_bytes(), 256u);
    ASSERT_TRUE(pool.Allocate(48, 24, middle));
    ASSERT_TRUE(pool.Allocate(36, 12, last));
    EXPECT_FALSE(pool.Allocate(36, 12, spare));
    auto mixed = first;
    mixed.index_offset = last.index_offset;
    EXPECT_FALSE(pool.Release(mixed));
    EXPECT_EQ(pool.vertices().live_count(), 3u);
    EXPECT_EQ(pool.indices().live_count(), 3u);

    ASSERT_TRUE(pool.Release(first));
    ASSERT_TRUE(pool.Release(last));
    EXPECT_FALSE(pool.Allocate(780, 264, spare));
    ASSERT_TRUE(pool.Release(middle));
    EXPECT_FALSE(pool.Release(middle));
    EXPECT_EQ(pool.vertices().free_range_count(), 1u);
    EXPECT_EQ(pool.indices().free_range_count(), 1u);
    ASSERT_TRUE(pool.Allocate(3 * 768, 3 * 256, spare));
    EXPECT_EQ(spare.vertex_offset, 0u);
    EXPECT_EQ(spare.index_offset, 0u);
    EXPECT_TRUE(pool.Release(spare));
    EXPECT_EQ(pool.vertices().used_bytes(), 0u);
    EXPECT_EQ(pool.indices().used_bytes(), 0u);
}

TEST(FarTilePoolAllocator, IndirectOffsetsFollowRecycledGeometryInVisibleOrder) {
    PooledDriver driver;
    auto first = UploadFarVolumeGpu(Mesh(), driver);
    const auto second = UploadFarVolumeGpu(Mesh(), driver);
    ASSERT_TRUE(first && second);
    first.reset();
    auto triangle = Mesh();
    triangle.vertices.resize(3);
    triangle.indices.resize(3);
    const auto replacement = UploadFarVolumeGpu(triangle, driver);
    ASSERT_TRUE(replacement);
    EXPECT_EQ(second->bytes(), 48u + 24u);
    EXPECT_EQ(replacement->bytes(), 36u + 12u);
    EXPECT_EQ(driver.geometry.vertices().used_bytes(), 1536u);
    EXPECT_EQ(driver.geometry.indices().used_bytes(), 512u);

    const auto& a = dynamic_cast<const FarVolumeGlAllocation&>(*second);
    const auto& b = dynamic_cast<const FarVolumeGlAllocation&>(*replacement);
    ASSERT_TRUE(a.pooled() && b.pooled());
    using Command = FarTilePoolAllocator::DrawElementsIndirectCommand;
    Command command;
    ASSERT_TRUE(driver.geometry.BuildCommand(a.pool_slot(), a.index_count(), 0, command));
    EXPECT_EQ(command.count, 6u);
    EXPECT_EQ(command.instance_count, 1u);
    EXPECT_EQ(command.first_index, 256u / sizeof(std::uint32_t));
    EXPECT_EQ(command.base_vertex, 64);
    EXPECT_EQ(command.base_instance, 0u);
    ASSERT_TRUE(driver.geometry.BuildCommand(b.pool_slot(), b.index_count(), 1, command));
    EXPECT_EQ(command.count, 3u);
    EXPECT_EQ(command.instance_count, 1u);
    EXPECT_EQ(command.first_index, 0u);
    EXPECT_EQ(command.base_vertex, 0);
    EXPECT_EQ(command.base_instance, 1u);

    const auto saved = command;
    auto invalid = a.pool_slot();
    ++invalid.base_vertex;
    EXPECT_FALSE(driver.geometry.BuildCommand(invalid, 6, 0, command));
    EXPECT_FALSE(driver.geometry.BuildCommand(a.pool_slot(), 7, 0, command));
    EXPECT_FALSE(driver.geometry.BuildCommand(a.pool_slot(), 6, kFarDrawRecordCapacity, command));
    EXPECT_EQ(command, saved);
}

TEST(FarVolumeGpuBackend, ContextChangeDuringAcquisitionReturnsBothRangesBeforePublication) {
    PooledDriver driver;
    driver.detach_after_acquire = true;
    auto result = UploadFarVolumeGpu(Mesh(), driver);
    driver.current_context = driver.context;
    EXPECT_EQ(result, nullptr);
    EXPECT_EQ(driver.acquired, 1u);
    EXPECT_EQ(driver.released, 1u);
    EXPECT_EQ(driver.geometry.vertices().used_bytes(), 0u);
    EXPECT_EQ(driver.geometry.indices().used_bytes(), 0u);
    EXPECT_EQ(driver.operation_count, 0u);
    driver.ExpectOldBindings();
}

TEST(FarVolumeGpuBackend, PooledUploadChargeParityHasNoObjectsAndReusesReleasedSlot) {
    for (unsigned variant = 0; variant < 3; ++variant) {
        PooledDriver pooled;
        FakeDriver legacy;
        auto mesh = Mesh();
        for (unsigned extra = 0; extra < variant; ++extra) {
            mesh.vertices.push_back(mesh.vertices.front());
            mesh.indices.insert(mesh.indices.end(), {1, 3, 2});
        }
        auto resource = UploadFarVolumeGpu(mesh, pooled);
        auto reference = UploadFarVolumeGpu(mesh, legacy);
        ASSERT_TRUE(resource);
        ASSERT_TRUE(reference);
        const auto* allocation = dynamic_cast<const FarVolumeGlAllocation*>(resource.get());
        ASSERT_NE(allocation, nullptr);
        ASSERT_TRUE(allocation->pooled());
        EXPECT_EQ(resource->bytes(), reference->bytes());
        EXPECT_EQ(resource->bytes(),
                  mesh.vertices.size() * sizeof(FarTileVertex) +
                      mesh.indices.size() * sizeof(std::uint32_t));
        EXPECT_EQ(allocation->native_vao(), 0u);
        EXPECT_EQ(allocation->native_vbo(), 0u);
        EXPECT_EQ(allocation->native_ebo(), 0u);
        EXPECT_EQ(pooled.operation_count, 0u);
        EXPECT_EQ(pooled.next_name, 8u);
        const auto slot = allocation->pool_slot();
        resource.reset();
        EXPECT_EQ(pooled.geometry.vertices().used_bytes(), 0u);
        EXPECT_EQ(pooled.geometry.indices().used_bytes(), 0u);
        EXPECT_EQ(pooled.released, 1u);
        resource = UploadFarVolumeGpu(mesh, pooled);
        ASSERT_TRUE(resource);
        allocation = dynamic_cast<const FarVolumeGlAllocation*>(resource.get());
        ASSERT_NE(allocation, nullptr);
        EXPECT_EQ(allocation->pool_slot().vertex_offset, slot.vertex_offset);
        EXPECT_EQ(allocation->pool_slot().index_offset, slot.index_offset);
    }
}

TEST(FarVolumeGpuBackend, FullPoolOrIndexExhaustionFallsBackWithoutRetainingPartialRanges) {
    for (const auto index_capacity : {256u, 512u}) {
        PooledDriver driver(index_capacity == 256u ? 1536 : 768, index_capacity);
        auto first = UploadFarVolumeGpu(Mesh(), driver);
        auto second = UploadFarVolumeGpu(Mesh(), driver);
        ASSERT_TRUE(first);
        ASSERT_TRUE(second);
        const auto* pooled = dynamic_cast<const FarVolumeGlAllocation*>(first.get());
        const auto* fallback = dynamic_cast<const FarVolumeGlAllocation*>(second.get());
        ASSERT_NE(pooled, nullptr);
        ASSERT_NE(fallback, nullptr);
        EXPECT_TRUE(pooled->pooled());
        EXPECT_FALSE(fallback->pooled());
        EXPECT_EQ(first->bytes(), second->bytes());
        EXPECT_EQ(driver.next_name, 11u);
        EXPECT_EQ(driver.geometry.vertices().used_bytes(), 768u);
        EXPECT_EQ(driver.geometry.indices().used_bytes(), 256u);
        EXPECT_EQ(driver.acquired, 1u);
        second.reset();
        EXPECT_EQ(driver.geometry.vertices().live_count(), 1u);
    }
}

TEST(FarVolumeGpuBackend, PooledRoutingRefusesForeignDriversAndBypassesAdapterStateCalls) {
    struct Foreign final : FarVolumeGpuAllocation {
        std::uint64_t bytes() const noexcept override {
            return 1;
        }
    } foreign;
    for (const bool owned : {false, true}) {
        PooledDriver driver, other;
        driver.owned = owned;
        auto anchor = UploadFarVolumeGpu(Mesh(), driver);
        ASSERT_TRUE(anchor);
        auto resource = UploadFarVolumeGpu(Mesh(), driver);
        ASSERT_TRUE(resource);
        const auto* allocation = dynamic_cast<const FarVolumeGlAllocation*>(resource.get());
        ASSERT_NE(allocation, nullptr);
        const auto reads = driver.error_reads;
        const auto operations = driver.operation_count;
        EXPECT_FALSE(DrawFarVolumeGpu(foreign, driver));
        EXPECT_FALSE(DrawFarVolumeGpu(*resource, other));
        driver.current_context = 2;
        EXPECT_FALSE(DrawFarVolumeGpu(*resource, driver));
        driver.current_context = 1;
        EXPECT_TRUE(DrawFarVolumeGpu(*resource, driver));
        EXPECT_EQ(driver.submitted.vertex_offset, allocation->pool_slot().vertex_offset);
        EXPECT_EQ(driver.submitted.vertex_bytes, allocation->pool_slot().vertex_bytes);
        EXPECT_EQ(driver.submitted.index_offset, allocation->pool_slot().index_offset);
        EXPECT_EQ(driver.submitted.index_bytes, allocation->pool_slot().index_bytes);
        EXPECT_EQ(driver.submitted.base_vertex, allocation->pool_slot().base_vertex);
        EXPECT_EQ(driver.submitted_count, allocation->index_count());
        EXPECT_EQ(driver.owned_draws, owned ? 1u : 0u);
        EXPECT_EQ(driver.legacy_draws, owned ? 0u : 1u);
        EXPECT_EQ(driver.object_draws, 0u);
        driver.draw_result = false;
        EXPECT_FALSE(DrawFarVolumeGpu(*resource, driver));
        EXPECT_EQ(driver.error_reads, reads);
        EXPECT_EQ(driver.operation_count, operations);
    }
}

TEST(FarVolumeGpuBackend, AdmissionChargesUnalignedLogicalBytesAndReturnsThemOnRelease) {
    using namespace Luminumbra::World;
    struct AdmissionDriver final : PooledDriver {
        AdmissionDriver()
            : PooledDriver(8 * 1024 * 1024, 2 * 1024 * 1024) {}
        void
        UploadBuffer(FarVolumeBufferKind kind, std::intptr_t bytes, const void*) noexcept override {
            Step(kind == FarVolumeBufferKind::Vertex ? Call::UploadVertex : Call::UploadIndex);
            buffers[Bound(kind)].bytes = bytes;
        }
    };
    JobSystem jobs;
    jobs.startup(1);
    FarTierBudgets budgets;
    budgets.bytes.fill(64 * 1024 * 1024);
    FarVolumeTierMemory memory(budgets);
    const FarVolumeQueueLimits limits{
        2,
        1,
        {{131 * 131, 20'000'000}, {131'072, 16'384}, {1'048'576, 3'000'000, 300'000, 1'000'000}},
        4 * 1024 * 1024};
    FarVolumeBuildQueue queue(jobs, *memory.Pool(1), limits);
    FarVolumeQueueRequest request;
    request.identity = {1, 42, 0, {1, 0, 0}, 7, 3};
    request.intent = {{1, 0, 0}, {}};
    request.authority = {42,
                         FarCaveMode::BandLimited,
                         FarVolumeNumericProfile::RawFloat,
                         [](std::int64_t, std::int64_t) { return 0.0f; },
                         [](const FarVolumePosition& position, float, std::uint32_t, FarCaveMode) {
                             return FarVolumeSample{static_cast<float>(position.y) + .25f, 7};
                         }};
    request.water = std::make_shared<const FarWorldConstantWaterObservation>(42, false, 0.0f);
    request.water_bound = FarWorldWaterBound{true, 0, 0};
    ASSERT_EQ(queue.Submit(request), FarVolumeSubmitStatus::Queued);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    std::optional<FarVolumeQueueCompletion> completion;
    do {
        queue.Pump(1);
        completion = queue.TakeCompleted(request.identity, request.intent);
        if (completion)
            break;
        std::this_thread::yield();
    } while (std::chrono::steady_clock::now() < deadline);
    ASSERT_TRUE(completion);
    if (!completion) {
        return;
    }
    ASSERT_EQ(completion->status(), FarVolumeBuildStatus::Ready);
    const auto logical_bytes = completion->mesh().vertices.size() * sizeof(FarTileVertex) +
                               completion->mesh().indices.size() * sizeof(std::uint32_t);
    std::array<std::uint64_t, 2> charges{};
    for (std::size_t mode = 0; mode < charges.size(); ++mode) {
        AdmissionDriver driver;
        driver.enabled = mode == 0;
        FarVolumeUploadedTile tile;
        const auto backend = [&](const FarVolumeRenderMesh& mesh) {
            return UploadFarVolumeGpu(mesh, driver);
        };
        ASSERT_TRUE(UploadFarVolume(
            *completion, request.identity, request.intent, memory, logical_bytes, backend, tile));
        const auto* allocation = dynamic_cast<const FarVolumeGlAllocation*>(tile.resource());
        ASSERT_NE(allocation, nullptr);
        EXPECT_EQ(allocation->pooled(), driver.enabled);
        const auto stats = memory.Stats(1);
        ASSERT_TRUE(stats);
        if (!stats) {
            return;
        }
        charges[mode] = stats->bytes_gpu;
        EXPECT_EQ(charges[mode], logical_bytes);
        EXPECT_EQ(tile.gpu_bytes(), logical_bytes);
        tile = FarVolumeUploadedTile{};
        const auto released = memory.Stats(1);
        ASSERT_TRUE(released);
        if (!released) {
            return;
        }
        EXPECT_EQ(released->bytes_gpu, 0u);
    }
    EXPECT_EQ(charges[0], charges[1]);
    jobs.shutdown();
}

TEST(FarVolumeGpuBackend, PooledRetirementRejectsWrongContextAndOwnerBeforeReleasingSlots) {
    PooledDriver driver;
    auto resource = UploadFarVolumeGpu(Mesh(), driver);
    ASSERT_TRUE(resource);
    EXPECT_DEATH(
        {
            driver.current_context = 2;
            resource.reset();
        },
        "");
    EXPECT_DEATH(
        {
            std::thread worker([&] { resource.reset(); });
            worker.join();
        },
        "");
    EXPECT_EQ(driver.released, 0u);
    EXPECT_EQ(driver.geometry.vertices().live_count(), 1u);
    resource.reset();
    EXPECT_EQ(driver.released, 1u);
}

TEST(FarVolumeGpuBackend, FarDrawRecordLayoutAndOptionalDefaults) {
    EXPECT_EQ(sizeof(FarDrawRecord), 112u);
    EXPECT_EQ(alignof(FarDrawRecord), 16u);
    EXPECT_EQ(offsetof(FarDrawRecord, relative_origin), 0u);
    EXPECT_EQ(offsetof(FarDrawRecord, arrival_eligible), 12u);
    EXPECT_EQ(offsetof(FarDrawRecord, world_origin), 16u);
    EXPECT_EQ(offsetof(FarDrawRecord, vertex_word_base), 28u);
    EXPECT_EQ(offsetof(FarDrawRecord, origin_chunk), 32u);
    EXPECT_EQ(offsetof(FarDrawRecord, index_base), 44u);
    EXPECT_EQ(offsetof(FarDrawRecord, origin_remainder), 48u);
    EXPECT_EQ(offsetof(FarDrawRecord, reserved), 60u);
    EXPECT_EQ(offsetof(FarDrawRecord, child_local_y_spans), 64u);
    EXPECT_EQ(offsetof(FarDrawRecord, tier_values), 96u);
    FakeDriver driver;
    std::uint32_t index = 99;
    EXPECT_FALSE(driver.FarDrawRecordsAvailable());
    EXPECT_FALSE(driver.BeginFarDrawRecords());
    EXPECT_FALSE(driver.AppendFarDrawRecord({}, {}, 3, index));
    EXPECT_EQ(index, 99u);
    EXPECT_FALSE(driver.UploadFarDrawRecords());
    EXPECT_FALSE(driver.BindFarDrawRecordPass());
    EXPECT_FALSE(driver.DrawOwnedFarDrawRecords());
    EXPECT_FALSE(driver.DrawOwnedPooledTileRecord({}, 3, 0));
}

TEST(FarVolumeGpuBackend, RecordValuesShareTheUniformTierDerivation) {
    for (std::size_t tier = 1; tier <= Luminumbra::World::kFarTierCount; ++tier) {
        FarWorldDrawCommand command;
        command.tile_edge_meters =
            static_cast<float>(Luminumbra::World::kFarTierTable[tier - 1].tile_edge_meters);
        command.horizontal_outer_clip_meters = Luminumbra::World::FarWantedRadiusMeters(tier);
        command.view_ray_bias_meters = 1.25;
        command.finer_outer_radius_meters = -99;
        command.relative_origin = {1, 2, 3};
        command.world_origin = {4, 5, 6};
        command.origin_chunk = {-1, 2, -3};
        command.origin_remainder = {7, 8, 9};
        command.child_local_y_spans = {{{-1, 1}, {-2, 2}, {-3, 3}, {-4, 4}}};
        command.arrival_eligible = true;
        const auto values = MakeFarDrawRecordValues(command);
        EXPECT_EQ(values.relative_origin, command.relative_origin);
        EXPECT_EQ(values.world_origin, command.world_origin);
        EXPECT_EQ(values.origin_chunk, command.origin_chunk);
        EXPECT_EQ(values.origin_remainder, command.origin_remainder);
        EXPECT_EQ(values.child_local_y_spans, command.child_local_y_spans);
        EXPECT_EQ(values.arrival_eligible, 1);
        EXPECT_EQ(values.tier_values[0], command.tile_edge_meters);
        EXPECT_EQ(values.tier_values[1], static_cast<float>(command.horizontal_outer_clip_meters));
        EXPECT_EQ(values.tier_values[3], 1.25f);
        EXPECT_EQ(values.tier_values[2],
                  tier > 1 ? static_cast<float>(Luminumbra::World::FarWantedRadiusMeters(tier - 1))
                           : 0);
        command.arrival_eligible = false;
        const auto ineligible_values = MakeFarDrawRecordValues(command);
        EXPECT_EQ(ineligible_values.arrival_eligible, 0);
        EXPECT_EQ(ineligible_values.tier_values, values.tier_values);
    }
    EXPECT_EQ(FarWorldFinerOuterRadius(0), 0);
    EXPECT_EQ(FarWorldFinerOuterRadius(123), 0);
}
