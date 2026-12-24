#include "TerrainOcclusion.h"
#include "DeviceVk.h"
#include "core/Log.h"
#include "luminumbra_common/core/Environment.h"

#include <algorithm>
#include <bit>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {
namespace {
constexpr u32 minted = 1; // The table only asks that an object is not zero.

// As HizPyramidPass declares it. The shadow variant adds the layers.
ComputeLayout camera_pyramid_layout() {
    auto layout = shadow_pyramid_layout();
    layout.name = "camera_pyramid";
    layout.samples.pop_back();
    layout.samples[0].optional = false;
    return layout;
}
} // namespace

TerrainOcclusionVk::~TerrainOcclusionVk() {
    release_far();
    auto& compute = device_.compute();
    for (const auto program : {camera_pyramid_, shadow_pyramid_, cull_})
        compute.erase(program);
    for (const auto buffer : {candidates_, commands_, counts_})
        compute.erase(buffer);
    for (const auto& pyramid : pyramids_)
        device_.images().erase(pyramid.image);
}

ProgramHandle TerrainOcclusionVk::add_program(const std::filesystem::path& path,
                                              const char* define,
                                              ComputeLayout layout) {
    const auto source = terrain_variant_source(path, define);
    const auto handle = handles_.insert<ResourceKind::Program>(minted);
    std::string error = "the file cannot be read";
    if (!source.empty() && device_.compute().add_program(handle, source, std::move(layout), error))
        return handle;
    LUMINUMBRA_CORE_WARN("Terrain culling is off: '{}': {}", path.string(), error);
    return {};
}

bool TerrainOcclusionVk::prepare(const std::filesystem::path& root) {
    if (cull_)
        return true;
    if (!device_.counts_commands())
        return false;
    const auto shaders = root / "res/shaders";
    camera_pyramid_ =
        add_program(shaders / "hiz_pyramid.comp", "HIZ_CAMERA", camera_pyramid_layout());
    shadow_pyramid_ =
        add_program(shaders / "hiz_pyramid.comp", "HIZ_CASCADES", shadow_pyramid_layout());
    if (camera_pyramid_ && shadow_pyramid_)
        cull_ = add_program(shaders / "instance_cull.comp", "TERRAIN_CULL", terrain_cull_layout());
    return available();
}

void TerrainOcclusionVk::reset() {
    enabled_ = fresh_ = false;
    for (auto& pyramid : pyramids_)
        pyramid.valid = false;
}

void TerrainOcclusionVk::begin(const TerrainStream::OcclusionView& view) {
    fresh_ = false;
    enabled_ = view.resources && view.depth && view.width && view.height &&
               (view.cascades.empty() || view.cascades.size() == camera);
    if (!enabled_) {
        reset();
        return;
    }
    view_ = view;
    layer_ = camera;
    matrix_ = view.projection * view.view;
    if (!view.cascades.empty()) {
        std::ranges::copy(view.cascades, lights_.begin());
        view_.cascades = lights_;
    }
}

bool TerrainOcclusionVk::select_layer() {
    if (!enabled_ || !available())
        return false;
    if (view_.cascades.empty())
        return true;
    const auto layer = device_.terrain_layer();
    if (layer < 0 || static_cast<std::size_t>(layer) >= camera)
        return false;
    layer_ = static_cast<std::size_t>(layer);
    matrix_ = lights_[layer_];
    return true;
}

bool TerrainOcclusionVk::dispatch(const ComputeDispatch& command) {
    std::string refusal;
    if (device_.compute().dispatch(command, refusal))
        return true;
    // The whole stream is then drawn, so the picture stays right. Say so once.
    LUMINUMBRA_CORE_WARN("Terrain culling is off: {}", refusal);
    reset();
    return false;
}

bool TerrainOcclusionVk::build() {
    auto& target = pyramids_[layer_];
    target.valid = false;
    const auto width = view_.width, height = view_.height;
    const auto levels = Hiz::LevelCount(width, height);
    if (!target.image || target.size != Hiz::Extent{width, height}) {
        if (!target.image)
            target.image = handles_.insert<ResourceKind::Texture>(minted);
        if (!device_.images().create(target.image,
                                     {ImageFormat::R32Float, width, height, 1, levels},
                                     "Terrain depth pyramid")) {
            target.size = {};
            return false;
        }
        target.size = {width, height};
    }
    const bool shadow = layer_ != camera;
    auto source = target.size;
    for (u32 mip = 0; mip < levels; ++mip) {
        const auto extent = Hiz::LevelExtent(width, height, mip);
        const SampleView above{target.image, mip ? mip - 1 : 0};
        const std::array samples{mip ? above : SampleView{shadow ? TextureHandle{} : view_.depth},
                                 SampleView{mip ? TextureHandle{} : view_.depth}};
        const StorageView images[]{{target.image, mip, NextUse::Sample | NextUse::Storage}};
        const int copy = mip ? 0 : shadow ? static_cast<int>(layer_ + 1) : 1;
        const ComputeValue constants[]{
            glm::ivec2(source.width, source.height), glm::ivec2(extent.width, extent.height), copy};
        if (!dispatch({.program = shadow ? shadow_pyramid_ : camera_pyramid_,
                       .x = (extent.width + 7) / 8,
                       .y = (extent.height + 7) / 8,
                       .resources = view_.resources,
                       .samples = std::span(samples).first(shadow ? 2 : 1),
                       .images = images,
                       .constants = constants}))
            return false;
        source = extent;
    }
    target.keep(view_, matrix_);
    fresh_ = !shadow;
    return true;
}

