#include "FullscreenDevice.h"

#include "../AtlasBake.h"
#include "../FoliageDraw.h"
#include "../WaterDraw.h"
#include "GpuTimestamps.h"

#include "Shader.h"
#include "ShaderResourceBinding.h"
#include "TextureView.h"

#include <algorithm>
#include <cstring>
#include <type_traits>
#include <utility>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {
namespace {
using namespace Diligent;

// Values of Pipeline::blend.
constexpr int blend_none = 0;
constexpr int blend_additive = 1;
constexpr int blend_source_alpha = 2;

template<class Entries, class Handle>
auto* lookup(Entries& entries, Handle handle) {
    const auto found =
        std::ranges::find_if(entries, [&](const auto& entry) { return entry.handle == handle; });
    return handle && found != entries.end() ? &*found : nullptr;
}

template<class Entries, class Entry>
void store(Entries& entries, Entry entry) {
    if (auto* known = lookup(entries, entry.handle))
        *known = std::move(entry);
    else
        entries.push_back(std::move(entry));
}

// Array parameters name their first element, as OpenGL reflection does.
std::string_view base_name(std::string_view name) {
    return name.ends_with("[0]") ? name.substr(0, name.size() - 3) : name;
}

bool accepts(const UniformField& field, const Parameter& parameter) {
    return std::visit(
        [&]<class T>(const T& value) {
            if constexpr (std::is_same_v<T, std::span<const Vec3>>)
                return field.type == UniformType::Vec3 && value.size() <= field.count;
            else if (field.count)
                return false;
            else if constexpr (std::is_same_v<T, int>)
                return field.type == UniformType::Int || field.type == UniformType::Bool;
            else if constexpr (std::is_same_v<T, float>)
                return field.type == UniformType::Float || field.type == UniformType::Bool;
            else if constexpr (std::is_same_v<T, Vec2>)
                return field.type == UniformType::Vec2;
            else if constexpr (std::is_same_v<T, Vec3>)
                return field.type == UniformType::Vec3;
            else
                return field.type == UniformType::Mat4;
        },
        parameter.value);
}

void write(std::vector<std::byte>& block, const UniformField& field, const Parameter& parameter) {
    auto* destination = block.data() + field.offset;
    std::visit(
        [&]<class T>(const T& value) {
            if constexpr (std::is_same_v<T, std::span<const Vec3>>) {
                // std140 pads every element to 16 bytes.
                for (std::size_t i = 0; i < value.size(); ++i)
                    std::memcpy(destination + i * 16, &value[i], sizeof(Vec3));
            } else if constexpr (std::is_arithmetic_v<T>) {
                if (field.type == UniformType::Bool) {
                    const std::uint32_t flag = value != T{};
                    std::memcpy(destination, &flag, sizeof(flag));
                } else {
                    std::memcpy(destination, &value, sizeof(value));
                }
            } else {
                std::memcpy(destination, &value, sizeof(value));
            }
        },
        parameter.value);
}

RefCntAutoPtr<IShader>
compile(IRenderDevice& device, SHADER_TYPE type, const std::string& source, std::string& error) {
    ShaderCreateInfo info;
    // Verbatim keeps the version line and the numbers the rewrite chose.
    info.SourceLanguage = SHADER_SOURCE_LANGUAGE_GLSL_VERBATIM;
    info.Desc.Name = type == SHADER_TYPE_VERTEX ? "Fullscreen vertex" : "Fullscreen fragment";
    info.Desc.ShaderType = type;
    info.Source = source.c_str();
    info.SourceLength = source.size();
    info.EntryPoint = "main";
    RefCntAutoPtr<IShader> shader;
    RefCntAutoPtr<IDataBlob> output;
    device.CreateShader(info, &shader, &output);
    if (!shader) {
        error = std::string(info.Desc.Name) + " did not compile";
        if (output && output->GetSize())
            error += ": " + std::string(static_cast<const char*>(output->GetConstDataPtr()),
                                        output->GetSize());
    }
    return shader;
}
} // namespace

