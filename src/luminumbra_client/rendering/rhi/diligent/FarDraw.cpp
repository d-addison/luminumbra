#include "FarDraw.h"
#include "../../FarVolumeTilePool.h"
#include "../../FarWorldSelection.h"
#include "../../GBufferTargets.h"
#include "../../PerfLeverEnvironment.h"
#include "TerrainOcclusion.h"

#include "BufferView.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <exception>
#include <numeric>
#include <utility>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {
namespace {
using namespace Diligent;

// Gives the draw its identity in a running capture. A draw that fails there ends the capture.
template<class Draw>
bool identified(bool ready, std::int32_t index_count, const Draw& draw) noexcept {
    auto* capture = GBufferDiagnosticCapture::Current();
    const bool drawn = ready && (!capture || FarWorldDiagnosticDraw::Write(index_count)) && draw();
    if (!drawn && capture && capture->deferred_attached())
        capture->abort();
    return drawn;
}

constexpr std::uint32_t vertices_binding = 5, indices_binding = 6, live_binding = 7;
constexpr std::size_t max_pooled_tiles = 4096;
constexpr auto read_as_vertices =
    static_cast<RESOURCE_STATE>(RESOURCE_STATE_VERTEX_BUFFER | RESOURCE_STATE_SHADER_RESOURCE);
constexpr auto read_as_indices =
    static_cast<RESOURCE_STATE>(RESOURCE_STATE_INDEX_BUFFER | RESOURCE_STATE_SHADER_RESOURCE);
constexpr auto vertex_use = static_cast<BIND_FLAGS>(BIND_VERTEX_BUFFER | BIND_SHADER_RESOURCE);
constexpr auto index_use = static_cast<BIND_FLAGS>(BIND_INDEX_BUFFER | BIND_SHADER_RESOURCE);

// One for each packed vertex, and just as large, so both have the same offsets.
using Position = std::array<float, 3>;
static_assert(sizeof(Position) == sizeof(FarTileVertex));

std::vector<Position> unpack_positions(const void* vertices, std::uint64_t bytes) {
    std::vector<Position> positions(static_cast<std::size_t>(bytes / sizeof(FarTileVertex)));
    for (std::size_t i = 0; i < positions.size(); ++i) {
        FarTileVertex vertex;
        std::memcpy(&vertex,
                    static_cast<const std::byte*>(vertices) + i * sizeof(FarTileVertex),
                    sizeof(FarTileVertex));
        for (std::size_t axis = 0; axis < 3; ++axis)
            positions[i][axis] = vertex.position[axis];
    }
    return positions;
}

FarTiles::View part_of(IBuffer& buffer, std::uint64_t offset, std::uint64_t bytes) {
    BufferViewDesc desc;
    desc.Name = "Distant land tile";
    desc.ViewType = BUFFER_VIEW_SHADER_RESOURCE;
    desc.ByteOffset = offset;
    desc.ByteWidth = bytes;
    FarTiles::View view;
    buffer.CreateView(desc, &view);
    return view;
}
} // namespace

bool FullscreenDevice::plan_far_tiles(const FarTiles& tiles, Program& program, Steps& steps) {
    if (!terrain_)
        return refuse("no pass is drawing terrain");
    const auto& terrain = *terrain_;
    if (!tiles.vertices || !tiles.positions || !tiles.record_numbers || !tiles.indices)
        return refuse("a buffer of the distant land is missing");
    auto step = terrain.step;
    step.state.layout = {
        .attributes = {{0, 1, 3, VT_FLOAT32, false, 0},
                       {1, 0, 4, VT_INT8, true, kFarTileNormalAttributeOffset},
                       {2, 0, 1, VT_UINT32, false, offsetof(FarTileVertex, material)},
                       {kFarDrawRecordAttribute, 2, 1, VT_UINT32, false, 0}},
        .slots = {{sizeof(FarTileVertex), false},
                  {sizeof(Position), false},
                  {sizeof(std::uint32_t), true}}};
    step.vertices = {tiles.vertices, tiles.positions, tiles.record_numbers};
    step.indices = tiles.indices;
    step.fill_attributes = true; // Like the near terrain.
    step.count = tiles.count;
    step.first = tiles.first;
    step.base_vertex = tiles.base_vertex;
    step.first_instance = tiles.record;
    step.instances = 1;
    if (tiles.commands) {
        if (!takes_commands(tiles.command_count))
            return refuse("the graphics card cannot take this many indirect draws");
        step.indirect.commands = tiles.commands;
        step.indirect.capacity = tiles.command_count;
        step.indirect.counts = tiles.counts;
        step.indirect.count_offset = tiles.count_offset;
    }
    step.storage = tiles.storage;
    step.ranges = tiles.ranges;
    if (tiles.owned) {
        step.state.depth_test = DepthTest::Greater;
        step.state.depth_write = true;
        step.state.depth_bias = 0;
        step.state.slope_bias = 0;
    }
    return prepare(program, terrain.views, std::move(step), steps);
}

