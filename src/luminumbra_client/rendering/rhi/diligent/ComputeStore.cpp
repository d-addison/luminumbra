#include "ComputeStore.h"
#include "GlslShader.h"
#include "GpuTimestamps.h"

#include "TextureView.h"

#include <algorithm>
#include <cstring>
#include <optional>
#include <type_traits>
#include <utility>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {
namespace {
using namespace Diligent;

bool contains(NextUse mask, NextUse bits) {
    return (static_cast<u32>(mask) & static_cast<u32>(bits)) == static_cast<u32>(bits);
}
// A write must say who reads it next, and only uses the resource supports.
bool valid_next_use(Access access, NextUse after, NextUse allowed) {
    return (access == Access::Read || after != NextUse::None) && contains(allowed, after);
}

bool accepts(UniformType type, ValueType value) {
    switch (value) {
        case ValueType::Int:
            return type == UniformType::Int || type == UniformType::Bool;
        case ValueType::Uint:
            return type == UniformType::Uint || type == UniformType::Bool;
        case ValueType::Float:
            return type == UniformType::Float || type == UniformType::Bool;
        case ValueType::Int2:
            return type == UniformType::IVec2;
        case ValueType::Float2:
            return type == UniformType::Vec2;
        case ValueType::Float3:
            return type == UniformType::Vec3;
        case ValueType::Float4:
            return type == UniformType::Vec4;
        case ValueType::Matrix4:
            return type == UniformType::Mat4;
    }
    return false;
}

void write(std::vector<std::byte>& block, const UniformField& field, const ComputeValue& value) {
    std::visit(
        [&]<class T>(const T& given) {
            if constexpr (std::is_arithmetic_v<T>) {
                if (field.type == UniformType::Bool) {
                    const u32 flag = given != T{};
                    std::memcpy(block.data() + field.offset, &flag, sizeof(flag));
                    return;
                }
            }
            if constexpr (!std::is_same_v<T, std::monostate>)
                std::memcpy(block.data() + field.offset, &given, sizeof(given));
        },
        value);
}

// A depth image has a read layout of its own.
RESOURCE_STATE read_state(const ITexture& texture) {
    return texture.GetDesc().BindFlags & BIND_DEPTH_STENCIL ? RESOURCE_STATE_DEPTH_READ
                                                            : RESOURCE_STATE_SHADER_RESOURCE;
}

StateTransitionDesc whole(ITexture& texture, RESOURCE_STATE state) {
    return {&texture, RESOURCE_STATE_UNKNOWN, state, STATE_TRANSITION_FLAG_UPDATE_STATE};
}
} // namespace

struct ComputeStore::Plan {
    std::vector<Ref<ITextureView>> samples; // In layout order. Null if left out.
    std::vector<Ref<ITextureView>> views;   // Of the storage images.
    std::vector<StorageUse> images;
    std::vector<ITexture*> sampled;
    std::vector<Storage*> buffers;
    std::vector<std::byte> values;
};

ComputeStore::ComputeStore(DeviceVk& device, ImageStore& images)
    : device_(device)
    , images_(images) {}

std::optional<ComputeStore::Kernel> ComputeStore::compile(std::string_view text,
                                                          std::string& error) {
    // Vulkan gives no error of its own for this. The behavior is just undefined.
    if (!device_.snapshot().adapter.long_integers &&
        text.find("GL_ARB_gpu_shader_int64") != std::string_view::npos) {
        error = "the adapter has no 64-bit shader integers";
        return {};
    }
    auto source = to_vulkan_compute(text, error);
    if (!source)
        return {};
    auto shader =
        compile_glsl(device_.device(), SHADER_TYPE_COMPUTE, "Compute", source->compute, error);
    if (!shader)
        return {};
    return Kernel{std::move(*source), std::move(shader)};
}

bool ComputeStore::add_program(ProgramHandle handle,
                               std::string_view text,
                               ComputeLayout layout,
                               std::string& error) {
    const auto kernel = compile(text, error);
    if (kernel)
        return add_program(handle, *kernel, std::move(layout), error);
    error = layout.name + ": " + error;
    return false;
}

