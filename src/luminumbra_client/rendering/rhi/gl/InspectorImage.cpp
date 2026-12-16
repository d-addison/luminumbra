#include "../../passes/DebugViewPass.h"
#include "../ImGuiBackend.h"
#include <imgui.h>

namespace Luminumbra::Rendering::Rhi::ImGuiBackend {

ImTextureRef inspector_image(Inspector view) {
    // DebugViewPass still owns these native images. Borrow only for this
    // frame and keep the temporary conversion on the adapter side.
    const auto& control = DebugViewPass::controls();
    const auto name = view == Inspector::Snapshot ? control.image_texture : control.zoom_texture;
    return ImTextureRef(static_cast<ImTextureID>(name));
}

} // namespace Luminumbra::Rendering::Rhi::ImGuiBackend
