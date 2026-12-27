#pragma once

#include "../GraphicsDevice.h"
#include "../Program.h"
#include "../UiBackend.h"
#include "../gl/ResourceTable.h"
#include "ComputeStore.h"
#include "DeviceVk.h"
#include "ImageStore.h"
#include "PassStorage.h"
#include "VulkanGlsl.h"

#include "BlendState.h"
#include "Buffer.h"
#include "DeviceContext.h"
#include "InputLayout.h"
#include "PipelineState.h"

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Luminumbra::Rendering::Rhi {
struct ArrayRange;
struct CausticsDraw;
struct CoverMaps;
struct FoliageInstance;
struct IndexedRange;
struct IndirectRange;
struct ParticleInstance;
struct ParticleMotionHistory;
struct ShadowLayers;
struct StaticGlass;
} // namespace Luminumbra::Rendering::Rhi

namespace Luminumbra::Rendering {
struct WaterDrawItem;
}

namespace Luminumbra::Rendering::Rhi::DiligentBackend {
class TerrainOcclusionVk;

// How the vertex buffers of a mesh feed the numbered inputs of a program.
struct VertexLayout {
    struct Attribute {
        std::uint32_t location = 0, slot = 0, components = 0;
        Diligent::VALUE_TYPE type = Diligent::VT_FLOAT32;
        bool normalized = false;
        std::uint32_t offset = 0;
        bool operator==(const Attribute&) const = default;
    };
    struct Slot {
        std::uint32_t stride = 0;
        bool per_instance = false;
        bool operator==(const Slot&) const = default;
    };
    std::vector<Attribute> attributes;
    std::vector<Slot> slots; // One for each buffer.
    bool strip = false;
    bool operator==(const VertexLayout&) const = default;
};

// Runs whole fullscreen passes, unchanged, on a Vulkan device. It takes the same
// Draw the OpenGL encoder takes. The handles still come from the caller's registry,
// so each one is first tied to the Vulkan object that stands for it. A handle names
// one generation, so a reloaded program or recreated image must be tied again.
//
// Every fullscreen state is implemented. So are the UI, compute, water, waterfalls, particles,
// plants, glass, the terrain, props, animated bodies and distant trees of the scene, static scenes,
// shadows, draws that a pass describes in full, such as ground decals, box decals, and the atlas of
// distant trees. Anything else is refused before a command is recorded, and last_refusal() says
// why.
// What one draw of the distant land reads. All of it belongs to the caller.
struct FarTiles {
    using View = Diligent::RefCntAutoPtr<Diligent::IBufferView>;
    // Packed vertices, their positions as floats, and the numbers 0, 1, 2, ... for instances.
    Diligent::IBuffer *vertices = nullptr, *positions = nullptr, *record_numbers = nullptr;
    Diligent::IBuffer* indices = nullptr;
    std::uint32_t count = 0, first = 0, record = 0;
    std::int32_t base_vertex = 0;
    // Given these, the four numbers above are ignored.
    Diligent::IBuffer* commands = nullptr;
    std::uint32_t command_count = 0;
    Diligent::IBuffer* counts = nullptr; // Null draws every command.
    std::uint64_t count_offset = 0;
    // By OpenGL binding: whole buffers, then parts of buffers.
    std::vector<std::pair<std::uint32_t, Diligent::IBuffer*>> storage;
    std::vector<std::pair<std::uint32_t, View>> ranges;
    bool owned = false; // Sets its own depth test instead of what the pass has.
};

class FullscreenDevice final : public Device,
                               private CommandEncoder,
                               private UniformReceiver,
                               private UiBackend,
                               private RasterStorage {
public:
    explicit FullscreenDevice(DeviceVk& device);

    std::unique_ptr<RegionMesh> create_region(std::span<const VoxelVertex>,
                                              std::span<const u32>) override;
    void create_far_driver(std::unique_ptr<FarVolumeGpuDriver>&) override;

    // Sources with their includes expanded. False leaves the program unknown.
    bool add_program(ProgramHandle program,
                     std::string_view vertex,
                     std::string_view fragment,
                     std::string& error);
    // Gives the handle an empty image like the one the description makes on OpenGL.
    bool create_texture(TextureHandle handle,
                        const Rendering::TextureDesc& desc,
                        std::uint32_t levels = 1);
    void bind_texture(TextureHandle handle,
                      Diligent::ITexture& texture,
                      Filter filter,
                      Wrap wrap = Wrap::Clamp);
    void bind_target(TargetHandle handle, Diligent::ITexture& texture);
    // Images known by handle. An empty depth handle leaves the target without depth.
    bool bind_target(TargetHandle handle, TextureHandle color, TextureHandle depth = {});
    // Several outputs, in their order.
    bool bind_target(TargetHandle handle,
                     std::span<const TextureHandle> colors,
                     TextureHandle depth = {});
    // The same for a target the resolve pass fills through its named outputs.
    void bind_empty_target(TargetHandle handle);
    // Stands for the window. Like every image here, its first row is the lowest one.
    void bind_window(Diligent::ITexture& texture);
    // The same, with a depth image of its size like the one an OpenGL window has.
    bool bind_window(Diligent::ITexture& texture, bool with_depth);
    void clear_window(const std::array<float, 4>& color);
    // A depth image that a pass names on its own.
    bool bind_depth(DepthHandle handle, TextureHandle depth);
    // Four corners as a strip: position in three floats, then two for UV.
    bool bind_quad(GeometryHandle handle, std::span<const float, 20> vertices);
    // Twelve triangles around the camera, position only.
    bool bind_dome(GeometryHandle handle, std::span<const float, 108> vertices);
    // One buffer for each slot of the layout. Without indices the vertices are drawn in order.
    bool bind_mesh(GeometryHandle handle,
                   VertexLayout layout,
                   std::span<const std::span<const std::byte>> buffers,
                   std::span<const std::uint32_t> indices = {});
    // A draw of so many vertices that the program makes from their number alone.
    bool bind_generated(GeometryHandle handle, std::uint32_t vertices);
    // Draws kept in a buffer. Each must fit the geometry, which must be tied first.
    bool bind_commands(BufferHandle handle,
                       GeometryHandle geometry,
                       std::span<const ArrayRange> ranges) override;
    bool bind_commands(BufferHandle handle,
                       GeometryHandle geometry,
                       std::span<const IndexedRange> ranges) override;
    // The images a mesh brings along. The mesh must be tied first; either may be empty.
    bool bind_mesh_maps(GeometryHandle handle, TextureHandle base, TextureHandle emission);
    // The joint matrices kept from the frame before, the whole buffer. A skinned draw
    // finds its own by the offset that the registry remembers.
    bool bind_palette_history(std::span<const std::byte> matrices);
    // The billboards of one ring slot. Both spans are equally long.
    bool write_particles(GeometryHandle handle,
                         std::size_t ring,
                         std::span<const ParticleInstance> instances,
                         std::span<const ParticleMotionHistory> history) override;
    // The plants that the CPU placed. A compute pass can place them instead.
    bool write_foliage(GeometryHandle handle, std::span<const FoliageInstance> blades) override;

    // The sources of a plant program that is tied already. Its draws can then report where
    // they put their vertices. False if they cannot, and the plants are drawn without that.
    bool add_foliage_feedback(ProgramHandle program,
                              std::string_view vertex,
                              std::string_view fragment,
                              std::string& error);

    // Draws distant land with the program and target of the open terrain pass.
    bool draw_far_tiles(const FarTiles& tiles);

    // Commands that a compute pass wrote in place of those of a submission: as many at most
    // for each bucket, in the same places, and how many there are.
    struct CulledTerrain {
        Diligent::IBuffer *commands = nullptr, *counts = nullptr;
    };
    bool draw_culled_terrain(const TerrainDraw& draw, const CulledTerrain& culled);
    // The layer of the shadow that terrain now goes to. Negative outside a shadow.
    int terrain_layer() const {
        return terrain_ ? terrain_->step.layer : -1;
    }
    bool counts_commands() const;
    bool prepare_occlusion(TerrainStream& stream,
                           const std::filesystem::path& root,
                           bool enabled) override;
    DeviceVk& vulkan() {
        return device_;
    }
    // Set only while the ladder of the distant land is submitted.
    TerrainOcclusionVk* far_culler = nullptr;

    // Null if the handle was never tied.
    Diligent::ITexture* texture(TextureHandle handle) const;
    // Null unless the mesh is known. Every kind of mesh has vertices, but not indices.
    Diligent::IBuffer* vertex_buffer(GeometryHandle handle) const;
    Diligent::IBuffer* index_buffer(GeometryHandle handle) const;
    ImageStore& images() {
        return images_;
    }
    ComputeStore& compute() {
        return compute_;
    }

    std::unique_ptr<ReadbackSlots> create_readback(std::size_t bytes, std::size_t slots) override;
    Capabilities capabilities() const override;
    std::string loss() const override {
        return device_.loss();
    }
    CommandEncoder& graphics() override {
        return *this;
    }
    UniformReceiver* uniforms() override {
        return this;
    }
    UiBackend* ui() override {
        return this;
    }
    PassResources* resources() override {
        return &storage_;
    }
    const std::string& last_refusal() const {
        return refusal_;
    }
    std::uint64_t draws() const {
        return draws_;
    }

private:
    template<class T>
    using Ref = Diligent::RefCntAutoPtr<T>;

    // How one output joins what is already there.
    struct Blending {
        bool enabled = false;
        Diligent::BLEND_FACTOR source{}, destination{}, source_alpha{}, destination_alpha{};
        std::uint8_t mask = 0xf;
        Diligent::BLEND_OPERATION alpha_operation = Diligent::BLEND_OPERATION_ADD;
        bool operator==(const Blending&) const = default;
    };
    enum class DepthTest {
        None,
        Greater,
        GreaterEqual,
        Less,
        Always
    };
    // Which sides of a triangle are dropped. Mirrored says that the front is clockwise
    // on OpenGL.
    enum class Cull {
        None,
        Back,
        BackMirrored,
        Front
    };
    // Six for the scene, one more for its diagnostics.
    static constexpr std::size_t max_outputs = 7;
    // Fixed state, and the key of a pipeline together with the program.
    struct State {
        std::array<Diligent::TEXTURE_FORMAT, max_outputs> formats{};
        Diligent::TEXTURE_FORMAT depth_format{};
        std::array<Blending, max_outputs> blending{};
        std::uint32_t first_output = 0; // Outputs of the shader before this one are dropped.
        DepthTest depth_test = DepthTest::None;
        bool depth_write = false;
        bool lines = false; // Only the edges of the triangles.
        int depth_bias = 0;
        float slope_bias = 0;
        Cull cull = Cull::None;
        UiState::Stencil stencil = UiState::Stencil::Off;
        bool scissored = false;
        std::uint32_t samples = 1;
        VertexLayout layout; // Without slots the program makes its own vertices.
        // Undefined leaves the choice between triangles and a strip to the layout.
        Diligent::PRIMITIVE_TOPOLOGY topology = Diligent::PRIMITIVE_TOPOLOGY_UNDEFINED;

        bool operator==(const State&) const = default;
    };
    struct Pipeline {
        State key;
        Ref<Diligent::IPipelineState> state;
    };
    struct Program {
        ProgramHandle handle;
        VulkanProgram source;
        Ref<Diligent::IShader> vertex, fragment;
        Ref<Diligent::IBuffer> uniforms;
        // OpenGL programs keep uniform values between draws, so this does too.
        std::vector<std::byte> values;
        std::vector<Pipeline> pipelines;
    };
    struct Geometry {
        GeometryHandle handle;
        VertexLayout layout;
        std::vector<Ref<Diligent::IBuffer>> vertices;
        Ref<Diligent::IBuffer> indices;
        std::uint32_t count = 0; // Indices if there are any, else vertices.
        std::uint32_t vertex_count = 0;
        std::uint32_t lowest = 0, highest = 0; // The indices found when it was tied.
        TextureHandle base{}, emission{};
        bool owns_maps = false; // Nobody else knows the two images.
    };
    // One draw or copy with nothing left to decide. Recording it cannot fail.
    struct Step {
        State state;
        std::array<Diligent::ITexture*, max_outputs> outputs{};
        Diligent::ITexture* depth = nullptr;
        std::array<const float*, max_outputs> clears{};
        bool clear_depth = false;
        float cleared_depth = 0; // Reversed, so this is the furthest.
        float furthest_depth = 1;
        int layer = -1; // Of array images. Otherwise the whole image is attached.
        Extent extent{};
        std::uint32_t left = 0, bottom = 0; // Where the extent starts.
        // The UI may place its viewport anywhere, even partly outside the target.
        std::optional<Diligent::Viewport> viewport;
        std::optional<Diligent::Rect> scissor;
        std::uint32_t stencil_reference = 0;
        float blend_factor = 1;
        std::vector<Diligent::IBuffer*> vertices;
        Diligent::IBuffer* indices = nullptr;
        std::uint32_t count = 0, first = 0, instances = 1;
        std::int32_t base_vertex = 0;
        std::uint32_t first_instance = 0;
        // Commands made on the GPU. They replace the three numbers above.
        struct Indirect {
            Diligent::IBuffer* commands = nullptr;
            Diligent::IBuffer* counts = nullptr; // Null draws every command there is room for.
            std::uint64_t offset = 0, count_offset = 0;
            std::uint32_t capacity = 0, stride = 0; // No stride means packed commands.
        } indirect;
        // What the storage blocks of the program read, by OpenGL binding. A block that
        // is left out reads zeros.
        std::vector<std::pair<std::uint32_t, Diligent::IBuffer*>> storage;
        // Parts of buffers, which count before the whole ones.
        std::vector<std::pair<std::uint32_t, Ref<Diligent::IBufferView>>> ranges;
        // OpenGL gives (0, 0, 0, 1) to an attribute that a mesh lacks. A pass that relies
        // on it says so. Elsewhere a missing attribute is a mistake.
        bool fill_attributes = false;
        // Data made for this draw alone.
        std::vector<Ref<Diligent::IBuffer>> owned;
        // Filled in by prepare().
        Diligent::IPipelineState* pipeline = nullptr;
        Ref<Diligent::IShaderResourceBinding> resources;
        Diligent::IBuffer* uniforms = nullptr;
        std::vector<std::byte> values;
        std::vector<Ref<Diligent::ITextureView>> layer_views; // The outputs, then the depth.
        // A copy has these and no pipeline. Its extent is the copied region.
        Diligent::ITexture* source = nullptr;
        Diligent::ITexture* destination = nullptr;
        bool resolves = false; // Averages the samples of the source.
    };
    // One slot for each frame in flight. A slot is always written whole.
    struct ParticleRing {
        Ref<Diligent::IBuffer> instances, history;
        std::uint32_t count = 0;
    };
    struct Particles {
        GeometryHandle handle;
        std::vector<ParticleRing> rings;
    };
    struct Foliage {
        GeometryHandle handle;
        Ref<Diligent::IBuffer> blades;
        std::uint32_t count = 0;
    };
    // Commands that were checked against one geometry when they were made.
    struct Commands {
        BufferHandle handle;
        GeometryHandle geometry;
        bool indexed = false;
        bool moves_instances = false; // Some start at a later instance than the first.
        std::uint64_t bytes = 0;
        Ref<Diligent::IBuffer> buffer;
    };
    // The two images that gather the panes of a frame. They follow the size of the draw.
    struct GlassImages {
        TargetHandle handle;
        Ref<Diligent::ITexture> accum, reveal;
    };
    // Where shadow casters draw while the callbacks of a shadow draw run.
    struct ShadowLayerTarget {
        Diligent::ITexture* depth = nullptr;
        int layer = 0;
        Extent extent{};
        bool cull = false; // What the caller of the shadow draw had.
    };
    // The meshes and images of one static scene, for the pass that owns the identity.
    struct StaticSet;
    struct StaticUploads;
    StaticSet& static_set(StaticResources& resources);
    // What one DecalBoxDraw keeps on OpenGL.
    struct DecalSet;
    using Views = std::vector<Ref<Diligent::ITextureView>>;
    using Steps = std::vector<Step>;
    struct TerrainState {
        ProgramHandle program;
        Step step;
        Views views;
        std::vector<Ref<Diligent::ITexture>> images; // Keeps those of the step alive.
    };

    static constexpr std::uint32_t triangle_vertices = 3;
    static constexpr std::uint32_t quad_vertices = 4;
    static constexpr std::uint32_t dome_vertices = 36;

    bool refuse(std::string reason);
    // Tells an attached diagnostic capture which program its next identity is for.
    static void name_program(ProgramHandle program);
    // Runs a plan with this device current. If it fails, the program keeps its values.
    template<class Plan>
    bool run(Program& program, const Plan& plan) {
        const auto kept = program.values;
        parameter_error_.clear();
        const DeviceScope scope(*this);
        name_program(program.handle);
        Steps steps;
        if (!plan(steps) || (!parameter_error_.empty() && !refuse(parameter_error_)) ||
            !record(steps)) {
            program.values = kept;
            return false;
        }
        return true;
    }
    // Gives the step a buffer of its own. Null if it cannot be made.
    Diligent::IBuffer*
    own(Step& step, std::span<const std::byte> bytes, Diligent::BIND_FLAGS use, const char* label);
    bool fill_attributes(const Program& program, Step& step);
    // Draws the whole of a mesh, which the caller may then shorten.
    static void use(const Geometry& geometry, Step& step);
    // Storage that a program writes is refused unless the caller says it has a place for it.
    bool link(Program& program, std::string& error, bool writes = false);
    bool link(ProgramHandle program,
              const GraphicsProgramDesc& desc,
              ReflectedLayout& reflection,
              std::string& error) override;
    void unlink(ProgramHandle program) override;
    bool keep_mesh(GeometryHandle mesh, MeshShape shape, std::span<const float> corners) override;
    bool keep_lit_mesh(GeometryHandle mesh, std::span<const float> corners);
    bool change_mesh(GeometryHandle mesh,
                     std::size_t first_float,
                     std::span<const float> corners) override;
    bool keep_scene_mesh(GeometryHandle handle, const SceneMesh& mesh) override;
    TextureHandle keep_map(const StaticTextureBinding& map);
    bool keep_plants(GeometryHandle mesh,
                     Diligent::IBuffer& vertices,
                     std::uint32_t vertex_count,
                     std::span<const std::uint32_t> indices) override;
    void drop_mesh(GeometryHandle mesh) override;
    void drop_target(TargetHandle target) override;
    void drop_commands(BufferHandle handle) override;
    bool keep_ground(GeometryHandle mesh, std::uint32_t vertices, std::uint32_t indices) override;
    bool fill_ground(GeometryHandle mesh,
                     std::uint32_t first_vertex,
                     std::span<const VoxelVertex> vertices,
                     std::uint32_t first_index,
                     std::span<const std::uint32_t> indices) override;
    bool reserve_palette_history(std::size_t bytes) override;
    Diligent::ITexture* window_image() const override {
        return window_.color;
    }
    bool write_palette_history(std::size_t offset, std::span<const std::byte> data) override;
    // A program of this device that covers the target with one triangle.
    bool make_internal(Program& program, std::string_view fragment, const char* what);
    // The window, or a target by its handle. Null if there is none.
    const ImageStore::Target* output(TargetHandle handle, bool window) const;
    void
    set_uniform(ProgramHandle program, std::string_view name, const UniformWrite& value) override;
    std::vector<UniformRead> read_uniforms(ProgramHandle program) const override;
    std::vector<UniformValues> save_uniforms() const override;
    void restore_uniforms(std::span<const UniformValues> saved) noexcept override;
    // For the programs of this device, which no pass has a handle for.
    static void assign(Program& program, std::string_view name, const UniformWrite& value);
    Diligent::IPipelineState* pipeline(Program& program, const State& key);
    bool
    resolve_inputs(const Program& program, std::span<const SampledTexture> textures, Views& views);
    // False if the pass gave a parameter of the wrong type.
    bool set_parameters(Program& program, const ParameterWriter& write);
    bool resolve_masks(const TransparencyMasks& masks, Extent extent, bool writes, Step& step);
    // An image for every sampler, black until the pass gives a real one.
    bool empty_views(const Program& program, Views& views);
    static void
    give(const Program& program, Views& views, std::string_view name, Diligent::ITextureView* view);
    // Checks the attachments, then makes the pipeline and bindings.
    bool prepare(Program& program, const Views& views, Step step, Steps& steps);
    std::optional<std::size_t> diagnostic_output(TargetHandle handle, const Step& step) const;
    void add_identities(const Program& program, Step& step);
    void add_surface(const Program& program, Step& step);
    // A plain copy if size and format allow it, else a draw that scales.
    bool copy_image(Diligent::ITexture* from,
                    Extent from_extent,
                    Diligent::ITexture* to,
                    Extent to_extent,
                    Filter filter,
                    const float* clear,
                    Steps& steps);
    bool
    copy_depth_image(Diligent::ITexture* from, Diligent::ITexture* to, Extent extent, Steps& steps);
    bool plan(const Draw& draw, Program& program, const ImageStore::Target& target, Steps& steps);
    bool plan_resolve(const Draw& draw,
                      Program& program,
                      const Resolve& state,
                      const Views& views,
                      const Step& base,
                      Steps& steps);
    bool plan_caustics(const CausticsDraw& draw, Steps& steps);
    bool plan_water(const WaterDraw& draw, Diligent::ITexture* visibility, Steps& steps);
    bool plan_water_motion(const WaterDraw& draw, const Step& base, Steps& steps);
    bool plan_water_items(const WaterDraw& draw,
                          Program& program,
                          const Views& views,
                          const Step& base,
                          Steps& steps,
                          void (*attribute)(const WaterDrawItem&) = nullptr);
    bool plan_waterfalls(const WaterfallDraw& draw, Program& program, Steps& steps);
    bool plan_particles(const ParticleDraw& draw, Program& program, Steps& steps);
    bool set_ramps(Program& program, std::span<const u32> packed);
    // The page parameters and the three images of the cover surface, if the program reads them.
    bool set_cover(Program& program, const CoverMaps& cover);
    bool give_cover(const Program& program, Views& views, const FoliageDraw& draw);
    bool plan_blades(const FoliageDraw& draw, Step& step);
    bool plan_foliage(const FoliageDraw& draw, Program& program, Steps& steps, bool& captures);
    bool plan_foliage_feedback(const FoliageDraw& draw, const Step& whole, Steps& steps);
    const GlassImages* glass_images(TargetHandle handle, Extent extent);
    bool plan_glass(const GlassAccum& draw, Program& program, Steps& steps);
    bool plan_glass_meshes(
        const GlassAccum& draw, Program& program, const Views& views, Step& next, Steps& steps);
    bool plan_glass_resolve(const GlassResolve& draw, Program& program, Steps& steps);
    bool gbuffer_step(const GBufferBegin& stage, Step& step);
    bool gbuffer_views(const GBufferProgram& command, const Program& program, Views& views);
    bool plan_instances(const InstanceDraw& draw, Program& program, Steps& steps);
    bool plan_indirect(const InstanceDraw& draw, Step step, Steps& steps, Program&, const Views&);
    bool plan_skinned(const SkinnedDraw& draw, Program& program, Steps& steps);
    bool plan_impostors(const ImpostorDraw& draw, Program& program, Steps& steps);
    static glm::mat4 light_space(const glm::mat4& matrix);
    static bool has_parameter(const Program* program, std::string_view name, UniformType type);
    bool check_shadow_layers(const ShadowLayers& draw);
    bool check_shadow(const ShadowDraw& draw);
    bool draw_shadow_depth(const ShadowLayers& draw, TextureHandle image);
    bool plan_shadow_tint(const ShadowDraw& draw, Program* program, Steps& steps);
    void keep_terrain(ProgramHandle program, Step step, Views views);
    bool plan_terrain(const TerrainDraw& draw,
                      const CulledTerrain& culled,
                      Program& program,
                      Steps& steps);
    bool plan_far_tiles(const FarTiles& tiles, Program& program, Steps& steps);
    // Whether the device takes so many indexed draws from one buffer.
    bool takes_commands(std::size_t count);
    // A step that draws depth alone into the current layer of the shadow.
    bool caster_step(Step& step);
    bool caster_step(const Geometry* mesh, std::uint32_t indices, Step& step);
    bool plan_casters(const CasterDraw& draw, Program& program, Steps& steps);
    bool plan_skinned_caster(const SkinnedCasterDraw& draw, Program& program, Steps& steps);
    // The first output, or the depth image of a draw without outputs.
    static Diligent::ITexture* any_attachment(const Step& step) {
        return step.outputs[0] ? step.outputs[0] : step.depth;
    }
    bool make_layer_views(Step& step);
    static bool fits(const Geometry& geometry, const ArrayRange& range);
    static bool fits(const Geometry& geometry, const IndexedRange& range);
    template<class Range>
    bool keep_commands(BufferHandle handle, GeometryHandle geometry, std::span<const Range> ranges);
    bool select(const Geometry& geometry, const ArrayRange& range, Step& step);
    bool select(const Geometry& geometry, const IndexedRange& range, Step& step);
    bool select(const Geometry& geometry, const IndirectRange& range, Step& step);
    bool scene_target(const SceneDraw& draw, Step& step);
    bool plan_scene(const SceneDraw& draw, Program& program, Steps& steps);
    bool plan_static(const StaticBatch& batch,
                     Program& program,
                     Steps& steps,
                     StaticUploads& uploads);
    bool plan_static_casters(const StaticCasterBatch& batch, Program& program, Steps& steps);
    bool plan_static_glass(
        const StaticGlass& glass, Program& program, const Views& views, Step& next, Steps& steps);
    std::uint32_t plan_decals(const DecalBoxes& command, Program& program, Steps& steps);
    bool atlas_steps(const AtlasBake& bake,
                     Diligent::ITexture* albedo,
                     Diligent::ITexture* normal,
                     Diligent::ITexture* depth,
                     Steps& steps);
    // False, with nothing recorded, once the device is lost.
    [[nodiscard]] bool record(const Steps& steps);

    bool add_ui_program(ProgramHandle program,
                        std::string_view vertex,
                        std::string_view fragment,
                        std::string& error) override;
    void set_ui_parameter(ProgramHandle program,
                          std::string_view name,
                          std::span<const float> values) override;
    void set_ui_parameter(ProgramHandle program, std::string_view name, int value) override;
    bool create_ui_mesh(GeometryHandle mesh,
                        std::span<const std::byte> vertices,
                        std::span<const int> indices) override;
    bool create_ui_texture(TextureHandle handle,
                           std::span<const unsigned char> pixels,
                           int width,
                           int height) override;
    bool create_ui_layer(const Layer& layer) override;
    void release_ui(GeometryHandle mesh) override;
    void release_ui(TextureHandle image) override;
    void release_ui(DepthHandle stencil) override;
    void release_ui(TargetHandle target) override;
    void clear_image(Diligent::ITexture& image);
    bool ui_step(TargetHandle handle, bool window, const UiState& state, Step& step);
    static void limit(const UiState::Area& area, Step& step);
    static bool empty_scissor(const Step& step) {
        return step.scissor && !step.scissor->IsValid();
    }
    static bool same_extent(const Diligent::ITexture& one, const Diligent::ITexture& other) {
        return one.GetDesc().Width == other.GetDesc().Width &&
               one.GetDesc().Height == other.GetDesc().Height;
    }

    bool draw(const Draw& draw) override;
    bool draw_ui(const UiDraw&) override;
    bool clear_ui(const UiClear&) override;
    bool copy_ui(const UiCopy&) override;
    bool dispatch(const ComputeDispatch&) override;
    bool present(const Blit&) override;
    bool copy_depth(const Blit&, bool) override;
    bool copy_color(const RenderResourceRegistry&, TargetHandle, TextureHandle, Extent) override;
    bool draw_shadow(const ShadowDraw&) override;
    bool draw_local_shadow(const LocalShadowDraw&) override;
    bool draw_static(const StaticBatch&) override;
    void prepare_static_casters(const StaticPreparation&) override;
    bool draw_static_casters(const StaticCasterBatch&) override;
    FoliageResult draw_foliage(const FoliageDraw&) override;
    bool draw_scene(const SceneDraw&) override;
    bool draw_particles(const ParticleDraw&) override;
    bool draw_waterfalls(const WaterfallDraw&) override;
    WaterResult draw_water(const WaterDraw&) override;
    BakedAtlas bake_atlas(const AtlasBake&, std::string& error) override;
    std::uint32_t draw_decal_boxes(const DecalBoxes&) override;
    bool begin_gbuffer(const GBufferBegin&) override;
    bool bind_gbuffer(const GBufferProgram&) override;
    bool draw_skinned(const SkinnedDraw&) override;
    bool draw_skinned_caster(const SkinnedCasterDraw&) override;
    bool draw_instances(const InstanceDraw&) override;
    bool draw_casters(const CasterDraw&) override;
    bool draw_impostors(const ImpostorDraw&) override;
    bool draw_terrain(const TerrainDraw&) override;
    bool draw_region(const RegionMesh&, u32 count) override;
    bool draw_lines(const LineDraw&) override;
    bool draw_glass(const GlassAccum&) override;
    bool resolve_glass(const GlassResolve&) override;

    DeviceVk& device_;
    ImageStore images_;
    ComputeStore compute_;
    PassStorage storage_;
    std::vector<Program> programs_, foliage_feedback_;
    ResourceTable handles_; // Only this object knows them, so no other handle can collide.
    BufferHandle captured_vertices_;
    std::vector<Geometry> geometry_;
    std::vector<Particles> particles_;
    std::vector<Foliage> foliage_;
    std::vector<Commands> commands_;
    std::vector<GlassImages> glass_;
    std::vector<std::shared_ptr<StaticSet>> static_sets_;
    std::vector<std::shared_ptr<DecalSet>> decal_sets_;
    Ref<Diligent::IBuffer> default_attributes_, zeros_; // Built on first use.
    std::vector<std::byte> palette_history_;
    std::optional<ShadowLayerTarget> shadow_;
    std::optional<TerrainState> terrain_;             // Set while a pass may draw terrain.
    Program scaled_copy_, atlas_, ui_fill_, ui_copy_; // Built on first use.
    ImageStore::Target window_;
    Ref<Diligent::ITexture> resolved_; // One UI layer after its samples were averaged.
    std::string ui_error_;             // Of a parameter set since the last UI draw.
    std::string parameter_error_;
    std::string refusal_;
    std::uint64_t draws_ = 0;
};

} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
