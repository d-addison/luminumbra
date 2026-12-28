#include "VulkanGlsl.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstring>
#include <functional>
#include <limits>
#include <map>
#include <set>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {
namespace {
constexpr const char* stage_main = "lumin_stage_main";
constexpr char clip_distance[] = "lumin_clip_distance";

struct Refused : std::runtime_error {
    using std::runtime_error::runtime_error;
};
[[noreturn]] void refuse(const std::string& reason) {
    throw Refused(reason);
}

struct TypeInfo {
    std::string_view name;
    UniformType type;
    std::uint32_t components;
    std::uint32_t alignment;
    std::uint32_t size;
};
constexpr std::array uniform_types{TypeInfo{"float", UniformType::Float, 1, 4, 4},
                                   TypeInfo{"int", UniformType::Int, 1, 4, 4},
                                   TypeInfo{"uint", UniformType::Uint, 1, 4, 4},
                                   TypeInfo{"bool", UniformType::Bool, 1, 4, 4},
                                   TypeInfo{"vec2", UniformType::Vec2, 2, 8, 8},
                                   TypeInfo{"vec3", UniformType::Vec3, 3, 16, 12},
                                   TypeInfo{"vec4", UniformType::Vec4, 4, 16, 16},
                                   TypeInfo{"ivec2", UniformType::IVec2, 2, 8, 8},
                                   TypeInfo{"ivec3", UniformType::IVec3, 3, 16, 12},
                                   TypeInfo{"ivec4", UniformType::IVec4, 4, 16, 16},
                                   TypeInfo{"uvec2", UniformType::UVec2, 2, 8, 8},
                                   TypeInfo{"uvec3", UniformType::UVec3, 3, 16, 12},
                                   TypeInfo{"uvec4", UniformType::UVec4, 4, 16, 16},
                                   // std140 pads each column to 16 bytes.
                                   TypeInfo{"mat3", UniformType::Mat3, 9, 16, 48},
                                   TypeInfo{"mat4", UniformType::Mat4, 16, 16, 64}};
const TypeInfo* find_type(std::string_view name) {
    const auto found = std::ranges::find(uniform_types, name, &TypeInfo::name);
    return found == uniform_types.end() ? nullptr : &*found;
}
template<class Range, class Value, class Projection>
bool has(const Range& range, const Value& value, Projection projection) {
    return std::ranges::find(range, value, projection) != std::ranges::end(range);
}
constexpr std::uint32_t round_up(std::uint32_t value, std::uint32_t alignment) {
    return (value + alignment - 1) / alignment * alignment;
}

std::optional<ViewDimension> view_dimension(std::string_view type, std::string_view prefix) {
    if (!type.starts_with(prefix))
        return std::nullopt;
    type.remove_prefix(prefix.size());
    if (type == "2D")
        return ViewDimension::Image2D;
    if (type == "3D")
        return ViewDimension::Volume3D;
    if (type == "2DArray")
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
    const TypeInfo* type = nullptr; // Null for a structure.
    std::string name;
    std::uint32_t count = 0;
    std::vector<std::byte> initial{}; // Empty when the source gives none.
    std::string structure{};
};
struct Structure {
    std::string name;
    std::size_t begin, end;
    std::vector<std::pair<const TypeInfo*, std::string>> members;
    std::string unsupported; // Matters only if a uniform has this type.
    bool used = false;
    std::uint32_t slots = 0; // Locations as an interface variable, 0 if it cannot be one.
};
struct Varying {
    std::string type; // The whole member list for a block.
    std::string name;
    std::size_t begin; // Where a layout qualifier can be inserted.
    std::optional<std::uint32_t> location;
    std::uint32_t slots = 1;
};
std::uint32_t location_of(const Varying& varying) {
    if (!varying.location)
        refuse("no location was given to " + varying.name);
    return *varying.location;
}
struct Edit {
    std::size_t begin, end;
    std::string text;
};
struct Resource {
    std::string name;
    std::uint32_t gl_binding;
    std::size_t edit; // Its text needs the Vulkan number at `insert`.
    std::size_t insert;
};
struct Buffer : Resource {
    bool uniform, read_only;
};
struct StorageImage : Resource {
    ViewDimension dimension;
};

enum class Kind {
    Vertex,
    Fragment,
    Compute
};
struct Stage {
    Kind kind{};
    std::string source;
    std::string masked;
    std::size_t header_end = 0; // After the last #version or #extension line.
    std::size_t main_name = 0;
    bool clips = false;
    std::map<std::string, std::string, std::less<>> macros;
    std::map<std::string, std::string, std::less<>> constants; // const int at file scope
    std::vector<Structure> structures;
    std::vector<Uniform> uniforms;
    std::vector<SamplerField> samplers;
    std::vector<std::pair<std::size_t, std::string>> sampler_sites;
    std::vector<Buffer> buffers;
    std::vector<StorageImage> images;
    std::vector<Varying> inputs, outputs;
    std::vector<Edit> edits;
    bool has_main = false;
    bool counts_instances = false;
    bool unpacks_half = false;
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

// A decimal literal, or a macro or an integer constant that stands for one.
std::uint32_t parse_count(const Stage& stage, std::string_view text) {
    if (const auto constant = stage.constants.find(text); constant != stage.constants.end())
        return parse_number<std::uint32_t>(constant->second);
    const auto macro = stage.macros.find(text);
    return parse_number<std::uint32_t>(macro == stage.macros.end() ? text : macro->second);
}

// One count, or a product of counts such as PAGES * 3.
std::uint32_t parse_product(const Stage& stage, std::span<const Token> tokens) {
    std::uint64_t product = 1;
    for (std::size_t i = 0; i < tokens.size(); ++i) {
        if (i % 2 == 1) {
            if (tokens[i].text != "*" || i + 1 == tokens.size())
                refuse("unsupported array size");
            continue;
        }
        product *= parse_count(stage, tokens[i].text);
        if (product > std::numeric_limits<std::uint32_t>::max())
            refuse("an array size is too large");
    }
    return static_cast<std::uint32_t>(product);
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
    if (type.size != type.components * 4)
        unsupported();
    const bool matrix = type.type == UniformType::Mat4;
    if (!matrix && type.type >= UniformType::IVec2)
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
    if (matrix && values.size() == 1) {
        // One number fills the diagonal.
        const auto diagonal = values.front();
        values.assign(type.components, 0.0f);
        for (std::size_t i = 0; i < values.size(); i += 5)
            values[i] = diagonal;
    }
    if (values.size() == 1)
        values.resize(type.components, values.front());
    for (float value : values)
        append(bytes, value);
    if (bytes.size() != type.components * sizeof(float))
        unsupported();
    return bytes;
}

// Replaces a declaration and keeps its line breaks, so error lines stay right.
void replace(Stage& stage, std::size_t begin, std::size_t end, std::string text) {
    text.append(std::ranges::count(std::string_view(stage.masked).substr(begin, end - begin), '\n'),
                '\n');
    stage.edits.push_back({begin, end, std::move(text)});
}

struct Layout {
    bool present = false;
    std::size_t begin = 0, end = 0;
    std::vector<std::pair<std::string, std::string>> parts; // Without a value: "".

