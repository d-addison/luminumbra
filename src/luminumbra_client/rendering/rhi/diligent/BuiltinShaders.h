#pragma once

#include <string>
#include <string_view>

// The GLSL that only the Vulkan backend has. It stands apart from the draws so that the
// module tool compiles the same text.
namespace Luminumbra::Rendering::Rhi::DiligentBackend {

// The corners come from the vertex number, so a scaled copy needs no buffer.
inline constexpr char scaled_vertex[] =
    "#version 450 core\n"
    "void main() {\n"
    "    vec2 corner = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);\n"
    "    gl_Position = vec4(corner * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n";
// Same texel choice as an OpenGL blit. Linear reads stay inside the source region.
inline constexpr char scaled_fragment[] =
    "#version 450 core\n"
    "layout (location = 0) out vec4 color;\n"
    "uniform sampler2D u_source;\n"
    "uniform vec2 u_scale;\n"
    "uniform vec2 u_extent;\n"
    "uniform bool u_linear;\n"
    "void main() {\n"
    "    vec2 position = gl_FragCoord.xy * u_scale;\n"
    "    if (u_linear) {\n"
    "        vec2 inside = clamp(position, vec2(0.5), u_extent - 0.5);\n"
    "        color = textureLod(u_source, inside / vec2(textureSize(u_source, 0)), 0.0);\n"
    "    } else {\n"
    "        color = texelFetch(u_source, ivec2(position), 0);\n"
    "    }\n"
    "}\n";

inline constexpr char fill_fragment[] = "#version 450 core\n"
                                        "layout (location = 0) out vec4 color;\n"
                                        "uniform vec4 u_color;\n"
                                        "void main() {\n"
                                        "    color = u_color;\n"
                                        "}\n";
// A blit whose edges may be the wrong way round. OpenGL leaves pixels alone that come
// from outside the source.
inline constexpr char copy_fragment[] =
    "#version 450 core\n"
    "layout (location = 0) out vec4 color;\n"
    "uniform sampler2D u_source;\n"
    "uniform vec2 u_from;\n"
    "uniform vec2 u_to;\n"
    "uniform vec2 u_scale;\n"
    "uniform bool u_linear;\n"
    "void main() {\n"
    "    vec2 position = u_from + (gl_FragCoord.xy - u_to) * u_scale;\n"
    "    vec2 size = vec2(textureSize(u_source, 0));\n"
    "    if (any(lessThan(position, vec2(0.0))) || any(greaterThanEqual(position, size)))\n"
    "        discard;\n"
    "    if (u_linear)\n"
    "        color = textureLod(u_source, position / size, 0.0);\n"
    "    else\n"
    "        color = texelFetch(u_source, ivec2(position), 0);\n"
    "}\n";

// The next two are Vulkan GLSL already and are not rewritten.
// One triangle over the whole window. The top of the picture is the last row of the
// canvas. Diligent puts +1 at the top of the window.
inline constexpr const char* window_vertex = R"(#version 450 core
layout(location = 0) out vec2 v_place;
void main() {
    v_place = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
    gl_Position = vec4(v_place * 2.0 - 1.0, 0.0, 1.0);
}
)";
inline constexpr const char* window_fragment = R"(#version 450 core
layout(location = 0) in vec2 v_place;
layout(binding = 0) uniform sampler2D u_canvas;
layout(location = 0) out vec4 o_color;
void main() {
    o_color = vec4(texture(u_canvas, v_place).rgb, 1.0);
}
)";

// Diligent has no transform feedback, so the vertex stage stores the same eight numbers for
// each vertex itself. It runs before the flip for Vulkan, so the position is that of OpenGL.
inline constexpr std::string_view feedback_main = R"(
layout(std430, binding = 15) writeonly buffer LuminFeedback { float lumin_feedback[]; };
uniform int lumin_first;
void main() {
    lumin_foliage_main();
    int at = ((gl_InstanceID - lumin_first) * 12 + gl_VertexID) * 8;
    lumin_feedback[at] = vs_out.worldPos.x;
    lumin_feedback[at + 1] = vs_out.worldPos.y;
    lumin_feedback[at + 2] = vs_out.worldPos.z;
    lumin_feedback[at + 3] = vs_out.heightT;
    lumin_feedback[at + 4] = gl_Position.x;
    lumin_feedback[at + 5] = gl_Position.y;
    lumin_feedback[at + 6] = gl_Position.z;
    lumin_feedback[at + 7] = gl_Position.w;
}
)";

// Empty if the plant shader has no main function of the known form.
inline std::string foliage_feedback_vertex(std::string_view vertex) {
    constexpr std::string_view entry = "void main()";
    const auto main = vertex.rfind(entry);
    if (main == std::string_view::npos)
        return {};
    std::string text(vertex);
    text.replace(main, entry.size(), "void lumin_foliage_main()");
    return text += feedback_main;
}

} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
