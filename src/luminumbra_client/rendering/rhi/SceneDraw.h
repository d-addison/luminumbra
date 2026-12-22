#pragma once

#include "GraphicsDevice.h"
#include "luminumbra_common/animation/MorphMesh.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace Luminumbra::Rendering {
struct MeshMaps;
struct Vertex;
struct SkinnedVertex;

namespace Rhi {
namespace Gl {
class Resources;
}

// Geometry owns its vertex and element storage. A generated draw uses only
// the vertex ID. All three forms carry an explicit vertex limit.
class SceneGeometry {
public:
    SceneGeometry() = default;
    ~SceneGeometry();
    SceneGeometry(const SceneGeometry&) = delete;
    SceneGeometry& operator=(const SceneGeometry&) = delete;
    SceneGeometry(SceneGeometry&& other) noexcept
        : handle_(std::exchange(other.handle_, {})) {}
    SceneGeometry& operator=(SceneGeometry&& other) noexcept;

    static SceneGeometry upload(std::span<const Vertex>,
                                std::span<const u32> indices = {},
                                std::span<const std::array<std::uint8_t, 4>> wind = {},
                                const MeshMaps* maps = nullptr);
    static SceneGeometry upload(std::span<const SkinnedVertex>,
                                u32 joint_count,
                                std::span<const u32> indices = {},
                                std::span<const luminumbra::animation::MorphDelta> morph = {});
    static SceneGeometry generated(u32 vertices);
    GeometryHandle handle() const {
        return handle_;
    }

private:
    friend class Gl::Resources;
    explicit SceneGeometry(GeometryHandle handle)
        : handle_(handle) {}
    GeometryHandle handle_;
};

// These also describe the tightly packed indirect argument records. first_index
// counts elements, never bytes. Base vertices must keep the uploaded index bounds in range.
struct ArrayRange {
    u32 count, instances = 1, first = 0, base_instance = 0;
};
struct IndexedRange {
    u32 count, instances = 1, first_index = 0;
    std::int32_t base_vertex = 0;
    u32 base_instance = 0;
};

enum class SceneIndexing {
    Arrays,
    Indexed
};
struct IndirectRange {
    BufferHandle commands;
    SceneIndexing indexing;
    std::size_t offset;
    u32 draws;
    u32 stride = 0; // Zero selects tightly packed arguments.
};

// Immutable commands are checked against a particular geometry generation
// before upload. A draw can select a subrange without reading back the GPU.
class SceneCommands {
public:
    SceneCommands() = default;
    ~SceneCommands();
    SceneCommands(const SceneCommands&) = delete;
    SceneCommands& operator=(const SceneCommands&) = delete;
    SceneCommands(SceneCommands&& other) noexcept
        : handle_(std::exchange(other.handle_, {})) {}
    SceneCommands& operator=(SceneCommands&& other) noexcept;
    static SceneCommands upload(GeometryHandle, std::span<const ArrayRange>);
    static SceneCommands upload(GeometryHandle, std::span<const IndexedRange>);
    BufferHandle handle() const {
        return handle_;
    }

private:
    explicit SceneCommands(BufferHandle handle)
        : handle_(handle) {}
    BufferHandle handle_;
};

enum class SceneDestination {
    Offscreen,
    Inherited, // Require this same non-window target and viewport on entry.
    Window,
    // The caller owns the complete stage, including raster state. Keep the
    // last sampled unit active (or the caller's unit for an untextured draw).
    InheritedStage
};
// Normalized attachments take floating point outputs. Integer IDs require
// an explicit matching scalar class. An empty span selects depth only.
enum class SceneColor {
    Float,
    Uint,
    Int
};
struct SceneTarget {
    static constexpr SceneColor default_color = SceneColor::Float;
    TargetHandle framebuffer;
    Extent extent;
    SceneDestination destination = SceneDestination::Offscreen;
    std::span<const SceneColor> colors{&default_color, 1};
    u32 first_color = 0;         // Inherited stages can route output zero to albedo.
    bool diagnostic_ids = false; // Additional sparse integer output at location 6.
};
enum class Topology {
    Triangles,
    TriangleStrip,
    Lines,
    Points
};
enum class DepthTest {
    Disabled,
    Less,
    Greater,
    GreaterEqual,
    Always
};
enum class Cull {
    None,
    Back,
    Front
};
enum class SceneBlend {
    Disabled,
    SourceAlpha,
    Additive,
    SourceAlphaAdditive,
    AccumulateAndReveal
};
struct SceneRaster {
    Topology topology = Topology::Triangles;
    DepthTest depth = DepthTest::Greater;
    bool depth_write = true;
    Cull cull = Cull::Back;
    SceneBlend blend = SceneBlend::Disabled;
};

// The immediate encoder leaves the target, raster state and program bound.
// The VAO and any used indirect buffer exit unbound. Texture units follow binding_exit.
struct SceneDraw {
    HistoryClass history_class;
    const RenderResourceRegistry& resources;
    ProgramHandle program;
    GeometryHandle geometry;
    SceneTarget target;
    std::variant<ArrayRange, IndexedRange, IndirectRange> range;
    SceneRaster raster{};
    std::span<const SampledTexture> textures{};
    BindingExit binding_exit = BindingExit::Keep;
    std::span<const Parameter> parameters{};
    ParameterWriter write{};
    bool preserve_for_replay = false;
};

} // namespace Rhi
} // namespace Luminumbra::Rendering
