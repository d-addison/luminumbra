#pragma once

#include "../DrawHistory.h"

struct GLFWwindow;
struct ImDrawData;
struct ImTextureRef;

namespace Luminumbra::Rendering::Rhi {
class PreviewImage;

namespace ImGuiBackend {
inline constexpr HistoryClass history_class = HistoryClass::Other;

// Separate ownership for attempts which may fail between the two backends.
bool initialize_platform(GLFWwindow* window);
bool initialize_renderer();
void shutdown_renderer();
void shutdown_platform();

// A null window selects renderer-only setup for an existing platform host.
bool initialize(GLFWwindow* window = nullptr);
void new_frame();
void render(ImDrawData* data);
// Pass the same window as initialize to release the platform backend as well.
void shutdown(GLFWwindow* window = nullptr);

// Borrow for the current ImGui frame. Owners retain storage through render().
ImTextureRef image(const PreviewImage&);
enum class Inspector {
    Snapshot,
    Zoom
};
ImTextureRef inspector_image(Inspector);

} // namespace ImGuiBackend
} // namespace Luminumbra::Rendering::Rhi
