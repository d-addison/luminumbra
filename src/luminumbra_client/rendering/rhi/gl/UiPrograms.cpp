/*
 * This source file is part of RmlUi, the HTML/CSS Interface Middleware
 *
 * For the latest information, see http://github.com/mikke89/RmlUi
 *
 * Copyright (c) 2008-2010 CodePoint Ltd, Shift Technology Ltd
 * Copyright (c) 2019-2023 The RmlUi Team, and contributors
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 *
 */

#include "../GraphicsDevice.h"
#include "../PassResources.h"
#include "../Ui.h"
#include "../UiBackend.h"
#include "LegacyLabels.h"
#include "UiProgram.h"
#include "app/FrameAttribution.h"
#include "core/Profiler.h"
#include <RmlUi/Core/Log.h>
#include <array>
#include <cstring>
#include <glad/glad.h>
#include <string>
#include <string_view>

namespace Luminumbra::Rendering::Rhi::Ui {
namespace {
#define RMLUI_SHADER_HEADER_VERSION "#version 330\n"
#define MAX_NUM_STOPS 16
#define BLUR_SIZE 7
#define BLUR_NUM_WEIGHTS ((BLUR_SIZE + 1) / 2)

static_assert(MaxGradientStops == MAX_NUM_STOPS && BlurWeights == BLUR_NUM_WEIGHTS);

#define RMLUI_STRINGIFY_IMPL(x) #x
#define RMLUI_STRINGIFY(x) RMLUI_STRINGIFY_IMPL(x)

#define RMLUI_SHADER_HEADER                                                                        \
    RMLUI_SHADER_HEADER_VERSION "#define MAX_NUM_STOPS " RMLUI_STRINGIFY(                          \
        MAX_NUM_STOPS) "\n#line " RMLUI_STRINGIFY(__LINE__) "\n"

static const char* const shader_vert_main = RMLUI_SHADER_HEADER R"(
uniform vec2 _translate;
uniform mat4 _transform;

in vec2 inPosition;
in vec4 inColor0;
in vec2 inTexCoord0;

out vec2 fragTexCoord;
out vec4 fragColor;

void main() {
	fragTexCoord = inTexCoord0;
	fragColor = inColor0;

	vec2 translatedPos = inPosition + _translate;
	vec4 outPos = _transform * vec4(translatedPos, 0.0, 1.0);

    gl_Position = outPos;
}
)";
static const char* const shader_frag_texture = RMLUI_SHADER_HEADER R"(
uniform sampler2D _tex;
in vec2 fragTexCoord;
in vec4 fragColor;

out vec4 finalColor;

void main() {
	vec4 texColor = texture(_tex, fragTexCoord);
	finalColor = fragColor * texColor;
}
)";
static const char* const shader_frag_color = RMLUI_SHADER_HEADER R"(
in vec2 fragTexCoord;
in vec4 fragColor;

out vec4 finalColor;

void main() {
	finalColor = fragColor;
}
)";

static const char* const shader_frag_gradient = RMLUI_SHADER_HEADER R"(
#define LINEAR 0
#define RADIAL 1
#define CONIC 2
#define REPEATING_LINEAR 3
#define REPEATING_RADIAL 4
#define REPEATING_CONIC 5
#define PI 3.14159265

uniform int _func; // one of the above definitions
uniform vec2 _p;   // linear: starting point,         radial: center,                        conic: center
uniform vec2 _v;   // linear: vector to ending point, radial: 2d curvature (inverse radius), conic: angled unit vector
uniform vec4 _stop_colors[MAX_NUM_STOPS];
uniform float _stop_positions[MAX_NUM_STOPS]; // normalized, 0 -> starting point, 1 -> ending point
uniform int _num_stops;

in vec2 fragTexCoord;
in vec4 fragColor;
out vec4 finalColor;

vec4 mix_stop_colors(float t) {
	vec4 color = _stop_colors[0];

	for (int i = 1; i < _num_stops; i++)
		color = mix(color, _stop_colors[i], smoothstep(_stop_positions[i-1], _stop_positions[i], t));

	return color;
}

