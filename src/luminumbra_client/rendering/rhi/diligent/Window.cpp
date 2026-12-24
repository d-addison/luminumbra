#include "Window.h"

#include "GlslShader.h"

#include "EngineFactoryVk.h"
#include "GraphicsAccessories.hpp"

namespace Luminumbra::Rendering::Rhi::DiligentBackend {
using namespace Diligent;

namespace {
// One triangle over the whole window. The top of the picture is the last row of the
// canvas. Diligent puts +1 at the top of the window.
constexpr const char* cover = R"(#version 450 core
layout(location = 0) out vec2 v_place;
void main() {
    v_place = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
    gl_Position = vec4(v_place * 2.0 - 1.0, 0.0, 1.0);
}
)";
constexpr const char* show = R"(#version 450 core
layout(location = 0) in vec2 v_place;
layout(binding = 0) uniform sampler2D u_canvas;
layout(location = 0) out vec4 o_color;
void main() {
    o_color = vec4(texture(u_canvas, v_place).rgb, 1.0);
}
)";
constexpr const char* canvas_name = "u_canvas";
} // namespace

std::unique_ptr<Window>
Window::open(DeviceVk& device, const NativeWindow& native, Extent extent, std::string& error) {
    if (!extent.width || !extent.height) {
        error = "the window has no size yet";
        return nullptr;
    }
    std::unique_ptr<Window> made(new Window(device));
    SwapChainDesc desc;
    desc.Width = extent.width;
    desc.Height = extent.height;
    // The interface writes finished display values, so nothing may encode them again.
    desc.ColorBufferFormat = TEX_FORMAT_RGBA8_UNORM;
    desc.DepthBufferFormat = TEX_FORMAT_UNKNOWN;
    desc.Usage = SWAP_CHAIN_USAGE_RENDER_TARGET | SWAP_CHAIN_USAGE_COPY_SOURCE;
    GetEngineFactoryVk()->CreateSwapChainVk(
        &device.device(), &device.context(), desc, native, &made->chain_);
    if (!made->chain_ || !made->chain_->GetCurrentBackBufferRTV()) {
        error = "the window cannot show Vulkan images";
        return nullptr;
    }
    const auto format = made->chain_->GetDesc().ColorBufferFormat;
    if (GetTextureFormatAttribs(format).ComponentType != COMPONENT_TYPE_UNORM) {
        error = std::string("the window only offers ") + GetTextureFormatAttribs(format).Name;
        return nullptr;
    }
    if (!made->make_pipeline(error))
        return nullptr;
    if (!made->make_canvas(extent)) {
        error = "the image behind the window could not be made";
        return nullptr;
    }
    return made;
}

bool Window::make_pipeline(std::string& error) {
    auto& device = device_.device();
    const auto vertex = compile_glsl(device, SHADER_TYPE_VERTEX, "Window vertex", cover, error);
    const auto pixel = compile_glsl(device, SHADER_TYPE_PIXEL, "Window pixel", show, error);
    if (!vertex || !pixel)
        return false;
    SamplerDesc sampler;
    sampler.Name = "Window sampler";
    sampler.AddressU = sampler.AddressV = sampler.AddressW = TEXTURE_ADDRESS_CLAMP;
    device.CreateSampler(sampler, &sampler_);

    GraphicsPipelineStateCreateInfo info;
    info.PSODesc.Name = "Window";
    info.PSODesc.ResourceLayout.DefaultVariableType = SHADER_RESOURCE_VARIABLE_TYPE_DYNAMIC;
    auto& graphics = info.GraphicsPipeline;
    graphics.PrimitiveTopology = PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    graphics.RasterizerDesc.CullMode = CULL_MODE_NONE;
    graphics.DepthStencilDesc.DepthEnable = False;
    graphics.NumRenderTargets = 1;
    graphics.RTVFormats[0] = chain_->GetDesc().ColorBufferFormat;
    info.pVS = vertex;
    info.pPS = pixel;
    device.CreateGraphicsPipelineState(info, &pipeline_);
    if (pipeline_)
        pipeline_->CreateShaderResourceBinding(&resources_, true);
    if (sampler_ && resources_ && resources_->GetVariableByName(SHADER_TYPE_PIXEL, canvas_name))
        return true;
    error = "the pipeline that fills the window could not be made";
    return false;
}

bool Window::make_canvas(Extent extent) {
    auto made =
        device_.create_target("Window canvas", extent.width, extent.height, TEX_FORMAT_RGBA8_UNORM);
    if (!made)
        return false;
    made->GetDefaultView(TEXTURE_VIEW_SHADER_RESOURCE)->SetSampler(sampler_);
    canvas_ = std::move(made);
    return true;
}

bool Window::resize(Extent extent) {
    if (!device_.loss().empty())
        return false;
    minimized_ = !extent.width || !extent.height;
    if (minimized_)
        return true;
    const auto& known = canvas_->GetDesc();
    const bool same = known.Width == extent.width && known.Height == extent.height;
    if (!same && !make_canvas(extent))
        return false;
    // The window may have lost its images although its size is the same again.
    chain_->Resize(extent.width, extent.height);
    return true;
}

ITexture* Window::compose() {
    auto* view =
        minimized_ || !device_.loss().empty() ? nullptr : chain_->GetCurrentBackBufferRTV();
    if (!view)
        return nullptr;
    auto& context = device_.context();
    constexpr auto transition = RESOURCE_STATE_TRANSITION_MODE_TRANSITION;
    context.SetRenderTargets(1, &view, nullptr, transition);
    context.SetPipelineState(pipeline_);
    resources_->GetVariableByName(SHADER_TYPE_PIXEL, canvas_name)
        ->Set(canvas_->GetDefaultView(TEXTURE_VIEW_SHADER_RESOURCE));
    context.CommitShaderResources(resources_, transition);
    context.Draw({3, DRAW_FLAG_VERIFY_ALL});
    context.SetRenderTargets(0, nullptr, nullptr, RESOURCE_STATE_TRANSITION_MODE_NONE);
    return view->GetTexture();
}

bool Window::present(bool wait_for_display) {
    if (!compose())
        return false;
    // Presenting waits for the next image, and a lost device may never give one.
    device_.context().Flush();
    if (!device_.working())
        return false;
    chain_->Present(wait_for_display ? 1 : 0);
    return true;
}

} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
