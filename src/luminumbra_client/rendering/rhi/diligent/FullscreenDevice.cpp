#include "FullscreenDevice.h"

#include "../../GBufferTargets.h"
#include "../../RenderResourceRegistry.h"
#include "../AtlasBake.h"
#include "../DebugView.h"
#include "../FoliageDraw.h"
#include "../SceneDraw.h"
#include "BuiltinShaders.h"
#include "GlslShader.h"
#include "GpuTimestamps.h"

#include "ShaderResourceBinding.h"
#include "TextureView.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <type_traits>
#include <utility>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {
namespace {
using namespace Diligent;

constexpr float opaque_black[] = {0, 0, 0, 1};
constexpr float no_color[] = {0, 0, 0, 0};

const VertexLayout& quad_layout() {
    static const VertexLayout layout{
        {{0, 0, 3}, {1, 0, 2, VT_FLOAT32, false, 12}}, {{5 * sizeof(float)}}, true};
    return layout;
}
const VertexLayout& dome_layout() {
    static const VertexLayout layout{{{0, 0, 3}}, {{3 * sizeof(float)}}};
    return layout;
}

// Whether the parameter can hold this kind of value.
bool accepts(const UniformField& field, const UniformWrite& value) {
    const auto type = field.type;
    return std::visit(
        [&]<class T>(const T& given) {
            if constexpr (std::is_same_v<T, std::span<const Vec3>>)
                return type == UniformType::Vec3 && given.size() <= std::max(field.count, 1u);
            else if constexpr (std::is_same_v<T, std::span<const glm::vec2>>)
                return type == UniformType::Vec2 && given.size() <= std::max(field.count, 1u);
            else if constexpr (std::is_same_v<T, glm::ivec3>)
                return type == UniformType::IVec3;
            else if constexpr (std::is_same_v<T, glm::uvec4>)
                return type == UniformType::UVec4;
            else if constexpr (std::is_same_v<T, int>)
                return type == UniformType::Int || type == UniformType::Bool;
            else if constexpr (std::is_same_v<T, float>)
                return type == UniformType::Float || type == UniformType::Bool;
            else if constexpr (std::is_same_v<T, glm::vec2>)
                return type == UniformType::Vec2;
            else if constexpr (std::is_same_v<T, glm::vec3>)
                return type == UniformType::Vec3;
            else if constexpr (std::is_same_v<T, glm::vec4>)
                return type == UniformType::Vec4;
            else if constexpr (std::is_same_v<T, glm::mat3>)
                return type == UniformType::Mat3;
            else if constexpr (std::is_same_v<T, glm::mat4>)
                return type == UniformType::Mat4;
            else
                return false; // No shipped shader has a mat2 parameter.
        },
        value);
}

// Array elements and mat3 columns take 16 bytes each in the block.
template<class Columns>
void write_columns(std::byte* destination, const Columns& columns, std::size_t count) {
    for (std::size_t i = 0; i < count; ++i)
        std::memcpy(destination + i * 16,
                    &columns[static_cast<int>(i)],
                    sizeof(columns[static_cast<int>(i)]));
}

void write(std::vector<std::byte>& block, const UniformField& field, const UniformWrite& value) {
    auto* destination = block.data() + field.offset;
    std::visit(
        [&]<class T>(const T& given) {
            if constexpr (std::is_same_v<T, std::span<const Vec3>> ||
                          std::is_same_v<T, std::span<const glm::vec2>>) {
                write_columns(destination, given.data(), given.size());
            } else if constexpr (std::is_same_v<T, glm::mat3>) {
                write_columns(destination, given, 3);
            } else if constexpr (std::is_arithmetic_v<T>) {
                if (field.type == UniformType::Bool) {
                    const std::uint32_t flag = given != T{};
                    std::memcpy(destination, &flag, sizeof(flag));
                } else {
                    std::memcpy(destination, &given, sizeof(given));
                }
            } else {
                std::memcpy(destination, &given, sizeof(given));
            }
        },
        value);
}

bool covers(const ITexture& texture, Extent extent) {
    const auto& desc = texture.GetDesc();
    return extent.width && extent.height && extent.width <= desc.Width &&
           extent.height <= desc.Height;
}
} // namespace

FullscreenDevice::FullscreenDevice(DeviceVk& device)
    : device_(device)
    , images_(device)
    , compute_(device, images_)
    , storage_(device, *this, compute_, images_) {}

Capabilities FullscreenDevice::capabilities() const {
    // Vulkan promises at least sixteen samplers per stage. Diligent hides the limit.
    return {Backend::Vulkan, 16, true};
}

bool FullscreenDevice::add_program(ProgramHandle handle,
                                   std::string_view vertex,
                                   std::string_view fragment,
                                   std::string& error) {
    if (!handle) {
        error = "the program handle is empty";
        return false;
    }
    auto source = to_vulkan(vertex, fragment, error);
    if (!source)
        return false;
    Program program;
    program.handle = handle;
    program.source = std::move(*source);
    if (!link(program, error))
        return false;
    store(programs_, std::move(program));
    return true;
}

bool FullscreenDevice::link(ProgramHandle handle,
                            const GraphicsProgramDesc& desc,
                            ReflectedLayout& reflection,
                            std::string& error) {
    if (!desc.geometry.empty()) {
        error = "geometry shaders are not supported on Vulkan";
        return false;
    }
    if (!add_program(handle, desc.vertex, desc.fragment, error))
        return false;
    // Only plants report where they put their vertices.
    if (!desc.feedback_varyings.empty() &&
        !add_foliage_feedback(handle, desc.vertex, desc.fragment, error)) {
        unlink(handle);
        return false;
    }
    reflection = reflect(lookup(programs_, handle)->source);
    return true;
}

void FullscreenDevice::unlink(ProgramHandle handle) {
    const auto same = [&](const Program& program) {
        return program.handle == handle;
    };
    std::erase_if(programs_, same);
    std::erase_if(foliage_feedback_, same);
}

bool FullscreenDevice::reserve_palette_history(std::size_t bytes) {
    palette_history_.assign(bytes, {});
    palette_history_.shrink_to_fit();
    return true;
}

bool FullscreenDevice::write_palette_history(std::size_t offset, std::span<const std::byte> data) {
    if (offset > palette_history_.size() || data.size() > palette_history_.size() - offset)
        return false;
    std::ranges::copy(data, palette_history_.begin() + static_cast<std::ptrdiff_t>(offset));
    return true;
}

