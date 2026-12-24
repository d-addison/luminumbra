#include "FullscreenDevice.h"

#include "../../RenderResourceRegistry.h"

#include "TextureView.h"

#include <algorithm>
#include <cstring>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {
namespace {
using namespace Diligent;

constexpr char fill_fragment[] = "#version 450 core\n"
                                 "layout (location = 0) out vec4 color;\n"
                                 "uniform vec4 u_color;\n"
                                 "void main() {\n"
                                 "    color = u_color;\n"
                                 "}\n";
// A blit whose edges may be the wrong way round. OpenGL leaves pixels alone that come
// from outside the source.
constexpr char copy_fragment[] =
    "#version 450 core\n"
    "layout (location = 0) out vec4 color;\n"
    "uniform sampler2D u_source;\n"
    "uniform vec2 u_from;\n"
    "uniform vec2 u_to;\n"
    "uniform vec2 u_scale;\n"
    "uniform bool u_linear;\n"
    "void main() {\n"
    "    vec2 position = u_from + (gl_FragCoord.xy - u_to) * u_scale;\n"
    "    vec2 size = vec2(textureSize(u_source, 0));\n"
    "    if (any(lessThan(position, vec2(0.0))) || any(greaterThanEqual(position, size)))\n"
    "        discard;\n"
    "    if (u_linear)\n"
    "        color = textureLod(u_source, position / size, 0.0);\n"
    "    else\n"
    "        color = texelFetch(u_source, ivec2(position), 0);\n"
    "}\n";

std::uint32_t components(UniformType type) {
    switch (type) {
        case UniformType::Float:
            return 1;
        case UniformType::Vec2:
            return 2;
        case UniformType::Vec4:
            return 4;
        case UniformType::Mat4:
            return 16;
        default:
            return 0; // No UI program sets any other from floats.
    }
}

UiState::Area between(const UiCopy::Edges& edges) {
    const auto [left, right] = std::minmax(edges.left, edges.right);
    const auto [bottom, top] = std::minmax(edges.bottom, edges.top);
    return {left, bottom, right - left, top - bottom};
}

SAMPLE_COUNT sample_count(IRenderDevice& device, int wanted) {
    const auto supported =
        device.GetTextureFormatInfoExt(vulkan_format(StorageFormat::RGBA8Unorm)).SampleCounts &
        device.GetTextureFormatInfoExt(vulkan_format(StorageFormat::Depth24Stencil8)).SampleCounts;
    for (int count = 2; count <= 64; count *= 2)
        if (count >= wanted && (supported & static_cast<SAMPLE_COUNT>(count)))
            return static_cast<SAMPLE_COUNT>(count);
    return SAMPLE_COUNT_1;
}
} // namespace

bool FullscreenDevice::add_ui_program(ProgramHandle program,
                                      std::string_view vertex,
                                      std::string_view fragment,
                                      std::string& error) {
    return add_program(program, vertex, fragment, error);
}

// OpenGL ignores a name that the program lacks. A value of the wrong shape is a bug,
// which the next draw reports.
void FullscreenDevice::set_ui_parameter(ProgramHandle handle,
                                        std::string_view name,
                                        std::span<const float> values) {
    auto* program = lookup(programs_, handle);
    const auto field = program ? program->source.locate(name) : std::nullopt;
    if (!field)
        return;
    const std::size_t each = components(field->type);
    if (!each || values.size() % each || values.size() / each > std::max(field->count, 1u)) {
        ui_error_ = "parameter '" + std::string(name) + "' has the wrong type";
        return;
    }
    for (std::size_t i = 0; i * each < values.size(); ++i)
        std::memcpy(program->values.data() + field->offset + i * field->stride,
                    values.data() + i * each,
                    each * sizeof(float));
}
void FullscreenDevice::set_ui_parameter(ProgramHandle handle, std::string_view name, int value) {
    auto* program = lookup(programs_, handle);
    const auto field = program ? program->source.locate(name) : std::nullopt;
    if (!field)
        return;
    if (field->type == UniformType::Int)
        std::memcpy(program->values.data() + field->offset, &value, sizeof(value));
    else
        ui_error_ = "parameter '" + std::string(name) + "' has the wrong type";
}