bool FullscreenDevice::draw_far_tiles(const FarTiles& tiles) {
    if (!terrain_)
        return refuse("no pass is drawing terrain");
    auto* program = lookup(programs_, terrain_->program);
    if (!program)
        return refuse("the terrain program is not registered");
    return run(*program, [&](Steps& steps) { return plan_far_tiles(tiles, *program, steps); });
}

struct FarVolumeVkDriver::Pool {
    using Command = FarTilePoolAllocator::DrawElementsIndirectCommand;

    explicit Pool(std::uint64_t alignment)
        : geometry(
              kFarVolumeVertexPoolBytes, kFarVolumeIndexPoolBytes, alignment, max_pooled_tiles) {}

    FarTilePoolAllocator geometry;
    BufferRef vertices, positions, indices, records, commands;
    std::array<FarDrawRecord, kFarDrawRecordCapacity> staged_records{};
    std::array<Command, kFarDrawRecordCapacity> staged_commands{};
    std::array<TerrainCandidate, kFarDrawRecordCapacity> candidates{}; // For the culling.
    std::size_t staged = 0, uploaded = 0;
    // How many at the start are the same on the device as here.
    std::size_t resident_records = 0, resident_commands = 0;
    bool staging = false;
};

FarVolumeVkDriver::FarVolumeVkDriver(DeviceVk& device, FullscreenDevice& draws)
    : device_(device)
    , draws_(draws) {}

void FullscreenDevice::create_far_driver(std::unique_ptr<FarVolumeGpuDriver>& driver) {
    driver = std::make_unique<FarVolumeVkDriver>(device_, *this);
}

FarVolumeVkDriver::~FarVolumeVkDriver() noexcept {
    // As on OpenGL: the tiles of another thread cannot be given back from here.
    if (!ValidContext())
        std::terminate();
}

template<class Work>
bool FarVolumeVkDriver::guard(const Work& work) noexcept {
    try {
        if (work())
            return true;
    } catch (const std::exception&) {
        // Out of memory. The caller learns of it like of any other failure.
    }
    failed_ = true;
    return false;
}

bool FarVolumeVkDriver::ValidContext() const noexcept {
    return std::this_thread::get_id() == owner_;
}

bool FarVolumeVkDriver::HasError() noexcept {
    draw_since_error_read_ = false;
    return std::exchange(failed_, false);
}

FarVolumeVkDriver::BufferRef FarVolumeVkDriver::make_buffer(const char* name,
                                                            std::uint64_t bytes,
                                                            Diligent::BIND_FLAGS use,
                                                            const void* data) {
    BufferDesc desc;
    desc.Name = name;
    desc.Size = bytes;
    desc.BindFlags = use;
    desc.Usage = data ? USAGE_IMMUTABLE : USAGE_DEFAULT;
    if (use & BIND_SHADER_RESOURCE)
        desc.Mode = BUFFER_MODE_RAW;
    const BufferData content(data, bytes);
    BufferRef buffer;
    device_.device().CreateBuffer(desc, data ? &content : nullptr, &buffer);
    return buffer;
}