bool FullscreenDevice::link(Program& program, std::string& error, bool writes) {
    if (program.source.samplers.size() > capabilities().fragment_texture_slots) {
        error = "the program samples too many images";
        return false;
    }
    const auto readable = [](const BufferField& buffer) {
        return buffer.read_only || buffer.uniform;
    };
    if ((!writes && !std::ranges::all_of(program.source.buffers, readable)) ||
        !program.source.images.empty()) {
        error = "a draw can only read its storage buffers, and cannot use storage images";
        return false;
    }
    auto& device = device_.device();
    // Vulkan ties this input to the geometry shader feature.
    if (program.source.fragment.find("gl_PrimitiveID") != std::string::npos &&
        device.GetDeviceInfo().Features.GeometryShaders != DEVICE_FEATURE_STATE_ENABLED) {
        error = "the program numbers its triangles, and this device cannot";
        return false;
    }
    program.vertex = compile_glsl(
        device_, SHADER_TYPE_VERTEX, "Fullscreen vertex", program.source.vertex, error);
    if (program.vertex)
        program.fragment = compile_glsl(
            device_, SHADER_TYPE_PIXEL, "Fullscreen fragment", program.source.fragment, error);
    if (!program.vertex || !program.fragment)
        return false;
    program.values = program.source.defaults;
    if (!program.values.empty()) {
        BufferDesc desc;
        desc.Name = VulkanProgram::block_name;
        desc.Size = program.values.size();
        desc.BindFlags = BIND_UNIFORM_BUFFER;
        desc.Usage = USAGE_DEFAULT;
        device.CreateBuffer(desc, nullptr, &program.uniforms);
        if (!program.uniforms) {
            error = "the uniform buffer could not be created";
            return false;
        }
    }
    return true;
}

bool FullscreenDevice::make_internal(Program& program,
                                     std::string_view fragment,
                                     const char* what) {
    if (program.fragment)
        return true;
    std::string error;
    auto source = to_vulkan(scaled_vertex, fragment, error);
    if (source)
        program.source = std::move(*source);
    return (source && link(program, error)) || refuse(std::string(what) + ": " + error);
}

bool FullscreenDevice::create_texture(TextureHandle handle,
                                      const Rendering::TextureDesc& desc,
                                      std::uint32_t levels) {
    return images_.create(handle, desc, levels);
}

void FullscreenDevice::bind_texture(TextureHandle handle,
                                    Diligent::ITexture& texture,
                                    Filter filter,
                                    Wrap wrap) {
    images_.bind(handle, texture, filter, wrap);
}

void FullscreenDevice::bind_target(TargetHandle handle, Diligent::ITexture& texture) {
    images_.bind(handle, &texture, nullptr);
}

bool FullscreenDevice::bind_target(TargetHandle handle, TextureHandle color, TextureHandle depth) {
    auto* first = texture(color);
    auto* second = texture(depth);
    if (!handle || (color && !first) || (depth && !second) || (!first && !second))
        return false;
    images_.bind(handle, first, second);
    return true;
}

bool FullscreenDevice::bind_target(TargetHandle handle,
                                   std::span<const TextureHandle> colors,
                                   TextureHandle depth) {
    auto* furthest = texture(depth);
    std::vector<ITexture*> outputs;
    for (const auto color : colors)
        outputs.push_back(texture(color));
    if (!handle || (depth && !furthest) || (outputs.empty() && !furthest) ||
        std::ranges::find(outputs, nullptr) != outputs.end())
        return false;
    images_.bind(handle, outputs, furthest);
    return true;
}

void FullscreenDevice::bind_window(Diligent::ITexture& texture) {
    window_.color = Ref<ITexture>(&texture);
    window_.depth.Release();
}
bool FullscreenDevice::bind_window(Diligent::ITexture& texture, bool with_depth) {
    bind_window(texture);
    if (!with_depth)
        return true;
    Diligent::TextureDesc desc;
    desc.Name = "Window depth";
    desc.Type = RESOURCE_DIM_TEX_2D;
    desc.Width = texture.GetDesc().Width;
    desc.Height = texture.GetDesc().Height;
    desc.Format = vulkan_format(StorageFormat::Depth24Stencil8);
    desc.BindFlags = BIND_DEPTH_STENCIL;
    device_.device().CreateTexture(desc, nullptr, &window_.depth);
    if (!window_.depth)
        return false;
    clear_window({0, 0, 0, 0});
    return true;
}
const ImageStore::Target* FullscreenDevice::output(TargetHandle handle, bool window) const {
    return window ? &window_ : images_.find(handle);
}

void FullscreenDevice::bind_empty_target(TargetHandle handle) {
    images_.bind(handle, nullptr, nullptr);
}

Diligent::ITexture* FullscreenDevice::texture(TextureHandle handle) const {
    const auto* image = images_.find(handle);
    return image ? image->texture.RawPtr() : nullptr;
}

bool FullscreenDevice::bind_mesh(GeometryHandle handle,
                                 VertexLayout layout,
                                 std::span<const std::span<const std::byte>> buffers,
                                 std::span<const std::uint32_t> indices) {
    if (!handle || buffers.empty() || buffers.size() != layout.slots.size() ||
        !layout.slots[0].stride)
        return false;
    const auto create = [&](std::span<const std::byte> bytes, BIND_FLAGS use) {
        Ref<IBuffer> buffer;
        if (bytes.empty())
            return buffer;
        BufferDesc desc;
        desc.Name = "Mesh";
        desc.Size = bytes.size();
        desc.BindFlags = use;
        desc.Usage = USAGE_IMMUTABLE;
        const BufferData data(bytes.data(), desc.Size);
        device_.device().CreateBuffer(desc, &data, &buffer);
        return buffer;
    };
    const auto vertices = buffers[0].size() / layout.slots[0].stride;
    Geometry geometry{handle, std::move(layout), {}, {}, 0};
    geometry.vertex_count = static_cast<std::uint32_t>(vertices);
    for (const auto& bytes : buffers) {
        geometry.vertices.push_back(create(bytes, BIND_VERTEX_BUFFER));
        if (!geometry.vertices.back())
            return false;
    }
    if (!indices.empty()) {
        const auto [low, high] = std::ranges::minmax_element(indices);
        geometry.lowest = *low;
        geometry.highest = *high;
        geometry.indices = create(std::as_bytes(indices), BIND_INDEX_BUFFER);
        if (!geometry.indices)
            return false;
    }
    geometry.count = static_cast<std::uint32_t>(indices.empty() ? vertices : indices.size());
    store(geometry_, std::move(geometry));
    return true;
}
bool FullscreenDevice::bind_quad(GeometryHandle handle, std::span<const float, 20> vertices) {
    const std::span<const std::byte> buffers[] = {std::as_bytes(vertices)};
    return bind_mesh(handle, quad_layout(), buffers);
}
bool FullscreenDevice::bind_dome(GeometryHandle handle, std::span<const float, 108> vertices) {
    const std::span<const std::byte> buffers[] = {std::as_bytes(vertices)};
    return bind_mesh(handle, dome_layout(), buffers);
}

bool FullscreenDevice::keep_mesh(GeometryHandle mesh,
                                 MeshShape shape,
                                 std::span<const float> corners) {
    if (shape == MeshShape::LitTriangles)
        return keep_lit_mesh(mesh, corners);
    const auto& layout = shape == MeshShape::TexturedStrip ? quad_layout() : dome_layout();
    const auto floats = layout.slots[0].stride / sizeof(float);
    if (corners.empty() || corners.size() % (shape == MeshShape::Triangles ? 3 * floats : floats))
        return false;
    const std::span<const std::byte> buffers[] = {std::as_bytes(corners)};
    return bind_mesh(mesh, layout, buffers);
}

