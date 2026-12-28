#pragma once

#include "GraphicsDevice.h"

#include <array>
#include <cstddef>
#include <optional>
#include <span>

namespace Luminumbra::Rendering {
struct FoliageQualificationEvidence;
struct CloudRenderState;
struct DirectionalLight;
struct SurfaceWeatherFrame;
struct RenderContext;

namespace Rhi {
class AsyncReadbackRing;

// Shared by CPU placement, the ten-word scatter output and the instance stream.
#pragma pack(push, 1)
struct FoliageInstance {
    float pos[3];
    float size[2];
    u8 color[4]; // Normalized RGBA, alpha is the sway weight.
    float sway[2];
    u16 phase, facing; // Half precision angles.
    float rampIndex;   // one-based index into the seasonal tint palette
};
#pragma pack(pop)
static_assert(sizeof(FoliageInstance) == 40);

class FoliageBuffers {
public:
    static constexpr std::size_t capacity = 262144;
    static constexpr std::size_t rings = 2;
    FoliageBuffers() = default;
    ~FoliageBuffers();
    FoliageBuffers(const FoliageBuffers&) = delete;
    FoliageBuffers& operator=(const FoliageBuffers&) = delete;
    void init();
    void reset();
    void reset_feedback();
    void cache_draw_uniforms(ProgramHandle program);
    std::size_t upload(std::span<const FoliageInstance> instances);
    GeometryHandle handle() const {
        return handle_;
    }
    // Temporary read-only inventory bridge for RenderPipeline and ground cover.
    u32 vao() const;
    u32 instance_buffer(std::size_t ring) const;

private:
    GeometryHandle handle_;
};

bool foliage_feedback_supported();
void foliage_identity(FoliageQualificationEvidence&);

struct FoliageIndirect {
    BufferHandle blades, command;
    std::size_t offset;
};

// Qualification partitions one real draw around a contiguous range. Only the
// completed readback with the matching frame tag can publish vertex evidence.
struct FoliageFeedback {
    static constexpr u32 samples = 64;
    static constexpr std::size_t bytes = samples * 12 * 8 * sizeof(float);
    AsyncReadbackRing& readback;
    u64 frame;
    u32 first;
    std::size_t total;
};

struct FoliageInputs {
    LitScene scene;
    const DirectionalLight& sun;
    Vec3 sky_ambient_color, moon_light_dir, moon_radiance;
    float moon_illumination;
    const CloudRenderState& cloud_state;
    TextureHandle motion_vectors{};
    CloudShadowField cloud_field{};
};
FoliageInputs foliage_inputs(const RenderContext&, RenderResourceRegistry&);

// The surface of kit ground cover, as shaded by foliage.frag. Three array images (colour, normal,
// occlusion/roughness/metallic/thickness) with one layer for every page, and three vec4 for
// every page in the order of the u_coverPage comment in foliage.frag. Left empty, every card
// takes the drawn blade, and so does a page whose third vec4 does not set its z to one.
struct CoverMaps {
    static constexpr std::size_t max_pages = 16;
    static constexpr std::size_t vectors_per_page = 3;
    std::array<TextureHandle, 3> maps{};
    std::span<const Vec4> pages{};
};

struct FoliageDraw {
    static constexpr HistoryClass history_class = HistoryClass::Foliage;

    const RenderResourceRegistry& resources;
    FoliageInputs inputs;
    Extent extent;
    ProgramHandle program;
    GeometryHandle geometry;
    const Mat4& view;
    const Mat4& projection;
    Vec3 camera;
    float time, sway_amplitude, sway_speed, fade_start, fade_end;
    bool cull_enabled;
    std::size_t instance_limit;
    std::optional<FoliageIndirect> indirect{};
    std::optional<FoliageFeedback> feedback{};
    const SurfaceWeatherFrame* surface_weather = nullptr;
    float season_phase = 0;
    std::span<const u32> packed_ramps{};
    Vec3 prev_camera = camera;
    Mat4 prev_view_proj{0.0f};
    Vec2 jitter_ndc{0.0f, 0.0f};
    float prev_time = 0.0f;
    bool sway_motion_enabled = true;
    CoverMaps cover{};
};

struct FoliageResult {
    std::size_t draws = 0;
    bool captured = false;
};

} // namespace Rhi
} // namespace Luminumbra::Rendering