void main() {
	float t = 0.0;

	if (_func == LINEAR || _func == REPEATING_LINEAR)
	{
		float dist_square = dot(_v, _v);
		vec2 V = fragTexCoord - _p;
		t = dot(_v, V) / dist_square;
	}
	else if (_func == RADIAL || _func == REPEATING_RADIAL)
	{
		vec2 V = fragTexCoord - _p;
		t = length(_v * V);
	}
	else if (_func == CONIC || _func == REPEATING_CONIC)
	{
		mat2 R = mat2(_v.x, -_v.y, _v.y, _v.x);
		vec2 V = R * (fragTexCoord - _p);
		t = 0.5 + atan(-V.x, V.y) / (2.0 * PI);
	}

	if (_func == REPEATING_LINEAR || _func == REPEATING_RADIAL || _func == REPEATING_CONIC)
	{
		float t0 = _stop_positions[0];
		float t1 = _stop_positions[_num_stops - 1];
		t = t0 + mod(t - t0, t1 - t0);
	}

	finalColor = fragColor * mix_stop_colors(t);
}
)";

// "Creation" by Danilo Guanabara, based on: https://www.shadertoy.com/view/XsXXDn
static const char* const shader_frag_creation = RMLUI_SHADER_HEADER R"(
uniform float _value;
uniform vec2 _dimensions;

in vec2 fragTexCoord;
in vec4 fragColor;
out vec4 finalColor;

void main() {
	float t = _value;
	vec3 c;
	float l;
	for (int i = 0; i < 3; i++) {
		vec2 p = fragTexCoord;
		vec2 uv = p;
		p -= .5;
		p.x *= _dimensions.x / _dimensions.y;
		float z = t + float(i) * .07;
		l = length(p);
		uv += p / l * (sin(z) + 1.) * abs(sin(l * 9. - z - z));
		c[i] = .01 / length(mod(uv, 1.) - .5);
	}
	finalColor = vec4(c / l, fragColor.a);
}
)";

static const char* const shader_vert_passthrough = RMLUI_SHADER_HEADER R"(
in vec2 inPosition;
in vec2 inTexCoord0;

out vec2 fragTexCoord;

void main() {
	fragTexCoord = inTexCoord0;
    gl_Position = vec4(inPosition, 0.0, 1.0);
}
)";
static const char* const shader_frag_passthrough = RMLUI_SHADER_HEADER R"(
uniform sampler2D _tex;
in vec2 fragTexCoord;
out vec4 finalColor;

void main() {
	finalColor = texture(_tex, fragTexCoord);
}
)";
static const char* const shader_frag_color_matrix = RMLUI_SHADER_HEADER R"(
uniform sampler2D _tex;
uniform mat4 _color_matrix;

in vec2 fragTexCoord;
out vec4 finalColor;

void main() {
	// The general case uses a 4x5 color matrix for full rgba transformation, plus a constant term with the last column.
	// However, we only consider the case of rgb transformations. Thus, we could in principle use a 3x4 matrix, but we
	// keep the alpha row for simplicity.
	// In the general case we should do the matrix transformation in non-premultiplied space. However, without alpha
	// transformations, we can do it directly in premultiplied space to avoid the extra division and multiplication
	// steps. In this space, the constant term needs to be multiplied by the alpha value, instead of unity.
	vec4 texColor = texture(_tex, fragTexCoord);
	vec3 transformedColor = vec3(_color_matrix * texColor);
	finalColor = vec4(transformedColor, texColor.a);
}
)";
static const char* const shader_frag_blend_mask = RMLUI_SHADER_HEADER R"(
uniform sampler2D _tex;
uniform sampler2D _texMask;

in vec2 fragTexCoord;
out vec4 finalColor;

void main() {
	vec4 texColor = texture(_tex, fragTexCoord);
	float maskAlpha = texture(_texMask, fragTexCoord).a;
	finalColor = texColor * maskAlpha;
}
)";

#define RMLUI_SHADER_BLUR_HEADER                                                                   \
    RMLUI_SHADER_HEADER "\n#define BLUR_SIZE " RMLUI_STRINGIFY(                                    \
        BLUR_SIZE) "\n#define BLUR_NUM_WEIGHTS " RMLUI_STRINGIFY(BLUR_NUM_WEIGHTS)

static const char* const shader_vert_blur = RMLUI_SHADER_BLUR_HEADER R"(
uniform vec2 _texelOffset;

in vec3 inPosition;
in vec2 inTexCoord0;

out vec2 fragTexCoord[BLUR_SIZE];