bool TerrainOcclusionVk::upload(std::span<const TerrainCandidate> items) {
    if (items.empty() || items.size() > TerrainStreamRing::kMaxCommands)
        return false;
    auto& compute = device_.compute();
    if (items.size() > capacity_) {
        const auto capacity = std::bit_ceil(items.size());
        for (auto* handle : {&candidates_, &commands_, &counts_})
            if (!*handle)
                *handle = handles_.insert_buffer(minted, 0);
        capacity_ = 0;
        if (!compute.create_buffer(candidates_,
                                   capacity * sizeof(TerrainCandidate),
                                   BufferUsage::Storage,
                                   "Terrain candidates") ||
            !compute.create_buffer(commands_,
                                   capacity * sizeof(TerrainStream::Command),
                                   BufferUsage::Indirect,
                                   "Terrain commands left") ||
            !compute.create_buffer(counts_,
                                   terrain_count_bytes(capacity),
                                   BufferUsage::Indirect,
                                   "Terrain command counts"))
            return false;
        capacity_ = capacity;
    }
    count_ = static_cast<u32>(items.size());
    return compute.update(candidates_, 0, std::as_bytes(items));
}

bool TerrainOcclusionVk::compact(TerrainCullStep step, FullscreenDevice::CulledTerrain& visible) {
    const auto& target = pyramids_[layer_];
    const bool predict = step == TerrainCullStep::Predict;
    if (!target.valid || (predict && !target.consecutive(view_)) ||
        (!predict && target.frame != view_.frame))
        return false;
    auto& compute = device_.compute();
    const std::vector<std::byte> zeros(terrain_count_bytes(count_));
    if (!compute.update(counts_, 0, zeros))
        return false;
    // Distant tiles are placed relative to the camera.
    const Mat4 matrix = step == TerrainCullStep::Far
                            ? view_.projection * Mat4(glm::mat3(view_.view))
                            : target.matrix;
    ComputeValue constants[]{
        matrix, count_, static_cast<int>(layer_ != camera), static_cast<int>(step)};
    const SampleView samples[]{{target.image}};
    constexpr auto arguments = NextUse::Indirect | NextUse::CopySource | NextUse::Storage;
    const BufferView buffers[]{{candidates_, NextUse::Storage | NextUse::CopySource},
                               {commands_, arguments},
                               {counts_, arguments}};
    ComputeDispatch command{.program = cull_,
                            .x = (count_ + 63) / 64,
                            .samples = samples,
                            .buffers = buffers,
                            .constants = constants};
    if (!dispatch(command))
        return false;
    constants[3] = static_cast<int>(TerrainCullStep::Scatter);
    command.x = (count_ + 2047) / 2048;
    if (!dispatch(command))
        return false;
    visible = {compute.find(commands_)->buffer, compute.find(counts_)->buffer};
    return true;
}

bool TerrainOcclusionVk::submit_visible(TerrainPool& pool,
                                        const TerrainStream::Submission& submission,
                                        std::span<const u32>,
                                        u32) {
    if (!select_layer() || !pyramids_[layer_].consecutive(view_))
        return false;
    gather_candidates(pool, submission, chunks_);
    FullscreenDevice::CulledTerrain visible;
    if (!upload(chunks_) || !compact(TerrainCullStep::Predict, visible))
        return false;
    const auto buckets = terrain_buckets(pool, submission);
    const TerrainDraw draw{.buckets = std::span(buckets).first(submission.per_block_count.size()),
                           .origins = submission.origins};
    // If a later step fails, the caller draws the entire stream over this part of it.
    if (!device_.draw_culled_terrain(draw, visible) || !build() ||
        !compact(TerrainCullStep::Confirm, visible))
        return false;
    return device_.draw_culled_terrain(draw, visible);
}

void TerrainOcclusionVk::seed() {
    if (select_layer())
        build();
}

void TerrainOcclusionVk::count_triangles() {
    triangles_.emplace(device_.vulkan().device(), device_.vulkan().context());
}
bool TerrainOcclusionVk::begin_primitives() {
    return triangles_ && enabled_ &&
           triangles_->begin(available(), !view_.cascades.empty(), view_.frame);
}

void TerrainOcclusionVk::bind_far() {
    device_.far_culler = fresh_ ? this : nullptr;
}
void TerrainOcclusionVk::release_far() {
    if (device_.far_culler == this)
        device_.far_culler = nullptr;
}

bool TerrainOcclusionVk::cull_far(std::span<const TerrainCandidate> tiles,
                                  FullscreenDevice::CulledTerrain& visible) {
    return fresh_ && upload(tiles) && compact(TerrainCullStep::Far, visible);
}

Diligent::IBuffer* TerrainOcclusionVk::candidates() const {
    const auto* found = device_.compute().find(candidates_);
    return found ? found->buffer.RawPtr() : nullptr;
}
Diligent::IBuffer* TerrainOcclusionVk::counts() const {
    const auto* found = device_.compute().find(counts_);
    return found ? found->buffer.RawPtr() : nullptr;
}

bool FullscreenDevice::prepare_occlusion(TerrainStream& stream,
                                         const std::filesystem::path& root,
                                         bool enabled) {
    const bool counting = Core::ReadEnvironment("LUMIN_HIZ_STATS") == "1";
    if (!enabled && !counting)
        return false;
    auto culling = std::make_unique<TerrainOcclusionVk>(*this);
    const bool ready = enabled && culling->prepare(root);
    if (counting)
        culling->count_triangles();
    if (ready || counting)
        stream.adopt_occlusion(std::move(culling));
    return ready;
}
} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