bool FullscreenDevice::create_ui_mesh(GeometryHandle mesh,
                                      std::span<const std::byte> vertices,
                                      std::span<const int> indices) {
    if (std::ranges::any_of(indices, [](int index) { return index < 0; }))
        return refuse("a UI mesh has a negative index");
    const std::vector<std::uint32_t> unsigned_indices(indices.begin(), indices.end());
    const std::span<const std::byte> buffers[] = {vertices};
    return bind_mesh(mesh,
                     {{{0, 0, 2}, {1, 0, 4, VT_UINT8, true, 8}, {2, 0, 2, VT_FLOAT32, false, 12}},
                      {{static_cast<std::uint32_t>(vertex_bytes)}}},
                     buffers,
                     unsigned_indices) ||
           refuse("the UI mesh could not be created");
}

bool FullscreenDevice::create_ui_texture(TextureHandle handle,
                                         std::span<const unsigned char> pixels,
                                         int width,
                                         int height) {
    Rendering::TextureDesc desc;
    desc.debug_label = "UI image";
    desc.format = StorageFormat::RGBA8Unorm;
    desc.width = static_cast<std::uint32_t>(std::max(width, 0));
    desc.height = static_cast<std::uint32_t>(std::max(height, 0));
    desc.min_filter = desc.mag_filter = SamplerFilter::Linear;
    desc.wrap_s = desc.wrap_t = SamplerWrap::Repeat;
    if (!images_.create(handle, desc))
        return refuse("the UI image could not be created");
    if (pixels.empty()) {
        clear_image(*texture(handle));
        return true;
    }
    return images_.upload(handle, std::as_bytes(pixels)) || refuse("the UI image has another size");
}

// New images start transparent. OpenGL leaves them undefined.
void FullscreenDevice::clear_image(ITexture& image) {
    static constexpr float transparent[] = {0, 0, 0, 0};
    Step step;
    step.outputs[0] = &image;
    step.clears[0] = transparent;
    static_cast<void>(record({step})); // The next draw reports a lost device.
}

void FullscreenDevice::clear_window(const std::array<float, 4>& color) {
    if (!window_.color)
        return;
    Step step;
    step.outputs[0] = window_.color;
    step.clears[0] = color.data();
    step.depth = window_.depth;
    step.clear_depth = window_.depth != nullptr;
    static_cast<void>(record({step}));
}

bool FullscreenDevice::create_ui_layer(const Layer& layer) {
    if (!layer.target || layer.width < 1 || layer.height < 1 || layer.samples < 0)
        return refuse("the UI layer has no size");
    const auto width = static_cast<std::uint32_t>(layer.width);
    const auto height = static_cast<std::uint32_t>(layer.height);
    const auto samples =
        layer.samples ? sample_count(device_.device(), layer.samples) : SAMPLE_COUNT_1;
    const auto attachment = [&](StorageFormat format, BIND_FLAGS use, const char* label) {
        Diligent::TextureDesc desc;
        desc.Name = label;
        desc.Type = RESOURCE_DIM_TEX_2D;
        desc.Width = width;
        desc.Height = height;
        desc.Format = vulkan_format(format);
        desc.SampleCount = samples;
        desc.BindFlags = use;
        Ref<ITexture> image;
        device_.device().CreateTexture(desc, nullptr, &image);
        return image;
    };
    Ref<ITexture> color;
    if (layer.samples) {
        color = attachment(StorageFormat::RGBA8Unorm, BIND_RENDER_TARGET, "UI layer");
    } else {
        Rendering::TextureDesc desc;
        desc.debug_label = "UI layer";
        desc.format = StorageFormat::RGBA8Unorm;
        desc.width = width;
        desc.height = height;
        desc.min_filter = desc.mag_filter = SamplerFilter::Linear;
        desc.wrap_s = desc.wrap_t = SamplerWrap::ClampToBorder;
        desc.has_border_color = true;
        desc.border_color = {0, 0, 0, 0};
        if (images_.create(layer.image, desc))
            color = texture(layer.image);
    }
    if (!color)
        return refuse("the UI layer could not be created");
    Ref<ITexture> stencil;
    if (layer.stencil) {
        if (const auto* shared = images_.find(layer.stencil)) {
            stencil = shared->texture;
        } else {
            stencil =
                attachment(StorageFormat::Depth24Stencil8, BIND_DEPTH_STENCIL, "UI layer stencil");
            if (!stencil)
                return refuse("the stencil of the UI layer could not be created");
            images_.bind(layer.stencil, *stencil);
        }
    }
    images_.bind(layer.target, color, stencil);
    clear_image(*color);
    return true;
}

