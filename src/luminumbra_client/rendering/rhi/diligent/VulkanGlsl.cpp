#include "VulkanGlsl.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstring>
#include <functional>
#include <set>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {
namespace {
constexpr const char* stage_main = "lumin_stage_main";

struct Refused : std::runtime_error {
    using std::runtime_error::runtime_error;
};
[[noreturn]] void refuse(std::string reason) {
    throw Refused(std::move(reason));
}

struct TypeInfo {
    std::string_view name;
    UniformType type;
    std::uint32_t components;
    std::uint32_t alignment;
};
constexpr std::array uniform_types{TypeInfo{"float", UniformType::Float, 1, 4},
                                   TypeInfo{"int", UniformType::Int, 1, 4},
                                   TypeInfo{"uint", UniformType::Uint, 1, 4},
                                   TypeInfo{"bool", UniformType::Bool, 1, 4},
                                   TypeInfo{"vec2", UniformType::Vec2, 2, 8},
                                   TypeInfo{"vec3", UniformType::Vec3, 3, 16},
                                   TypeInfo{"vec4", UniformType::Vec4, 4, 16},
                                   TypeInfo{"mat4", UniformType::Mat4, 16, 16}};
const TypeInfo* find_type(std::string_view name) {
    const auto found = std::ranges::find(uniform_types, name, &TypeInfo::name);
    return found == uniform_types.end() ? nullptr : &*found;
}

std::optional<ViewDimension> sampler_dimension(std::string_view type) {
    if (type == "sampler2D")
        return ViewDimension::Image2D;
    if (type == "sampler3D")
        return ViewDimension::Volume3D;
    if (type == "sampler2DArray")
        return ViewDimension::Array2D;
    return std::nullopt;
}

struct Token {
    std::string_view text;
    std::size_t begin;
};

bool word(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
}

std::vector<Token> tokenize(std::string_view source, std::size_t begin, std::size_t end) {
    std::vector<Token> tokens;
    while (begin < end) {
        const char c = source[begin];
        if (std::isspace(static_cast<unsigned char>(c))) {
            ++begin;
            continue;
        }
        std::size_t last = begin + 1;
        const bool number =
            std::isdigit(static_cast<unsigned char>(c)) ||
            (c == '.' && last < end && std::isdigit(static_cast<unsigned char>(source[last])));
        if (number) {
            while (last < end && (word(source[last]) || source[last] == '.' ||
                                  ((source[last] == '+' || source[last] == '-') &&
                                   (source[last - 1] == 'e' || source[last - 1] == 'E'))))
                ++last;
        } else if (word(c)) {
            while (last < end && word(source[last]))
                ++last;
        }
        tokens.push_back({source.substr(begin, last - begin), begin});
        begin = last;
    }
    return tokens;
}

// Same length and line breaks as the input, so offsets apply to both.
std::string mask_comments(std::string_view source) {
    std::string result(source);
    std::size_t i = 0;
    while (i + 1 < result.size()) {
        if (result[i] == '/' && result[i + 1] == '/') {
            while (i < result.size() && result[i] != '\n')
                result[i++] = ' ';
        } else if (result[i] == '/' && result[i + 1] == '*') {
            auto close = result.find("*/", i + 2);
            close = close == std::string::npos ? result.size() : close + 2;
            for (; i < close; ++i)
                if (result[i] != '\n')
                    result[i] = ' ';
        } else {
            ++i;
        }
    }
    return result;
}

struct Uniform {
    const TypeInfo* type;
    std::string name;
    std::uint32_t count = 0;
    std::vector<std::byte> initial; // Empty when the source gives none.
};
struct Varying {
    std::string type;
    std::string name;
    std::size_t begin; // Where a layout qualifier can be inserted.
    std::optional<std::uint32_t> location;
};
struct Edit {
    std::size_t begin, end;
    std::string text;
};

struct Stage {
    bool vertex;
    std::string source;
    std::string masked;
    std::size_t header_end = 0; // After the last #version or #extension line.
    std::vector<Uniform> uniforms;
    std::vector<std::pair<std::string, ViewDimension>> samplers;
    std::vector<std::pair<std::size_t, std::string>> sampler_sites;
    std::vector<Varying> inputs, outputs;
    std::vector<Edit> edits;
    bool has_main = false;
};

template<class T>
T parse_number(std::string_view text) {
    if constexpr (std::is_floating_point_v<T>) {
        if (text.ends_with('f') || text.ends_with('F'))
            text.remove_suffix(1);
    } else if (text.ends_with('u') || text.ends_with('U')) {
        text.remove_suffix(1);
    }
    T value{};
    const auto [end, code] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (code != std::errc{} || end != text.data() + text.size())
        refuse("unsupported literal '" + std::string(text) + "'");
    return value;
}

void append(std::vector<std::byte>& bytes, const auto& value) {
    const auto* data = reinterpret_cast<const std::byte*>(&value);
    bytes.insert(bytes.end(), data, data + sizeof(value));
}

std::vector<std::byte> parse_initializer(const TypeInfo& type, std::span<const Token> tokens) {
    const auto unsupported = [] {
        refuse("unsupported default value");
    };
    std::vector<std::byte> bytes;
    if (type.type == UniformType::Bool) {
        if (tokens.size() != 1 || (tokens[0].text != "true" && tokens[0].text != "false"))
            unsupported();
        append(bytes, std::uint32_t{tokens[0].text == "true"});
        return bytes;
    }
    if (type.type == UniformType::Mat4)
        unsupported();
    if (type.components > 1) {
        if (tokens.size() < 4 || tokens[0].text != type.name || tokens[1].text != "(" ||
            tokens.back().text != ")")
            unsupported();
        tokens = tokens.subspan(2, tokens.size() - 3);
    }
    std::vector<float> values;
    for (std::size_t i = 0; i < tokens.size();) {
        const bool negative = tokens[i].text == "-";
        if (negative && ++i == tokens.size())
            unsupported();
        const auto text = tokens[i++].text;
        if (type.type == UniformType::Int) {
            const auto value = parse_number<std::int32_t>(text);
            append(bytes, negative ? -value : value);
        } else if (type.type == UniformType::Uint) {
            if (negative)
                unsupported();
            append(bytes, parse_number<std::uint32_t>(text));
        } else {
            const auto value = parse_number<float>(text);
            values.push_back(negative ? -value : value);
        }
        if (i < tokens.size() && (tokens[i].text != "," || ++i == tokens.size()))
            unsupported();
    }
    if (values.size() == 1)
        values.resize(type.components, values.front());
    for (float value : values)
        append(bytes, value);
    if (bytes.size() != type.components * sizeof(float))
        unsupported();
    return bytes;
}

void parse_uniform(Stage& stage,
                   std::span<const Token> tokens,
                   bool only_binding_layout,
                   std::size_t begin,
                   std::size_t end) {
    if (tokens.size() < 2)
        refuse("malformed uniform");
    const std::string name(tokens[1].text);
    const auto blank = [&](std::string text) {
        text.append(
            std::ranges::count(std::string_view(stage.masked).substr(begin, end - begin), '\n'),
            '\n');
        stage.edits.push_back({begin, end, std::move(text)});
    };
    if (const auto dimension = sampler_dimension(tokens[0].text)) {
        if (tokens.size() != 2)
            refuse("sampler '" + name + "' is an array or shares its declaration");
        stage.samplers.emplace_back(name, *dimension);
        stage.sampler_sites.emplace_back(stage.edits.size(), name);
        blank(" uniform " + std::string(tokens[0].text) + " " + name + ";");
        return;
    }
    const auto* type = find_type(tokens[0].text);
    if (!type)
        refuse("uniform type '" + std::string(tokens[0].text) + "' is not supported");
    if (only_binding_layout)
        refuse("uniform '" + name + "' has a layout qualifier");
    Uniform uniform{type, name};
    tokens = tokens.subspan(2);
    if (tokens.size() >= 3 && tokens[0].text == "[" && tokens[2].text == "]") {
        uniform.count = parse_number<std::uint32_t>(tokens[1].text);
        if (uniform.count == 0)
            refuse("uniform '" + name + "' has no elements");
        tokens = tokens.subspan(3);
    }
    if (!tokens.empty()) {
        if (tokens[0].text != "=" || uniform.count)
            refuse("uniform '" + name + "' shares its declaration or has an array default");
        uniform.initial = parse_initializer(*type, tokens.subspan(1));
    }
    stage.uniforms.push_back(std::move(uniform));
    blank("");
}

void parse_varying(Stage& stage,
                   bool input,
                   bool layout,
                   std::optional<std::uint32_t> location,
                   std::span<const Token> tokens,
                   std::size_t begin) {
    if (tokens.empty()) {
        // For example layout(early_fragment_tests) in;
        if (!layout)
            refuse("malformed interface declaration");
        return;
    }
    if (tokens.size() != 2)
        refuse("only plain interface variables are supported");
    if (layout && !location)
        refuse("interface variable '" + std::string(tokens[1].text) +
               "' has a layout without a location");
    if (tokens[0].text.starts_with("mat") || tokens[0].text.starts_with("d"))
        refuse("interface variable '" + std::string(tokens[1].text) +
               "' needs more than one location");
    (input ? stage.inputs : stage.outputs)
        .push_back({std::string(tokens[0].text), std::string(tokens[1].text), begin, location});
}

void parse_declaration(Stage& stage, std::size_t begin, std::size_t end, bool conditional) {
    const auto tokens = tokenize(stage.masked, begin, end);
    if (tokens.empty())
        return;
    begin = tokens.front().begin;
    std::span<const Token> rest(tokens);
    bool layout = false, only_binding = false;
    std::optional<std::uint32_t> location;
    if (rest.size() > 1 && rest[0].text == "layout" && rest[1].text == "(") {
        const auto close = std::ranges::find(rest, std::string_view(")"), &Token::text);
        if (close == rest.end())
            refuse("malformed layout");
        const auto inside = rest.subspan(2, static_cast<std::size_t>(close - rest.begin()) - 2);
        layout = true;
        only_binding = inside.size() == 3 && inside[0].text == "binding" && inside[1].text == "=";
        if (inside.size() == 3 && inside[0].text == "location" && inside[1].text == "=")
            location = parse_number<std::uint32_t>(inside[2].text);
        rest = rest.subspan(inside.size() + 3);
    }
    while (!rest.empty() && (rest[0].text == "flat" || rest[0].text == "smooth" ||
                             rest[0].text == "noperspective" || rest[0].text == "centroid"))
        rest = rest.subspan(1);
    if (rest.empty())
        return;
    const auto storage = rest[0].text;
    if (storage == "buffer" || storage == "readonly" || storage == "writeonly" ||
        storage == "coherent")
        refuse("storage buffers are not supported");
    if (storage != "uniform" && storage != "in" && storage != "out")
        return;
    if (conditional)
        refuse("an interface declaration depends on a preprocessor condition");
    rest = rest.subspan(1);
    if (std::ranges::find(rest, std::string_view("{"), &Token::text) != rest.end())
        refuse("interface and uniform blocks are not supported");
    if (storage == "uniform") {
        if (layout && !only_binding)
            refuse("a uniform has an unsupported layout qualifier");
        parse_uniform(stage, rest, only_binding, begin, end + 1);
    } else {
        parse_varying(stage, storage == "in", layout, location, rest, begin);
    }
}

void note_function(Stage& stage, std::size_t begin, std::size_t brace) {
    const auto tokens = tokenize(stage.masked, begin, brace);
    if (tokens.size() < 3 || tokens[0].text != "void" || tokens[1].text != "main" ||
        tokens[2].text != "(")
        return;
    if (stage.has_main)
        refuse("main is defined more than once");
    stage.has_main = true;
    if (stage.vertex)
        stage.edits.push_back({tokens[1].begin, tokens[1].begin + 4, stage_main});
}

Stage scan(bool vertex, std::string_view source) {
    Stage stage{vertex, std::string(source), mask_comments(source)};
    const std::string_view text = stage.masked;
    for (const auto& token : tokenize(text, 0, text.size())) {
        if (token.text == "gl_InstanceID")
            refuse("gl_InstanceID counts differently on Vulkan");
        if (token.text == "gl_VertexID")
            stage.edits.push_back({token.begin, token.begin + token.text.size(), "gl_VertexIndex"});
    }
    std::size_t begin = 0;
    int depth = 0, conditions = 0;
    bool line_start = true;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '\n') {
            line_start = true;
            continue;
        }
        if (line_start && c == '#') {
            auto end = i;
            do
                end = std::min(text.find('\n', end + 1), text.size());
            while (end < text.size() && end > 0 && text[end - 1] == '\\');
            const auto tokens = tokenize(text, i + 1, end);
            const auto name = tokens.empty() ? std::string_view{} : tokens[0].text;
            if (name == "if" || name == "ifdef" || name == "ifndef")
                ++conditions;
            else if (name == "endif")
                --conditions;
            else if (name == "version" || name == "extension")
                stage.header_end = std::min(end + 1, text.size());
            else if (name == "include")
                refuse("an include was not expanded");
            if (depth == 0)
                begin = end;
            i = end - 1;
            continue;
        }
        if (std::isspace(static_cast<unsigned char>(c)))
            continue;
        line_start = false;
        if (c == '{') {
            // A block has to be refused here, before its body hides the header.
            if (depth++ == 0) {
                note_function(stage, begin, i);
                parse_declaration(stage, begin, i + 1, conditions > 0);
            }
        } else if (c == '}') {
            if (--depth == 0)
                begin = i + 1;
        } else if (c == ';' && depth == 0) {
            parse_declaration(stage, begin, i, conditions > 0);
            begin = i + 1;
        }
    }
    if (depth != 0 || conditions != 0)
        refuse("unbalanced braces or preprocessor conditions");
    if (!stage.has_main)
        refuse("main was not found");
    if (stage.header_end == 0)
        refuse("the version line is missing");
    return stage;
}