FullscreenDevice::FullscreenDevice(DeviceVk& device)
    : device_(device) {
    for (std::size_t i = 0; i < samplers_.size(); ++i) {
        SamplerDesc desc;
        desc.Name = "Fullscreen input";
        desc.MinFilter = desc.MagFilter = desc.MipFilter =
            i / 2 == static_cast<std::size_t>(Filter::Linear) ? FILTER_TYPE_LINEAR
                                                              : FILTER_TYPE_POINT;
        desc.AddressU = desc.AddressV = desc.AddressW =
            i % 2 == static_cast<std::size_t>(Wrap::Repeat) ? TEXTURE_ADDRESS_WRAP
                                                            : TEXTURE_ADDRESS_CLAMP;
        device_.device().CreateSampler(desc, &samplers_[i]);
    }
}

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
    if (source->samplers.size() > capabilities().fragment_texture_slots) {
        error = "the program samples too many images";
        return false;
    }
    Program program{handle, std::move(*source)};
    auto& device = device_.device();
    program.vertex = compile(device, SHADER_TYPE_VERTEX, program.source.vertex, error);
    if (program.vertex)
        program.fragment = compile(device, SHADER_TYPE_PIXEL, program.source.fragment, error);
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
    store(programs_, std::move(program));
    return true;
}

void FullscreenDevice::bind_texture(TextureHandle handle,
                                    ITexture& texture,
                                    Filter filter,
                                    Wrap wrap) {
    // A view of its own, because the sampler belongs to the view.
    TextureViewDesc desc;
    desc.Name = "Fullscreen input";
    desc.ViewType = TEXTURE_VIEW_SHADER_RESOURCE;
    Image image{handle, Ref<ITexture>(&texture), {}};
    texture.CreateView(desc, &image.view);
    if (image.view)
        image.view->SetSampler(
            samplers_[static_cast<std::size_t>(filter) * 2 + static_cast<std::size_t>(wrap)]);
    store(images_, std::move(image));
}

void FullscreenDevice::bind_target(TargetHandle handle, ITexture& texture) {
    store(targets_, Target{handle, Ref<ITexture>(&texture)});
}

bool FullscreenDevice::bind_quad(GeometryHandle handle, std::span<const float, 20> vertices) {
    BufferDesc desc;
    desc.Name = "Fullscreen quad";
    desc.Size = vertices.size_bytes();
    desc.BindFlags = BIND_VERTEX_BUFFER;
    desc.Usage = USAGE_IMMUTABLE;
    const BufferData data(vertices.data(), desc.Size);
    Quad quad{handle, {}};
    device_.device().CreateBuffer(desc, &data, &quad.vertices);
    if (!quad.vertices)
        return false;
    store(quads_, std::move(quad));
    return true;
}

bool FullscreenDevice::refuse(std::string reason) {
    refusal_ = std::move(reason);
    return false;
}

// An unbound OpenGL sampler reads opaque black. Vulkan needs a real image.
ITextureView* FullscreenDevice::empty_view(ViewDimension dimension) {
    std::size_t index = 0;
    TextureDesc desc;
    desc.Name = "Unbound input";
    desc.Type = RESOURCE_DIM_TEX_2D;
    if (dimension == ViewDimension::Volume3D) {
        index = 1;
        desc.Type = RESOURCE_DIM_TEX_3D;
    } else if (dimension == ViewDimension::Array2D) {
        index = 2;
        desc.Type = RESOURCE_DIM_TEX_2D_ARRAY;
    }
    auto& texture = empty_[index];
    if (!texture) {
        desc.Width = desc.Height = 1;
        desc.Format = TEX_FORMAT_RGBA8_UNORM;
        desc.Usage = USAGE_IMMUTABLE;
        desc.BindFlags = BIND_SHADER_RESOURCE;
        constexpr std::array<std::uint8_t, 4> black{0, 0, 0, 255};
        TextureSubResData level(black.data(), black.size(), black.size());
        const TextureData data(&level, 1);
        device_.device().CreateTexture(desc, &data, &texture);
        if (!texture)
            return nullptr;
        texture->GetDefaultView(TEXTURE_VIEW_SHADER_RESOURCE)->SetSampler(samplers_[0]);
    }
    return texture->GetDefaultView(TEXTURE_VIEW_SHADER_RESOURCE);
}