    std::optional<std::uint32_t> number(std::string_view key) const {
        const auto found =
            std::ranges::find(parts, key, &std::pair<std::string, std::string>::first);
        if (found == parts.end() || found->second.empty())
            return std::nullopt;
        return parse_number<std::uint32_t>(found->second);
    }
    bool has(std::string_view key) const {
        return std::ranges::find(parts, key, &std::pair<std::string, std::string>::first) !=
               parts.end();
    }
    // Everything but the binding, ready for the number that replaces it.
    std::string opening() const {
        std::string text = "layout(";
        for (const auto& [key, value] : parts)
            if (key != "binding")
                text += key + (value.empty() ? "" : " = " + value) + ", ";
        return text + "binding = ";
    }
};

Layout parse_layout(std::span<const Token>& tokens) {
    Layout layout;
    if (tokens.size() < 2 || tokens[0].text != "layout" || tokens[1].text != "(")
        return layout;
    layout.present = true;
    layout.begin = tokens[0].begin;
    std::size_t i = 2;
    while (i < tokens.size() && tokens[i].text != ")") {
        std::pair<std::string, std::string> part(tokens[i++].text, "");
        if (i + 1 < tokens.size() && tokens[i].text == "=") {
            part.second = tokens[i + 1].text;
            i += 2;
        }
        layout.parts.push_back(std::move(part));
        if (i < tokens.size() && tokens[i].text == ",")
            ++i;
        else if (i < tokens.size() && tokens[i].text != ")")
            refuse("malformed layout");
    }
    if (i == tokens.size())
        refuse("malformed layout");
    layout.end = tokens[i].begin + 1;
    tokens = tokens.subspan(i + 1);
    return layout;
}

// Locations that one member takes: a matrix takes one for each column, and a
// structure as many as its members.
std::uint32_t location_slots(const Stage& stage, std::span<const Token> member) {
    if (member.size() != 2 &&
        !(member.size() == 5 && member[2].text == "[" && member[4].text == "]"))
        refuse("only plain interface variables are supported");
    const auto type = member[0].text;
    if (type.starts_with("d"))
        refuse("interface variable '" + std::string(member[1].text) + "' has a double type");
    std::uint32_t slots = 1;
    if (type.starts_with("mat"))
        slots = type.starts_with("mat2") ? 2 : type.starts_with("mat3") ? 3 : 4;
    const auto structure = std::ranges::find(stage.structures, type, &Structure::name);
    if (structure != stage.structures.end()) {
        slots = structure->slots;
        if (!slots)
            refuse("structure '" + structure->name + "' cannot pass between stages");
    }
    return member.size() == 5 ? slots * parse_count(stage, member[3].text) : slots;
}

std::uint32_t structure_slots(const Stage& stage, std::span<const Token> body) {
    std::uint32_t slots = 0;
    try {
        while (!body.empty()) {
            const auto end = std::ranges::find(body, std::string_view(";"), &Token::text);
            const auto length = static_cast<std::size_t>(end - body.begin());
            slots += location_slots(stage, body.first(length));
            body = body.subspan(std::min(length + 1, body.size()));
        }
    } catch (const Refused&) {
        return 0; // Matters only if the structure passes between stages.
    }
    return slots;
}

void parse_structure(Stage& stage,
                     std::span<const Token> tokens,
                     std::size_t begin,
                     std::size_t end) {
    // struct Name { type member; ... };
    if (tokens.size() < 4 || tokens[2].text != "{" || tokens.back().text != "}")
        return;
    Structure structure{std::string(tokens[1].text), begin, end, {}, {}};
    for (auto body = tokens.subspan(3, tokens.size() - 4); !body.empty();) {
        const auto* type = find_type(body[0].text);
        if (!type || body.size() < 3 || body[2].text != ";") {
            structure.unsupported = "structure '" + structure.name + "' has an unsupported member";
            break;
        }
        structure.members.emplace_back(type, std::string(body[1].text));
        body = body.subspan(3);
    }
    structure.slots = structure_slots(stage, tokens.subspan(3, tokens.size() - 4));
    stage.structures.push_back(std::move(structure));
}

void parse_buffer(Stage& stage,
                  const Layout& layout,
                  std::span<const Token> tokens,
                  bool read_only) {
    // tokens: [uniform|buffer] Name { ... } [instance]
    const bool uniform = tokens[0].text == "uniform";
    if (tokens.size() < 4 || tokens[2].text != "{")
        refuse("malformed block");
    const std::string name(tokens[1].text);
    const auto binding = layout.number("binding");
    if (!binding || !layout.has(uniform ? "std140" : "std430"))
        refuse("block '" + name + "' needs a binding and a fixed layout");
    auto text = layout.opening();
    const auto insert = text.size();
    stage.buffers.push_back({{name, *binding, stage.edits.size(), insert}, uniform, read_only});
    replace(stage, layout.begin, layout.end, text + ")");
}

void parse_uniform(Stage& stage,
                   const Layout& layout,
                   std::span<const Token> tokens,
                   std::size_t begin,
                   std::size_t end) {
    std::string access;
    while (!tokens.empty() && (tokens[0].text == "readonly" || tokens[0].text == "writeonly" ||
                               tokens[0].text == "coherent" || tokens[0].text == "restrict")) {
        access += std::string(tokens[0].text) + " ";
        tokens = tokens.subspan(1);
    }
    if (tokens.size() < 2)
        refuse("malformed uniform");
    const std::string type_name(tokens[0].text), name(tokens[1].text);
    if (const auto dimension = view_dimension(type_name, "image")) {
        const auto binding = layout.number("binding");
        if (tokens.size() != 2 || !binding || layout.parts.size() != 2)
            refuse("image '" + name + "' needs one format and one binding");
        auto text = layout.opening();
        const auto insert = text.size();
        stage.images.push_back({{name, *binding, stage.edits.size(), insert}, *dimension});
        replace(stage, begin, end, text + ") uniform " + access + type_name + " " + name + ";");
        return;
    }
    const bool only_binding = layout.parts.size() == 1 && layout.has("binding");
    if (layout.present && !only_binding)
        refuse("a uniform has an unsupported layout qualifier");
    const bool integer = type_name.starts_with("usampler");
    if (const auto dimension = view_dimension(type_name, integer ? "usampler" : "sampler")) {
        if (tokens.size() != 2)
            refuse("sampler '" + name + "' is an array or shares its declaration");
        stage.samplers.push_back(
            {name, *dimension, 0, integer, layout.number("binding").value_or(0)});
        stage.sampler_sites.emplace_back(stage.edits.size(), name);
        replace(stage, begin, end, " uniform " + type_name + " " + name + ";");
        return;
    }
    const auto* type = find_type(type_name);
    const auto structure = std::ranges::find(stage.structures, type_name, &Structure::name);
    if (!type && structure == stage.structures.end())
        refuse("uniform type '" + type_name + "' is not supported");
    if (only_binding)
        refuse("uniform '" + name + "' has a layout qualifier");
    Uniform uniform{type, name};
    if (!type) {
        if (!structure->unsupported.empty())
            refuse(structure->unsupported);
        uniform.structure = type_name;
        if (!std::exchange(structure->used, true))
            replace(stage, structure->begin, structure->end, "");
    }
    tokens = tokens.subspan(2);
    const auto close = std::ranges::find(tokens, std::string_view("]"), &Token::text);
    if (tokens.size() >= 3 && tokens[0].text == "[" && close != tokens.end()) {
        const auto length = static_cast<std::size_t>(close - tokens.begin());
        uniform.count = parse_product(stage, tokens.subspan(1, length - 1));
        if (length == 1 || uniform.count == 0)
            refuse("uniform '" + name + "' has no elements");
        tokens = tokens.subspan(length + 1);
    }
    // More names of the same type. A default or an array among them is refused below.
    while (type && !uniform.count && tokens.size() >= 2 && tokens[0].text == ",") {
        stage.uniforms.push_back(std::exchange(uniform, {type, std::string(tokens[1].text)}));
        tokens = tokens.subspan(2);
    }
    if (!tokens.empty()) {
        if (tokens[0].text != "=" || uniform.count || !type || uniform.name != name)
            refuse("uniform '" + name + "' has an array default or an unclear declaration");
        // A macro may stand for the whole value.
        auto value = tokens.subspan(1);
        std::vector<Token> expanded;
        if (value.size() == 1) {
            if (const auto macro = stage.macros.find(value[0].text); macro != stage.macros.end()) {
                expanded = tokenize(macro->second, 0, macro->second.size());
                value = expanded;
            }
        }
        uniform.initial = parse_initializer(*type, value);
    }
    stage.uniforms.push_back(std::move(uniform));
    replace(stage, begin, end, "");
}

bool interpolation(std::string_view text) {
    return text == "flat" || text == "smooth" || text == "noperspective" || text == "centroid";
}

void parse_varying(Stage& stage,
                   bool input,
                   const Layout& layout,
                   std::span<const Token> tokens,
                   std::size_t begin) {
    if (tokens.empty()) {
        // For example layout(early_fragment_tests) in;
        if (!layout.present)
            refuse("malformed interface declaration");
        return;
    }
    auto& varyings = input ? stage.inputs : stage.outputs;
    if (tokens.size() > 2 && tokens[1].text == "{") {
        const std::string name(tokens[0].text);
        const auto close = std::ranges::find(tokens, std::string_view("}"), &Token::text);
        // A redeclared built-in block, gl_PerVertex, takes no location.
        if (name.starts_with("gl_"))
            return;
        if (layout.present || close == tokens.end())
            refuse("interface block '" + name + "' is not supported");
        Varying block{"", name, begin, {}, 0};
        std::vector<Token> member;
        for (auto token = tokens.begin() + 2; token != close; ++token) {
            if (interpolation(token->text))
                continue;
            block.type += std::string(token->text) + " ";
            if (token->text != ";") {
                member.push_back(*token);
                continue;
            }
            block.slots += location_slots(stage, member);
            member.clear();
        }
        varyings.push_back(std::move(block));
        return;
    }
    const auto slots = location_slots(stage, tokens);
    const std::string name(tokens[1].text);
    const auto location = layout.number("location");
    if (layout.present && !location)
        refuse("interface variable '" + name + "' has a layout without a location");
    std::string type(tokens[0].text);
    if (tokens.size() == 5)
        type += "[" + std::to_string(parse_count(stage, tokens[3].text)) + "]";
    varyings.push_back({std::move(type), name, begin, location, slots});
}

void parse_declaration(Stage& stage, std::size_t begin, std::size_t end, bool conditional) {
    const auto tokens = tokenize(stage.masked, begin, end);
    if (tokens.empty())
        return;
    begin = tokens.front().begin;
    std::span<const Token> rest(tokens);
    const auto layout = parse_layout(rest);
    while (!rest.empty() && interpolation(rest[0].text))
        rest = rest.subspan(1);
    if (rest.empty())
        return;
    if (rest[0].text == "struct") {
        if (!conditional)
            parse_structure(stage, rest, begin, end + 1);
        return;
    }
    if (rest.size() == 5 && rest[0].text == "const" && rest[1].text == "int" &&
        rest[3].text == "=") {
        if (!conditional)
            stage.constants[std::string(rest[2].text)] = rest[4].text;
        return;
    }
    bool read_only = false;
    auto block = rest;
    while (!block.empty() && (block[0].text == "readonly" || block[0].text == "writeonly" ||
                              block[0].text == "coherent" || block[0].text == "restrict")) {
        read_only |= block[0].text == "readonly";
        block = block.subspan(1);
    }
    const bool buffer = !block.empty() && block[0].text == "buffer";
    const auto storage = rest[0].text;
    if (!buffer && storage != "uniform" && storage != "in" && storage != "out")
        return;
    if (conditional)
        refuse("an interface declaration depends on a preprocessor condition");
    if (buffer || (storage == "uniform" && rest.size() > 2 && rest[2].text == "{")) {
        parse_buffer(stage, layout, buffer ? block : rest, buffer && read_only);
        return;
    }
    rest = rest.subspan(1);
    if (storage == "uniform")
        parse_uniform(stage, layout, rest, begin, end + 1);
    else if (stage.kind != Kind::Compute || !rest.empty())
        parse_varying(stage, storage == "in", layout, rest, begin);
}

// A block or structure ends at the semicolon after its brace, a function at the brace.
bool opens_block(std::string_view text, std::size_t begin, std::size_t brace) {
    const auto tokens = tokenize(text, begin, brace);
    std::span<const Token> rest(tokens);
    parse_layout(rest);
    if (std::ranges::find(rest, std::string_view("("), &Token::text) != rest.end())
        return false;
    return std::ranges::any_of(rest, [](const Token& token) {
        return token.text == "uniform" || token.text == "buffer" || token.text == "in" ||
               token.text == "out" || token.text == "struct" || token.text == "=";
    });
}

void rename_main(Stage& stage) {
    stage.edits.push_back({stage.main_name, stage.main_name + 4, stage_main});
}

void note_function(Stage& stage, std::size_t begin, std::size_t brace) {
    const auto tokens = tokenize(stage.masked, begin, brace);
    if (tokens.size() < 3 || tokens[0].text != "void" || tokens[1].text != "main" ||
        tokens[2].text != "(")
        return;
    if (stage.has_main)
        refuse("main is defined more than once");
    stage.has_main = true;
    stage.main_name = tokens[1].begin;
    if (stage.kind == Kind::Vertex)
        rename_main(stage);
}

// Last character of the directive that starts at `begin`, continuations included.
std::size_t directive_end(std::string_view text, std::size_t begin) {
    auto end = begin;
    do
        end = std::min(text.find('\n', end + 1), text.size());
    while (end < text.size() && text[end - 1] == '\\');
    return end;
}

// Drops the branches that the source's own definitions switch off, together with
// the directives. A condition on anything else stays, with all that is in it.
void resolve_conditions(Stage& stage) {
    struct Condition {
        bool known, active;
    };
    std::vector<Condition> open;
    auto& text = stage.masked;
    std::set<std::string, std::less<>> uncertain;
    std::string main_alias; // What a wrapped shader calls its own main function.
    const auto state = [&] {
        struct {
            bool known = true, active = true;
        } all;
        for (const auto& condition : open) {
            all.known &= condition.known;
            all.active &= !condition.known || condition.active;
        }
        return all;
    };
    const auto blank = [&](std::size_t begin, std::size_t end) {
        for (; begin < end; ++begin)
            if (text[begin] != '\n')
                text[begin] = stage.source[begin] = ' ';
    };
    for (std::size_t line = 0; line < text.size();) {
        const auto start = std::min(text.find_first_not_of(" \t\r", line), text.size());
        const bool directive = start < text.size() && text[start] == '#';
        auto end =
            directive ? directive_end(text, start) : std::min(text.find('\n', line), text.size());
        const std::string whole = directive ? text.substr(start + 1, end - start - 1) : "";
        const auto tokens = tokenize(whole, 0, whole.size());
        const auto name = tokens.empty() ? std::string_view{} : tokens[0].text;
        const auto outer = state();
        bool drop = !outer.active;
        if (name == "ifdef" || name == "ifndef") {
            if (tokens.size() != 2)
                refuse("malformed preprocessor condition");
            const auto macro = tokens[1].text;
            const bool known =
                !macro.starts_with("GL_") && !macro.starts_with("__") && !uncertain.contains(macro);
            open.push_back({known, stage.macros.contains(macro) == (name == "ifdef")});
            drop |= known;
        } else if (name == "if") {
            open.push_back({false, true});
        } else if (name == "else" || name == "elif" || name == "endif") {
            if (open.empty())
                refuse("unbalanced braces or preprocessor conditions");
            auto& last = open.back();
            const bool known = last.known;
            if (name == "elif" && known)
                refuse("#elif after a resolved condition is not supported");
            last.active = !last.active || !known;
            if (name == "endif")
                open.pop_back();
            drop = known || !state().active;
        } else if (outer.active && (name == "define" || name == "undef") && tokens.size() > 1) {
            const std::string macro(tokens[1].text);
            if (!outer.known) {
                uncertain.insert(macro);
            } else if (macro == "main" && tokens.size() == (name == "define" ? 3 : 2)) {
                main_alias = name == "define" ? std::string(tokens[2].text) : "";
                drop = true;
            } else if (name == "undef")
                stage.macros.erase(macro);
            else
                // The whole replacement text. A macro with parameters is never expanded.
                stage.macros[macro] =
                    tokens.size() > 2
                        ? whole.substr(tokens[2].begin,
                                       tokens.back().begin + tokens.back().text.size() -
                                           tokens[2].begin)
                        : "";
        } else if (!directive && !main_alias.empty() && !drop) {
            const auto words = text.substr(line, end - line);
            const auto uses = tokenize(words, 0, words.size());
            for (auto use = uses.rbegin(); use != uses.rend(); ++use) {
                if (use->text != "main")
                    continue;
                for (auto* copy : {&text, &stage.source})
                    copy->replace(line + use->begin, use->text.size(), main_alias);
                end += main_alias.size() - use->text.size();
            }
        }
        if (drop)
            blank(line, end);
        line = end + 1;
    }
    if (!open.empty())
        refuse("unbalanced braces or preprocessor conditions");
}

// Vulkan compilers may drop unpackHalf2x16(packHalf2x16(x)) and keep x, though shaders use the
// pair to round. This does the same work in steps that no compiler takes for the inverse.
constexpr std::string_view unpack_half = "lumin_unpack_half";
constexpr std::string_view unpack_half_source = R"(vec2 lumin_unpack_half(uint pair) {
    uvec2 bits = uvec2(pair & 0xFFFFu, pair >> 16);
    uvec2 exponent = (bits >> 10) & 31u, fraction = bits & 1023u;
    uvec2 wide = mix(exponent + 112u, uvec2(255u), equal(exponent, uvec2(31u)));
    vec2 size = mix(uintBitsToFloat((wide << 23) | (fraction << 13)),
                    vec2(fraction) / 16777216.0,
                    equal(exponent, uvec2(0u)));
    return mix(size, -size, notEqual(bits & 0x8000u, uvec2(0u)));
}
)";