void merge_uniforms(VulkanProgram& program, const Stage& stage) {
    for (const auto& uniform : stage.uniforms) {
        const auto* known = program.uniform(uniform.name);
        if (known) {
            if (known->type != uniform.type->type || known->count != uniform.count)
                refuse("uniform '" + uniform.name + "' differs between declarations");
            if (!uniform.initial.empty() && std::memcmp(program.defaults.data() + known->offset,
                                                        uniform.initial.data(),
                                                        uniform.initial.size()) != 0)
                refuse("uniform '" + uniform.name + "' has two default values");
            continue;
        }
        // std140: array elements start on 16 bytes. Matrices already do.
        const auto alignment = uniform.count ? 16u : uniform.type->alignment;
        const auto size = uniform.type->components * 4u;
        const auto stride = std::max(size, 16u);
        const auto offset = (static_cast<std::uint32_t>(program.defaults.size()) + alignment - 1) /
                            alignment * alignment;
        program.defaults.resize(offset + (uniform.count ? stride * uniform.count : size));
        std::ranges::copy(uniform.initial, program.defaults.begin() + offset);
        program.uniforms.push_back({uniform.name, uniform.type->type, offset, uniform.count});
    }
}

void merge_samplers(VulkanProgram& program, const Stage& stage) {
    for (const auto& [name, dimension] : stage.samplers) {
        if (const auto* known = program.sampler(name)) {
            if (known->dimension != dimension)
                refuse("sampler '" + name + "' differs between declarations");
            continue;
        }
        program.samplers.push_back({name,
                                    dimension,
                                    VulkanProgram::block_binding + 1 +
                                        static_cast<std::uint32_t>(program.samplers.size())});
    }
}

