#include "ShaderReflection.h"
#include <cstdint>

#include <algorithm>
#include <array>
#include <utility>

namespace Luminumbra::Rendering {
namespace {
SamplerType sampler_type(GLenum type) {
    switch (type) {
        case GL_SAMPLER_1D:
            return SamplerType::Sampler1D;
        case GL_SAMPLER_2D:
            return SamplerType::Sampler2D;
        case GL_SAMPLER_3D:
            return SamplerType::Sampler3D;
        case GL_SAMPLER_CUBE:
            return SamplerType::SamplerCube;
        case GL_SAMPLER_1D_SHADOW:
            return SamplerType::Sampler1DShadow;
        case GL_SAMPLER_2D_SHADOW:
            return SamplerType::Sampler2DShadow;
        case GL_SAMPLER_1D_ARRAY:
            return SamplerType::Sampler1DArray;
        case GL_SAMPLER_2D_ARRAY:
            return SamplerType::Sampler2DArray;
        case GL_SAMPLER_1D_ARRAY_SHADOW:
            return SamplerType::Sampler1DArrayShadow;
        case GL_SAMPLER_2D_ARRAY_SHADOW:
            return SamplerType::Sampler2DArrayShadow;
        case GL_SAMPLER_2D_MULTISAMPLE:
            return SamplerType::Sampler2DMultisample;
        case GL_SAMPLER_2D_MULTISAMPLE_ARRAY:
            return SamplerType::Sampler2DMultisampleArray;
        case GL_SAMPLER_CUBE_SHADOW:
            return SamplerType::SamplerCubeShadow;
        case GL_SAMPLER_BUFFER:
            return SamplerType::SamplerBuffer;
        case GL_SAMPLER_2D_RECT:
            return SamplerType::Sampler2DRect;
        case GL_SAMPLER_2D_RECT_SHADOW:
            return SamplerType::Sampler2DRectShadow;
        case GL_SAMPLER_CUBE_MAP_ARRAY:
            return SamplerType::SamplerCubeArray;
        case GL_SAMPLER_CUBE_MAP_ARRAY_SHADOW:
            return SamplerType::SamplerCubeArrayShadow;
        case GL_INT_SAMPLER_1D:
            return SamplerType::ISampler1D;
        case GL_INT_SAMPLER_2D:
            return SamplerType::ISampler2D;
        case GL_INT_SAMPLER_3D:
            return SamplerType::ISampler3D;
        case GL_INT_SAMPLER_CUBE:
            return SamplerType::ISamplerCube;
        case GL_INT_SAMPLER_1D_ARRAY:
            return SamplerType::ISampler1DArray;
        case GL_INT_SAMPLER_2D_ARRAY:
            return SamplerType::ISampler2DArray;
        case GL_INT_SAMPLER_2D_MULTISAMPLE:
            return SamplerType::ISampler2DMultisample;
        case GL_INT_SAMPLER_2D_MULTISAMPLE_ARRAY:
            return SamplerType::ISampler2DMultisampleArray;
        case GL_INT_SAMPLER_BUFFER:
            return SamplerType::ISamplerBuffer;
        case GL_INT_SAMPLER_2D_RECT:
            return SamplerType::ISampler2DRect;
        case GL_INT_SAMPLER_CUBE_MAP_ARRAY:
            return SamplerType::ISamplerCubeArray;
        case GL_UNSIGNED_INT_SAMPLER_1D:
            return SamplerType::USampler1D;
        case GL_UNSIGNED_INT_SAMPLER_2D:
            return SamplerType::USampler2D;
        case GL_UNSIGNED_INT_SAMPLER_3D:
            return SamplerType::USampler3D;
        case GL_UNSIGNED_INT_SAMPLER_CUBE:
            return SamplerType::USamplerCube;
        case GL_UNSIGNED_INT_SAMPLER_1D_ARRAY:
            return SamplerType::USampler1DArray;
        case GL_UNSIGNED_INT_SAMPLER_2D_ARRAY:
            return SamplerType::USampler2DArray;
        case GL_UNSIGNED_INT_SAMPLER_2D_MULTISAMPLE:
            return SamplerType::USampler2DMultisample;
        case GL_UNSIGNED_INT_SAMPLER_2D_MULTISAMPLE_ARRAY:
            return SamplerType::USampler2DMultisampleArray;
        case GL_UNSIGNED_INT_SAMPLER_BUFFER:
            return SamplerType::USamplerBuffer;
        case GL_UNSIGNED_INT_SAMPLER_2D_RECT:
            return SamplerType::USampler2DRect;
        case GL_UNSIGNED_INT_SAMPLER_CUBE_MAP_ARRAY:
            return SamplerType::USamplerCubeArray;
        default:
            return SamplerType::Unknown;
    }
}

template<size_t N>
std::array<GLint, N> query(GLuint program,
                           GLenum interface_type,
                           GLuint index,
                           const std::array<GLenum, N>& properties) {
    std::array<GLint, N> values{};
    glGetProgramResourceiv(program,
                           interface_type,
                           index,
                           static_cast<GLsizei>(N),
                           properties.data(),
                           static_cast<GLsizei>(N),
                           nullptr,
                           values.data());
    return values;
}

GLuint resource_count(GLuint program, GLenum interface_type) {
    GLint count = 0;
    glGetProgramInterfaceiv(program, interface_type, GL_ACTIVE_RESOURCES, &count);
    return static_cast<GLuint>(count);
}

std::string resource_name(GLuint program, GLenum interface_type, GLuint index, GLint length) {
    if (length <= 0)
        return {};
    std::string name(static_cast<size_t>(length), '\0');
    GLsizei written = 0;
    glGetProgramResourceName(program, interface_type, index, length, &written, name.data());
    name.resize(static_cast<size_t>(written));
    return name;
}

std::string base_name(std::string name) {
    if (name.ends_with("[0]"))
        name.resize(name.size() - 3);
    return name;
}

std::set<std::string> visibility(GLuint program, GLenum interface_type, GLuint index) {
    constexpr auto props = std::to_array<GLenum>({GL_REFERENCED_BY_VERTEX_SHADER,
                                                  GL_REFERENCED_BY_GEOMETRY_SHADER,
                                                  GL_REFERENCED_BY_FRAGMENT_SHADER,
                                                  GL_REFERENCED_BY_COMPUTE_SHADER});
    constexpr auto stages = std::to_array({"vert", "geom", "frag", "comp"});
    const auto flags = query(program, interface_type, index, props);
    std::set<std::string> result;
    for (size_t i = 0; i < flags.size(); ++i)
        if (flags[i])
            result.insert(stages[i]);
    return result;
}

std::string value_type(GLint type) {
    switch (type) {
        case GL_FLOAT:
            return "float";
        case GL_FLOAT_VEC2:
            return "vec2";
        case GL_FLOAT_VEC3:
            return "vec3";
        case GL_FLOAT_VEC4:
            return "vec4";
        case GL_FLOAT_MAT2:
            return "mat2";
        case GL_FLOAT_MAT2x3:
            return "mat2x3";
        case GL_FLOAT_MAT2x4:
            return "mat2x4";
        case GL_FLOAT_MAT3x2:
            return "mat3x2";
        case GL_FLOAT_MAT3:
            return "mat3";
        case GL_FLOAT_MAT3x4:
            return "mat3x4";
        case GL_FLOAT_MAT4x2:
            return "mat4x2";
        case GL_FLOAT_MAT4x3:
            return "mat4x3";
        case GL_FLOAT_MAT4:
            return "mat4";
        case GL_INT:
            return "int";
        case GL_INT_VEC2:
            return "ivec2";
        case GL_INT_VEC3:
            return "ivec3";
        case GL_INT_VEC4:
            return "ivec4";
        case GL_UNSIGNED_INT:
            return "uint";
        case GL_UNSIGNED_INT_VEC2:
            return "uvec2";
        case GL_UNSIGNED_INT_VEC3:
            return "uvec3";
        case GL_UNSIGNED_INT_VEC4:
            return "uvec4";
        case GL_BOOL:
            return "bool";
        case GL_BOOL_VEC2:
            return "bvec2";
        case GL_BOOL_VEC3:
            return "bvec3";
        case GL_BOOL_VEC4:
            return "bvec4";
        case GL_DOUBLE:
            return "double";
        case GL_DOUBLE_VEC2:
            return "dvec2";
        case GL_DOUBLE_VEC3:
            return "dvec3";
        case GL_DOUBLE_VEC4:
            return "dvec4";
        case GL_DOUBLE_MAT2:
            return "dmat2";
        case GL_DOUBLE_MAT2x3:
            return "dmat2x3";
        case GL_DOUBLE_MAT2x4:
            return "dmat2x4";
        case GL_DOUBLE_MAT3x2:
            return "dmat3x2";
        case GL_DOUBLE_MAT3:
            return "dmat3";
        case GL_DOUBLE_MAT3x4:
            return "dmat3x4";
        case GL_DOUBLE_MAT4x2:
            return "dmat4x2";
        case GL_DOUBLE_MAT4x3:
            return "dmat4x3";
        case GL_DOUBLE_MAT4:
            return "dmat4";
#ifdef GL_INT64_ARB
        case GL_INT64_ARB:
            return "int64_t";
        case GL_UNSIGNED_INT64_ARB:
            return "uint64_t";
#endif
        default:
            return "unknown";
    }
}

void describe_uniform(ShaderResource& resource, GLenum type, SamplerType sampler) {
    if (sampler != SamplerType::Unknown) {
        resource.kind = "sampled_image";
        const auto spelling = SamplerName(sampler);
        resource.scalar = spelling.starts_with('u')   ? "uint"
                          : spelling.starts_with('i') ? "int"
                                                      : "float";
        resource.dimension = spelling.substr(spelling.find("sampler") + 7);
        resource.comparison = resource.dimension.ends_with("Shadow");
        if (resource.comparison)
            resource.dimension.resize(resource.dimension.size() - 6);
        return;
    }
    // GL image types are three consecutive ranges in the same dimension order.
    constexpr auto dimensions = std::to_array({"1D",
                                               "2D",
                                               "3D",
                                               "2DRect",
                                               "Cube",
                                               "Buffer",
                                               "1DArray",
                                               "2DArray",
                                               "CubeArray",
                                               "2DMS",
                                               "2DMSArray"});
    static_assert(GL_IMAGE_2D_MULTISAMPLE_ARRAY - GL_IMAGE_1D + 1 == dimensions.size());
    if (type >= GL_IMAGE_1D && type <= GL_UNSIGNED_INT_IMAGE_2D_MULTISAMPLE_ARRAY) {
        resource.kind = "storage_image";
        resource.scalar = type >= GL_UNSIGNED_INT_IMAGE_1D ? "uint"
                          : type >= GL_INT_IMAGE_1D        ? "int"
                                                           : "float";
        resource.dimension = dimensions[(type - GL_IMAGE_1D) % dimensions.size()];
    } else {
        // A loose value must show up as an extra declaration on a migrated program.
        resource.kind = "loose_uniform";
    }
}

void reflect_uniforms(GLuint program, ReflectedLayout& layout, ShaderLayoutV1& abi) {
    constexpr auto props = std::to_array<GLenum>(
        {GL_TYPE, GL_LOCATION, GL_NAME_LENGTH, GL_ARRAY_SIZE, GL_BLOCK_INDEX});
    const auto count = resource_count(program, GL_UNIFORM);
    for (GLuint index = 0; index < count; ++index) {
        const auto [type, location, length, extent, block] =
            query(program, GL_UNIFORM, index, props);
        if (block >= 0)
            continue;
        const auto sampler = sampler_type(static_cast<GLenum>(type));
        auto name = resource_name(program, GL_UNIFORM, index, length);
        if (name.empty() || name.starts_with("gl_"))
            continue;
        ShaderResource resource;
        resource.name = base_name(name);
        resource.count = extent;
        resource.stages = visibility(program, GL_UNIFORM, index);
        describe_uniform(resource, static_cast<GLenum>(type), sampler);
        if (resource.kind != "loose_uniform" && location >= 0)
            glGetUniformiv(program, location, &resource.gl_slot);
        if (sampler != SamplerType::Unknown)
            layout.samplers.push_back(
                {name.substr(0, name.find('[')), sampler, location < 0 ? 0 : resource.gl_slot});
        if (resource.kind != "loose_uniform" && location >= 0) {
            for (int i = 1; i < extent; ++i) {
                GLint unit = -1;
                glGetUniformiv(program, location + i, &unit);
                if (unit != resource.gl_slot + i) {
                    resource.gl_slot = -1; // Noncontiguous arrays cannot satisfy a v1 remap.
                    break;
                }
            }
        }
        abi.resources.push_back(std::move(resource));
    }
}

ShaderMember reflect_member(GLuint program, GLenum interface_type, GLuint index) {
    constexpr auto props = std::to_array<GLenum>({GL_NAME_LENGTH,
                                                  GL_TYPE,
                                                  GL_OFFSET,
                                                  GL_ARRAY_SIZE,
                                                  GL_ARRAY_STRIDE,
                                                  GL_MATRIX_STRIDE,
                                                  GL_IS_ROW_MAJOR});
    const auto [length, type, offset, extent, stride, matrix, row] =
        query(program, interface_type, index, props);
    auto name = base_name(resource_name(program, interface_type, index, length));
    const auto separator = name.find('.');
    if (separator != std::string::npos)
        name.erase(0, separator + 1);
    return {name,
            value_type(type),
            offset,
            extent,
            stride,
            matrix,
            matrix == 0 ? "none"
            : row       ? "row"
                        : "column"};
}

void reflect_blocks(GLuint program,
                    GLenum interface_type,
                    ReflectedLayout& layout,
                    ShaderLayoutV1& abi) {
    constexpr auto props = std::to_array<GLenum>(
        {GL_NAME_LENGTH, GL_BUFFER_BINDING, GL_BUFFER_DATA_SIZE, GL_NUM_ACTIVE_VARIABLES});
    const bool uniform = interface_type == GL_UNIFORM_BLOCK;
    auto& legacy = uniform ? layout.uniform_blocks : layout.storage_blocks;
    const auto first = abi.resources.size();
    const auto count = resource_count(program, interface_type);
    for (GLuint index = 0; index < count; ++index) {
        const auto [length, binding, size, active] = query(program, interface_type, index, props);
        const auto name = resource_name(program, interface_type, index, length);
        legacy.push_back({name, binding});
        ShaderResource block;
        block.name = base_name(name);
        block.kind = uniform ? "uniform_block" : "storage_block";
        block.stages = visibility(program, interface_type, index);
        block.gl_slot = binding;
        block.block_size = size;
        if (active > 0) {
            std::vector<GLint> variables(static_cast<size_t>(active));
            constexpr GLenum property = GL_ACTIVE_VARIABLES;
            glGetProgramResourceiv(
                program, interface_type, index, 1, &property, active, nullptr, variables.data());
            for (GLint variable : variables) {
                auto member = reflect_member(program,
                                             uniform ? GL_UNIFORM : GL_BUFFER_VARIABLE,
                                             static_cast<GLuint>(variable));
                // GL reports a minimum allocation for a runtime tail, Cross reports the fixed
                // prefix.
                if (!uniform && member.count == 0)
                    block.block_size = member.offset;
                block.members.push_back(std::move(member));
            }
        }
        abi.resources.push_back(std::move(block));
    }

    // GL lists one block per array element in arbitrary order. Keep the legacy
    // names and check the full consecutive remap before folding into a v1 row.
    for (size_t i = first; i < abi.resources.size(); ++i) {
        auto& element = abi.resources[i];
        const auto bracket = element.name.find('[');
        if (bracket == std::string::npos)
            continue;
        const auto base = element.name.substr(0, bracket);
        const auto head = std::ranges::find(abi.resources, base, &ShaderResource::name);
        if (head == abi.resources.end() || head->kind != element.kind)
            continue; // An orphan element remains an extra active declaration.
        ++head->count;
        const auto offset = element.gl_slot - head->gl_slot;
        if (offset <= 0 || element.name != base + "[" + std::to_string(offset) + "]")
            head->gl_slot = -1;
        head->stages.insert(element.stages.begin(), element.stages.end());
        element.name.clear();
    }
    std::erase_if(abi.resources, [](const auto& block) { return block.name.empty(); });
}

void reflect_io(GLuint program,
                GLenum interface_type,
                ReflectedLayout& layout,
                ShaderLayoutV1& abi) {
    constexpr auto props =
        std::to_array<GLenum>({GL_LOCATION, GL_NAME_LENGTH, GL_TYPE, GL_ARRAY_SIZE});
    const bool input = interface_type == GL_PROGRAM_INPUT;
    const auto count = resource_count(program, interface_type);
    for (GLuint index = 0; index < count; ++index) {
        const auto [location, length, type, extent] = query(program, interface_type, index, props);
        auto name = resource_name(program, interface_type, index, length);
        if (!input)
            layout.outputs.push_back({name, location});
        if (!name.starts_with("gl_"))
            abi.io.push_back({base_name(std::move(name)),
                              input ? "vert" : "frag",
                              input ? "in" : "out",
                              location,
                              value_type(type),
                              extent});
    }
}
} // namespace

bool operator==(SamplerType type, std::uint32_t legacy_type) {
    return type != SamplerType::Unknown && type == sampler_type(legacy_type);
}

namespace Rhi::Gl {
ReflectedLayout ReflectProgramLayout(GLuint program) {
    ReflectedLayout layout;
    if (program == 0)
        return layout;

    layout.linked_gl = true;
    auto& abi = layout.abi.emplace();
    reflect_uniforms(program, layout, abi);
    reflect_blocks(program, GL_UNIFORM_BLOCK, layout, abi);
    reflect_blocks(program, GL_SHADER_STORAGE_BLOCK, layout, abi);
    reflect_io(program, GL_PROGRAM_INPUT, layout, abi);
    reflect_io(program, GL_PROGRAM_OUTPUT, layout, abi);
    return layout;
}

} // namespace Rhi::Gl
} // namespace Luminumbra::Rendering