void FullscreenDevice::release_ui(GeometryHandle mesh) {
    std::erase_if(geometry_, [&](const Geometry& known) { return known.handle == mesh; });
}
void FullscreenDevice::release_ui(TextureHandle image) {
    images_.erase(image);
}
void FullscreenDevice::release_ui(DepthHandle stencil) {
    images_.erase(stencil);
}
void FullscreenDevice::release_ui(TargetHandle target) {
    images_.erase(target);
}

bool FullscreenDevice::ui_step(TargetHandle handle, bool window, const UiState& state, Step& step) {
    const auto* target = output(handle, window);
    if (!target || !target->color || (window && handle))
        return refuse(window ? "there is no Vulkan window" : "the UI layer is not registered");
    step.outputs[0] = target->color;
    step.depth = target->depth;
    const auto& size = target->color->GetDesc();
    step.extent = {size.Width, size.Height};
    if (state.scissored)
        limit(state.scissor, step);
    return true;
}

// Narrows what the step may write to. Everything outside the target is left out.
void FullscreenDevice::limit(const UiState::Area& area, Step& step) {
    if (!step.scissor)
        step.scissor = Rect(
            0, 0, static_cast<Int32>(step.extent.width), static_cast<Int32>(step.extent.height));
    auto& rect = *step.scissor;
    // Wide enough for any sum of two edges.
    const auto end = [](int start, int length) {
        return std::min<std::int64_t>(std::int64_t{start} + length, 0x7fffffff);
    };
    rect.left = std::max(rect.left, area.left);
    rect.top = std::max(rect.top, area.bottom);
    rect.right = static_cast<Int32>(std::min<std::int64_t>(rect.right, end(area.left, area.width)));
    rect.bottom =
        static_cast<Int32>(std::min<std::int64_t>(rect.bottom, end(area.bottom, area.height)));
}

bool FullscreenDevice::draw_ui(const UiDraw& command) {
    if (!ui_error_.empty())
        return refuse(std::exchange(ui_error_, {}));
    auto* program = lookup(programs_, command.program);
    const auto* mesh = lookup(geometry_, command.geometry);
    if (!program || !mesh || !mesh->indices || command.index_count <= 0 ||
        command.first_index < 0 ||
        std::uint64_t{static_cast<std::uint32_t>(command.first_index)} +
                static_cast<std::uint32_t>(command.index_count) >
            mesh->count)
        return refuse("the UI program or mesh is not registered");
    if (command.keep_image)
        return refuse("a UI draw must name its image");
    const auto* image = images_.find(command.image);
    const auto* mask = images_.find(command.mask);
    if ((command.image && !image) || (command.mask && (!mask || !image)))
        return refuse("a UI image is not registered");
    return run(*program, [&](Steps& steps) {
        Step step;
        Views views;
        if (!ui_step(command.target, command.window, command.state, step) ||
            !empty_views(*program, views))
            return false;
        if (image)
            give(*program, views, "_tex", image->view);
        if (mask)
            give(*program, views, "_texMask", mask->view);
        use(*mesh, step);
        step.count = static_cast<std::uint32_t>(command.index_count);
        step.first = static_cast<std::uint32_t>(command.first_index);
        const auto& state = command.state;
        step.viewport = Viewport(static_cast<float>(state.viewport.left),
                                 static_cast<float>(state.viewport.bottom),
                                 static_cast<float>(state.viewport.width),
                                 static_cast<float>(state.viewport.height));
        if (state.blend == UiState::Blend::Premultiplied)
            step.state.blending[0] = {true,
                                      BLEND_FACTOR_ONE,
                                      BLEND_FACTOR_INV_SRC_ALPHA,
                                      BLEND_FACTOR_ONE,
                                      BLEND_FACTOR_INV_SRC_ALPHA};
        else if (state.blend == UiState::Blend::Factor)
            step.state.blending[0] = {true,
                                      BLEND_FACTOR_BLEND_FACTOR,
                                      BLEND_FACTOR_ZERO,
                                      BLEND_FACTOR_BLEND_FACTOR,
                                      BLEND_FACTOR_ZERO};
        step.blend_factor = state.factor;
        const bool marks = state.stencil == UiState::Stencil::Replace ||
                           state.stencil == UiState::Stencil::Increase;
        if (marks)
            step.state.blending[0].mask = 0;
        // Without a stencil OpenGL passes every test and writes nothing.
        if (step.depth)
            step.state.stencil = state.stencil;
        step.stencil_reference =
            marks ? 1 : static_cast<std::uint32_t>(std::clamp(state.reference, 0, 255));
        const bool nothing =
            state.viewport.width <= 0 || state.viewport.height <= 0 || empty_scissor(step);
        return nothing || prepare(*program, views, std::move(step), steps);
    });
}