void main() {
	for(int i = 0; i < BLUR_SIZE; i++)
		fragTexCoord[i] = inTexCoord0 - float(i - BLUR_NUM_WEIGHTS + 1) * _texelOffset;
    gl_Position = vec4(inPosition, 1.0);
}
)";
static const char* const shader_frag_blur = RMLUI_SHADER_BLUR_HEADER R"(
uniform sampler2D _tex;
uniform float _weights[BLUR_NUM_WEIGHTS];
uniform vec2 _texCoordMin;
uniform vec2 _texCoordMax;

in vec2 fragTexCoord[BLUR_SIZE];
out vec4 finalColor;

void main() {
	vec4 color = vec4(0.0, 0.0, 0.0, 0.0);
	for(int i = 0; i < BLUR_SIZE; i++)
	{
		vec2 in_region = step(_texCoordMin, fragTexCoord[i]) * step(fragTexCoord[i], _texCoordMax);
		color += texture(_tex, fragTexCoord[i]) * in_region.x * in_region.y * _weights[abs(i - BLUR_NUM_WEIGHTS + 1)];
	}
	finalColor = color;
}
)";
static const char* const shader_frag_drop_shadow = RMLUI_SHADER_HEADER R"(
uniform sampler2D _tex;
uniform vec2 _texCoordMin;
uniform vec2 _texCoordMax;
uniform vec4 _color;

in vec2 fragTexCoord;
out vec4 finalColor;

void main() {
	vec2 in_region = step(_texCoordMin, fragTexCoord) * step(fragTexCoord, _texCoordMax);
	finalColor = texture(_tex, fragTexCoord).a * in_region.x * in_region.y * _color;
}
)";

enum class VertShaderId {
    Main,
    Passthrough,
    Blur,
    Count,
};
enum class FragShaderId {
    Color,
    Texture,
    Gradient,
    Creation,
    Passthrough,
    ColorMatrix,
    BlendMask,
    Blur,
    DropShadow,
    Count,
};
static constexpr const char* program_uniform_names[] = {"_translate",
                                                        "_transform",
                                                        "_tex",
                                                        "_color",
                                                        "_color_matrix",
                                                        "_texelOffset",
                                                        "_texCoordMin",
                                                        "_texCoordMax",
                                                        "_texMask",
                                                        "_weights[0]",
                                                        "_func",
                                                        "_p",
                                                        "_v",
                                                        "_stop_colors[0]",
                                                        "_stop_positions[0]",
                                                        "_num_stops",
                                                        "_value",
                                                        "_dimensions"};

enum class VertexAttribute {
    Position,
    Color0,
    TexCoord0,
    Count
};
static constexpr const char* vertex_attribute_names[] = {"inPosition", "inColor0", "inTexCoord0"};

struct VertShaderDefinition {
    VertShaderId id;
    const char* name_str;
    const char* code_str;
};
struct FragShaderDefinition {
    FragShaderId id;
    const char* name_str;
    const char* code_str;
};
struct ProgramDefinition {
    ProgramId id;
    const char* name_str;
    VertShaderId vert_shader;
    FragShaderId frag_shader;
};

// clang-format off
static const VertShaderDefinition vert_shader_definitions[] = {
	{VertShaderId::Main,        "main",         shader_vert_main},
	{VertShaderId::Passthrough, "passthrough",  shader_vert_passthrough},
	{VertShaderId::Blur,        "blur",         shader_vert_blur},
};
static const FragShaderDefinition frag_shader_definitions[] = {
	{FragShaderId::Color,       "color",        shader_frag_color},
	{FragShaderId::Texture,     "texture",      shader_frag_texture},
	{FragShaderId::Gradient,    "gradient",     shader_frag_gradient},
	{FragShaderId::Creation,    "creation",     shader_frag_creation},
	{FragShaderId::Passthrough, "passthrough",  shader_frag_passthrough},
	{FragShaderId::ColorMatrix, "color_matrix", shader_frag_color_matrix},
	{FragShaderId::BlendMask,   "blend_mask",   shader_frag_blend_mask},
	{FragShaderId::Blur,        "blur",         shader_frag_blur},
	{FragShaderId::DropShadow,  "drop_shadow",  shader_frag_drop_shadow},
};
static const ProgramDefinition program_definitions[] = {
	{ProgramId::Color,       "color",        VertShaderId::Main,        FragShaderId::Color},
	{ProgramId::Texture,     "texture",      VertShaderId::Main,        FragShaderId::Texture},
	{ProgramId::Gradient,    "gradient",     VertShaderId::Main,        FragShaderId::Gradient},
	{ProgramId::Creation,    "creation",     VertShaderId::Main,        FragShaderId::Creation},
	{ProgramId::Passthrough, "passthrough",  VertShaderId::Passthrough, FragShaderId::Passthrough},
	{ProgramId::ColorMatrix, "color_matrix", VertShaderId::Passthrough, FragShaderId::ColorMatrix},
	{ProgramId::BlendMask,   "blend_mask",   VertShaderId::Passthrough, FragShaderId::BlendMask},
	{ProgramId::Blur,        "blur",         VertShaderId::Blur,        FragShaderId::Blur},
	{ProgramId::DropShadow,  "drop_shadow",  VertShaderId::Passthrough, FragShaderId::DropShadow},
};
// clang-format on

