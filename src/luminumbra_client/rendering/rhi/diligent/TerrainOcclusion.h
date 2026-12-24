#pragma once

#include "../TerrainCulling.h"
#include "../gl/ResourceTable.h"
#include "FullscreenDevice.h"
#include "TriangleCounts.h"

#include <array>
#include <filesystem>
#include <optional>
#include <span>
#include <vector>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {

// Leaves out terrain that other terrain hides, by the same rules and shaders as on OpenGL.
// What the last frame hid is drawn after the rest, and only if this frame shows it.
class TerrainOcclusionVk final : public TerrainStream::Occlusion {
public:
    explicit TerrainOcclusionVk(FullscreenDevice& device)
        : device_(device) {}
    ~TerrainOcclusionVk() override;
    TerrainOcclusionVk(const TerrainOcclusionVk&) = delete;
    TerrainOcclusionVk& operator=(const TerrainOcclusionVk&) = delete;

    // False if the graphics card cannot count draws or a shader does not compile.
    bool prepare(const std::filesystem::path& root);
    bool available() const override {
        return static_cast<bool>(cull_);
    }
    void begin(const TerrainStream::OcclusionView& view) override;
    void reset() override;
    bool submit_visible(TerrainPool& pool,
                        const TerrainStream::Submission& submission,
                        std::span<const u32> arrays,
                        u32 origins) override;
    void seed() override;
    void bind_far() override;
    void release_far() override;
    // Without it nothing is counted.
    void count_triangles();
    bool begin_primitives() override;
    void end_primitives() override {
        triangles_->end();
    }

    // The commands left of a list of distant tiles, if this frame has a pyramid of the camera.
    bool cull_far(std::span<const TerrainCandidate> tiles,
                  FullscreenDevice::CulledTerrain& visible);

    // What the latest dispatch worked on, for tests.
    Diligent::IBuffer* candidates() const;
    Diligent::IBuffer* counts() const;

private:
    struct Pyramid : PyramidHistory {
        TextureHandle image;
        Hiz::Extent size{};
    };
    static constexpr auto camera = static_cast<std::size_t>(ShadowMap::CASCADE_COUNT);

    ProgramHandle
    add_program(const std::filesystem::path& path, const char* define, ComputeLayout layout);
    bool dispatch(const ComputeDispatch& command);
    bool select_layer();
    bool build();
    bool upload(std::span<const TerrainCandidate> items);
    bool compact(TerrainCullStep step, FullscreenDevice::CulledTerrain& visible);

    FullscreenDevice& device_;
    ResourceTable handles_; // Only this object knows them, so no other handle can collide.
    ProgramHandle camera_pyramid_, shadow_pyramid_, cull_;
    BufferHandle candidates_, commands_, counts_;
    std::size_t capacity_ = 0;
    u32 count_ = 0;
    std::array<Pyramid, camera + 1> pyramids_{};
    TerrainStream::OcclusionView view_{};
    std::array<Mat4, camera> lights_{};
    Mat4 matrix_{1.f};
    std::size_t layer_ = camera;
    bool enabled_ = false, fresh_ = false;
    std::vector<TerrainCandidate> chunks_;
    std::optional<TriangleCounts> triangles_;
};

} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
