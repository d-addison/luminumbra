#pragma once

#include "../DrawHistory.h"
#include "../RenderResourceHandles.h"
#include "RhiBackend.h"

#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>

namespace Luminumbra {
struct VoxelVertex;
}

namespace Luminumbra::Rendering {
struct StaticCasterGroup;
class FarVolumeGpuDriver;
class RenderResourceRegistry;

namespace Rhi {
class UiBackend;
class UniformReceiver;
class PassResources;
class TerrainStream;

struct Capabilities {
    Backend backend;
    u32 fragment_texture_slots;
    bool sampled_volume;
};

// Layout order, with an explicit binding for sparse or reordered sets.
struct SampledTexture {
    std::string_view name;
    TextureHandle texture;
    ViewDimension dimension = ViewDimension::Image2D;
    bool allow_unbound = false;
    int binding = -1;
};

void set_uniform(ProgramHandle, std::string_view, std::span<const Vec3>);

struct Parameter {
    std::string_view name;
    std::variant<int, float, Vec2, Vec3, Mat4, std::span<const Vec3>> value;
};

enum class Blend {
    Additive,
    SourceAlpha
};
enum class BindingExit {
    Keep,
    Unbind
};
struct Extent {
    u32 width, height;
};

// A window is always explicit. An empty or retired offscreen target must
// never redirect a rejected operation to the window.
struct Presentation {
    static constexpr HistoryClass history_class = HistoryClass::Other;

    bool window;
    bool over = false; // Blends by alpha over what is there, which keeps its own alpha.
};
struct ClearColor {
    static constexpr HistoryClass history_class = HistoryClass::Other;

    bool set_viewport;
    Extent restore_viewport{};
    unsigned exit_binding = 0;
};
struct Resolve {
    static constexpr HistoryClass history_class = HistoryClass::Other;

    TextureHandle output;
    TargetHandle copy_to;
    Extent copy_extent;
    TextureHandle disocclusion{};
    TextureHandle depth_history{}; // Replay writes only scratch color.
};
struct Deferred {
    static constexpr HistoryClass history_class = HistoryClass::Other;

    bool depth_enabled;
    TargetHandle copy_depth_from{};
    TextureHandle second_color{};
    ProgramHandle second_output_program{};
    TextureHandle retained_array{};
};
struct Dome {
    static constexpr HistoryClass history_class = HistoryClass::Sky;

    bool cull_enabled;
    bool inherited_target;
    bool reduced;
};
struct Composite {
    static constexpr HistoryClass history_class = HistoryClass::Sky;
};
struct Overlay {
    static constexpr HistoryClass history_class = HistoryClass::Transparent;

    // When present, first copy the destination color for sampling.
    TextureHandle snapshot{};
    TextureHandle retained_position{};
};
using DrawState =
    std::variant<Blend, ClearColor, Resolve, Deferred, Dome, Composite, Overlay, Presentation>;

// Large indexed parameter sets use the same immediate Shader setters as the
// small spans. Invoke only after validation and binding the selected program.
// The encoder never retains the callable or allocates a closure.
class ParameterWriter {
public:
    ParameterWriter() = default;
    template<class F>
    explicit ParameterWriter(const F& write)
        : data_(&write)
        , write_([](const void* data, ProgramHandle program) {
            (*static_cast<const F*>(data))(program);
        }) {}
    void operator()(ProgramHandle program) const {
        if (write_)
            write_(data_, program);
    }

    explicit operator bool() const {
        return write_ != nullptr;
    }

private:
    const void* data_ = nullptr;
    void (*write_)(const void*, ProgramHandle) = nullptr;
};

// Handles select a specific generation. All spans are consumed synchronously.
struct Draw {
    ProgramHandle program;
    const RenderResourceRegistry& resources;
    TargetHandle target;
    u32 width;
    u32 height;
    GeometryHandle geometry;
    DrawState state;
    BindingExit binding_exit;
    std::span<const SampledTexture> textures;
    std::span<const Parameter> parameters{};
    ParameterWriter write{};
    TransparencyMasks transparency{};

    HistoryClass history_class() const {
        return std::visit(
            []<class State>(const State&) {
                if constexpr (std::is_same_v<State, Blend>)
                    return HistoryClass::Transparent;
                else
                    return State::history_class;
            },
            state);
    }
};

// How the canvas draws. OpenGL already has all of it set.
struct UiState {
    struct Area {
        int left = 0, bottom = 0, width = 0, height = 0;
    };
    enum class Blend {
        Off,
        Premultiplied,
        Factor // Scales the image by the factor and drops what is there.
    };
    enum class Stencil {
        Off,
        Any,     // Draws everywhere.
        Equal,   // Draws where the stencil holds the reference.
        Replace, // Sets the stencil to one, and draws no color.
        Increase // Adds one to the stencil, and draws no color.
    };
    Area viewport;
    bool scissored = false;
    Area scissor;
    Blend blend = Blend::Off;
    float factor = 1;
    Stencil stencil = Stencil::Off;
    int reference = 0;
};

// Indexed, premultiplied UI in an active layer or the explicit window.
// The UI pass selects its program and sets loose parameters before submission.
struct UiDraw {
    static constexpr HistoryClass history_class = HistoryClass::Other;