bool FullscreenDevice::bind_depth(DepthHandle handle, TextureHandle depth) {
    auto* image = texture(depth);
    if (!handle || !image)
        return false;
    images_.bind(handle, *image);
    return true;
}
bool FullscreenDevice::bind_mesh_maps(GeometryHandle handle,
                                      TextureHandle base,
                                      TextureHandle emission) {
    auto* mesh = lookup(geometry_, handle);
    if (!mesh || (base && !texture(base)) || (emission && !texture(emission)))
        return false;
    mesh->base = base;
    mesh->emission = emission;
    return true;
}

void FullscreenDevice::use(const Geometry& geometry, Step& step) {
    step.state.layout = geometry.layout;
    step.vertices.assign(geometry.vertices.begin(), geometry.vertices.end());
    step.indices = geometry.indices;
    step.count = geometry.count;
}

bool FullscreenDevice::refuse(std::string reason) {
    refusal_ = std::move(reason);
    return false;
}

void FullscreenDevice::set_uniform(ProgramHandle handle,
                                   std::string_view name,
                                   const UniformWrite& value) {
    auto* program = lookup(programs_, handle);
    if (!program)
        return;
    if (const auto* span = std::get_if<std::span<const Vec3>>(&value); span && span->empty())
        return;
    if (const auto* span = std::get_if<std::span<const glm::vec2>>(&value); span && span->empty())
        return;
    // OpenGL ignores a name the program does not have, and a sampler's unit number
    // means nothing here. A wrong type is a bug.
    const auto field = program->source.locate(name);
    if (!field)
        return;
    if (accepts(*field, value))
        write(program->values, *field, value);
    else
        parameter_error_ = "parameter '" + std::string(name) + "' has the wrong type";
}

std::vector<UniformValues> FullscreenDevice::save_uniforms() const {
    std::vector<UniformValues> result;
    for (const auto& program : programs_)
        if (program.handle && !program.values.empty())
            result.push_back({program.handle, program.values});
    return result;
}

void FullscreenDevice::restore_uniforms(std::span<const UniformValues> saved) noexcept {
    for (const auto& [handle, values] : saved) {
        auto* program = lookup(programs_, handle);
        if (program && program->values.size() == values.size())
            std::ranges::copy(values, program->values.begin());
    }
}

std::vector<UniformRead> FullscreenDevice::read_uniforms(ProgramHandle handle) const {
    std::vector<UniformRead> result;
    const auto program = std::ranges::find(programs_, handle, &Program::handle);
    if (!handle || program == programs_.end())
        return result;
    for (const auto& field : program->source.uniforms) {
        if (field.count)
            continue;
        const auto read = [&]<class T>(T value) {
            std::memcpy(&value, program->values.data() + field.offset, sizeof(value));
            return value;
        };
        // Array elements aside, these types lie in the block as they do in memory.
        switch (field.type) {
            case UniformType::Float:
                result.push_back({field.name, read(0.f)});
                break;
            case UniformType::Vec2:
                result.push_back({field.name, read(glm::vec2(0))});
                break;
            case UniformType::Vec3:
                result.push_back({field.name, read(glm::vec3(0))});
                break;
            case UniformType::Vec4:
                result.push_back({field.name, read(glm::vec4(0))});
                break;
            case UniformType::Mat4:
                result.push_back({field.name, read(glm::mat4(0))});
                break;
            case UniformType::Int:
                result.push_back({field.name, read(0)});
                break;
            case UniformType::Bool:
                result.push_back({field.name, read(0u) != 0});
                break;
            default:
                break;
        }
    }
    return result;
}

void FullscreenDevice::assign(Program& program, std::string_view name, const UniformWrite& value) {
    if (const auto field = program.source.locate(name); field && accepts(*field, value))
        write(program.values, *field, value);
}

Diligent::IPipelineState* FullscreenDevice::pipeline(Program& program, const State& key) {
    for (auto& known : program.pipelines)
        if (known.key == key)
            return known.state;

    GraphicsPipelineStateCreateInfo info;
    info.PSODesc.Name = "Fullscreen pass";
    info.PSODesc.ResourceLayout.DefaultVariableType = SHADER_RESOURCE_VARIABLE_TYPE_MUTABLE;
    auto& graphics = info.GraphicsPipeline;
    graphics.PrimitiveTopology = key.topology != PRIMITIVE_TOPOLOGY_UNDEFINED ? key.topology
                                 : key.layout.strip ? PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP
                                                    : PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    graphics.RasterizerDesc.CullMode = key.cull == Cull::None    ? CULL_MODE_NONE
                                       : key.cull == Cull::Front ? CULL_MODE_FRONT
                                                                 : CULL_MODE_BACK;
    // The first row in memory is the bottom of the picture, as on OpenGL. Vulkan
    // measures the winding with that row on top, so it sees the other one.
    graphics.RasterizerDesc.FrontCounterClockwise = key.cull == Cull::BackMirrored;
    graphics.RasterizerDesc.FillMode = key.lines ? FILL_MODE_WIREFRAME : FILL_MODE_SOLID;
    graphics.RasterizerDesc.DepthBias = key.depth_bias;
    graphics.RasterizerDesc.SlopeScaledDepthBias = key.slope_bias;
    graphics.DepthStencilDesc.DepthEnable = key.depth_test != DepthTest::None;
    graphics.DepthStencilDesc.DepthWriteEnable = key.depth_write;
    graphics.DepthStencilDesc.DepthFunc =
        key.depth_test == DepthTest::Less      ? COMPARISON_FUNC_LESS
        : key.depth_test == DepthTest::Always  ? COMPARISON_FUNC_ALWAYS
        : key.depth_test == DepthTest::Greater ? COMPARISON_FUNC_GREATER
                                               : COMPARISON_FUNC_GREATER_EQUAL;
    if (key.stencil != UiState::Stencil::Off) {
        auto& stencil = graphics.DepthStencilDesc;
        stencil.StencilEnable = True;
        stencil.FrontFace.StencilFunc =
            key.stencil == UiState::Stencil::Equal ? COMPARISON_FUNC_EQUAL : COMPARISON_FUNC_ALWAYS;
        stencil.FrontFace.StencilPassOp =
            key.stencil == UiState::Stencil::Replace    ? STENCIL_OP_REPLACE
            : key.stencil == UiState::Stencil::Increase ? STENCIL_OP_INCR_SAT
                                                        : STENCIL_OP_KEEP;
        stencil.BackFace = stencil.FrontFace;
    }
    graphics.RasterizerDesc.ScissorEnable = key.scissored;
    graphics.SmplDesc.Count = static_cast<Uint8>(key.samples);
    graphics.DSVFormat = key.depth_format;
    graphics.NumRenderTargets = static_cast<Uint8>(key.first_output);
    // An output that the target lacks keeps its place, so later ones stay on their location.
    for (std::size_t i = 0; i < key.formats.size(); ++i)
        if (key.formats[i] != TEX_FORMAT_UNKNOWN) {
            graphics.RTVFormats[key.first_output + i] = key.formats[i];
            graphics.NumRenderTargets = static_cast<Uint8>(key.first_output + i + 1);
        }
    graphics.BlendDesc.IndependentBlendEnable = graphics.NumRenderTargets > 1;
    for (std::size_t i = 0; i < graphics.NumRenderTargets; ++i) {
        if (i < key.first_output)
            continue;
        const auto& blending = key.blending[i - key.first_output];
        auto& output = graphics.BlendDesc.RenderTargets[i];
        output.RenderTargetWriteMask = static_cast<COLOR_MASK>(blending.mask);
        if (!blending.enabled)
            continue;
        output.BlendEnable = True;
        output.SrcBlend = blending.source;
        output.DestBlend = blending.destination;
        output.SrcBlendAlpha = blending.source_alpha;
        output.DestBlendAlpha = blending.destination_alpha;
        output.BlendOpAlpha = blending.alpha_operation;
    }
    // A mesh may carry more than this program reads.
    std::vector<LayoutElement> elements;
    for (const auto& attribute : key.layout.attributes) {
        const auto reads = [&](const VertexInput& input) {
            return attribute.location - input.location < input.slots;
        };
        if (std::ranges::none_of(program.source.inputs, reads))
            continue;
        const auto& slot = key.layout.slots[attribute.slot];
        elements.emplace_back(attribute.location,
                              attribute.slot,
                              attribute.components,
                              attribute.type,
                              attribute.normalized,
                              attribute.offset,
                              slot.stride,
                              slot.per_instance ? INPUT_ELEMENT_FREQUENCY_PER_INSTANCE
                                                : INPUT_ELEMENT_FREQUENCY_PER_VERTEX);
    }
    graphics.InputLayout.LayoutElements = elements.data();
    graphics.InputLayout.NumElements = static_cast<Uint32>(elements.size());
    info.pVS = program.vertex;
    info.pPS = program.fragment;
    Pipeline created{key, {}};
    device_.device().CreateGraphicsPipelineState(info, &created.state);
    if (!created.state)
        return nullptr;
    program.pipelines.push_back(std::move(created));
    return program.pipelines.back().state;
}