IPipelineState* FullscreenDevice::pipeline(Program& program,
                                           const std::array<TEXTURE_FORMAT, 3>& formats,
                                           int blend) {
    for (auto& known : program.pipelines)
        if (known.formats == formats && known.blend == blend)
            return known.state;

    GraphicsPipelineStateCreateInfo info;
    info.PSODesc.Name = "Fullscreen pass";
    info.PSODesc.ResourceLayout.DefaultVariableType = SHADER_RESOURCE_VARIABLE_TYPE_MUTABLE;
    auto& graphics = info.GraphicsPipeline;
    graphics.PrimitiveTopology = PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    graphics.RasterizerDesc.CullMode = CULL_MODE_NONE;
    graphics.DepthStencilDesc.DepthEnable = False;
    graphics.DepthStencilDesc.DepthWriteEnable = False;
    for (const auto format : formats)
        if (format != TEX_FORMAT_UNKNOWN)
            graphics.RTVFormats[graphics.NumRenderTargets++] = format;
    if (blend != blend_none) {
        // Light over the scene leaves the stored alpha alone.
        auto& color = graphics.BlendDesc.RenderTargets[0];
        color.BlendEnable = True;
        color.SrcBlend = blend == blend_additive ? BLEND_FACTOR_ONE : BLEND_FACTOR_SRC_ALPHA;
        color.DestBlend = blend == blend_additive ? BLEND_FACTOR_ONE : BLEND_FACTOR_INV_SRC_ALPHA;
        color.SrcBlendAlpha = BLEND_FACTOR_ZERO;
        color.DestBlendAlpha = BLEND_FACTOR_ONE;
        // The reactive and composition masks gather coverage instead.
        graphics.BlendDesc.IndependentBlendEnable = graphics.NumRenderTargets > 1;
        for (Uint8 i = 1; i < graphics.NumRenderTargets; ++i) {
            auto& mask = graphics.BlendDesc.RenderTargets[i];
            mask.BlendEnable = True;
            mask.SrcBlend = mask.SrcBlendAlpha = BLEND_FACTOR_ONE;
            mask.DestBlend = BLEND_FACTOR_INV_SRC_COLOR;
            mask.DestBlendAlpha = BLEND_FACTOR_INV_SRC_ALPHA;
        }
    }
    const LayoutElement elements[] = {LayoutElement{0, 0, 3, VT_FLOAT32, False},
                                      LayoutElement{1, 0, 2, VT_FLOAT32, False}};
    graphics.InputLayout.LayoutElements = elements;
    graphics.InputLayout.NumElements = 2;
    info.pVS = program.vertex;
    info.pPS = program.fragment;
    Pipeline created{formats, blend, {}};
    device_.device().CreateGraphicsPipelineState(info, &created.state);
    if (!created.state)
        return nullptr;
    program.pipelines.push_back(std::move(created));
    return program.pipelines.back().state;
}

