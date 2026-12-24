#pragma once

#include <string>
#include <vector>

// Shader text that the client keeps in its code instead of res/shaders. Each list is made
// beside the text, so the module tool compiles what the client compiles.
namespace Luminumbra::Rendering::Rhi {

// A compute program has only its compute text.
struct EmbeddedShader {
    std::string name, vertex, fragment, compute;
};

std::vector<EmbeddedShader> ui_shaders(); // As a backend other than OpenGL gets them.
EmbeddedShader imgui_shader();
EmbeddedShader far_sun_shader();
std::vector<EmbeddedShader> atmosphere_shaders();

} // namespace Luminumbra::Rendering::Rhi