// One draw reads the same buffer as vertices and as storage, so it must be ready for both.
void FarVolumeVkDriver::upload(Diligent::IBuffer& buffer,
                               std::uint64_t offset,
                               std::uint64_t bytes,
                               const void* data,
                               Diligent::RESOURCE_STATE next) {
    auto& context = device_.context();
    context.UpdateBuffer(&buffer, offset, bytes, data, RESOURCE_STATE_TRANSITION_MODE_TRANSITION);
    const StateTransitionDesc ready(
        &buffer, RESOURCE_STATE_UNKNOWN, next, STATE_TRANSITION_FLAG_UPDATE_STATE);
    context.TransitionResourceStates(1, &ready);
}

FarVolumeVkDriver::Pool* FarVolumeVkDriver::pool() {
    if (pool_ || pool_refused_)
        return pool_.get();
    pool_refused_ = true; // Unless everything below works.
    const auto alignment = std::max<std::uint64_t>(
        device_.device().GetAdapterInfo().Buffer.StructuredBufferOffsetAlignment, 1);
    auto made = std::make_unique<Pool>(alignment);
    made->vertices = make_buffer("Distant land vertices", kFarVolumeVertexPoolBytes, vertex_use);
    made->positions =
        make_buffer("Distant land positions", kFarVolumeVertexPoolBytes, BIND_VERTEX_BUFFER);
    made->indices = make_buffer("Distant land indices", kFarVolumeIndexPoolBytes, index_use);
    made->records =
        make_buffer("Distant land records", sizeof(made->staged_records), BIND_SHADER_RESOURCE);
    made->commands = make_buffer(
        "Distant land commands", sizeof(made->staged_commands), BIND_INDIRECT_DRAW_ARGS);
    if (made->vertices && made->positions && made->indices && made->records && made->commands) {
        pool_ = std::move(made);
        pool_refused_ = false;
    }
    return pool_.get();
}

bool FarVolumeVkDriver::valid_slot(const FarVolumePoolSlot& slot,
                                   std::int32_t count) const noexcept {
    return pool_ && pool_->geometry.Valid(slot, count);
}

bool FarVolumeVkDriver::AcquirePooledTile(const void* vertices,
                                          std::uint64_t vertex_bytes,
                                          const void* indices,
                                          std::uint64_t index_bytes,
                                          FarVolumePoolSlot& slot) noexcept {
    if (!ValidContext() || !vertices || !indices)
        return false;
    FarVolumePoolSlot found;
    try {
        if (!pool() || !pool_->geometry.Allocate(vertex_bytes, index_bytes, found))
            return false;
        const auto positions = unpack_positions(vertices, vertex_bytes);
        upload(*pool_->vertices, found.vertex_offset, vertex_bytes, vertices, read_as_vertices);
        upload(*pool_->positions,
               found.vertex_offset,
               vertex_bytes,
               positions.data(),
               RESOURCE_STATE_VERTEX_BUFFER);
        upload(*pool_->indices, found.index_offset, index_bytes, indices, read_as_indices);
    } catch (const std::exception&) {
        if (found.valid())
            pool_->geometry.Release(found);
        return false;
    }
    slot = found;
    return true;
}

void FarVolumeVkDriver::ReleasePooledTile(const FarVolumePoolSlot& slot) noexcept {
    // Draws already recorded keep what they read: a later upload waits for them.
    if (!pool_ || !pool_->geometry.Release(slot))
        std::terminate();
}

FarTiles FarVolumeVkDriver::pool_tiles() const {
    FarTiles tiles;
    tiles.vertices = pool_->vertices;
    tiles.positions = pool_->positions;
    tiles.indices = pool_->indices;
    return tiles;
}

bool FarVolumeVkDriver::submit(FarTiles tiles, bool owned) {
    if (!record_indices_) {
        std::array<std::uint32_t, kFarDrawRecordCapacity> numbers{};
        std::iota(numbers.begin(), numbers.end(), 0u);
        record_indices_ = make_buffer(
            "Distant land record numbers", sizeof(numbers), BIND_VERTEX_BUFFER, numbers.data());
    }
    tiles.record_numbers = record_indices_;
    tiles.owned = owned;
    if (owned)
        tiles.storage.emplace_back(live_binding, live_cells_);
    return draws_.draw_far_tiles(tiles);
}

