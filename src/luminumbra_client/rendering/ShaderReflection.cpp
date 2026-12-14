#include "ShaderReflection.h"

#include <cstdio>

namespace Luminumbra::Rendering {

namespace {

const ReflectedSampler* find_sampler_impl(const std::vector<ReflectedSampler>& v,
                                          std::string_view name) {
    for (const auto& s : v) {
        if (s.name == name)
            return &s;
    }
    return nullptr;
}
const ReflectedBlock* find_block_impl(const std::vector<ReflectedBlock>& v, std::string_view name) {
    for (const auto& b : v) {
        if (b.name == name)
            return &b;
    }
    return nullptr;
}

} // namespace

const ReflectedSampler* ReflectedLayout::find_sampler(std::string_view name) const {
    return find_sampler_impl(samplers, name);
}
const ReflectedBlock* ReflectedLayout::find_uniform_block(std::string_view name) const {
    return find_block_impl(uniform_blocks, name);
}
const ReflectedBlock* ReflectedLayout::find_storage_block(std::string_view name) const {
    return find_block_impl(storage_blocks, name);
}

std::string GlTypeName(GLenum type) {
    switch (type) {
        case GL_SAMPLER_2D:
            return "sampler2D";
        case GL_SAMPLER_3D:
            return "sampler3D";
        case GL_SAMPLER_CUBE:
            return "samplerCube";
        case GL_SAMPLER_2D_ARRAY:
            return "sampler2DArray";
        case GL_SAMPLER_2D_SHADOW:
            return "sampler2DShadow";
        case GL_SAMPLER_2D_ARRAY_SHADOW:
            return "sampler2DArrayShadow";
        case GL_SAMPLER_CUBE_MAP_ARRAY:
            return "samplerCubeArray";
        case GL_SAMPLER_1D:
            return "sampler1D";
        case GL_INT_SAMPLER_2D:
            return "isampler2D";
        case GL_UNSIGNED_INT_SAMPLER_2D:
            return "usampler2D";
        case GL_INT_SAMPLER_2D_ARRAY:
            return "isampler2DArray";
        case GL_UNSIGNED_INT_SAMPLER_2D_ARRAY:
            return "usampler2DArray";
        case GL_IMAGE_2D:
            return "image2D";
        case GL_IMAGE_2D_ARRAY:
            return "image2DArray";
        case GL_FLOAT:
            return "float";
        case GL_FLOAT_VEC2:
            return "vec2";
        case GL_FLOAT_VEC3:
            return "vec3";
        case GL_FLOAT_VEC4:
            return "vec4";
        case GL_INT:
            return "int";
        case GL_FLOAT_MAT4:
            return "mat4";
        default: {
            char buf[24];
            std::snprintf(buf, sizeof(buf), "0x%04X", static_cast<unsigned>(type));
            return std::string(buf);
        }
    }
}

ValidationResult ValidateReflectedLayout(const ReflectedLayout& reflected,
                                         const ExpectedLayout& expected) {
    ValidationResult res;
    std::string errs;
    std::string warns;

    for (const auto& es : expected.samplers) {
        const ReflectedSampler* rs = reflected.find_sampler(es.name);
        if (!rs) {
            // The linker strips declared-but-unused uniforms -> not a hard fail.
            warns += "  sampler '" + es.name + "' (" + GlTypeName(es.type) +
                     ") not active in the linked program (stripped-unused?)\n";
            continue;
        }
        if (es.type != 0 && rs->type != es.type) {
            errs += "  sampler '" + es.name + "' TYPE mismatch: shader declares " +
                    GlTypeName(rs->type) + ", pass adopts it as " + GlTypeName(es.type) + "\n";
        }
        if (es.unit >= 0 && rs->unit != es.unit) {
            errs += "  sampler '" + es.name +
                    "' UNIT mismatch: shader layout(binding)=" + std::to_string(rs->unit) +
                    ", pass binds unit " + std::to_string(es.unit) + "\n";
        }
    }

    auto check_block = [&](const std::vector<ExpectedBlock>& exp,
                           const std::vector<ReflectedBlock>& refl,
                           const char* kind) {
        for (const auto& eb : exp) {
            const ReflectedBlock* rb = find_block_impl(refl, eb.name);
            if (!rb) {
                warns += std::string("  ") + kind + " '" + eb.name +
                         "' not active in the linked program\n";
                continue;
            }
            if (eb.binding >= 0 && rb->binding != eb.binding) {
                errs += std::string("  ") + kind + " '" + eb.name +
                        "' BINDING mismatch: shader binding=" + std::to_string(rb->binding) +
                        ", pass expects " + std::to_string(eb.binding) + "\n";
            }
        }
    };
    check_block(expected.uniform_blocks, reflected.uniform_blocks, "UBO");
    check_block(expected.storage_blocks, reflected.storage_blocks, "SSBO");

    res.ok = errs.empty();
    res.had_warning = !warns.empty();
    if (!errs.empty()) {
        res.diagnostic =
            "reflected-layout MISMATCH for pass '" + expected.pass_name + "':\n" + errs;
        if (!warns.empty())
            res.diagnostic += warns;
    } else if (!warns.empty()) {
        res.diagnostic =
            "reflected-layout warnings for pass '" + expected.pass_name + "':\n" + warns;
    }
    return res;
}

} // namespace Luminumbra::Rendering