template<typename T, typename Enum>
struct EnumArray : std::array<T, static_cast<std::size_t>(Enum::Count)> {
    T& operator[](Enum id) {
        return this->at(static_cast<std::size_t>(id));
    }
};

struct Stages {
    EnumArray<GLuint, VertShaderId> vert_shaders{};
    EnumArray<GLuint, FragShaderId> frag_shaders{};
    ~Stages() {
        for (auto id : vert_shaders)
            if (id)
                glDeleteShader(id);
        for (auto id : frag_shaders)
            if (id)
                glDeleteShader(id);
    }
};
using Uniforms = EnumArray<GLint, UniformId>;
// Create the shader, 'shader_type' is either GL_VERTEX_SHADER or GL_FRAGMENT_SHADER.
static bool CreateShader(GLuint& out_shader_id, GLenum shader_type, const char* code_string) {
    RMLUI_ASSERT(shader_type == GL_VERTEX_SHADER || shader_type == GL_FRAGMENT_SHADER);

    GLuint id = glCreateShader(shader_type);
    if (!id)
        return false;
    glShaderSource(id, 1, &code_string, nullptr);
    {
        LUMIN_PROFILE_ZONE_N("Shader compile");
        glCompileShader(id);
    }

    GLint status = 0;
    glGetShaderiv(id, GL_COMPILE_STATUS, &status);
    if (status == GL_FALSE) {
        GLint info_log_length = 0;
        glGetShaderiv(id, GL_INFO_LOG_LENGTH, &info_log_length);
        char* info_log_string = new char[static_cast<std::size_t>(info_log_length) + 1];
        glGetShaderInfoLog(id, info_log_length, nullptr, info_log_string);

        Rml::Log::Message(
            Rml::Log::LT_ERROR, "Compile failure in OpenGL shader: %s", info_log_string);
        delete[] info_log_string;
        glDeleteShader(id);
        return false;
    }

    out_shader_id = id;
    return true;
}

