#include "InspectorImage.h"
#include "../../passes/DebugViewPass.h"
#include "../ImGuiBackend.h"
#include "../ImGuiOverlay.h"
#include <imgui.h>

namespace Luminumbra::Rendering::Rhi::ImGuiBackend {

ImTextureRef inspector_image(Inspector view) {
    const auto& control = DebugViewPass::controls();
    const auto& image = view == Inspector::Snapshot ? control.image_texture : control.zoom_texture;
    if (auto* overlay = ImGuiOverlay::current())
        return ImTextureRef(
            static_cast<ImTextureID>(overlay->borrow(Gl::InspectorImage::resolve_image(image))));
    return ImTextureRef(static_cast<ImTextureID>(Gl::InspectorImage::resolve(image)));
}

} // namespace Luminumbra::Rendering::Rhi::ImGuiBackend