void assign_locations(std::vector<Varying>& varyings) {
    std::set<std::uint32_t> used;
    for (const auto& varying : varyings)
        if (varying.location && !used.insert(*varying.location).second)
            refuse("two interface variables share a location");
    std::uint32_t next = 0;
    for (auto& varying : varyings) {
        if (varying.location)
            continue;
        while (used.contains(next))
            ++next;
        used.insert(next);
        varying.location = next;
    }
}

void number(Stage& stage, const Varying& varying, std::uint32_t location) {
    stage.edits.push_back(
        {varying.begin, varying.begin, "layout(location = " + std::to_string(location) + ") "});
}

void link_varyings(Stage& vertex, Stage& fragment) {
    for (const auto& input : vertex.inputs)
        if (!input.location)
            refuse("vertex input '" + input.name + "' has no location");
    const auto declared = vertex.outputs;
    assign_locations(vertex.outputs);
    for (std::size_t i = 0; i < declared.size(); ++i)
        if (!declared[i].location)
            number(vertex, declared[i], *vertex.outputs[i].location);
    for (const auto& input : fragment.inputs) {
        const auto source =
            input.location ? std::ranges::find(vertex.outputs, input.location, &Varying::location)
                           : std::ranges::find(vertex.outputs, input.name, &Varying::name);
        if (source == vertex.outputs.end() || source->type != input.type)
            refuse("fragment input '" + input.name + "' has no matching vertex output");
        if (!input.location)
            number(fragment, input, *source->location);
    }
    // OpenGL picks numbers for unlabelled outputs at link time. Only a lone one is certain.
    for (const auto& output : fragment.outputs)
        if (!output.location) {
            if (fragment.outputs.size() != 1)
                refuse("fragment output '" + output.name + "' has no location");
            number(fragment, output, 0);
        }
}