bool FarVolumeVkDriver::draw_slot(const FarVolumePoolSlot& slot, std::int32_t count, bool owned) {
    auto tiles = pool_tiles();
    tiles.count = static_cast<std::uint32_t>(count);
    tiles.first = static_cast<std::uint32_t>(slot.index_offset / sizeof(std::uint32_t));
    tiles.base_vertex = slot.base_vertex;
    // The shader counts from the start of the tile.
    tiles.ranges.emplace_back(vertices_binding,
                              part_of(*pool_->vertices, slot.vertex_offset, slot.vertex_bytes));
    tiles.ranges.emplace_back(indices_binding,
                              part_of(*pool_->indices, slot.index_offset, slot.index_bytes));
    return tiles.ranges[0].second && tiles.ranges[1].second && submit(std::move(tiles), owned);
}

bool FarVolumeVkDriver::DrawOwnedPooledTile(const FarVolumePoolSlot& slot,
                                            std::int32_t index_count) noexcept {
    if (!identified(ownership_bound_ && ValidContext() && valid_slot(slot, index_count),
                    index_count,
                    [&] { return guard([&] { return draw_slot(slot, index_count, true); }); }))
        return false;
    draw_since_error_read_ = true;
    return true;
}

bool FarVolumeVkDriver::DrawPooledTile(const FarVolumePoolSlot& slot,
                                       std::int32_t index_count) noexcept {
    return identified(ValidContext() && valid_slot(slot, index_count) && !HasError(),
                      index_count,
                      [&] { return guard([&] { return draw_slot(slot, index_count, false); }); });
}

bool FarVolumeVkDriver::FarDrawRecordsAvailable() const noexcept {
    return ValidContext() && pool_;
}

bool FarVolumeVkDriver::BeginFarDrawRecords() noexcept {
    if (!FarDrawRecordsAvailable() || record_pass_bound_ || GBufferDiagnosticCapture::Current())
        return false;
    pool_->staged = pool_->uploaded = 0;
    if (!PerformanceLevers().Enabled(PerfLever::FarCommandReuse))
        pool_->resident_records = pool_->resident_commands = 0;
    pool_->staging = true;
    return true;
}

bool FarVolumeVkDriver::AppendFarDrawRecord(const FarVolumePoolSlot& slot,
                                            const FarDrawRecordValues& values,
                                            std::int32_t index_count,
                                            std::uint32_t& record_index) noexcept {
    if (!FarDrawRecordsAvailable() || record_pass_bound_ || !pool_->staging ||
        pool_->staged >= kFarDrawRecordCapacity)
        return false;
    const auto index = pool_->staged;
    Pool::Command command;
    if (!pool_->geometry.BuildCommand(
            slot, index_count, static_cast<std::uint32_t>(index), command))
        return false;
    const FarDrawRecord record{
        .relative_origin = values.relative_origin,
        .arrival_eligible = values.arrival_eligible,
        .world_origin = values.world_origin,
        .vertex_word_base = static_cast<std::uint32_t>(slot.vertex_offset / sizeof(std::uint32_t)),
        .origin_chunk = values.origin_chunk,
        .index_base = command.first_index,
        .origin_remainder = values.origin_remainder,
        .reserved = 0,
        .child_local_y_spans = values.child_local_y_spans,
        .tier_values = values.tier_values};
    if (std::memcmp(&pool_->staged_records[index], &record, sizeof(record)) != 0) {
        pool_->resident_records = std::min(pool_->resident_records, index);
        pool_->staged_records[index] = record;
    }
    if (pool_->staged_commands[index] != command) {
        pool_->resident_commands = std::min(pool_->resident_commands, index);
        pool_->staged_commands[index] = command;
    }
    auto& tile = pool_->candidates[index];
    tile = {};
    static_assert(sizeof(tile.command) == sizeof(command));
    std::memcpy(&tile.command, &command, sizeof(command));
    // Without bounds, or with a bias towards the camera, nothing proves that it is hidden.
    if (values.bounds && record.tier_values[3] >= 0) {
        const auto& o = record.relative_origin;
        tile.enclose({o[0], o[1], o[2]}, values.bounds->min, values.bounds->max);
    }
    ++pool_->staged;
    pool_->uploaded = 0;
    record_index = static_cast<std::uint32_t>(index);
    return true;
}