// Diligent never switches on the Vulkan feature behind gl_ClipDistance. So the vertex stage
// hands the distance on, and link_clipping() makes the fragment stage drop what is behind it.
void carry_clip_distance(Stage& stage) {
    const auto tokens = tokenize(stage.masked, 0, stage.masked.size());
    for (std::size_t i = 1; i < tokens.size(); ++i) {
        if (tokens[i].text != "gl_ClipDistance")
            continue;
        if (stage.kind != Kind::Vertex || i + 4 >= tokens.size() || tokens[i + 1].text != "[" ||
            tokens[i + 3].text != "]")
            refuse("this use of gl_ClipDistance is not supported");
        const auto number = tokens[i + 2].text;
        if (tokens[i - 1].text == "float" && number == "1" && tokens[i + 4].text == ";")
            stage.edits.push_back({tokens[i - 1].begin, tokens[i + 4].begin + 1, ""});
        else if (number == "0")
            stage.edits.push_back({tokens[i].begin, tokens[i + 3].begin + 1, clip_distance});
        else
            refuse("only one clip distance is supported");
        stage.clips = true;
    }
}

// A shader that lists the built-in outputs it uses hides the others, so emit() could not set this.
void keep_point_size(Stage& stage) {
    const auto tokens = tokenize(stage.masked, 0, stage.masked.size());
    const auto block = std::ranges::find(tokens, std::string_view("gl_PerVertex"), &Token::text);
    if (block == tokens.end() || block + 1 == tokens.end() || block[1].text != "{")
        return;
    const auto end = std::find_if(block, tokens.end(), [](auto& t) { return t.text == "}"; });
    if (std::none_of(block, end, [](auto& t) { return t.text == "gl_PointSize"; }))
        stage.edits.push_back({block[1].begin + 1, block[1].begin + 1, " float gl_PointSize;"});
}