std::string declare_block(const VulkanProgram& program, const Stage& stage) {
    if (stage.uniforms.empty())
        return {};
    std::string text = "layout(std140, binding = " + std::to_string(VulkanProgram::block_binding) +
                       ") uniform " + VulkanProgram::block_name + " {";
    // Member offsets must increase, so follow the shared order.
    for (const auto& field : program.uniforms) {
        const auto used = std::ranges::find(stage.uniforms, field.name, &Uniform::name);
        if (used == stage.uniforms.end())
            continue;
        text += " layout(offset = " + std::to_string(field.offset) + ") " +
                std::string(used->type->name) + " " + field.name;
        if (field.count)
            text += "[" + std::to_string(field.count) + "]";
        text += ";";
    }
    return text + " };\n";
}

std::string emit(const VulkanProgram& program, Stage& stage) {
    for (const auto& [edit, name] : stage.sampler_sites)
        stage.edits[edit].text.insert(
            0, "layout(binding = " + std::to_string(program.sampler(name)->binding) + ")");
    std::string text = std::move(stage.source);
    std::ranges::sort(stage.edits, std::greater{}, &Edit::begin);
    for (const auto& edit : stage.edits)
        text.replace(edit.begin, edit.end - edit.begin, edit.text);
    text.insert(stage.header_end, declare_block(program, stage));
    if (stage.vertex)
        text += "\nvoid main() {\n    " + std::string(stage_main) +
                "();\n    gl_Position.y = -gl_Position.y;\n}\n";
    return text;
}
} // namespace

const UniformField* VulkanProgram::uniform(std::string_view name) const {
    const auto found = std::ranges::find(uniforms, name, &UniformField::name);
    return found == uniforms.end() ? nullptr : &*found;
}

const SamplerField* VulkanProgram::sampler(std::string_view name) const {
    const auto found = std::ranges::find(samplers, name, &SamplerField::name);
    return found == samplers.end() ? nullptr : &*found;
}

std::optional<VulkanProgram>
to_vulkan(std::string_view vertex, std::string_view fragment, std::string& error) {
    const char* label = "vertex: ";
    try {
        auto first = scan(true, vertex);
        label = "fragment: ";
        auto second = scan(false, fragment);
        label = "program: ";
        VulkanProgram program;
        for (const auto* stage : {&first, &second}) {
            merge_uniforms(program, *stage);
            merge_samplers(program, *stage);
        }
        program.defaults.resize((program.defaults.size() + 15) / 16 * 16);
        link_varyings(first, second);
        program.vertex = emit(program, first);
        program.fragment = emit(program, second);
        error.clear();
        return program;
    } catch (const Refused& refused) {
        error = label + std::string(refused.what());
        return std::nullopt;
    }
}
} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