// OpenGL refuses a draw whose images are not the declared ones, in order and on their units.
// Vulkan finds images by name and has no units, so without this a pass that is wrong for
// OpenGL would look right here.
static bool as_declared(const ExpectedLayout& layout, std::span<const SampledTexture> textures) {
    if (textures.size() != layout.samplers.size())
        return false;
    std::vector<int> used;
    for (std::size_t i = 0; i < textures.size(); ++i) {
        const auto& input = textures[i];
        const auto& expected = layout.samplers[i];
        const int unit = input.binding == -1 ? static_cast<int>(i) : input.binding;
        const auto type = input.dimension == ViewDimension::Volume3D  ? SamplerType::Sampler3D
                          : input.dimension == ViewDimension::Array2D ? SamplerType::Sampler2DArray
                                                                      : SamplerType::Sampler2D;
        if (input.name != expected.name || type != expected.type || unit < 0 ||
            (expected.unit >= 0 && unit != expected.unit) ||
            std::ranges::find(used, unit) != used.end())
            return false;
        used.push_back(unit);
    }
    return true;
}

bool FullscreenDevice::resolve_inputs(const Program& program,
                                      std::span<const SampledTexture> textures,
                                      Views& views) {
    const auto& declared = program.source.samplers;
    views.assign(declared.size(), {});
    if (const auto* layout = storage_.declared(program.handle);
        layout && !as_declared(*layout, textures))
        return refuse("the sampled images differ from the layout of '" + layout->pass_name + "'");
    for (const auto& input : textures) {
        const auto name = "sampled image '" + std::string(input.name) + "' ";
        const auto* sampler = program.source.sampler(input.name);
        if (!sampler || sampler->dimension != input.dimension)
            return refuse(name + "does not match the program");
        auto& view = views[static_cast<std::size_t>(sampler - declared.data())];
        if (view)
            return refuse(name + "is given twice");
        if (!input.texture) {
            if (!input.allow_unbound)
                return refuse(name + "is missing");
            if (sampler->integer)
                return refuse(name + "holds integers and cannot be left out");
            view = images_.empty(input.dimension);
        } else if (const auto* image = images_.find(input.texture)) {
            const auto type = image->texture->GetDesc().Type;
            const auto expected = input.dimension == ViewDimension::Volume3D ? RESOURCE_DIM_TEX_3D
                                  : input.dimension == ViewDimension::Array2D
                                      ? RESOURCE_DIM_TEX_2D_ARRAY
                                      : RESOURCE_DIM_TEX_2D;
            if (type != expected)
                return refuse(name + "has another dimension");
            view = image->view;
        }
        if (!view)
            return refuse(name + "is not registered");
    }
    return true;
}

bool FullscreenDevice::empty_views(const Program& program, Views& views) {
    views.clear();
    for (const auto& sampler : program.source.samplers) {
        if (sampler.integer)
            return refuse("sampled image '" + sampler.name + "' holds integers");
        auto* placed = images_.placed(sampler.gl_unit, sampler.dimension);
        views.emplace_back(placed ? placed : images_.empty(sampler.dimension));
    }
    return true;
}

void FullscreenDevice::give(const Program& program,
                            Views& views,
                            std::string_view name,
                            Diligent::ITextureView* view) {
    if (const auto* sampler = program.source.sampler(name))
        views[static_cast<std::size_t>(sampler - program.source.samplers.data())] = view;
}

bool FullscreenDevice::resolve_masks(const TransparencyMasks& masks,
                                     Extent extent,
                                     bool writes,
                                     Step& step) {
    if (!masks)
        return masks.reactive || masks.composition || masks.disocclusion
                   ? refuse("the transparency masks are incomplete")
                   : true;
    auto* reactive = texture(masks.reactive);
    auto* composition = texture(masks.composition);
    if (!reactive || !composition || !texture(masks.disocclusion))
        return refuse("a transparency mask is not registered");
    for (const auto* mask : {reactive, composition}) {
        const auto& desc = mask->GetDesc();
        if (desc.Width != extent.width || desc.Height != extent.height)
            return refuse("a transparency mask does not match the draw");
    }
    if (writes) {
        step.outputs[1] = reactive;
        step.outputs[2] = composition;
        // They gather coverage.
        step.state.blending[1] = step.state.blending[2] = {true,
                                                           BLEND_FACTOR_ONE,
                                                           BLEND_FACTOR_INV_SRC_COLOR,
                                                           BLEND_FACTOR_ONE,
                                                           BLEND_FACTOR_INV_SRC_ALPHA};
    }
    return true;
}

Diligent::IBuffer* FullscreenDevice::own(Step& step,
                                         std::span<const std::byte> bytes,
                                         Diligent::BIND_FLAGS use,
                                         const char* label) {
    BufferDesc desc;
    desc.Name = label;
    desc.Size = bytes.size();
    desc.BindFlags = use;
    desc.Usage = USAGE_IMMUTABLE;
    if (use & BIND_SHADER_RESOURCE)
        desc.Mode = BUFFER_MODE_RAW;
    const BufferData data(bytes.data(), desc.Size);
    Ref<IBuffer> buffer;
    if (!bytes.empty())
        device_.device().CreateBuffer(desc, &data, &buffer);
    if (!buffer)
        return nullptr;
    step.owned.push_back(buffer);
    return buffer;
}

