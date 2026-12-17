#pragma once
#include "GraphicsDevice.h"

namespace Luminumbra::Rendering {
struct GBuffer;
struct StaticCallerState;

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
    Skinned
};
struct GBufferProgram {
    const GBufferBegin& stage;
    ProgramHandle program;
    bool diagnostic;
    GBufferProducer producer = GBufferProducer::Terrain;
};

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
private:
    BufferHandle handle_;
};

struct SkinnedDraw {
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
};

namespace Gl {
bool begin_gbuffer(const GBufferBegin&);
bool bind_gbuffer(const GBufferProgram&);
bool draw_skinned(const SkinnedDraw&);
} // namespace Gl

void create_gbuffer(GBuffer&, RenderResourceRegistry&, Extent, bool authored);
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