    const RenderResourceRegistry& resources;
    ProgramHandle program;
    GeometryHandle geometry;
    int index_count;
    TargetHandle target;
    bool window;
    TextureHandle image;
    TextureHandle mask;
    bool keep_image = false;
    UiState state{};
    int first_index = 0;
};

// Clears one part of a layer or of the window. The scissor limits it.
struct UiClear {
    const RenderResourceRegistry& resources;
    TargetHandle target;
    bool window;
    enum class Part {
        Transparent,
        OpaqueBlack,
        Stencil
    } part;
    UiState state{};
};

// Copies the color of a layer. Edges that are the wrong way round flip the image.
struct UiCopy {
    struct Edges {
        int left, bottom, right, top;
    };
    const RenderResourceRegistry& resources;
    TargetHandle source;
    // One of the two. The scissor limits a copy to a layer. A copy to a texture keeps the
    // size and starts at the lower left corner of both.
    TargetHandle destination;
    TextureHandle texture;
    Edges from, to;
    bool linear = false;
    UiState state{};
};

struct Blit {
    const RenderResourceRegistry& resources;
    TargetHandle source, destination;
    Extent from, to;
    bool window = false;
};

struct ComputeDispatch;
struct SceneDraw;
struct ShadowDraw;
struct LocalShadowDraw;
struct LineDraw;
struct ParticleDraw;
struct WaterfallDraw;
struct WaterDraw;
struct WaterResult;
struct StaticBatch;
class StaticResources;
struct StaticCasterBatch;
struct GBufferBegin;
struct GBufferProgram;
struct SkinnedDraw;
struct SkinnedCasterDraw;
struct InstanceDraw;
struct CasterDraw;
struct ImpostorDraw;
struct TerrainDraw;
struct GlassAccum;
struct GlassResolve;
struct AtlasBake;
struct DecalBoxes;
class BakedAtlas;
struct FoliageDraw;
struct FoliageResult;

// Distant land on a device other than OpenGL. It frees itself.
class RegionMesh {
public:
    virtual ~RegionMesh() = default;
};

// The slots behind an AsyncReadbackRing on a device other than OpenGL. Nothing here waits.
class ReadbackSlots {
public:
    virtual ~ReadbackSlots() = default;
    // False if the device does not know the buffer or the copy does not fit.
    [[nodiscard]] virtual bool copy(std::size_t slot,
                                    BufferHandle source,
                                    std::size_t from,
                                    std::size_t to,
                                    std::size_t bytes) = 0;
    // Ends the copies into a slot.
    virtual void submit(std::size_t slot) = 0;
    // The contents, once the graphics card has finished the copies. Null until then.
    [[nodiscard]] virtual const void* finished(std::size_t slot) = 0;
};

class CommandEncoder {
public:
    virtual ~CommandEncoder() = default;
    // Rejection leaves the current command stream and state untouched.
    [[nodiscard]] virtual bool draw(const Draw& draw) = 0;
    [[nodiscard]] virtual bool draw_ui(const UiDraw& draw) = 0;
    [[nodiscard]] virtual bool clear_ui(const UiClear& clear) = 0;
    [[nodiscard]] virtual bool copy_ui(const UiCopy& copy) = 0;
    [[nodiscard]] bool draw_fullscreen(const Draw& command) {
        return draw(command);
    }
    [[nodiscard]] virtual bool dispatch(const ComputeDispatch& command) = 0;
    [[nodiscard]] virtual bool present(const Blit& blit) = 0;
    [[nodiscard]] virtual bool copy_depth(const Blit& blit, bool already_copied) = 0;
    // Without a source it reads the window, on a device that has no OpenGL.
    [[nodiscard]] virtual bool
    copy_color(const RenderResourceRegistry&, TargetHandle, TextureHandle, Extent) = 0;
    [[nodiscard]] virtual bool draw_shadow(const ShadowDraw& draw) = 0;
    [[nodiscard]] virtual bool draw_local_shadow(const LocalShadowDraw& draw) = 0;
    [[nodiscard]] virtual bool draw_static(const StaticBatch& batch) = 0;
    virtual void prepare_static_casters(StaticResources& resources,
                                        std::span<const StaticCasterGroup> groups) = 0;
    [[nodiscard]] virtual bool draw_static_casters(const StaticCasterBatch& batch) = 0;
    [[nodiscard]] virtual FoliageResult draw_foliage(const FoliageDraw& draw) = 0;
    [[nodiscard]] virtual bool draw_scene(const SceneDraw& draw) = 0;
    [[nodiscard]] virtual bool draw_particles(const ParticleDraw& draw) = 0;
    [[nodiscard]] virtual bool draw_waterfalls(const WaterfallDraw& draw) = 0;
    [[nodiscard]] virtual WaterResult draw_water(const WaterDraw& draw) = 0;
    [[nodiscard]] virtual BakedAtlas bake_atlas(const AtlasBake&, std::string& error) = 0;
    // The number of draws. Zero means that the command was refused or had no decals.
    [[nodiscard]] virtual u32 draw_decal_boxes(const DecalBoxes&) = 0;
    [[nodiscard]] virtual bool begin_gbuffer(const GBufferBegin&) = 0;
    [[nodiscard]] virtual bool bind_gbuffer(const GBufferProgram&) = 0;
    [[nodiscard]] virtual bool draw_skinned(const SkinnedDraw&) = 0;
    [[nodiscard]] virtual bool draw_skinned_caster(const SkinnedCasterDraw&) = 0;
    [[nodiscard]] virtual bool draw_instances(const InstanceDraw&) = 0;
    [[nodiscard]] virtual bool draw_casters(const CasterDraw&) = 0;
    [[nodiscard]] virtual bool draw_impostors(const ImpostorDraw&) = 0;
    [[nodiscard]] virtual bool draw_terrain(const TerrainDraw&) {
        return false;
    }
    // One distant region in the state of the terrain pass, lifted towards the camera.
    // OpenGL draws its regions itself.
    [[nodiscard]] virtual bool draw_region(const RegionMesh&, u32 count) {
        (void)count;
        return false;
    }
    // The lines of the loading screen, to the window. OpenGL draws them itself.
    [[nodiscard]] virtual bool draw_lines(const LineDraw&) {
        return false;
    }
    [[nodiscard]] virtual bool draw_glass(const GlassAccum& draw) = 0;
    [[nodiscard]] virtual bool resolve_glass(const GlassResolve& draw) = 0;
};

class Device {
public:
    virtual ~Device() = default;
    // Null means that the device keeps no regions, as on OpenGL, or that this one failed.
    [[nodiscard]] virtual std::unique_ptr<RegionMesh> create_region(std::span<const VoxelVertex>,
                                                                    std::span<const u32>) {
        return nullptr;
    }
    // Gives the stream what leaves out hidden terrain. OpenGL has its own. False means that
    // the device cannot, and the stream then draws everything. A stream that need not be
    // culled gets it only to count triangles for LUMIN_HIZ_STATS.
    [[nodiscard]] virtual bool
    prepare_occlusion(TerrainStream&, const std::filesystem::path&, bool /*enabled*/) {
        return false;
    }
    // Fills in what stores and draws distant land. OpenGL has its own and leaves it empty.
    virtual void create_far_driver(std::unique_ptr<FarVolumeGpuDriver>&) {}
    // Null on OpenGL, which has its own, or if the memory could not be had.
    [[nodiscard]] virtual std::unique_ptr<ReadbackSlots> create_readback(std::size_t bytes,
                                                                         std::size_t slots) {
        (void)bytes, (void)slots;
        return nullptr;
    }
    [[nodiscard]] virtual Capabilities capabilities() const = 0;
    // Why the device can take no more work. Empty while it works. OpenGL never says so: its
    // context asks for no reset notification.
    [[nodiscard]] virtual std::string loss() const {
        return {};
    }
    virtual CommandEncoder& graphics() = 0;
    // Where set_uniform goes while this device is in use. Null means OpenGL.
    virtual UniformReceiver* uniforms() {
        return nullptr;
    }
    // Null means OpenGL here too.
    virtual UiBackend* ui() {
        return nullptr;
    }
    // Makes what passes own while this device is in use. Null means OpenGL once more.
    virtual PassResources* resources() {
        return nullptr;
    }
};

// The render thread owns the current context. No selection or device creation
// happens here. A client that runs Vulkan has a DeviceScope
// open for as long as its window.
Device& current_device();

// Sends this process's draws to another device until the scope ends. A client without
// OpenGL keeps one for its life. Parity tests run one pass on both backends with it.
class DeviceScope {
public:
    explicit DeviceScope(Device& device);
    ~DeviceScope();
    DeviceScope(const DeviceScope&) = delete;
    DeviceScope& operator=(const DeviceScope&) = delete;

private:
    Device* previous_;
};

} // namespace Rhi
} // namespace Luminumbra::Rendering