// Adds what OpenGL supplies for each attribute the mesh does not have.
bool FullscreenDevice::fill_attributes(const Program& program, Step& step) {
    struct Defaults {
        float numbers[4]{0, 0, 0, 1};
        std::uint32_t integers[4]{0, 0, 0, 1};
    };
    auto& layout = step.state.layout;
    const auto slot = static_cast<std::uint32_t>(layout.slots.size());
    for (const auto& input : program.source.inputs)
        for (std::uint32_t i = 0; i < input.slots; ++i) {
            const auto location = input.location + i;
            if (std::ranges::find(layout.attributes,
                                  location,
                                  &VertexLayout::Attribute::location) != layout.attributes.end())
                continue;
            if (!step.fill_attributes)
                return refuse("the geometry has no '" + input.name + "'");
            const bool integer = input.type.starts_with('u') || input.type.starts_with('i');
            layout.attributes.push_back(
                {location,
                 slot,
                 4,
                 integer ? VT_UINT32 : VT_FLOAT32,
                 false,
                 static_cast<std::uint32_t>(integer ? offsetof(Defaults, integers) : 0)});
        }
    if (layout.attributes.empty() || layout.attributes.back().slot != slot)
        return true;
    if (!default_attributes_) {
        const Defaults defaults;
        BufferDesc desc;
        desc.Name = "Missing attributes";
        desc.Size = sizeof(defaults);
        desc.BindFlags = BIND_VERTEX_BUFFER;
        desc.Usage = USAGE_IMMUTABLE;
        const BufferData data(&defaults, sizeof(defaults));
        device_.device().CreateBuffer(desc, &data, &default_attributes_);
        if (!default_attributes_)
            return refuse("the buffer for missing attributes could not be created");
    }
    // Without a stride every vertex reads the same place.
    layout.slots.push_back({0, false});
    step.vertices.push_back(default_attributes_);
    return true;
}

// One layer of each array image as an attachment.
bool FullscreenDevice::make_layer_views(Step& step) {
    const auto add = [&](ITexture* image, TEXTURE_VIEW_TYPE type) {
        const auto& whole = image->GetDesc();
        if (whole.Type != RESOURCE_DIM_TEX_2D_ARRAY ||
            static_cast<Uint32>(step.layer) >= whole.ArraySize)
            return false;
        TextureViewDesc desc;
        desc.Name = "One layer";
        desc.ViewType = type;
        desc.TextureDim = RESOURCE_DIM_TEX_2D_ARRAY;
        desc.NumMipLevels = 1;
        desc.FirstArraySlice = static_cast<Uint32>(step.layer);
        desc.NumArraySlices = 1;
        image->CreateView(desc, &step.layer_views.emplace_back());
        return step.layer_views.back() != nullptr;
    };
    for (auto* output : step.outputs)
        if (output && !add(output, TEXTURE_VIEW_RENDER_TARGET))
            return refuse("the target has no such layer");
    return !step.depth || add(step.depth, TEXTURE_VIEW_DEPTH_STENCIL) ||
           refuse("the depth image has no such layer");
}

void FullscreenDevice::name_program(ProgramHandle program) {
    if (auto* capture = GBufferDiagnosticCapture::Current())
        capture->use(program);
}

// Where the seventh output of the scene's shaders lands, if the draw is to that target.
std::optional<std::size_t> FullscreenDevice::diagnostic_output(TargetHandle handle,
                                                               const Step& step) const {
    constexpr std::size_t location = 6; // That of the shaders' gDiagnosticIds output.
    const auto first = step.state.first_output;
    if (!handle || first > location || step.layer >= 0 || !step.outputs[0])
        return std::nullopt;
    const auto* target = images_.find(handle);
    const auto* glass = lookup(glass_, handle);
    if ((glass && glass->accum == step.outputs[0]) ||
        (target && (target->color == step.outputs[0] ||
                    std::ranges::find(target->more, step.outputs[0]) != target->more.end())))
        return location - first;
    return std::nullopt;
}

// While a diagnostic capture is attached to the target, every draw to it also writes the
// identity plane or, if its program knows no identities, leaves that plane alone.
void FullscreenDevice::add_identities(const Program& program, Step& step) {
    auto* capture = GBufferDiagnosticCapture::Current();
    if (!capture)
        return;
    const auto output = diagnostic_output(capture->attached_target(), step);
    if (!output)
        return;
    auto* plane = texture(capture->plane());
    if (!plane || step.outputs[*output] || !same_extent(*plane, *step.outputs[0])) {
        capture->abort();
        return;
    }
    step.outputs[*output] = plane;
    step.state.blending[*output] = {};
    step.state.blending[*output].mask =
        capture->writes_ids(program.handle) ? COLOR_MASK_ALL : COLOR_MASK_NONE;
}

// The same for the plane of a surface view. A replay draws the scene once more for the plane
// alone, so it leaves every image of the scene as it is.
void FullscreenDevice::add_surface(const Program& program, Step& step) {
    const auto surface = DebugView::surface_output(program.handle);
    const auto output = surface ? diagnostic_output(surface->target, step) : std::nullopt;
    if (!output)
        return;
    const bool lines = surface->replay && !surface->overdraw;
    auto* plane = texture(surface->plane);
    const bool fits = plane && !step.outputs[*output] && same_extent(*plane, *step.outputs[0]) &&
                      (!lines || device_.device().GetDeviceInfo().Features.WireframeFill);
    if (!fits)
        DebugView::unsupported_surface();
    if (surface->replay) {
        for (auto& blending : step.state.blending)
            blending = {.mask = COLOR_MASK_NONE};
        step.state.depth_write = false;
        step.state.depth_test = surface->overdraw ? DepthTest::None : DepthTest::GreaterEqual;
        step.state.lines = lines && fits;
    }
    if (!fits)
        return;
    step.outputs[*output] = plane;
    auto& blending = step.state.blending[*output];
    blending = {};
    if (!surface->writes)
        blending.mask = COLOR_MASK_NONE;
    else if (surface->overdraw)
        blending = {true, BLEND_FACTOR_ONE, BLEND_FACTOR_ONE, BLEND_FACTOR_ONE, BLEND_FACTOR_ONE};
}

