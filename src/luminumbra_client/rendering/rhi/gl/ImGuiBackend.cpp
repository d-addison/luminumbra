#include "../ImGuiBackend.h"

#include "../PreviewImage.h"
#include "Resources.h"
#include <backends/imgui_impl_glfw.h>
#include <backends/imgui_impl_opengl3.h>
#include <imgui.h>

namespace Luminumbra::Rendering::Rhi::ImGuiBackend {

bool initialize(GLFWwindow* window) {
    if (window && !ImGui_ImplGlfw_InitForOpenGL(window, false))
        return false;
    if (ImGui_ImplOpenGL3_Init(window ? "#version 450" : "#version 330"))
        return true;
    if (window)
        ImGui_ImplGlfw_Shutdown();
    return false;
}

void new_frame() {
    ImGui_ImplOpenGL3_NewFrame();
}

void render(ImDrawData* data) {
    ImGui_ImplOpenGL3_RenderDrawData(data);
}

void shutdown(GLFWwindow* window) {
    ImGui_ImplOpenGL3_Shutdown();
    if (window)
        ImGui_ImplGlfw_Shutdown();
}

ImTextureRef image(const PreviewImage& preview) {
    const auto name =
        Gl::Resources::sampled_name(preview.resources(), preview.texture(), ViewDimension::Image2D);
    return ImTextureRef(static_cast<ImTextureID>(name));
}

} // namespace Luminumbra::Rendering::Rhi::ImGuiBackend
