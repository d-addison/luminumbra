#include "../ImGuiOverlay.h"

#include "../GraphicsDevice.h"
#include "../UiBackend.h"
#include "ResourceTable.h"

#include <imgui.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

namespace Luminumbra::Rendering::Rhi {
namespace {

// The canvas blends colors that carry their alpha, so the shader multiplies it in.
const std::string vertex_source =
    "#version 450 core\n"
    "layout (location = 0) in vec2 a_position;\n"
    "layout (location = 1) in vec4 a_color;\n"
    "layout (location = 2) in vec2 a_uv;\n"
    "uniform vec4 u_view;\n" // The corner of the display, then two over its size.
    "layout (location = 0) out vec4 v_color;\n"
    "layout (location = 1) out vec2 v_uv;\n"
    "void main() {\n"
    "    v_color = a_color;\n"
    "    v_uv = a_uv;\n"
    "    vec2 place = (a_position - u_view.xy) * u_view.zw;\n"
    "    gl_Position = vec4(place.x - 1.0, 1.0 - place.y, 0.0, 1.0);\n"
    "}\n";
const std::string fragment_source = "#version 450 core\n"
                                    "layout (location = 0) in vec4 v_color;\n"
                                    "layout (location = 1) in vec2 v_uv;\n"
                                    "uniform sampler2D _tex;\n"
                                    "layout (location = 0) out vec4 color;\n"
                                    "void main() {\n"
                                    "    vec4 result = v_color * texture(_tex, v_uv);\n"
                                    "    color = vec4(result.rgb * result.a, result.a);\n"
                                    "}\n";

struct Vertex {
    float position[2];
    ImU32 color;
    float uv[2];
};
static_assert(sizeof(Vertex) == UiBackend::vertex_bytes);
static_assert(IM_COL32_R_SHIFT == 0 && IM_COL32_A_SHIFT == 24); // Red comes first in memory.

ImGuiOverlay*& overlay() {
    static ImGuiOverlay* current = nullptr;
    return current;
}

} // namespace

ImGuiOverlay* ImGuiOverlay::current() {
    return overlay();
}

bool ImGuiOverlay::start() {
    if (overlay() || !current_device().ui() || !ImGui::GetCurrentContext())
        return false;
    overlay() = new ImGuiOverlay;
    if (overlay()->program_)
        return true;
    stop();
    return false;
}

void ImGuiOverlay::stop() {
    delete std::exchange(overlay(), nullptr);
}

ImGuiOverlay::ImGuiOverlay()
    : backend_(*current_device().ui())
    , handles_(std::make_unique<ResourceTable>()) {
    const std::string name = "imgui";
    std::string error;
    program_ = Program::graphics({vertex_source, fragment_source, {}, name, name}, error);
    auto& io = ImGui::GetIO();
    io.BackendRendererName = "luminumbra_rhi";
    io.BackendFlags |= ImGuiBackendFlags_RendererHasVtxOffset;
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
}

ImGuiOverlay::~ImGuiOverlay() {
    for (auto* texture : ImGui::GetPlatformIO().Textures)
        if (texture->RefCount == 1)
            release(*texture);
    auto& io = ImGui::GetIO();
    io.BackendRendererName = nullptr;
    io.BackendFlags &=
        ~(ImGuiBackendFlags_RendererHasVtxOffset | ImGuiBackendFlags_RendererHasTextures);
}

void ImGuiOverlay::new_frame() {
    borrowed_.clear();
}

// Odd identifiers are ours and even ones are borrowed. Zero is no image.
std::uint64_t ImGuiOverlay::borrow(TextureHandle image) {
    if (!image)
        return 0;
    borrowed_.push_back(image);
    return borrowed_.size() * 2;
}

TextureHandle ImGuiOverlay::image(std::uint64_t id) const {
    const auto& images = id % 2 ? own_ : borrowed_;
    const auto index = id % 2 ? id / 2 : id / 2 - 1; // Wraps for zero, which finds nothing.
    return index < images.size() ? images[index] : TextureHandle{};
}

void ImGuiOverlay::update(ImTextureData& texture) {
    if (texture.Status == ImTextureStatus_WantDestroy) {
        if (texture.UnusedFrames > 0)
            release(texture);
        return;
    }
    if (texture.Status != ImTextureStatus_WantCreate &&
        texture.Status != ImTextureStatus_WantUpdates)
        return;
    IM_ASSERT(texture.Format == ImTextureFormat_RGBA32);
    // Updates are rare, and frames in flight may still read the old image. So each gives a
    // new image to the same identifier.
    const auto handle = handles_->insert<ResourceKind::Texture>(1);
    if (!backend_.create_ui_texture(handle,
                                    {static_cast<const unsigned char*>(texture.GetPixels()),
                                     static_cast<std::size_t>(texture.GetSizeInBytes())},
                                    texture.Width,
                                    texture.Height)) {
        handles_->retire(handle);
        return; // ImGui asks again in the next frame.
    }
    if (texture.TexID == ImTextureID_Invalid) {
        const auto unused = std::ranges::find(own_, TextureHandle{});
        const auto index = static_cast<std::size_t>(unused - own_.begin());
        if (unused == own_.end())
            own_.emplace_back();
        own_[index] = handle;
        texture.SetTexID(static_cast<ImTextureID>(index * 2 + 1));
    } else {
        auto& kept = own_[static_cast<std::size_t>(texture.TexID / 2)];
        backend_.release_ui(kept);
        handles_->retire(kept);
        kept = handle;
    }
    texture.SetStatus(ImTextureStatus_OK);
}

void ImGuiOverlay::release(ImTextureData& texture) {
    if (texture.TexID != ImTextureID_Invalid) {
        auto& kept = own_[static_cast<std::size_t>(texture.TexID / 2)];
        backend_.release_ui(kept);
        handles_->retire(kept);
        kept = {};
    }
    texture.SetTexID(ImTextureID_Invalid);
    texture.SetStatus(ImTextureStatus_Destroyed);
}

void ImGuiOverlay::render(ImDrawData& data) {
    if (data.Textures)
        for (auto* texture : *data.Textures)
            if (texture->Status != ImTextureStatus_OK)
                update(*texture);
    if (data.DisplaySize.x * data.FramebufferScale.x < 1 ||
        data.DisplaySize.y * data.FramebufferScale.y < 1)
        return;
    const std::array view{
        data.DisplayPos.x, data.DisplayPos.y, 2.0f / data.DisplaySize.x, 2.0f / data.DisplaySize.y};
    backend_.set_ui_parameter(program_.handle(), "u_view", view);
    for (const auto* list : data.CmdLists)
        if (list->VtxBuffer.Size && list->IdxBuffer.Size)
            draw(data, *list);
}

void ImGuiOverlay::draw(const ImDrawData& data, const ImDrawList& list) {
    std::vector<Vertex> vertices;
    vertices.reserve(static_cast<std::size_t>(list.VtxBuffer.Size));
    for (const auto& from : list.VtxBuffer)
        vertices.push_back({{from.pos.x, from.pos.y}, from.col, {from.uv.x, from.uv.y}});
    std::vector<int> indices(static_cast<std::size_t>(list.IdxBuffer.Size));
    for (const auto& command : list.CmdBuffer)
        for (unsigned i = command.IdxOffset; i < command.IdxOffset + command.ElemCount; ++i)
            indices[i] = static_cast<int>(list.IdxBuffer[static_cast<int>(i)] + command.VtxOffset);

    const auto mesh = handles_->insert<ResourceKind::Geometry>(1);
    const bool made = backend_.create_ui_mesh(mesh, std::as_bytes(std::span(vertices)), indices);
    const auto scale = data.FramebufferScale;
    const int width = static_cast<int>(data.DisplaySize.x * scale.x);
    const int height = static_cast<int>(data.DisplaySize.y * scale.y);
    for (const auto& command : list.CmdBuffer) {
        const auto handle = image(static_cast<std::uint64_t>(command.GetTexID()));
        if (!made || !handle || !command.ElemCount || command.UserCallback)
            continue;
        const auto edge = [](float value, int limit) {
            return static_cast<int>(std::clamp(value, 0.0f, static_cast<float>(limit)));
        };
        const auto& clip = command.ClipRect;
        const int left = edge((clip.x - data.DisplayPos.x) * scale.x, width);
        const int top = edge((clip.y - data.DisplayPos.y) * scale.y, height);
        const int right = edge((clip.z - data.DisplayPos.x) * scale.x, width);
        const int bottom = edge((clip.w - data.DisplayPos.y) * scale.y, height);
        if (right <= left || bottom <= top)
            continue;
        UiDraw step{.resources = resources_,
                    .program = program_.handle(),
                    .geometry = mesh,
                    .index_count = static_cast<int>(command.ElemCount),
                    .target = {},
                    .window = true,
                    .image = handle,
                    .mask = {}};
        step.state.viewport = {0, 0, width, height};
        step.state.scissored = true;
        step.state.scissor = {left, height - bottom, right - left, bottom - top};
        step.state.blend = UiState::Blend::Premultiplied;
        step.first_index = static_cast<int>(command.IdxOffset);
        (void)current_device().graphics().draw_ui(step);
    }
    backend_.release_ui(mesh);
    handles_->retire(mesh);
}

} // namespace Luminumbra::Rendering::Rhi