bool FullscreenDevice::prepare(Program& program, const Views& views, Step step, Steps& steps) {
    const auto* any = any_attachment(step);
    add_identities(program, step);
    add_surface(program, step);
    for (std::size_t i = 0; i < step.outputs.size(); ++i) {
        const auto* output = step.outputs[i];
        if (!output)
            continue;
        const auto& desc = output->GetDesc();
        if (!(desc.BindFlags & BIND_RENDER_TARGET))
            return refuse("the target cannot be drawn to");
        // Attachments of one pass must share an extent on Vulkan.
        if (!same_extent(*output, *any))
            return refuse("the outputs of the draw differ in size");
        step.state.formats[i] = desc.Format;
        step.state.samples = desc.SampleCount;
    }
    if (!any || !covers(*any, {step.left + step.extent.width, step.bottom + step.extent.height}))
        return refuse("the draw extent does not fit the target");
    if (step.depth) {
        if (!(step.depth->GetDesc().BindFlags & BIND_DEPTH_STENCIL) ||
            !same_extent(*step.depth, *any))
            return refuse("the depth image does not match the target");
        step.state.depth_format = step.depth->GetDesc().Format;
    }
    step.state.scissored = step.scissor.has_value();
    if ((step.layer >= 0 && !make_layer_views(step)) || !fill_attributes(program, step))
        return false;
    step.pipeline = pipeline(program, step.state);
    if (!step.pipeline)
        return refuse("the pipeline could not be created");
    step.pipeline->CreateShaderResourceBinding(&step.resources, true);
    if (!step.resources)
        return refuse("the resource bindings could not be created");
    const auto& declared = program.source.samplers;
    for (const auto stage : {SHADER_TYPE_VERTEX, SHADER_TYPE_PIXEL}) {
        // The compiler drops what a stage never reads, so a variable may be absent.
        if (auto* block = step.resources->GetVariableByName(stage, VulkanProgram::block_name))
            block->Set(program.uniforms);
        for (std::size_t i = 0; i < declared.size(); ++i) {
            auto* variable = step.resources->GetVariableByName(stage, declared[i].name.c_str());
            if (!variable)
                continue;
            if (!views[i])
                return refuse("sampled image '" + declared[i].name + "' is missing");
            const auto* source = views[i]->GetTexture();
            if (source == step.depth ||
                std::ranges::find(step.outputs, source) != step.outputs.end())
                return refuse("sampled image '" + declared[i].name + "' is also being drawn to");
            variable->Set(views[i]);
        }
    }
    for (const auto& block : program.source.buffers) {
        const auto given = std::ranges::find(
            step.storage, block.gl_binding, [](const auto& e) { return e.first; });
        const auto range =
            std::ranges::find(step.ranges, block.gl_binding, [](const auto& e) { return e.first; });
        auto* buffer = given == step.storage.end() ? nullptr : given->second;
        if (range != step.ranges.end())
            buffer = range->second->GetBuffer();
        if (block.uniform && !buffer)
            return refuse("uniform block '" + block.name + "' is missing");
        if (!buffer) {
            if (!zeros_) {
                constexpr std::array<std::byte, 256> nothing{};
                Step holder;
                zeros_ = own(holder, nothing, BIND_SHADER_RESOURCE, "Unbound storage");
            }
            buffer = zeros_;
        }
        IDeviceObject* view = buffer;
        if (range != step.ranges.end())
            view = range->second;
        else if (buffer && !block.uniform)
            view = buffer->GetDefaultView(block.read_only ? BUFFER_VIEW_SHADER_RESOURCE
                                                          : BUFFER_VIEW_UNORDERED_ACCESS);
        if (!view)
            return refuse("storage block '" + block.name + "' cannot be read");
        for (const auto stage : {SHADER_TYPE_VERTEX, SHADER_TYPE_PIXEL})
            if (auto* variable = step.resources->GetVariableByName(stage, block.name.c_str()))
                variable->Set(view);
    }
    step.uniforms = program.uniforms;
    step.values = program.values;
    steps.push_back(std::move(step));
    return true;
}

bool FullscreenDevice::copy_image(Diligent::ITexture* from,
                                  Extent from_extent,
                                  Diligent::ITexture* to,
                                  Extent to_extent,
                                  Filter filter,
                                  const float* clear,
                                  Steps& steps) {
    if (!from || !to || from == to)
        return refuse("the images of the copy are not registered");
    if (!covers(*from, from_extent) || !covers(*to, to_extent))
        return refuse("the copied region does not fit the images");
    const bool same_extent =
        from_extent.width == to_extent.width && from_extent.height == to_extent.height;
    if (!clear && same_extent && from->GetDesc().Format == to->GetDesc().Format) {
        Step step;
        step.extent = from_extent;
        step.source = from;
        step.destination = to;
        steps.push_back(std::move(step));
        return true;
    }
    if (!make_internal(scaled_copy_, scaled_fragment, "the scaled copy"))
        return false;
    const glm::vec2 source_size(from_extent.width, from_extent.height);
    assign(scaled_copy_, "u_scale", source_size / glm::vec2(to_extent.width, to_extent.height));
    assign(scaled_copy_, "u_extent", source_size);
    assign(scaled_copy_, "u_linear", filter == Filter::Linear ? 1 : 0);
    TextureViewDesc desc;
    desc.Name = "Scaled copy source";
    desc.ViewType = TEXTURE_VIEW_SHADER_RESOURCE;
    Views views(1);
    from->CreateView(desc, &views[0]);
    if (!views[0])
        return refuse("the source of the copy cannot be read");
    views[0]->SetSampler(images_.sampler(filter, Wrap::Clamp));
    Step step;
    step.count = 3;
    step.outputs[0] = to;
    step.clears[0] = clear;
    step.extent = to_extent;
    return prepare(scaled_copy_, views, std::move(step), steps);
}

// Vulkan copies depth only between equal formats, and Diligent only whole images.
bool FullscreenDevice::copy_depth_image(Diligent::ITexture* from,
                                        Diligent::ITexture* to,
                                        Extent extent,
                                        Steps& steps) {
    if (!from || !to || from == to)
        return refuse("the depth images of the copy are not registered");
    const auto& desc = from->GetDesc();
    if (desc.Format != to->GetDesc().Format || !same_extent(*from, *to) ||
        desc.Width != extent.width || desc.Height != extent.height)
        return refuse("the depth images of the copy differ");
    Step step;
    step.extent = extent;
    step.source = from;
    step.destination = to;
    steps.push_back(std::move(step));
    return true;
}