bool FarVolumeVkDriver::UploadFarDrawRecords() noexcept {
    if (!FarDrawRecordsAvailable() || record_pass_bound_ || !pool_->staging)
        return false;
    pool_->uploaded = 0;
    const auto count = pool_->staged;
    const bool uploaded = guard([&] {
        if (count > pool_->resident_records)
            upload(*pool_->records,
                   0,
                   count * sizeof(FarDrawRecord),
                   pool_->staged_records.data(),
                   RESOURCE_STATE_SHADER_RESOURCE);
        if (count > pool_->resident_commands)
            upload(*pool_->commands,
                   0,
                   count * sizeof(Pool::Command),
                   pool_->staged_commands.data(),
                   RESOURCE_STATE_INDIRECT_ARGUMENT);
        return true;
    });
    if (!uploaded)
        return false;
    pool_->resident_records = std::max(pool_->resident_records, count);
    pool_->resident_commands = std::max(pool_->resident_commands, count);
    pool_->uploaded = count;
    return true;
}

bool FarVolumeVkDriver::BindFarDrawRecordPass() noexcept {
    if (!FarDrawRecordsAvailable() || !ownership_bound_ || record_pass_bound_ ||
        pool_->uploaded == 0 || GBufferDiagnosticCapture::Current())
        return false;
    record_pass_bound_ = true;
    return true;
}

bool FarVolumeVkDriver::DrawOwnedFarDrawRecords() noexcept {
    if (!FarDrawRecordsAvailable() || !ownership_bound_ || !record_pass_bound_ ||
        GBufferDiagnosticCapture::Current() || pool_->uploaded == 0 ||
        pool_->uploaded != pool_->staged || draw_since_error_read_ || HasError())
        return false;
    const bool drawn = guard([&] {
        auto tiles = pool_tiles();
        tiles.commands = pool_->commands;
        tiles.command_count = static_cast<std::uint32_t>(pool_->uploaded);
        FullscreenDevice::CulledTerrain visible;
        if (draws_.far_culler &&
            draws_.far_culler->cull_far(std::span(pool_->candidates).first(pool_->uploaded),
                                        visible)) {
            tiles.commands = visible.commands;
            tiles.counts = visible.counts;
            tiles.count_offset = terrain_count_offset(0);
        }
        tiles.storage = {{kFarDrawRecordBinding, pool_->records},
                         {vertices_binding, pool_->vertices},
                         {indices_binding, pool_->indices}};
        return submit(std::move(tiles), true);
    });
    draw_since_error_read_ = drawn;
    return drawn;
}

bool FarVolumeVkDriver::DrawOwnedPooledTileRecord(const FarVolumePoolSlot& slot,
                                                  std::int32_t index_count,
                                                  std::uint32_t record_index) noexcept {
    if (!FarDrawRecordsAvailable() || !ownership_bound_ || !record_pass_bound_ ||
        GBufferDiagnosticCapture::Current() || record_index >= pool_->uploaded ||
        !valid_slot(slot, index_count))
        return false;
    const auto& record = pool_->staged_records[record_index];
    if (record.vertex_word_base != slot.vertex_offset / sizeof(std::uint32_t) ||
        record.index_base != slot.index_offset / sizeof(std::uint32_t))
        return false;
    const bool drawn = guard([&] {
        auto tiles = pool_tiles();
        tiles.count = static_cast<std::uint32_t>(index_count);
        tiles.first = record.index_base;
        tiles.base_vertex = slot.base_vertex;
        tiles.record = record_index;
        tiles.storage = {{kFarDrawRecordBinding, pool_->records},
                         {vertices_binding, pool_->vertices},
                         {indices_binding, pool_->indices}};
        return submit(std::move(tiles), true);
    });
    draw_since_error_read_ |= drawn;
    return drawn;
}

