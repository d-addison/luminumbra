#pragma once
#include "../GBufferInstanceData.h"
#include "GraphicsDevice.h"
#include "luminumbra_common/authoring/StaticMeshFormat.h"

namespace Luminumbra::Rendering {
struct GBuffer;
struct StaticCallerState;
struct StaticModelTex;
struct GBufferPassInput;

namespace Rhi {

// Missing arrays are allowed for untextured scenes. An expired binding is
// distinct from an absent array and cannot take a fallback.
struct GBufferSamples {
    TextureHandle material, terrain, normals, skin, roughness;
};
struct GBufferBegin {
    const RenderResourceRegistry& resources;
    TargetHandle target;
    Extent extent;
    bool authored;
    GBufferSamples samples;
};
enum class GBufferProducer {
    Terrain,
    Skinned,
    Static
};

// One generation owns the paired matrix/surface streams, plus the billboard
// view and its interleaved stream. All instance spans are consumed inline.
class InstanceStreams {
public:
    InstanceStreams() = default;
    ~InstanceStreams();
    InstanceStreams(const InstanceStreams&) = delete;
    InstanceStreams& operator=(const InstanceStreams&) = delete;
    void create();
    void reset();
    BufferHandle handle() const {
        return handle_;
    }
    // Legacy hosts still lend their array for the duration of the shadow callback.
    u32 inventory_name() const;

private:
    BufferHandle handle_;
};

struct StaticSamples {
    TextureHandle albedo, normal, surface;
};
struct GBufferProgram {
    const GBufferBegin& stage;
    ProgramHandle program;
    bool diagnostic;
    GBufferProducer producer = GBufferProducer::Terrain;
    StaticSamples models{};
};

StaticSamples static_samples(const GBufferPassInput& input);
struct InstanceBatch {
    BufferHandle streams;
    GeometryHandle geometry;
    u32 indices;
    std::span<const Mat4> matrices;
};

struct InstanceIndirect {
    BufferHandle items, commands, counts;
    u32 instances = 0, first = 0, capacity = 0, bin = 0;
};

struct InstanceDraw {
    HistoryClass history_class() const {
        return wind > 0.0f ? HistoryClass::Foliage : HistoryClass::Rigid;
    }

    const GBufferProgram& pipeline;
    InstanceBatch batch;
    std::span<const StaticInstanceSurface> surfaces;
    int material;
    const StaticModelTex* texture;
    float wind;
    int alpha_test;
    bool flat, leaf_surface, cull, split_ids;
    ParameterWriter identity;
    const InstanceIndirect* indirect = nullptr;
    Authoring::LMeshMaterial compiled_material{};
    // Direct batches only. Empty reuses the current model for stationary props.
    std::span<const Mat4> previous_models{};
};

struct CasterDraw {
    HistoryClass history_class() const {
        return wind > 0.0f ? HistoryClass::Foliage : HistoryClass::Rigid;
    }

    ProgramHandle program;
    const RenderResourceRegistry* resources;
    TextureHandle albedo;
    InstanceBatch batch;
    int alpha_test, albedo_layer;
    float wind;
    bool two_sided;
};

struct ImpostorDraw {
    static constexpr HistoryClass history_class = HistoryClass::Foliage;

    const GBufferBegin& stage;
    ProgramHandle program;
    bool diagnostic;
    BufferHandle streams;
    ImpostorImages images;
    int grid;
    std::span<const ImpostorInstance> instances;
    ParameterWriter parameters;
};

bool bind_casters(ProgramHandle program,
                  BufferHandle streams,
                  float time,
                  const RenderResourceRegistry* resources,
                  TextureHandle image);
void finish_instances(bool cull);
void finish_casters();

class JointPalette {
public:
    JointPalette() = default;
    ~JointPalette();
    JointPalette(const JointPalette&) = delete;
    JointPalette& operator=(const JointPalette&) = delete;
    void create();
    void reset();
    BufferHandle handle() const {
        return handle_;
    }
    u32 inventory_name() const; // Legacy RenderPipeline resource census.
    u64 capacity_bytes() const; // Zero for an expired handle.
private:
    BufferHandle handle_;
};

// Half-open run of indices in the mesh element buffer.
struct IndexRange {
    u32 first, count;
};

struct SkinnedDraw {
    static constexpr HistoryClass history_class = HistoryClass::Skinned;

    const GBufferProgram& pipeline;
    GeometryHandle geometry;
    BufferHandle palette;
    u32 indices, joints;
    std::span<const float> matrices;
    const Mat4& model;
    int material;
    Vec3 tint;
    bool frozen;
    ParameterWriter identity;
    // Empty means the whole mesh. Empty runs are skipped; every run must lie in `indices`.
    std::span<const IndexRange> ranges = {};
    EntityID entity = entt::null;
    std::uintptr_t skeleton = 0;
    // Page or shared arrays in albedo, normal, surface order. Albedo is required if supplied.
    std::array<TextureHandle, 3> maps = {};
};

// Depth-only skinned caster. The palette must already fit the storage: this
// draw never grows it. The program is the active shadow-caster program.
struct SkinnedCasterDraw {
    static constexpr HistoryClass history_class = HistoryClass::Skinned;

    ProgramHandle program;
    GeometryHandle geometry;
    BufferHandle palette;
    u32 indices, joints;
    std::span<const float> matrices;
    const Mat4& light_space;
    const Mat4& model;
    std::span<const IndexRange> ranges = {};
};

namespace Gl {
bool begin_gbuffer(const GBufferBegin&);
bool bind_gbuffer(const GBufferProgram&);
bool draw_skinned(const SkinnedDraw&);
bool draw_skinned_caster(const SkinnedCasterDraw&);
bool draw_instances(const InstanceDraw&);
bool draw_casters(const CasterDraw&);
bool draw_impostors(const ImpostorDraw&);
} // namespace Gl

void create_gbuffer(GBuffer&, RenderResourceRegistry&, Extent, bool authored);
void refresh_gbuffer(GBuffer&, RenderResourceRegistry&);
bool resize_gbuffer(GBuffer&, RenderResourceRegistry&, Extent);
void destroy_gbuffer(GBuffer&, RenderResourceRegistry&);
StaticCallerState authored_caller(const GBuffer&);
void finish_terrain();
void finish_skinned();
void finish_gbuffer();

// Only the diagnostic path snapshots bindings. Authored draws may replace
// the logical target while this scope is active.
class GBufferCaller {
public:
    void save(const GBuffer&, bool cull);
    void restore(const GBuffer&) const noexcept;

private:
    int vao_ = 0, draw_ = 0, read_ = 0;
    u32 original_ = 0;
    bool cull_ = false;
};
} // namespace Rhi
} // namespace Luminumbra::Rendering