static bool CreateProgram(Program& out_program,
                          Uniforms& inout_uniform_map,
                          ProgramId program_id,
                          GLuint vertex_shader,
                          GLuint fragment_shader) {
    auto id = AttributedGl::CreateProgram(glCreateProgram);
    if (!id)
        return false;
    Gl::label_gl_object(GlDebug::kLabelProgram,
                        id,
                        "ui.program." + std::to_string(static_cast<unsigned int>(program_id)));

    for (GLuint i = 0; i < static_cast<GLuint>(VertexAttribute::Count); i++)
        glBindAttribLocation(id, i, vertex_attribute_names[i]);

    glAttachShader(id, vertex_shader);
    glAttachShader(id, fragment_shader);

    {
        LUMIN_PROFILE_ZONE_N("Shader link");

        glLinkProgram(id);
    }

    glDetachShader(id, vertex_shader);
    glDetachShader(id, fragment_shader);

    GLint status = 0;
    glGetProgramiv(id, GL_LINK_STATUS, &status);
    if (status == GL_FALSE) {
        GLint info_log_length = 0;
        glGetProgramiv(id, GL_INFO_LOG_LENGTH, &info_log_length);
        char* info_log_string = new char[static_cast<std::size_t>(info_log_length) + 1];
        glGetProgramInfoLog(id, info_log_length, nullptr, info_log_string);

        Rml::Log::Message(
            Rml::Log::LT_ERROR, "OpenGL program linking failure: %s", info_log_string);
        delete[] info_log_string;
        AttributedGl::DeleteProgram(glDeleteProgram, id);
        return false;
    }

    out_program = Gl::adopt_ui_program(id);
    inout_uniform_map.fill(-1);

    // Make a lookup table for the uniform locations.
    GLint num_active_uniforms = 0;
    glGetProgramiv(id, GL_ACTIVE_UNIFORMS, &num_active_uniforms);

    constexpr size_t name_size = 64;
    GLchar name_buf[name_size] = "";
    for (int unif = 0; unif < num_active_uniforms; ++unif) {
        GLint array_size = 0;
        GLenum type = 0;
        GLsizei actual_length = 0;
        glGetActiveUniform(
            id, static_cast<GLuint>(unif), name_size, &actual_length, &array_size, &type, name_buf);
        GLint location = glGetUniformLocation(id, name_buf);

        // See if we have the name in our pre-defined name list.
        UniformId program_uniform = UniformId::Count;
        for (int i = 0; i < static_cast<int>(UniformId::Count); i++) {
            const char* uniform_name = program_uniform_names[i];
            if (strcmp(name_buf, uniform_name) == 0) {
                program_uniform = static_cast<UniformId>(i);
                break;
            }
        }

        if (program_uniform != UniformId::Count) {
            inout_uniform_map[program_uniform] = location;
        } else {
            Rml::Log::Message(
                Rml::Log::LT_ERROR, "OpenGL program uses unknown uniform '%s'.", name_buf);
            return false;
        }
    }

    return true;
}

// OpenGL numbers the vertex inputs when it links. Other backends need the numbers in
// the text, which takes a newer version of the language, and plain array lengths.
std::string portable_source(std::string_view text) {
    std::string result(text);
    const auto replace = [&](std::string_view from, const std::string& to) {
        if (const auto at = result.find(from); at != std::string::npos)
            result.replace(at, from.size(), to);
    };
    replace("#version 330", "#version 450 core");
    replace("_weights[BLUR_NUM_WEIGHTS]", "_weights[" + std::to_string(BlurWeights) + "]");
    for (std::size_t i = 0; i < static_cast<std::size_t>(VertexAttribute::Count); ++i)
        for (const std::string type : {"vec2 ", "vec3 ", "vec4 "}) {
            const auto declaration = "in " + type + vertex_attribute_names[i] + ";";
            replace(declaration, "layout(location = " + std::to_string(i) + ") " + declaration);
        }
    return result;
}

// Sends a parameter of the active program to a backend other than OpenGL.
template<class Value>
void send(ProgramHandle program, UniformId id, const Value& value) {
    if (auto* backend = current_device().ui())
        backend->set_ui_parameter(program, program_uniform_names[static_cast<int>(id)], value);
}

} // namespace

struct Programs::Data {
    EnumArray<Program, ProgramId> programs{};
    EnumArray<Uniforms, ProgramId> uniforms{};
    ProgramId active = ProgramId::None;
    ProgramHandle program() {
        return programs[active].handle();
    }
    int location(UniformId id) {
        return uniforms[active][id];
    }
    bool create();
    bool create_elsewhere(); // Without OpenGL, the device in use compiles the text.
};

bool Programs::Data::create_elsewhere() {
    for (const ProgramDefinition& def : program_definitions) {
        const auto vertex =
            portable_source(vert_shader_definitions[static_cast<int>(def.vert_shader)].code_str);
        const auto fragment =
            portable_source(frag_shader_definitions[static_cast<int>(def.frag_shader)].code_str);
        const auto name = std::string("ui.program.") + def.name_str;
        std::string error;
        programs[def.id] = Program::graphics({vertex, fragment, {}, name, name}, error);
        if (!programs[def.id])
            return false; // Already in the log.
    }
    return true;
}