void FarVolumeVkDriver::GetVertexArrayBinding(std::uint32_t& name) noexcept {
    name = bound_array_;
}
void FarVolumeVkDriver::GetVertexBufferBinding(std::uint32_t& name) noexcept {
    name = bound_vertices_;
}
void FarVolumeVkDriver::CreateVertexArray(std::uint32_t& name) noexcept {
    guard([&] {
        arrays_.try_emplace(next_name_);
        name = next_name_++;
        return true;
    });
}
void FarVolumeVkDriver::CreateBuffer(std::uint32_t& name) noexcept {
    guard([&] {
        buffers_.try_emplace(next_name_);
        name = next_name_++;
        return true;
    });
}
void FarVolumeVkDriver::DeleteVertexArray(std::uint32_t name) noexcept {
    arrays_.erase(name);
    if (bound_array_ == name)
        bound_array_ = 0;
}
void FarVolumeVkDriver::DeleteBuffer(std::uint32_t name) noexcept {
    buffers_.erase(name);
    if (bound_vertices_ == name)
        bound_vertices_ = 0;
}
void FarVolumeVkDriver::BindVertexArray(std::uint32_t name) noexcept {
    if (name && !arrays_.contains(name))
        failed_ = true;
    else
        bound_array_ = name;
}
void FarVolumeVkDriver::BindBuffer(FarVolumeBufferKind kind, std::uint32_t name) noexcept {
    const auto array = arrays_.find(bound_array_);
    if ((name && !buffers_.contains(name)) ||
        (kind == FarVolumeBufferKind::Index && array == arrays_.end()))
        failed_ = true;
    else if (kind == FarVolumeBufferKind::Vertex)
        bound_vertices_ = name;
    else
        array->second.indices = name; // The array remembers its indices, as on OpenGL.
}

void FarVolumeVkDriver::UploadBuffer(FarVolumeBufferKind kind,
                                     std::intptr_t bytes,
                                     const void* data) noexcept {
    guard([&] {
        const bool vertices = kind == FarVolumeBufferKind::Vertex;
        const auto array = arrays_.find(bound_array_);
        const auto name = vertices                 ? bound_vertices_
                          : array != arrays_.end() ? array->second.indices
                                                   : 0;
        const auto found = buffers_.find(name);
        if (found == buffers_.end() || bytes <= 0 || !data)
            return false;
        Buffer made;
        made.bytes = static_cast<std::uint64_t>(bytes);
        made.data =
            make_buffer(vertices ? "Distant land tile vertices" : "Distant land tile indices",
                        made.bytes,
                        vertices ? vertex_use : index_use);
        if (!made.data)
            return false;
        upload(*made.data, 0, made.bytes, data, vertices ? read_as_vertices : read_as_indices);
        if (vertices) {
            if (made.bytes % sizeof(FarTileVertex) != 0)
                return false;
            const auto positions = unpack_positions(data, made.bytes);
            made.positions = make_buffer(
                "Distant land tile positions", made.bytes, BIND_VERTEX_BUFFER, positions.data());
            if (!made.positions)
                return false;
        }
        found->second = std::move(made);
        return true;
    });
}

void FarVolumeVkDriver::GetBufferBytes(FarVolumeBufferKind kind, std::int64_t& bytes) noexcept {
    const auto array = arrays_.find(bound_array_);
    const auto name = kind == FarVolumeBufferKind::Vertex ? bound_vertices_
                      : array != arrays_.end()            ? array->second.indices
                                                          : 0;
    const auto found = buffers_.find(name);
    if (found == buffers_.end())
        failed_ = true;
    else
        bytes = static_cast<std::int64_t>(found->second.bytes);
}

// The layout of a tile is fixed, so this only checks that the caller agrees with it.
void FarVolumeVkDriver::SetAttribute(FarVolumeVertexAttribute attribute,
                                     std::int32_t stride,
                                     std::size_t offset) noexcept {
    constexpr std::array offsets{offsetof(FarTileVertex, position),
                                 kFarTileNormalAttributeOffset,
                                 offsetof(FarTileVertex, material)};
    const auto index = static_cast<std::size_t>(attribute);
    const auto array = arrays_.find(bound_array_);
    if (array == arrays_.end() || !bound_vertices_ || index >= offsets.size() ||
        stride != std::int32_t{sizeof(FarTileVertex)} || offset != offsets[index]) {
        failed_ = true;
        return;
    }
    array->second.vertices = bound_vertices_;
    array->second.formats |= static_cast<std::uint8_t>(1u << index);
}

