#include "rendering/rhi/Device.h"
#include "rendering/kit/KitTexture.h"

#include <cstring>
#include <map>
#include <stdexcept>
#include <utility>

// The ONLY place Diligent headers are included on the client side (rhi/ boundary).
#include "DeviceContext.h"
#include "EngineFactoryOpenGL.h"
#include "EngineFactoryVk.h"
#include "PipelineState.h"
#include "RefCntAutoPtr.hpp"
#include "RenderDevice.h"
#include "Shader.h"
#include "ShaderResourceBinding.h"
#include "Texture.h"
#include "TextureView.h"

namespace Luminumbra::Rendering::Rhi {

namespace {

Diligent::TEXTURE_FORMAT TextureFormat(const StaticTexture& texture) {
    using namespace Diligent;
    const bool srgb = texture.encoding == StaticEncoding::Srgb;
    switch (texture.storage) {
        case StaticStorage::Bc1:
            return TEX_FORMAT_BC1_UNORM_SRGB;
        case StaticStorage::Bc5:
            return TEX_FORMAT_BC5_UNORM;
        case StaticStorage::Bc7:
            return srgb ? TEX_FORMAT_BC7_UNORM_SRGB : TEX_FORMAT_BC7_UNORM;
        case StaticStorage::Bc4:
            return TEX_FORMAT_BC4_UNORM;
        case StaticStorage::Bc6h:
            return TEX_FORMAT_BC6H_UF16;
        case StaticStorage::Rgba16f:
            return TEX_FORMAT_RGBA16_FLOAT;
        case StaticStorage::Rgba8:
            return srgb ? TEX_FORMAT_RGBA8_UNORM_SRGB : TEX_FORMAT_RGBA8_UNORM;
    }
    throw std::invalid_argument("Unknown kit storage");
}

using KitResource = Diligent::RefCntAutoPtr<Diligent::ITexture>;

KitResource UploadKitTexture(Diligent::IRenderDevice& device, const StaticTexture& texture) {
    using namespace Diligent;
    TextureDesc desc;
    desc.Name = texture.identity.c_str();
    desc.Type = RESOURCE_DIM_TEX_2D;
    desc.Width = texture.mips.front().width;
    desc.Height = texture.mips.front().height;
    desc.MipLevels = static_cast<Uint32>(texture.mips.size());
    desc.Format = TextureFormat(texture);
    desc.Usage = USAGE_IMMUTABLE;
    desc.BindFlags = BIND_SHADER_RESOURCE;
    std::vector<TextureSubResData> levels;
    for (const auto& mip : texture.mips) {
        const bool texels =
            texture.storage == StaticStorage::Rgba8 || texture.storage == StaticStorage::Rgba16f;
        const auto rows = texels ? mip.height : (mip.height + 3) / 4;
        levels.emplace_back(mip.rgba8.data(), mip.rgba8.size() / rows, mip.rgba8.size());
    }
    const TextureData data(levels.data(), desc.MipLevels);
    KitResource resource;
    device.CreateTexture(desc, &data, &resource);
    if (!resource || !resource->GetDefaultView(TEXTURE_VIEW_SHADER_RESOURCE))
        throw std::runtime_error("KTX2: could not create sampled texture");
    return resource;
}

// Read the sampled view, since copying BC blocks would miss format and swizzle errors.
std::array<float, 4> SampleKitTexture(Diligent::IRenderDevice& device,
                                      Diligent::IDeviceContext& context,
                                      Diligent::ITexture& texture) {
    using namespace Diligent;
    ShaderCreateInfo shader;
    shader.Desc = {"Kit texture sample", SHADER_TYPE_COMPUTE, true};
    shader.SourceLanguage = SHADER_SOURCE_LANGUAGE_GLSL;
    shader.Source = R"(
        layout(local_size_x = 1) in;
        uniform sampler2D kitMap;
        layout(rgba32f) writeonly uniform image2D pixel;
        void main() {
            ivec2 xy = textureSize(kitMap, 0) / 2;
            imageStore(pixel, ivec2(0), texelFetch(kitMap, xy, 0));
        }
    )";
    RefCntAutoPtr<IShader> compute;
    device.CreateShader(shader, &compute);
    if (!compute)
        throw std::runtime_error("Kit sample shader compilation failed");
    ComputePipelineStateCreateInfo pipeline;
    pipeline.PSODesc.Name = shader.Desc.Name;
    pipeline.PSODesc.PipelineType = PIPELINE_TYPE_COMPUTE;
    const ImmutableSamplerDesc sampler{SHADER_TYPE_COMPUTE, "kitMap", SamplerDesc{}};
    pipeline.PSODesc.ResourceLayout.ImmutableSamplers = &sampler;
    pipeline.PSODesc.ResourceLayout.NumImmutableSamplers = 1;
    pipeline.pCS = compute;
    RefCntAutoPtr<IPipelineState> state;
    device.CreateComputePipelineState(pipeline, &state);
    if (!state)
        throw std::runtime_error("Kit sample pipeline creation failed");