bool FullscreenDevice::draw(const Draw& draw) {
    // Decide everything first. Nothing below the last refusal may fail quietly.
    const auto* blend = std::get_if<Blend>(&draw.state);
    if (!blend && !std::holds_alternative<ClearColor>(draw.state))
        return refuse("this draw state is not implemented on Vulkan");
    if (draw.write)
        return refuse("a uniform writer issues OpenGL calls");
    auto* program = lookup(programs_, draw.program);
    if (!program)
        return refuse("the program is not registered");
    const auto* target = lookup(targets_, draw.target);
    if (!target)
        return refuse("the target is not registered");
    const auto* quad = lookup(quads_, draw.geometry);
    if (!quad)
        return refuse("the geometry is not registered");
    const auto& size = target->texture->GetDesc();
    if (!draw.width || !draw.height || draw.width > size.Width || draw.height > size.Height)
        return refuse("the draw extent does not fit the target");

    // Both color attachments and sampled images, so a feedback loop is caught.
    std::array<ITexture*, 3> outputs{target->texture};
    const auto& masks = draw.transparency;
    if (masks) {
        const auto* reactive = lookup(images_, masks.reactive);
        const auto* composition = lookup(images_, masks.composition);
        if (!reactive || !composition || !lookup(images_, masks.disocclusion))
            return refuse("a transparency mask is not registered");
        if (blend) {
            outputs[1] = reactive->texture;
            outputs[2] = composition->texture;
        }
        for (const auto* mask : {reactive, composition}) {
            const auto& desc = mask->texture->GetDesc();
            if (desc.Width != draw.width || desc.Height != draw.height ||
                !(desc.BindFlags & BIND_RENDER_TARGET))
                return refuse("a transparency mask does not match the draw");
        }
        // Attachments of one pass must share an extent on Vulkan.
        if (blend && (size.Width != draw.width || size.Height != draw.height))
            return refuse("the transparency masks do not match the target");
    } else if (masks.reactive || masks.composition || masks.disocclusion) {
        return refuse("the transparency masks are incomplete");
    }

    const auto& declared = program->source.samplers;
    if (draw.textures.size() != declared.size())
        return refuse("the sampled images do not match the program");
    std::vector<ITextureView*> views(declared.size());
    for (const auto& input : draw.textures) {
        const auto* sampler = program->source.sampler(input.name);
        if (!sampler || sampler->dimension != input.dimension)
            return refuse("sampled image '" + std::string(input.name) +
                          "' does not match the program");
        auto& view = views[static_cast<std::size_t>(sampler - declared.data())];
        if (view)
            return refuse("sampled image '" + std::string(input.name) + "' is given twice");
        if (!input.texture) {
            if (!input.allow_unbound)
                return refuse("sampled image '" + std::string(input.name) + "' is missing");
            view = empty_view(input.dimension);
        } else if (const auto* image = lookup(images_, input.texture)) {
            const auto type = image->texture->GetDesc().Type;
            const auto expected = input.dimension == ViewDimension::Volume3D ? RESOURCE_DIM_TEX_3D
                                  : input.dimension == ViewDimension::Array2D
                                      ? RESOURCE_DIM_TEX_2D_ARRAY
                                      : RESOURCE_DIM_TEX_2D;
            if (type != expected)
                return refuse("sampled image '" + std::string(input.name) +
                              "' has another dimension");
            if (std::ranges::find(outputs, image->texture.RawPtr()) != outputs.end())
                return refuse("sampled image '" + std::string(input.name) +
                              "' is also being drawn to");
            view = image->view;
        }
        if (!view)
            return refuse("sampled image '" + std::string(input.name) + "' is not registered");
    }
    for (const auto& parameter : draw.parameters) {
        // OpenGL ignores a name the program does not have. A wrong type is a bug.
        const auto* field = program->source.uniform(base_name(parameter.name));
        if (field && !accepts(*field, parameter))
            return refuse("parameter '" + std::string(parameter.name) + "' has the wrong type");
    }

    std::array<TEXTURE_FORMAT, 3> formats{};
    std::array<ITextureView*, 3> attachments{};
    Uint32 attachment_count = 0;
    for (auto* output : outputs) {
        if (!output)
            continue;
        formats[attachment_count] = output->GetDesc().Format;
        attachments[attachment_count] = output->GetDefaultView(TEXTURE_VIEW_RENDER_TARGET);
        if (!attachments[attachment_count++])
            return refuse("the target cannot be drawn to");
    }
    const int mode = !blend                      ? blend_none
                     : *blend == Blend::Additive ? blend_additive
                                                 : blend_source_alpha;
    auto* state = pipeline(*program, formats, mode);
    if (!state)
        return refuse("the pipeline could not be created");
    RefCntAutoPtr<IShaderResourceBinding> resources;
    state->CreateShaderResourceBinding(&resources, true);
    if (!resources)
        return refuse("the resource bindings could not be created");
    for (const auto stage : {SHADER_TYPE_VERTEX, SHADER_TYPE_PIXEL}) {
        // The compiler drops what a stage never reads, so a variable may be absent.
        if (auto* block = resources->GetVariableByName(stage, VulkanProgram::block_name))
            block->Set(program->uniforms);
        for (std::size_t i = 0; i < declared.size(); ++i)
            if (auto* image = resources->GetVariableByName(stage, declared[i].name.c_str()))
                image->Set(views[i]);
    }

    for (const auto& parameter : draw.parameters)
        if (const auto* field = program->source.uniform(base_name(parameter.name)))
            write(program->values, *field, parameter);

    auto& context = device_.context();
    const DebugScope scope(context, "Fullscreen pass");
    constexpr auto transition = RESOURCE_STATE_TRANSITION_MODE_TRANSITION;
    if (program->uniforms)
        context.UpdateBuffer(
            program->uniforms, 0, program->values.size(), program->values.data(), transition);
    // Move inputs out of their attachment layout before the render pass begins.
    context.SetRenderTargets(0, nullptr, nullptr, RESOURCE_STATE_TRANSITION_MODE_NONE);
    context.SetPipelineState(state);
    context.CommitShaderResources(resources, transition);
    context.SetRenderTargets(attachment_count, attachments.data(), nullptr, transition);
    if (!blend) {
        constexpr float black[] = {0, 0, 0, 1};
        context.ClearRenderTarget(attachments[0], black, transition);
    }
    const Viewport viewport(
        0.0f, 0.0f, static_cast<float>(draw.width), static_cast<float>(draw.height));
    context.SetViewports(1, &viewport, size.Width, size.Height);
    IBuffer* buffers[] = {quad->vertices};
    const Uint64 offsets[] = {0};
    context.SetVertexBuffers(0, 1, buffers, offsets, transition, SET_VERTEX_BUFFERS_FLAG_RESET);
    context.Draw(DrawAttribs{4, DRAW_FLAG_VERIFY_ALL});
    // Leave no attachment bound: the next pass may sample this target.
    context.SetRenderTargets(0, nullptr, nullptr, RESOURCE_STATE_TRANSITION_MODE_NONE);
    refusal_.clear();
    ++draws_;
    return true;
}