Stage scan(Kind kind, std::string_view source) {
    Stage stage;
    stage.kind = kind;
    stage.source = source;
    stage.masked = mask_comments(source);
    resolve_conditions(stage);
    const std::string_view text = stage.masked;
    if (kind == Kind::Vertex)
        keep_point_size(stage);
    for (const auto& token : tokenize(text, 0, text.size())) {
        const auto rename = [&](std::string_view name) {
            stage.edits.push_back(
                {token.begin, token.begin + token.text.size(), std::string(name)});
        };
        if (token.text == "gl_InstanceID") {
            stage.counts_instances = true;
            rename("gl_InstanceIndex");
        } else if (token.text == "gl_VertexID") {
            rename("gl_VertexIndex");
        } else if (token.text == "unpackHalf2x16") {
            stage.unpacks_half = true;
            rename(unpack_half);
        }
    }
    carry_clip_distance(stage);
    std::size_t begin = 0;
    int depth = 0, conditions = 0;
    bool line_start = true, block = false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '\n') {
            line_start = true;
            continue;
        }
        if (line_start && c == '#') {
            const auto end = directive_end(text, i);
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
            if (depth++ == 0) {
                block = opens_block(text, begin, i);
                if (!block)
                    note_function(stage, begin, i);
            }
        } else if (c == '}') {
            if (--depth == 0 && !block)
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

// What each stage's block has to declare, in offset order.
struct Member {
    std::string name, type;
    std::uint32_t offset, count;
};
using Members = std::vector<Member>;

std::uint32_t reserve(VulkanProgram& program, std::uint32_t alignment, std::uint32_t size) {
    const auto offset = round_up(static_cast<std::uint32_t>(program.defaults.size()), alignment);
    program.defaults.resize(offset + size);
    return offset;
}

void merge_structure(VulkanProgram& program,
                     Members& members,
                     const Stage& stage,
                     const Uniform& uniform) {
    if (has(members, uniform.name, &Member::name))
        refuse("structure uniform '" + uniform.name + "' is declared in both stages");
    const auto& structure =
        *std::ranges::find(stage.structures, uniform.structure, &Structure::name);
    // std140 rounds a structure's start and size up to 16 bytes.
    std::uint32_t size = 0;
    std::vector<std::uint32_t> offsets;
    for (const auto& [type, name] : structure.members) {
        offsets.push_back(round_up(size, type->alignment));
        size = offsets.back() + type->size;
    }
    const auto stride = round_up(size, 16);
    const auto start = reserve(program, 16, stride * std::max(uniform.count, 1u));
    for (std::uint32_t i = 0; i < std::max(uniform.count, 1u); ++i) {
        const auto prefix =
            uniform.name + (uniform.count ? "[" + std::to_string(i) + "]." : std::string("."));
        for (std::size_t m = 0; m < offsets.size(); ++m)
            program.uniforms.push_back({prefix + structure.members[m].second,
                                        structure.members[m].first->type,
                                        start + i * stride + offsets[m]});
    }
    members.push_back({uniform.name, uniform.structure, start, uniform.count});
}

void merge_uniforms(VulkanProgram& program, Members& members, const Stage& stage) {
    for (const auto& uniform : stage.uniforms) {
        if (!uniform.type) {
            merge_structure(program, members, stage, uniform);
            continue;
        }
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
        const auto stride = uniform.count ? round_up(uniform.type->size, 16) : 0;
        const auto offset = reserve(
            program, alignment, uniform.count ? stride * uniform.count : uniform.type->size);
        std::ranges::copy(uniform.initial, program.defaults.begin() + offset);
        program.uniforms.push_back(
            {uniform.name, uniform.type->type, offset, uniform.count, stride});
        members.push_back({uniform.name, std::string(uniform.type->name), offset, uniform.count});
    }
}

void merge_samplers(VulkanProgram& program, const Stage& stage) {
    for (const auto& sampler : stage.samplers) {
        if (const auto* known = program.sampler(sampler.name)) {
            if (known->dimension != sampler.dimension || known->integer != sampler.integer)
                refuse("sampler '" + sampler.name + "' differs between declarations");
            continue;
        }
        program.samplers.push_back(sampler);
        program.samplers.back().binding =
            VulkanProgram::block_binding + static_cast<std::uint32_t>(program.samplers.size());
    }
}

// Runs after every sampler of the program has its number.
void merge_storage(VulkanProgram& program, const Stage& stage) {
    const auto next = [&] {
        return VulkanProgram::block_binding + 1 +
               static_cast<std::uint32_t>(program.samplers.size() + program.buffers.size() +
                                          program.images.size());
    };
    for (const auto& buffer : stage.buffers) {
        const auto known = std::ranges::find(program.buffers, buffer.name, &BufferField::name);
        if (known == program.buffers.end())
            program.buffers.push_back(
                {buffer.name, buffer.gl_binding, next(), buffer.uniform, buffer.read_only});
        else if (known->gl_binding != buffer.gl_binding || known->uniform != buffer.uniform ||
                 known->read_only != buffer.read_only)
            refuse("block '" + buffer.name + "' differs between declarations");
    }
    for (const auto& image : stage.images) {
        if (has(program.images, image.name, &ImageField::name))
            refuse("image '" + image.name + "' is declared in both stages");
        program.images.push_back({image.name, image.dimension, image.gl_binding, next()});
    }
}

void assign_locations(std::vector<Varying>& varyings) {
    std::set<std::uint32_t> used;
    const auto claim = [&](const Varying& varying) {
        for (std::uint32_t i = 0; i < varying.slots; ++i)
            if (!used.insert(*varying.location + i).second)
                refuse("two interface variables share a location");
    };
    const auto free = [&](std::uint32_t first, std::uint32_t slots) {
        for (std::uint32_t i = 0; i < slots; ++i)
            if (used.contains(first + i))
                return false;
        return true;
    };
    for (const auto& varying : varyings)
        if (varying.location)
            claim(varying);
    for (auto& varying : varyings) {
        if (varying.location)
            continue;
        std::uint32_t location = 0;
        while (!free(location, varying.slots))
            ++location;
        varying.location = location;
        claim(varying);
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
    // OpenGL numbers unlabelled outputs at link time. Only a lone one is certain to get zero,
    // and only if no other output has taken it.
    for (const auto& output : fragment.outputs)
        if (!output.location) {
            if (std::ranges::count(
                    fragment.outputs,
                    false,
                    [](const Varying& other) { return other.location.has_value(); }) != 1 ||
                std::ranges::find(fragment.outputs, std::optional(0u), &Varying::location) !=
                    fragment.outputs.end())
                refuse("fragment output '" + output.name + "' has no location");
            number(fragment, output, 0);
        }
}

// The distance is linear over a triangle, so both ways cut along the same line. The test
// comes last because a discarded pixel must not disturb the derivatives of its neighbors.
void link_clipping(VulkanProgram& program, Stage& vertex, Stage& fragment) {
    if (!vertex.clips)
        return;
    std::uint32_t location = 0;
    for (const auto& output : vertex.outputs)
        location = std::max(location, location_of(output) + output.slots);
    const auto declare = [&](std::string& text, const Stage& stage, const char* storage) {
        text.insert(stage.header_end,
                    "layout(location = " + std::to_string(location) + ") " + storage + " float " +
                        clip_distance + ";\n");
    };
    declare(program.vertex, vertex, "out");
    declare(program.fragment, fragment, "in");
    program.fragment += "\nvoid main() {\n    " + std::string(stage_main) + "();\n    if (" +
                        clip_distance + " < 0.0)\n        discard;\n}\n";
}

std::string declare_block(const Members& members, const Stage& stage) {
    if (stage.uniforms.empty())
        return {};
    std::string text;
    for (const auto& structure : stage.structures)
        if (structure.used)
            text += stage.masked.substr(structure.begin, structure.end - structure.begin) + "\n";
    text += "layout(std140, binding = " + std::to_string(VulkanProgram::block_binding) +
            ") uniform " + VulkanProgram::block_name + " {";
    // Member offsets must increase, so follow the shared order.
    for (const auto& field : members) {
        if (!has(stage.uniforms, field.name, &Uniform::name))
            continue;
        text += " layout(offset = " + std::to_string(field.offset) + ") " + field.type + " " +
                field.name;
        if (field.count)
            text += "[" + std::to_string(field.count) + "]";
        text += ";";
    }
    return text + " };\n";
}

std::string emit(const VulkanProgram& program, const Members& members, Stage& stage) {
    const auto number = [&](const Resource& site, const auto& fields) {
        const auto field =
            std::ranges::find(fields, site.name, [](const auto& f) { return f.name; });
        stage.edits[site.edit].text.insert(site.insert, std::to_string(field->binding));
    };
    for (const auto& buffer : stage.buffers)
        number(buffer, program.buffers);
    for (const auto& image : stage.images)
        number(image, program.images);
    const auto declarations = declare_block(members, stage);
    for (const auto& [edit, name] : stage.sampler_sites)
        stage.edits[edit].text.insert(
            0, "layout(binding = " + std::to_string(program.sampler(name)->binding) + ")");
    std::string text = std::move(stage.source);
    std::ranges::sort(stage.edits, std::greater{}, &Edit::begin);
    for (const auto& edit : stage.edits)
        text.replace(edit.begin, edit.end - edit.begin, edit.text);
    text.insert(stage.header_end, declarations);
    if (stage.unpacks_half)
        text.insert(stage.header_end, unpack_half_source);
    // Vulkan takes the size of a point from here and has no default. The client never lets
    // OpenGL read it, so there a point is one pixel whatever the shader writes.
    if (stage.kind == Kind::Vertex)
        text += "\nvoid main() {\n    " + std::string(stage_main) +
                "();\n    gl_Position.y = -gl_Position.y;\n    gl_PointSize = 1.0;\n}\n";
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

std::optional<UniformField> VulkanProgram::locate(std::string_view name) const {
    if (const auto* exact = uniform(name))
        return *exact;
    const auto open = name.rfind('[');
    if (open == std::string_view::npos || !name.ends_with(']'))
        return std::nullopt;
    const auto* array = uniform(name.substr(0, open));
    std::uint32_t index = 0;
    const auto* last = name.data() + name.size() - 1;
    const auto [end, code] = std::from_chars(name.data() + open + 1, last, index);
    if (!array || code != std::errc{} || end != last || index >= array->count)
        return std::nullopt;
    auto element = *array;
    element.offset += index * element.stride;
    element.count -= index;
    return element;
}

std::optional<VulkanProgram>
to_vulkan(std::string_view vertex, std::string_view fragment, std::string& error) {
    const char* label = "vertex: ";
    try {
        auto first = scan(Kind::Vertex, vertex);
        label = "fragment: ";
        auto second = scan(Kind::Fragment, fragment);
        label = "program: ";
        VulkanProgram program;
        Members members;
        for (const auto* stage : {&first, &second}) {
            merge_uniforms(program, members, *stage);
            merge_samplers(program, *stage);
        }
        for (const auto* stage : {&first, &second})
            merge_storage(program, *stage);
        program.counts_instances = first.counts_instances;
        program.defaults.resize((program.defaults.size() + 15) / 16 * 16);
        link_varyings(first, second);
        for (const auto& input : first.inputs)
            program.inputs.push_back({input.name, input.type, location_of(input), input.slots});
        if (first.clips)
            rename_main(second);
        program.vertex = emit(program, members, first);
        program.fragment = emit(program, members, second);
        link_clipping(program, first, second);
        error.clear();
        return program;
    } catch (const Refused& refused) {
        error = label + std::string(refused.what());
        return std::nullopt;
    }
}

std::optional<VulkanProgram> to_vulkan_compute(std::string_view source, std::string& error) {
    try {
        auto stage = scan(Kind::Compute, source);
        VulkanProgram program;
        Members members;
        merge_uniforms(program, members, stage);
        merge_samplers(program, stage);
        merge_storage(program, stage);
        program.defaults.resize((program.defaults.size() + 15) / 16 * 16);
        program.compute = emit(program, members, stage);
        error.clear();
        return program;
    } catch (const Refused& refused) {
        error = "compute: " + std::string(refused.what());
        return std::nullopt;
    }
}
} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