bool FullscreenDevice::plan(const Draw& draw,
                            Program& program,
                            const ImageStore::Target& target,
                            Steps& steps) {
    Views views;
    if (!resolve_inputs(program, draw.textures, views))
        return false;
    const auto* dome = std::get_if<Dome>(&draw.state);
    const auto* geometry = lookup(geometry_, draw.geometry);
    // Some programs make one large triangle of their own instead of the usual quad.
    const auto fits = [&](const Geometry& shape) {
        if (dome)
            return shape.count == dome_vertices;
        return shape.count == quad_vertices ||
               (shape.count == triangle_vertices && shape.vertices.empty() && !shape.indices);
    };
    if (!geometry || !fits(*geometry))
        return refuse("the geometry is not registered");
    Step step;
    use(*geometry, step);
    step.extent = {draw.width, draw.height};
    if (const auto* resolve = std::get_if<Resolve>(&draw.state))
        return resolve_masks(draw.transparency, step.extent, false, step) &&
               plan_resolve(draw, program, *resolve, views, step, steps);

    if (!target.color)
        return refuse(&target == &window_ ? "there is no Vulkan window"
                                          : "the target has no color image");
    step.outputs[0] = target.color;
    const auto* overlay = std::get_if<Overlay>(&draw.state);
    const auto* blend = std::get_if<Blend>(&draw.state);
    // OpenGL would write them all. No pass needs that except to fill whole targets.
    if (!target.more.empty() && !std::holds_alternative<ClearColor>(draw.state))
        return refuse("this kind of draw writes one color image");
    if (!resolve_masks(draw.transparency, step.extent, blend || overlay, step))
        return false;
    if (blend) {
        // Light over the scene leaves the stored alpha alone.
        const bool add = *blend == Blend::Additive;
        step.state.blending[0] = {true,
                                  add ? BLEND_FACTOR_ONE : BLEND_FACTOR_SRC_ALPHA,
                                  add ? BLEND_FACTOR_ONE : BLEND_FACTOR_INV_SRC_ALPHA,
                                  BLEND_FACTOR_ZERO,
                                  BLEND_FACTOR_ONE};
    } else if (std::holds_alternative<ClearColor>(draw.state)) {
        step.clears[0] = opaque_black;
        for (std::size_t i = 0; i < target.more.size(); ++i) {
            if (i + 1 >= max_outputs || step.outputs[i + 1])
                return refuse("the target has too many color images");
            step.outputs[i + 1] = target.more[i];
            step.clears[i + 1] = opaque_black;
        }
    } else if (const auto* shown = std::get_if<Presentation>(&draw.state)) {
        if (shown->over)
            step.state.blending[0] = {true,
                                      BLEND_FACTOR_SRC_ALPHA,
                                      BLEND_FACTOR_INV_SRC_ALPHA,
                                      BLEND_FACTOR_ZERO,
                                      BLEND_FACTOR_ONE};
        else
            step.clears[0] = opaque_black;
    } else if (overlay) {
        // Weather and lightning replace the color and keep the stored alpha.
        step.state.blending[0].mask = COLOR_MASK_RGB;
        if (overlay->snapshot) {
            auto* snapshot = texture(overlay->snapshot);
            if (!snapshot || draw.textures.empty() ||
                draw.textures.front().texture != overlay->snapshot)
                return refuse("the snapshot must be the first sampled image");
            if (!copy_image(target.color,
                            step.extent,
                            snapshot,
                            step.extent,
                            Filter::Nearest,
                            nullptr,
                            steps))
                return false;
        }
    } else if (dome) {
        if (dome->inherited_target)
            return refuse("a draw must name its target");
        if (target.depth && !dome->reduced) {
            step.depth = target.depth;
            step.state.depth_test = DepthTest::GreaterEqual;
        }
    } else if (const auto* deferred = std::get_if<Deferred>(&draw.state)) {
        step.depth = target.depth;
        if (deferred->copy_depth_from) {
            const auto* source = images_.find(deferred->copy_depth_from);
            if (!copy_depth_image(
                    source ? source->depth.RawPtr() : nullptr, target.depth, step.extent, steps))
                return false;
            // Reversed-Z sky is zero. Only shade samples with positive depth.
            step.clears[0] = no_color;
            step.state.depth_test = DepthTest::Less;
            step.furthest_depth = 0;
        } else {
            step.clears[0] = opaque_black;
            step.clear_depth = step.depth != nullptr;
        }
        if (deferred->second_color) {
            step.outputs[1] = texture(deferred->second_color);
            step.clears[1] = no_color;
            if (!step.outputs[1])
                return refuse("the second output is not registered");
        }
    }
    return prepare(program, views, std::move(step), steps);
}

bool FullscreenDevice::plan_resolve(const Draw& draw,
                                    Program& program,
                                    const Resolve& state,
                                    const Views& views,
                                    const Step& base,
                                    Steps& steps) {
    auto* output = texture(state.output);
    const auto* copy_to = images_.find(state.copy_to);
    if (!output || !copy_to || state.copy_to == draw.target)
        return refuse("the outputs of the resolve are not registered");
    auto* depth_history = texture(state.depth_history);
    if (state.depth_history && (!depth_history || depth_history == output))
        return refuse("the depth history is not registered");
    const auto set_mode = [&](int mode) {
        set_uniform(program.handle, "u_resolveMode", mode);
    };
    if (state.disocclusion) {
        auto* mask = texture(state.disocclusion);
        if (!mask || draw.textures.size() != 8 || draw.textures.back().name != "u_disocclusion" ||
            draw.textures.back().texture != state.disocclusion)
            return refuse("the disocclusion mask must be the last sampled image");
        // Generate correspondence at render resolution even when upscaling. Its own
        // input stays empty until it has been drawn.
        auto step = base;
        step.outputs[0] = mask;
        step.extent = state.copy_extent;
        auto first = views;
        const auto* sampler = program.source.sampler("u_disocclusion");
        first[static_cast<std::size_t>(sampler - program.source.samplers.data())] =
            images_.empty(ViewDimension::Image2D);
        set_mode(1);
        const bool ready = prepare(program, first, std::move(step), steps);
        set_mode(0);
        if (!ready)
            return false;
    }
    auto step = base;
    step.outputs[0] = output;
    step.outputs[1] = depth_history;
    if (!prepare(program, views, std::move(step), steps) || !copy_image(output,
                                                                        base.extent,
                                                                        copy_to->color,
                                                                        state.copy_extent,
                                                                        Filter::Nearest,
                                                                        nullptr,
                                                                        steps))
        return false;
    if (!state.disocclusion)
        return true;
    // Scene alpha has reached its consumer. Only the private history alpha can now
    // carry the depth and composition sign into the next frame.
    step = base;
    step.outputs[0] = output;
    step.state.blending[0].mask = COLOR_MASK_ALPHA;
    set_mode(2);
    const bool ready = prepare(program, views, std::move(step), steps);
    set_mode(0);
    return ready;
}

bool FullscreenDevice::set_parameters(Program& program, const ParameterWriter& write) {
    parameter_error_.clear();
    const DeviceScope scope(*this);
    write(program.handle);
    return parameter_error_.empty() || refuse(parameter_error_);
}

bool FullscreenDevice::draw(const Draw& draw) {
    // Decide everything first. Nothing below the last refusal may fail quietly.
    const auto* shown = std::get_if<Presentation>(&draw.state);
    const auto* target = output(draw.target, shown && shown->window);
    if (!target)
        return refuse("the target is not registered");
    auto* program = lookup(programs_, draw.program);
    const auto* deferred = std::get_if<Deferred>(&draw.state);
    if (deferred && (deferred->second_color || deferred->second_output_program)) {
        if (!program || !deferred->second_color)
            return refuse("the second output is incomplete");
        program = lookup(programs_, deferred->second_output_program);
    }
    if (!program)
        return refuse("the program is not registered");

    const auto kept = program->values;
    const auto write_all = [&](ProgramHandle handle) {
        for (const auto& parameter : draw.parameters)
            std::visit([&](const auto& value) { set_uniform(handle, parameter.name, value); },
                       parameter.value);
        draw.write(handle);
    };
    Steps steps;
    if (!set_parameters(*program, ParameterWriter(write_all)) ||
        !plan(draw, *program, *target, steps)) {
        program->values = kept;
        return false;
    }
    return record(steps);
}