bool ComputeStore::add_program(ProgramHandle handle,
                               const Kernel& kernel,
                               ComputeLayout layout,
                               std::string& error) {
    if (!handle) {
        error = "the program handle is empty";
        return false;
    }
    const auto* source = &kernel.source;
    // Something the layout leaves out would read or overwrite a stranger's data.
    if (source->samplers.size() != layout.samples.size()) {
        error = "the layout does not list every sampled image";
        return false;
    }
    for (const auto& slot : layout.samples) {
        const auto* sampler = source->sampler(slot.name);
        if (!sampler || sampler->dimension != slot.dimension) {
            error = "sampled image '" + slot.name + "' does not match the program";
            return false;
        }
    }
    for (const auto& image : source->images)
        if (image.gl_binding >= layout.images.size() ||
            layout.images[image.gl_binding].dimension != image.dimension) {
            error = "storage image '" + image.name + "' does not match the layout";
            return false;
        }
    for (const auto& buffer : source->buffers)
        if (buffer.uniform ||
            std::ranges::find(layout.buffers, buffer.gl_binding, &BufferSlot::binding) ==
                layout.buffers.end()) {
            error = "buffer '" + buffer.name + "' is not in the layout";
            return false;
        }
    for (const auto& slot : layout.constants) {
        const auto field = source->locate(slot.name);
        if (field && !accepts(field->type, slot.type)) {
            error = "parameter '" + slot.name + "' has the wrong type";
            return false;
        }
    }

    Program program{handle, *source, std::move(layout), {}, {}, {}};
    auto& device = device_.device();
    ComputePipelineStateCreateInfo info;
    info.PSODesc.Name = program.layout.name.c_str();
    info.PSODesc.ResourceLayout.DefaultVariableType = SHADER_RESOURCE_VARIABLE_TYPE_MUTABLE;
    info.pCS = kernel.shader;
    device.CreateComputePipelineState(info, &program.pipeline);
    if (!program.pipeline) {
        error = "the compute pipeline could not be created";
        return false;
    }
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

bool ComputeStore::create_buffer(BufferHandle handle,
                                 std::size_t bytes,
                                 BufferUsage usage,
                                 const char* label,
                                 std::span<const std::byte> data) {
    // Shaders read whole words, and Vulkan updates and clears in words.
    if (!handle || !bytes || (!data.empty() && data.size() != bytes))
        return false;
    BufferDesc desc;
    desc.Name = label;
    desc.Size = (bytes + 3) / 4 * 4;
    desc.Usage = USAGE_DEFAULT;
    desc.Mode = BUFFER_MODE_RAW;
    desc.BindFlags = BIND_UNORDERED_ACCESS | BIND_SHADER_RESOURCE;
    if (usage == BufferUsage::Vertex)
        desc.BindFlags |= BIND_VERTEX_BUFFER;
    if (usage == BufferUsage::Indirect)
        desc.BindFlags |= BIND_INDIRECT_DRAW_ARGS;
    Storage storage{handle, {}, usage, NextUse::None};
    device_.device().CreateBuffer(desc, nullptr, &storage.buffer);
    if (!storage.buffer)
        return false;
    store(buffers_, std::move(storage));
    return data.empty() || update(handle, 0, data);
}

bool ComputeStore::update(BufferHandle handle,
                          std::size_t offset,
                          std::span<const std::byte> data) {
    auto* storage = lookup(buffers_, handle);
    if (!storage || data.empty())
        return false;
    const auto size = static_cast<std::size_t>(storage->buffer->GetDesc().Size);
    if (offset > size || data.size() > size - offset)
        return false;
    storage->after = NextUse::None;
    device_.context().SetRenderTargets(0, nullptr, nullptr, RESOURCE_STATE_TRANSITION_MODE_NONE);
    device_.context().UpdateBuffer(storage->buffer,
                                   offset,
                                   data.size(),
                                   data.data(),
                                   RESOURCE_STATE_TRANSITION_MODE_TRANSITION);
    return true;
}

bool ComputeStore::resolve(const ComputeDispatch& command,
                           const Program& program,
                           Plan& plan,
                           std::string& refusal) {
    const auto refuse = [&](std::string reason) {
        refusal = program.layout.name + ": " + std::move(reason);
        return false;
    };
    const auto& layout = program.layout;
    // The smallest limit every Vulkan driver has, and the one OpenGL uses.
    for (const auto count : {command.x, command.y, command.z})
        if (!count || count > 65535)
            return refuse("the group count is out of range");
    if (command.samples.size() != layout.samples.size() ||
        command.images.size() != layout.images.size() ||
        command.buffers.size() != layout.buffers.size() ||
        command.constants.size() != layout.constants.size())
        return refuse("the command does not match the layout");

    plan.values = program.values;
    const auto set = [&](std::string_view name, const ComputeValue& value) {
        // OpenGL ignores a parameter the program does not use.
        if (const auto field = program.source.locate(name))
            write(plan.values, *field, value);
    };
    for (std::size_t i = 0; i < command.constants.size(); ++i) {
        const auto& slot = layout.constants[i];
        const auto type = command.constants[i].index();
        if (type != static_cast<std::size_t>(slot.type) && !(slot.optional && type == 0))
            return refuse("parameter '" + slot.name + "' has the wrong type");
        set(slot.name, command.constants[i]);
    }

    for (std::size_t i = 0; i < command.images.size(); ++i) {
        const auto& given = command.images[i];
        const auto& slot = layout.images[i];
        const auto* image = images_.find(given.texture);
        if (!image || !image->storage)
            return refuse("storage image " + std::to_string(i) + " is not registered");
        const auto& desc = image->texture->GetDesc();
        const auto format =
            slot.format == ImageFormat::R32Float ? TEX_FORMAT_R32_FLOAT : TEX_FORMAT_RGBA16_FLOAT;
        const auto type =
            slot.dimension == ViewDimension::Volume3D ? RESOURCE_DIM_TEX_3D : RESOURCE_DIM_TEX_2D;
        if (desc.Format != format || desc.Type != type || given.level >= desc.MipLevels ||
            !valid_next_use(slot.access, given.after, NextUse::Storage | NextUse::Sample))
            return refuse("storage image " + std::to_string(i) + " does not match its slot");
        for (const auto& other : plan.images)
            if (other.texture == image->texture && other.level == given.level)
                return refuse("a storage image is given twice");
        TextureViewDesc view;
        view.Name = desc.Name;
        view.ViewType = TEXTURE_VIEW_UNORDERED_ACCESS;
        view.MostDetailedMip = given.level;
        view.NumMipLevels = 1;
        view.AccessFlags = slot.access == Access::Read    ? UAV_ACCESS_FLAG_READ
                           : slot.access == Access::Write ? UAV_ACCESS_FLAG_WRITE
                                                          : UAV_ACCESS_FLAG_READ_WRITE;
        image->texture->CreateView(view, &plan.views.emplace_back());
        if (!plan.views.back())
            return refuse("a storage image cannot be bound");
        plan.images.push_back({image->texture, given.level, false});
    }

    for (std::size_t i = 0; i < command.samples.size(); ++i) {
        const auto& given = command.samples[i];
        const auto& slot = layout.samples[i];
        auto& view = plan.samples.emplace_back();
        if (given.level && slot.level_parameter.empty())
            return refuse("sampled image '" + slot.name + "' takes no level");
        auto level = given.level;
        if (!given.texture && slot.optional) {
            view = images_.empty(slot.dimension);
        } else {
            const auto* image = images_.find(given.texture);
            // Only a storage image has levels a pass may choose from.
            if (!image || (!image->storage && (!command.resources || given.level)))
                return refuse("sampled image '" + slot.name + "' is not registered");
            const auto& desc = image->texture->GetDesc();
            const auto type = slot.dimension == ViewDimension::Volume3D  ? RESOURCE_DIM_TEX_3D
                              : slot.dimension == ViewDimension::Array2D ? RESOURCE_DIM_TEX_2D_ARRAY
                                                                         : RESOURCE_DIM_TEX_2D;
            if (desc.Type != type || given.level >= desc.MipLevels)
                return refuse("sampled image '" + slot.name + "' does not match its slot");
            view = image->view;
            bool written = false;
            for (auto& use : plan.images) {
                if (use.texture != image->texture)
                    continue;
                // One level cannot have the layouts of both kinds of binding.
                if (use.level == given.level)
                    return refuse("sampled image '" + slot.name + "' is also a storage image");
                use.sampled = written = true;
            }
            if (written) {
                // The levels then differ in layout, so the shader may only see its
                // own. That level is number zero of the narrower view.
                TextureViewDesc narrow;
                narrow.Name = desc.Name;
                narrow.ViewType = TEXTURE_VIEW_SHADER_RESOURCE;
                narrow.MostDetailedMip = given.level;
                narrow.NumMipLevels = 1;
                auto* sampler = image->view->GetSampler();
                view.Release();
                image->texture->CreateView(narrow, &view);
                if (!view)
                    return refuse("sampled image '" + slot.name + "' cannot be bound");
                view->SetSampler(sampler);
                level = 0;
            }
            plan.sampled.push_back(image->texture);
        }
        if (!slot.level_parameter.empty())
            set(slot.level_parameter, static_cast<int>(level));
    }

    for (std::size_t i = 0; i < command.buffers.size(); ++i) {
        const auto& given = command.buffers[i];
        const auto& slot = layout.buffers[i];
        const auto what = "buffer " + std::to_string(slot.binding);
        auto* storage = lookup(buffers_, given.buffer);
        if (!storage || storage->buffer->GetDesc().Size < slot.min_bytes)
            return refuse(what + " is not registered or too small");
        auto allowed = NextUse::Storage | NextUse::CopySource;
        if (storage->usage == BufferUsage::Vertex)
            allowed = allowed | NextUse::Vertex;
        if (storage->usage == BufferUsage::Indirect)
            allowed = allowed | NextUse::Indirect;
        if (!valid_next_use(slot.access, given.after, allowed))
            return refuse(what + " has an unsupported next use");
        for (std::size_t j = 0; j < i; ++j)
            if (plan.buffers[j] == storage &&
                (slot.access != Access::Read || layout.buffers[j].access != Access::Read))
                return refuse(what + " is given twice");
        plan.buffers.push_back(storage);
    }
    return true;
}

bool ComputeStore::dispatch(const ComputeDispatch& command, std::string& refusal) {
    if (!device_.loss().empty()) {
        refusal = "the device is lost: " + device_.loss();
        return false;
    }
    auto* program = lookup(programs_, command.program);
    if (!program) {
        refusal = "the compute program is not registered";
        return false;
    }
    Plan plan;
    if (!resolve(command, *program, plan, refusal))
        return false;
    Ref<IShaderResourceBinding> resources;
    program->pipeline->CreateShaderResourceBinding(&resources, true);
    if (!resources) {
        refusal = "the resource bindings could not be created";
        return false;
    }
    // The compiler drops what the shader never reads, so a variable may be absent.
    const auto bind = [&](const std::string& name, IDeviceObject* object) {
        if (auto* variable = resources->GetVariableByName(SHADER_TYPE_COMPUTE, name.c_str()))
            variable->Set(object);
    };
    if (program->uniforms)
        bind(VulkanProgram::block_name, program->uniforms);
    const auto& layout = program->layout;
    for (std::size_t i = 0; i < plan.samples.size(); ++i)
        bind(layout.samples[i].name, plan.samples[i]);
    for (const auto& image : program->source.images)
        bind(image.name, plan.views[image.gl_binding]);

    std::vector<StateTransitionDesc> before, after;
    for (const auto& declared : program->source.buffers) {
        const auto slot =
            std::ranges::find(layout.buffers, declared.gl_binding, &BufferSlot::binding);
        auto& buffer = *plan.buffers[static_cast<std::size_t>(slot - layout.buffers.begin())];
        bind(declared.name,
             buffer.buffer->GetDefaultView(declared.read_only ? BUFFER_VIEW_SHADER_RESOURCE
                                                              : BUFFER_VIEW_UNORDERED_ACCESS));
        before.push_back(
            {buffer.buffer.RawPtr(),
             RESOURCE_STATE_UNKNOWN,
             declared.read_only ? RESOURCE_STATE_SHADER_RESOURCE : RESOURCE_STATE_UNORDERED_ACCESS,
             STATE_TRANSITION_FLAG_UPDATE_STATE});
    }
    for (auto* texture : plan.sampled)
        before.push_back(whole(*texture, read_state(*texture)));
    for (const auto& use : plan.images)
        if (!use.sampled)
            before.push_back(whole(*use.texture, RESOURCE_STATE_UNORDERED_ACCESS));

    auto& context = device_.context();
    constexpr auto transition = RESOURCE_STATE_TRANSITION_MODE_TRANSITION;
    constexpr auto keep = RESOURCE_STATE_TRANSITION_MODE_NONE;
    const DebugScope scope(context, layout.name.c_str());
    context.SetRenderTargets(0, nullptr, nullptr, keep);
    if (program->uniforms)
        context.UpdateBuffer(
            program->uniforms, 0, plan.values.size(), plan.values.data(), transition);
    if (program->uniforms)
        before.push_back({program->uniforms.RawPtr(),
                          RESOURCE_STATE_UNKNOWN,
                          RESOURCE_STATE_CONSTANT_BUFFER,
                          STATE_TRANSITION_FLAG_UPDATE_STATE});
    if (!before.empty())
        context.TransitionResourceStates(static_cast<Uint32>(before.size()), before.data());

    // Diligent tracks one state for a whole texture. While one level is written and
    // another read, the two levels are moved by hand and tracking is off.
    before.clear();
    for (const auto& use : plan.images) {
        if (!use.sampled)
            continue;
        use.texture->SetState(RESOURCE_STATE_UNKNOWN);
        before.push_back({use.texture,
                          RESOURCE_STATE_SHADER_RESOURCE,
                          RESOURCE_STATE_UNORDERED_ACCESS,
                          use.level,
                          1u});
        after.push_back({use.texture,
                         RESOURCE_STATE_UNORDERED_ACCESS,
                         RESOURCE_STATE_SHADER_RESOURCE,
                         use.level,
                         1u});
    }
    if (!before.empty())
        context.TransitionResourceStates(static_cast<Uint32>(before.size()), before.data());
    context.SetPipelineState(program->pipeline);
    context.CommitShaderResources(resources, keep);
    context.DispatchCompute(DispatchComputeAttribs{command.x, command.y, command.z});
    if (!after.empty())
        context.TransitionResourceStates(static_cast<Uint32>(after.size()), after.data());
    for (const auto& use : plan.images)
        if (use.sampled)
            use.texture->SetState(RESOURCE_STATE_SHADER_RESOURCE);

    program->values = std::move(plan.values);
    for (std::size_t i = 0; i < plan.buffers.size(); ++i)
        plan.buffers[i]->after = command.buffers[i].after;
    return true;
}
} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
