#pragma once

#include "../DrawHistory.h"

struct GLFWwindow;
struct ImDrawData;
struct ImTextureRef;

namespace Luminumbra::Rendering::Rhi {
class PreviewImage;

namespace ImGuiBackend {
inline constexpr HistoryClass history_class = HistoryClass::Other;

// A null window selects renderer-only setup for an existing platform host.
bool initialize(GLFWwindow* window = nullptr);
void new_frame();
void render(ImDrawData* data);
void shutdown();

// Borrow for the current ImGui frame. Owners retain storage through render().
ImTextureRef image(const PreviewImage&);
enum class Inspector {
    Snapshot,
    Zoom
};
ImTextureRef inspector_image(Inspector);

} // namespace ImGuiBackend
} // namespace Luminumbra::Rendering::Rhi