bool FullscreenDevice::clear_ui(const UiClear& command) {
    if (!make_internal(ui_fill_, fill_fragment, "the UI fill"))
        return false;
    return run(ui_fill_, [&](Steps& steps) {
        Step step;
        if (!ui_step(command.target, command.window, command.state, step))
            return false;
        step.count = 3;
        const bool stencil = command.part == UiClear::Part::Stencil;
        if (stencil) {
            step.state.blending[0].mask = 0;
            step.state.stencil = UiState::Stencil::Replace; // By the reference, which is zero.
        }
        const float alpha = command.part == UiClear::Part::OpaqueBlack ? 1.f : 0.f;
        assign(ui_fill_, "u_color", glm::vec4(0, 0, 0, alpha));
        if (empty_scissor(step) || (stencil && !step.depth))
            return true;
        return prepare(ui_fill_, {}, std::move(step), steps);
    });
}

bool FullscreenDevice::copy_ui(const UiCopy& command) {
    const auto* from = images_.find(command.source);
    if (!from || !from->color)
        return refuse("the copied UI layer is not registered");
    ITexture* source = from->color;
    const bool gathered = source->GetDesc().SampleCount > 1;
    Steps steps;
    if (command.texture) {
        if (command.destination || gathered || command.to.right < 1 || command.to.top < 1)
            return refuse("a copy to an image needs a plain UI layer");
        const Extent extent{static_cast<std::uint32_t>(command.to.right),
                            static_cast<std::uint32_t>(command.to.top)};
        if (!copy_image(
                source, extent, texture(command.texture), extent, Filter::Nearest, nullptr, steps))
            return false;
        return record(steps);
    }
    if (command.source == command.destination)
        return refuse("a UI layer cannot be copied to itself");
    if (!make_internal(ui_copy_, copy_fragment, "the UI copy"))
        return false;
    return run(ui_copy_, [&](Steps& planned) {
        Step step;
        if (!ui_step(command.destination, false, command.state, step))
            return false;
        step.depth = nullptr;
        limit(between(command.to), step);
        if (empty_scissor(step) || !between(command.from).width || !between(command.from).height)
            return true;
        if (gathered) {
            // Vulkan resolves whole images, and only into another image.
            const auto& desc = source->GetDesc();
            if (!resolved_ || !same_extent(*resolved_, *source)) {
                Diligent::TextureDesc plain;
                plain.Name = "Resolved UI layer";
                plain.Type = RESOURCE_DIM_TEX_2D;
                plain.Width = desc.Width;
                plain.Height = desc.Height;
                plain.Format = desc.Format;
                plain.BindFlags = BIND_SHADER_RESOURCE | BIND_RENDER_TARGET;
                resolved_.Release();
                device_.device().CreateTexture(plain, nullptr, &resolved_);
                if (!resolved_)
                    return refuse("the image for the resolved UI layer could not be created");
            }
            Step resolve;
            resolve.source = source;
            resolve.destination = resolved_;
            resolve.resolves = true;
            planned.push_back(std::move(resolve));
            source = resolved_;
        }
        TextureViewDesc desc;
        desc.Name = "Copied UI layer";
        desc.ViewType = TEXTURE_VIEW_SHADER_RESOURCE;
        Views views(1);
        source->CreateView(desc, &views[0]);
        if (!views[0])
            return refuse("the copied UI layer cannot be read");
        views[0]->SetSampler(
            images_.sampler(command.linear ? Filter::Linear : Filter::Nearest, Wrap::Clamp));
        const auto &in = command.from, &out = command.to;
        assign(ui_copy_, "u_from", glm::vec2(in.left, in.bottom));
        assign(ui_copy_, "u_to", glm::vec2(out.left, out.bottom));
        assign(ui_copy_,
               "u_scale",
               glm::vec2(in.right - in.left, in.top - in.bottom) /
                   glm::vec2(out.right - out.left, out.top - out.bottom));
        assign(ui_copy_, "u_linear", command.linear ? 1 : 0);
        step.count = 3;
        return prepare(ui_copy_, views, std::move(step), planned);
    });
}
} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