namespace {
constexpr const char* unavailable = "this operation is not implemented on Vulkan";
}
bool FullscreenDevice::draw_ui(const UiDraw&) {
    return refuse(unavailable);
}
bool FullscreenDevice::dispatch(const ComputeDispatch&) {
    return refuse(unavailable);
}
bool FullscreenDevice::present(const Blit&) {
    return refuse(unavailable);
}
bool FullscreenDevice::copy_depth(const Blit&, bool) {
    return refuse(unavailable);
}
bool FullscreenDevice::copy_color(const RenderResourceRegistry&,
                                  TargetHandle,
                                  TextureHandle,
                                  Extent) {
    return refuse(unavailable);
}
bool FullscreenDevice::draw_shadow(const ShadowDraw&) {
    return refuse(unavailable);
}
bool FullscreenDevice::draw_static(const StaticBatch&) {
    return refuse(unavailable);
}
FoliageResult FullscreenDevice::draw_foliage(const FoliageDraw&) {
    refuse(unavailable);
    return {};
}
bool FullscreenDevice::draw_scene(const SceneDraw&) {
    return refuse(unavailable);
}
bool FullscreenDevice::draw_particles(const ParticleDraw&) {
    return refuse(unavailable);
}
bool FullscreenDevice::draw_waterfalls(const WaterfallDraw&) {
    return refuse(unavailable);
}
WaterResult FullscreenDevice::draw_water(const WaterDraw&) {
    refuse(unavailable);
    return {};
}
BakedAtlas FullscreenDevice::bake_atlas(const AtlasBake&, std::string& error) {
    refuse(unavailable);
    error = unavailable;
    return {};
}
bool FullscreenDevice::begin_gbuffer(const GBufferBegin&) {
    return refuse(unavailable);
}
bool FullscreenDevice::bind_gbuffer(const GBufferProgram&) {
    return refuse(unavailable);
}
bool FullscreenDevice::draw_skinned(const SkinnedDraw&) {
    return refuse(unavailable);
}
bool FullscreenDevice::draw_skinned_caster(const SkinnedCasterDraw&) {
    return refuse(unavailable);
}
bool FullscreenDevice::draw_instances(const InstanceDraw&) {
    return refuse(unavailable);
}
bool FullscreenDevice::draw_casters(const CasterDraw&) {
    return refuse(unavailable);
}
bool FullscreenDevice::draw_impostors(const ImpostorDraw&) {
    return refuse(unavailable);
}
bool FullscreenDevice::draw_glass(const GlassAccum&) {
    return refuse(unavailable);
}
bool FullscreenDevice::resolve_glass(const GlassResolve&) {
    return refuse(unavailable);
}
} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