bool Programs::Data::create() {
    const Client::Attribution::PhaseScope phase_scope(Client::Attribution::Phase::ShaderLoad);
    if (Rhi::PassResources::current())
        return create_elsewhere();
    Stages stages;
    auto ReportError = [](const char* type, const char* name) {
        Rml::Log::Message(Rml::Log::LT_ERROR, "Could not create OpenGL %s: '%s'.", type, name);
        return false;
    };

    for (const VertShaderDefinition& def : vert_shader_definitions) {
        if (!CreateShader(stages.vert_shaders[def.id], GL_VERTEX_SHADER, def.code_str))
            return ReportError("vertex shader", def.name_str);
    }

    for (const FragShaderDefinition& def : frag_shader_definitions) {
        if (!CreateShader(stages.frag_shaders[def.id], GL_FRAGMENT_SHADER, def.code_str))
            return ReportError("fragment shader", def.name_str);
    }

    for (const ProgramDefinition& def : program_definitions) {
        if (!CreateProgram(programs[def.id],
                           uniforms[def.id],
                           def.id,
                           stages.vert_shaders[def.vert_shader],
                           stages.frag_shaders[def.frag_shader]))
            return ReportError("program", def.name_str);
        auto* backend = current_device().ui();
        const auto* vertex = vert_shader_definitions[static_cast<int>(def.vert_shader)].code_str;
        const auto* fragment = frag_shader_definitions[static_cast<int>(def.frag_shader)].code_str;
        std::string error;
        if (backend && !backend->add_ui_program(programs[def.id].handle(),
                                                portable_source(vertex),
                                                portable_source(fragment),
                                                error)) {
            Rml::Log::Message(
                Rml::Log::LT_ERROR, "UI program '%s': %s", def.name_str, error.c_str());
            return false;
        }
    }

    programs[ProgramId::BlendMask].use();
    glUniform1i(uniforms[ProgramId::BlendMask][UniformId::TexMask], 1);
    AttributedGl::UseProgram(glUseProgram, 0);
    return true;
}

Programs::Programs()
    : data(std::make_unique<Data>()) {
    if (!data->create())
        data.reset();
}
Programs::~Programs() = default;
Programs::operator bool() const {
    return data != nullptr;
}
ProgramHandle Programs::select(ProgramId id) {
    if (!data || id == ProgramId::None)
        return {};
    auto& program = data->programs[id];
    data->active = id;
    program.use();
    return program.handle();
}
void Programs::set(UniformId id, int value) const {
    if (!PassResources::current())
        glUniform1i(data->location(id), value);
    send(data->program(), id, value);
}
void Programs::set(UniformId id, float value) const {
    if (!PassResources::current())
        glUniform1f(data->location(id), value);
    send(data->program(), id, std::span<const float>(&value, 1));
}
void Programs::set(UniformId id, float x, float y) const {
    if (!PassResources::current())
        glUniform2f(data->location(id), x, y);
    const float both[] = {x, y};
    send(data->program(), id, std::span<const float>(both));
}
void Programs::set(UniformId id, std::span<const float> values) const {
    if (!PassResources::current())
        glUniform1fv(data->location(id), static_cast<GLsizei>(values.size()), values.data());
    send(data->program(), id, values);
}
void Programs::colors(UniformId id, int count, const float* rgba) const {
    if (!PassResources::current())
        glUniform4fv(data->location(id), count, rgba);
    send(data->program(), id, std::span(rgba, static_cast<std::size_t>(count) * 4));
}
void Programs::matrix(UniformId id, const float* values, bool transpose) const {
    if (!PassResources::current())
        glUniformMatrix4fv(data->location(id), 1, transpose, values);
    std::array<float, 16> columns{};
    for (std::size_t i = 0; i < columns.size(); ++i)
        columns[i] = values[transpose ? i % 4 * 4 + i / 4 : i];
    send(data->program(), id, std::span<const float>(columns));
}
} // namespace Luminumbra::Rendering::Rhi::Ui

// Down here because the shader text above records its own line numbers.
#include "../EmbeddedShaders.h"

namespace Luminumbra::Rendering::Rhi {
std::vector<EmbeddedShader> ui_shaders() {
    std::vector<EmbeddedShader> result;
    for (const auto& def : Ui::program_definitions) {
        const auto* vertex =
            Ui::vert_shader_definitions[static_cast<int>(def.vert_shader)].code_str;
        const auto* fragment =
            Ui::frag_shader_definitions[static_cast<int>(def.frag_shader)].code_str;
        result.push_back({std::string("ui.") + def.name_str,
                          Ui::portable_source(vertex),
                          Ui::portable_source(fragment),
                          {}});
    }
    return result;
}
} // namespace Luminumbra::Rendering::Rhi