bool FullscreenDevice::record(const Steps& steps) {
    if (!device_.loss().empty())
        return refuse("the device is lost: " + device_.loss());
    auto& context = device_.context();
    constexpr auto transition = RESOURCE_STATE_TRANSITION_MODE_TRANSITION;
    constexpr auto keep = RESOURCE_STATE_TRANSITION_MODE_NONE;
    const DebugScope scope(context, "Fullscreen pass");
    for (const auto& step : steps) {
        // Move inputs out of their attachment layout before the render pass begins.
        context.SetRenderTargets(0, nullptr, nullptr, keep);
        if (step.resolves) {
            ResolveTextureSubresourceAttribs resolve;
            resolve.SrcTextureTransitionMode = resolve.DstTextureTransitionMode = transition;
            context.ResolveTextureSubresource(step.source, step.destination, resolve);
            continue;
        }
        if (step.source) {
            CopyTextureAttribs copy(step.source, transition, step.destination, transition);
            const Box region(0, step.extent.width, 0, step.extent.height);
            // Null copies a whole level, the only way to copy depth.
            const bool whole = step.source->GetDesc().Width == step.extent.width &&
                               step.source->GetDesc().Height == step.extent.height;
            copy.pSrcBox = whole ? nullptr : &region;
            context.CopyTexture(copy);
            continue;
        }
        if (step.uniforms)
            context.UpdateBuffer(
                step.uniforms, 0, step.values.size(), step.values.data(), transition);
        std::array<ITextureView*, max_outputs> attachments{};
        Uint32 count = 0;
        std::size_t layered = 0;
        for (std::size_t i = 0; i < step.outputs.size(); ++i) {
            if (!step.outputs[i])
                continue;
            attachments[i] = step.layer >= 0
                                 ? step.layer_views[layered++].RawPtr()
                                 : step.outputs[i]->GetDefaultView(TEXTURE_VIEW_RENDER_TARGET);
            count = static_cast<Uint32>(i + 1);
        }
        auto* depth = step.depth ? step.depth->GetDefaultView(TEXTURE_VIEW_DEPTH_STENCIL) : nullptr;
        if (step.layer >= 0 && depth)
            depth = step.layer_views.back();
        std::array<ITextureView*, MAX_RENDER_TARGETS> bound{};
        const auto first = step.state.first_output;
        std::ranges::copy_n(attachments.begin(), count, bound.begin() + first);
        context.SetRenderTargets(first + count, bound.data(), depth, transition);
        for (std::size_t i = 0; i < count; ++i)
            if (attachments[i] && step.clears[i])
                context.ClearRenderTarget(attachments[i], step.clears[i], transition);
        if (step.clear_depth)
            context.ClearDepthStencil(depth, CLEAR_DEPTH_FLAG, step.cleared_depth, 0, transition);
        if (!step.pipeline) // This step only clears.
            continue;
        context.SetPipelineState(step.pipeline);
        context.CommitShaderResources(step.resources, transition);
        const Viewport viewport(static_cast<float>(step.left),
                                static_cast<float>(step.bottom),
                                static_cast<float>(step.extent.width),
                                static_cast<float>(step.extent.height),
                                0.0f,
                                step.furthest_depth);
        const auto& size = any_attachment(step)->GetDesc();
        const auto shown = step.viewport.value_or(viewport);
        context.SetViewports(1, &shown, size.Width, size.Height);
        if (const auto& scissor = step.scissor)
            context.SetScissorRects(1, &*scissor, size.Width, size.Height);
        if (step.state.stencil != UiState::Stencil::Off)
            context.SetStencilRef(step.stencil_reference);
        if (step.state.blending[0].source == BLEND_FACTOR_BLEND_FACTOR) {
            const auto factor = step.blend_factor;
            const float factors[] = {factor, factor, factor, factor};
            context.SetBlendFactors(factors);
        }
        if (!step.vertices.empty())
            context.SetVertexBuffers(0,
                                     static_cast<Uint32>(step.vertices.size()),
                                     step.vertices.data(),
                                     nullptr,
                                     transition,
                                     SET_VERTEX_BUFFERS_FLAG_RESET);
        if (step.indirect.commands && !step.indices) {
            DrawIndirectAttribs draw(step.indirect.commands,
                                     DRAW_FLAG_VERIFY_ALL,
                                     step.indirect.capacity,
                                     step.indirect.offset,
                                     step.indirect.stride,
                                     transition);
            context.DrawIndirect(draw);
        } else if (step.indirect.commands) {
            context.SetIndexBuffer(step.indices, 0, transition);
            DrawIndexedIndirectAttribs draw;
            draw.IndexType = VT_UINT32;
            draw.pAttribsBuffer = step.indirect.commands;
            draw.DrawArgsOffset = step.indirect.offset;
            draw.DrawArgsStride =
                step.indirect.stride ? step.indirect.stride : std::uint32_t{sizeof(IndexedRange)};
            draw.DrawCount = step.indirect.capacity;
            draw.Flags = DRAW_FLAG_VERIFY_ALL;
            draw.AttribsBufferStateTransitionMode = transition;
            if (step.indirect.counts) {
                draw.pCounterBuffer = step.indirect.counts;
                draw.CounterOffset = step.indirect.count_offset;
                draw.CounterBufferStateTransitionMode = transition;
            }
            context.DrawIndexedIndirect(draw);
        } else if (step.indices) {
            context.SetIndexBuffer(step.indices, 0, transition);
            context.DrawIndexed(DrawIndexedAttribs{step.count,
                                                   VT_UINT32,
                                                   DRAW_FLAG_VERIFY_ALL,
                                                   step.instances,
                                                   step.first,
                                                   static_cast<Uint32>(step.base_vertex),
                                                   step.first_instance});
        } else {
            context.Draw(DrawAttribs{
                step.count, DRAW_FLAG_VERIFY_ALL, step.instances, step.first, step.first_instance});
        }
    }
    // Leave no attachment bound: the next pass may sample this target.
    context.SetRenderTargets(0, nullptr, nullptr, keep);
    refusal_.clear();
    ++draws_;
    return true;
}

bool FullscreenDevice::present(const Blit& blit) {
    const auto* source = images_.find(blit.source);
    const auto* destination = output(blit.destination, blit.window);
    Steps steps;
    if (!copy_image(source ? source->color.RawPtr() : nullptr,
                    blit.from,
                    destination ? destination->color.RawPtr() : nullptr,
                    blit.to,
                    Filter::Linear,
                    opaque_black,
                    steps))
        return false;
    return record(steps);
}

bool FullscreenDevice::copy_depth(const Blit& blit, bool already_copied) {
    const auto* source = images_.find(blit.source);
    const auto* destination = images_.find(blit.destination);
    if (blit.window || !source || !destination)
        return refuse("the depth images of the copy are not registered");
    if (blit.from.width != blit.to.width || blit.from.height != blit.to.height)
        return refuse("the depth images of the copy differ");
    Steps steps;
    if (!copy_depth_image(source->depth, destination->depth, blit.from, steps))
        return false;
    return already_copied || record(steps);
}

bool FullscreenDevice::copy_color(const RenderResourceRegistry&,
                                  TargetHandle source,
                                  TextureHandle destination,
                                  Extent extent) {
    const auto* target = output(source, !source);
    Steps steps;
    if (!copy_image(target ? target->color.RawPtr() : nullptr,
                    extent,
                    texture(destination),
                    extent,
                    Filter::Nearest,
                    nullptr,
                    steps))
        return false;
    return record(steps);
}

bool FullscreenDevice::dispatch(const ComputeDispatch& command) {
    std::string reason;
    if (!compute_.dispatch(command, reason))
        return refuse(std::move(reason));
    refusal_.clear();
    ++draws_;
    return true;
}
} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