    TextureDesc desc;
    desc.Name = "Kit sample";
    desc.Type = RESOURCE_DIM_TEX_2D;
    desc.Width = desc.Height = 1;
    desc.Format = TEX_FORMAT_RGBA32_FLOAT;
    desc.BindFlags = BIND_UNORDERED_ACCESS;
    RefCntAutoPtr<ITexture> output, staging;
    device.CreateTexture(desc, nullptr, &output);
    desc.Name = "Kit sample readback";
    desc.Usage = USAGE_STAGING;
    desc.BindFlags = BIND_NONE;
    desc.CPUAccessFlags = CPU_ACCESS_READ;
    device.CreateTexture(desc, nullptr, &staging);
    auto* source = state->GetStaticVariableByName(SHADER_TYPE_COMPUTE, "kitMap");
    auto* target = state->GetStaticVariableByName(SHADER_TYPE_COMPUTE, "pixel");
    if (!source || !target || !output || !staging)
        throw std::runtime_error("Missing kit sample resources");
    source->Set(texture.GetDefaultView(TEXTURE_VIEW_SHADER_RESOURCE));
    target->Set(output->GetDefaultView(TEXTURE_VIEW_UNORDERED_ACCESS));
    RefCntAutoPtr<IShaderResourceBinding> bindings;
    state->CreateShaderResourceBinding(&bindings, true);
    if (!bindings)
        throw std::runtime_error("Missing kit sample bindings");
    context.SetPipelineState(state);
    context.CommitShaderResources(bindings, RESOURCE_STATE_TRANSITION_MODE_TRANSITION);
    context.DispatchCompute(DispatchComputeAttribs{1, 1});