void FarVolumeVkDriver::EnableAttribute(FarVolumeVertexAttribute attribute) noexcept {
    const auto array = arrays_.find(bound_array_);
    if (array == arrays_.end())
        failed_ = true;
    else
        array->second.enabled |= static_cast<std::uint8_t>(1u << static_cast<unsigned>(attribute));
}

bool FarVolumeVkDriver::draw_buffers(const Buffer& vertices,
                                     const Buffer& indices,
                                     std::int32_t count,
                                     bool owned) {
    if (!vertices.data || !vertices.positions || !indices.data ||
        static_cast<std::uint64_t>(count) > indices.bytes / sizeof(std::uint32_t))
        return false;
    FarTiles tiles;
    tiles.vertices = vertices.data;
    tiles.positions = vertices.positions;
    tiles.indices = indices.data;
    tiles.count = static_cast<std::uint32_t>(count);
    tiles.storage = {{vertices_binding, vertices.data}, {indices_binding, indices.data}};
    return submit(std::move(tiles), owned);
}

bool FarVolumeVkDriver::DrawOwnedTile(std::uint32_t vao,
                                      std::uint32_t vbo,
                                      std::uint32_t ebo,
                                      std::int32_t index_count) noexcept {
    const auto vertices = buffers_.find(vbo), indices = buffers_.find(ebo);
    const bool ready = ownership_bound_ && index_count > 0 && ValidContext() &&
                       arrays_.contains(vao) && vertices != buffers_.end() &&
                       indices != buffers_.end();
    if (!identified(ready, index_count, [&] {
            return guard(
                [&] { return draw_buffers(vertices->second, indices->second, index_count, true); });
        }))
        return false;
    draw_since_error_read_ = true;
    return true;
}

bool FarVolumeVkDriver::DrawIndexed(std::int32_t index_count) noexcept {
    constexpr std::uint8_t all = 7;
    const auto array = arrays_.find(bound_array_);
    const bool bound = index_count > 0 && ValidContext() && !HasError() && array != arrays_.end() &&
                       array->second.formats == all && array->second.enabled == all;
    const auto vertices = bound ? buffers_.find(array->second.vertices) : buffers_.end();
    const auto indices = bound ? buffers_.find(array->second.indices) : buffers_.end();
    return identified(vertices != buffers_.end() && indices != buffers_.end(), index_count, [&] {
        return guard(
            [&] { return draw_buffers(vertices->second, indices->second, index_count, false); });
    });
}

bool FarVolumeVkDriver::BindLiveOwnership(std::span<const FarWorldLiveCell> cells) noexcept {
    if (!ValidContext() || ownership_bound_ || cells.size() > kFarWorldLiveCellLimit || HasError())
        return false;
    const bool uploaded = guard([&] {
        if (!live_cells_)
            live_cells_ = make_buffer(
                "Distant land live cells", kFarWorldOwnershipGpuBytes, BIND_SHADER_RESOURCE);
        if (live_cells_ && !cells.empty())
            upload(
                *live_cells_, 0, cells.size_bytes(), cells.data(), RESOURCE_STATE_SHADER_RESOURCE);
        return static_cast<bool>(live_cells_);
    });
    if (!uploaded) {
        failed_ = false; // Reported by the result.
        return false;
    }
    ownership_bound_ = true;
    draw_since_error_read_ = false;
    return true;
}

void FarVolumeVkDriver::UnbindLiveOwnership() noexcept {
    if (!ownership_bound_)
        return;
    if (!ValidContext())
        std::terminate();
    ownership_bound_ = record_pass_bound_ = false;
    if (HasError())
        ++drained_errors_;
}

std::uint32_t FarVolumeVkDriver::TakeDrainedErrorCount() noexcept {
    return std::exchange(drained_errors_, 0);
}

void FarVolumeVkDriver::ReleaseLiveOwnership() noexcept {
    UnbindLiveOwnership();
    live_cells_.Release();
}
} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
