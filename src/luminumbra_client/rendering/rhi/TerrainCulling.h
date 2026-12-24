#pragma once

#include "../HizPyramidReference.h"
#include "../ShadowCascadeSchedule.h"
#include "Compute.h"
#include "TerrainPool.h"
#include "luminumbra_common/core/CaptureContentPaths.h"

#include <array>
#include <cstddef>
#include <filesystem>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

// What both graphics devices share when the GPU leaves out hidden terrain.
namespace Luminumbra::Rendering::Rhi {

// The command remains byte-identical to the validated input. In particular
// baseInstance is an index in the original origin or tile record store.
struct TerrainCandidate {
    Vec4 center{}, radius{};
    TerrainStream::Command command{};
    u32 bucket = 0, first = 0, deferred = 0;

    void enclose(Vec3 origin, Vec3 lo, Vec3 hi) {
        if (!glm::all(glm::lessThanEqual(lo, hi))) {
            radius = Vec4(0.f);
            return;
        }
        // Include rounding of the translation, projection and camera-relative
        // subtraction even when two large values nearly cancel.
        const Vec3 scale = glm::abs(origin) + glm::max(glm::abs(lo), glm::abs(hi));
        const float guard =
            64.f * std::numeric_limits<float>::epsilon() * (1.f + scale.x + scale.y + scale.z);
        center = Vec4(origin + (lo + hi) * .5f, 1.f);
        radius = Vec4((hi - lo) * .5f + guard, 1.f);
    }
};
static_assert(sizeof(TerrainCandidate) == 64 && offsetof(TerrainCandidate, command) == 32);

// The numbers of u_step in instance_cull.comp.
enum class TerrainCullStep {
    Predict,
    Confirm,
    Far,
    Scatter
};

// Prefix of four reserved words, one count per block, then a bit per command.
static_assert(TerrainPool::kMaxBlocks == 16);
constexpr std::size_t terrain_count_offset(std::size_t block) {
    return (4 + block) * sizeof(u32);
}
constexpr std::size_t terrain_count_bytes(std::size_t commands) {
    return terrain_count_offset(TerrainPool::kMaxBlocks) + (commands + 31) / 32 * sizeof(u32);
}

// What a depth pyramid was made from. Only the very next frame of nearly the same view
// may trust it.
struct PyramidHistory {
    bool valid = false;
    u64 frame = 0, resize = 0;
    Vec3 eye{}, forward{};
    Mat4 matrix{1.f};
    Hiz::Extent extent{};

    bool consecutive(const TerrainStream::OcclusionView& view) const {
        return valid && frame + 1 == view.frame && resize == view.resize &&
               extent == Hiz::Extent{view.width, view.height} &&
               glm::distance(view.eye, eye) < ShadowCascadeSchedule::kJumpDistanceM &&
               glm::dot(view.forward, forward) >= ShadowCascadeSchedule::kSnapTurnCosine;
    }
    void keep(const TerrainStream::OcclusionView& view, const Mat4& from) {
        frame = view.frame;
        resize = view.resize;
        eye = view.eye;
        forward = view.forward;
        extent = {view.width, view.height};
        matrix = from;
        valid = true;
    }
};

inline std::array<TerrainBucket, TerrainPool::kMaxBlocks>
terrain_buckets(const TerrainPool& pool, const TerrainStream::Submission& submission) {
    std::array<TerrainBucket, TerrainPool::kMaxBlocks> buckets{};
    std::size_t first = 0;
    for (std::size_t b = 0; b < submission.per_block_count.size(); ++b) {
        const auto count = submission.per_block_count[b];
        buckets[b] = {pool.blocks()[b].geometry, submission.commands.subspan(first, count)};
        first += count;
    }
    return buckets;
}

// One candidate for each command, in the order of the submission.
inline void gather_candidates(const TerrainPool& pool,
                              const TerrainStream::Submission& submission,
                              std::vector<TerrainCandidate>& chunks) {
    chunks.resize(submission.commands.size());
    std::size_t first = 0;
    for (std::size_t b = 0; b < submission.per_block_count.size(); ++b) {
        const auto count = submission.per_block_count[b];
        for (auto i = first; i < first + count; ++i) {
            auto& item = chunks[i];
            const auto& slice = pool.allocation(submission.residents[i].index);
            item.enclose(Vec3(submission.origins[i]), slice.minimum, slice.maximum);
            item.command = submission.commands[i];
            item.first = static_cast<u32>(first);
            item.bucket = static_cast<u32>(b);
        }
        first += count;
    }
}

// The shader with one variant switched on. Empty if it cannot be read.
inline std::string terrain_variant_source(const std::filesystem::path& path, const char* define) {
    const Filesystem::ContentInput file(path);
    if (!file)
        return {};
    std::ostringstream stream;
    stream << file.rdbuf();
    auto source = stream.str();
    const auto line = source.find('\n');
    if (line == std::string::npos)
        return {};
    return source.insert(line + 1, std::string("#define ") + define + "\n");
}

inline ComputeLayout shadow_pyramid_layout() {
    return {.name = "shadow_pyramid",
            .samples = {{"u_src", ViewDimension::Image2D, true, "u_src_level"},
                        {"u_cascades", ViewDimension::Array2D, true}},
            .images = {{ImageFormat::R32Float, Access::Write}},
            .constants = {{"u_src_size", ValueType::Int2},
                          {"u_dst_size", ValueType::Int2},
                          {"u_copy", ValueType::Int}}};
}

inline ComputeLayout terrain_cull_layout() {
    return {.name = "terrain_cull",
            .samples = {{"u_depth", ViewDimension::Image2D}},
            .buffers = {{0, Access::ReadWrite, sizeof(TerrainCandidate)},
                        {1, Access::Write, sizeof(TerrainStream::Command)},
                        {2, Access::ReadWrite, terrain_count_bytes(1)}},
            .constants = {{"u_matrix", ValueType::Matrix4},
                          {"u_count", ValueType::Uint},
                          {"u_shadow", ValueType::Int},
                          {"u_step", ValueType::Int}}};
}

} // namespace Luminumbra::Rendering::Rhi