    CopyTextureAttribs copy;
    copy.pSrcTexture = output;
    copy.pDstTexture = staging;
    copy.SrcTextureTransitionMode = copy.DstTextureTransitionMode =
        RESOURCE_STATE_TRANSITION_MODE_TRANSITION;
    context.CopyTexture(copy);
    context.WaitForIdle();
    MappedTextureSubresource mapped;
    context.MapTextureSubresource(staging, 0, 0, MAP_READ, MAP_FLAG_DO_NOT_WAIT, nullptr, mapped);
    if (!mapped.pData)
        throw std::runtime_error("Kit sample readback failed");
    std::array<float, 4> rgba{};
    std::memcpy(rgba.data(), mapped.pData, sizeof(rgba));
    context.UnmapTextureSubresource(staging, 0, 0);
    return rgba;
}

void LoadKitMaterial(Diligent::IRenderDevice& device,
                     Diligent::IDeviceContext& context,
                     const std::string& mesh,
                     DeviceBringupResult& result) {
    using namespace Diligent;
    const auto sampled = [&](TEXTURE_FORMAT format) {
        const auto& info = device.GetTextureFormatInfoExt(format);
        return info.Supported && (info.BindFlags & BIND_SHADER_RESOURCE) != 0 &&
               (info.Dimensions & RESOURCE_DIMENSION_SUPPORT_TEX_2D) != 0;
    };
    const Kit::TextureSupport support{.bc1 = sampled(TEX_FORMAT_BC1_UNORM_SRGB),
                                      .bc5 = sampled(TEX_FORMAT_BC5_UNORM),
                                      .bc7 = sampled(TEX_FORMAT_BC7_UNORM) &&
                                             sampled(TEX_FORMAT_BC7_UNORM_SRGB),
                                      .bc4 = sampled(TEX_FORMAT_BC4_UNORM),
                                      .bc6h = sampled(TEX_FORMAT_BC6H_UF16)};
    StaticMaterial material;
    material.identity = mesh;
    Kit::LoadTextures(material, mesh, 0, support);
    std::map<const StaticTexture*, KitResource> resources;
    for (const auto& slot : material.textures) {
        if (slot.texture && !resources.contains(slot.texture.get())) {
            auto resource = UploadKitTexture(device, *slot.texture);
            if (slot.texture->storage == StaticStorage::Bc4)
                result.bc4_sample = SampleKitTexture(device, context, *resource);
            if (slot.texture->storage == StaticStorage::Bc6h)
                result.bc6h_sample = SampleKitTexture(device, context, *resource);
            resources.emplace(slot.texture.get(), std::move(resource));
            if (slot.texture->storage != StaticStorage::Rgba8 &&
                slot.texture->storage != StaticStorage::Rgba16f)
                ++result.compressed_kit_textures;
        }
    }
    result.kit_textures = static_cast<unsigned>(resources.size());
}

// Query a freshly-created device for its adapter/type, then tear it down. The
// immediate context is Flush'ed before release -- Diligent logs an error on
// teardown of a context with outstanding (never-submitted) commands otherwise.
DeviceBringupResult QueryAndRelease(Diligent::IRenderDevice* device,
                                    Diligent::IDeviceContext* context,
                                    Backend backend,
                                    const std::string& kit_mesh) {
    DeviceBringupResult result;
    result.backend = BackendName(backend);
    if (device == nullptr) {
        result.created = false;
        result.diagnostic = "device factory returned a null device";
        if (context != nullptr) {
            context->Flush();
            context->Release();
        }
        return result;
    }
    const Diligent::GraphicsAdapterInfo& adapter = device->GetAdapterInfo();
    const Diligent::RenderDeviceInfo& info = device->GetDeviceInfo();
    result.created = true;
    result.adapter = adapter.Description;
    result.device_type = static_cast<int>(info.Type);
    if (!kit_mesh.empty()) {
        try {
            if (!context)
                throw std::runtime_error("Missing kit upload context");
            LoadKitMaterial(*device, *context, kit_mesh, result);
        } catch (const std::exception& error) {
            result.diagnostic = error.what();
        }
    }
    if (context != nullptr) {
        context->Flush();
        context->Release();
    }
    device->Release();
    return result;
}

} // namespace

DeviceBringupResult CreateHeadlessDevice(Backend backend, const std::string& kit_mesh) {
    using namespace Diligent;
    switch (backend) {
        case Backend::Gl: {
            IEngineFactoryOpenGL* factory = GetEngineFactoryOpenGL();
            EngineGLCreateInfo create_info;
            IRenderDevice* device = nullptr;
            IDeviceContext* context = nullptr;
            // Attaches to the GL context current on this thread (headless: the
            // caller stands one up first). No window/swapchain is created.
            factory->AttachToActiveGLContext(create_info, &device, &context);
            return QueryAndRelease(device, context, backend, kit_mesh);
        }
        case Backend::Vulkan: {
            IEngineFactoryVk* factory = GetEngineFactoryVk();
            EngineVkCreateInfo create_info;
            if (!kit_mesh.empty())
                create_info.Features.TextureCompressionBC = DEVICE_FEATURE_STATE_OPTIONAL;
            IRenderDevice* device = nullptr;
            IDeviceContext* context = nullptr;
            // Creates its own Vulkan instance/device with no swapchain -- the
            // natural headless shape (device-no-swapchain).
            factory->CreateDeviceAndContextsVk(create_info, &device, &context);
            return QueryAndRelease(device, context, backend, kit_mesh);
        }
        default: {
            DeviceBringupResult result;
            result.backend = BackendName(backend);
            result.created = false;
            result.diagnostic = "unsupported RHI backend";
            return result;
        }
    }
}

} // namespace Luminumbra::Rendering::Rhi
