#include "../ImGuiBackend.h"

#include "../PreviewImage.h"
#include "Resources.h"
#include <backends/imgui_impl_glfw.h>
#include <backends/imgui_impl_opengl3.h>
#include <imgui.h>

namespace Luminumbra::Rendering::Rhi::ImGuiBackend {

bool initialize_platform(GLFWwindow* window) {
    return ImGui_ImplGlfw_InitForOpenGL(window, false);
}

bool initialize_renderer() {
    return ImGui_ImplOpenGL3_Init("#version 450");
}

bool initialize(GLFWwindow* window) {
    if (!window)
        return ImGui_ImplOpenGL3_Init("#version 330");
    if (!initialize_platform(window))
        return false;
    if (initialize_renderer())
        return true;
    shutdown_platform();
    return false;
}

void new_frame() {
    ImGui_ImplOpenGL3_NewFrame();
}

void render(ImDrawData* data) {
    ImGui_ImplOpenGL3_RenderDrawData(data);
}

void shutdown_renderer() {
    ImGui_ImplOpenGL3_Shutdown();
}

void shutdown_platform() {
    ImGui_ImplGlfw_Shutdown();
}

void shutdown(GLFWwindow* window) {
    shutdown_renderer();
    if (window)
        shutdown_platform();
}

ImTextureRef image(const PreviewImage& preview) {
    const auto name =
        Gl::Resources::sampled_name(preview.resources(), preview.texture(), ViewDimension::Image2D);
    return ImTextureRef(static_cast<ImTextureID>(name));
}

} // namespace Luminumbra::Rendering::Rhi::ImGuiBackend
