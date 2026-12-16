#include "ShaderReflection.h"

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

namespace {
std::string SamplerName(SamplerType type) {
    switch (type) {
        case SamplerType::Sampler1D:
            return "sampler1D";
        case SamplerType::Sampler2D:
            return "sampler2D";
        case SamplerType::Sampler3D:
            return "sampler3D";
        case SamplerType::SamplerCube:
            return "samplerCube";
        case SamplerType::Sampler1DShadow:
            return "sampler1DShadow";
        case SamplerType::Sampler2DShadow:
            return "sampler2DShadow";
        case SamplerType::Sampler1DArray:
            return "sampler1DArray";
        case SamplerType::Sampler2DArray:
            return "sampler2DArray";
        case SamplerType::Sampler1DArrayShadow:
            return "sampler1DArrayShadow";
        case SamplerType::Sampler2DArrayShadow:
            return "sampler2DArrayShadow";
        case SamplerType::Sampler2DMultisample:
            return "sampler2DMS";
        case SamplerType::Sampler2DMultisampleArray:
            return "sampler2DMSArray";
        case SamplerType::SamplerCubeShadow:
            return "samplerCubeShadow";
        case SamplerType::SamplerBuffer:
            return "samplerBuffer";
        case SamplerType::Sampler2DRect:
            return "sampler2DRect";
        case SamplerType::Sampler2DRectShadow:
            return "sampler2DRectShadow";
        case SamplerType::SamplerCubeArray:
            return "samplerCubeArray";
        case SamplerType::SamplerCubeArrayShadow:
            return "samplerCubeArrayShadow";
        case SamplerType::ISampler1D:
            return "isampler1D";
        case SamplerType::ISampler2D:
            return "isampler2D";
        case SamplerType::ISampler3D:
            return "isampler3D";
        case SamplerType::ISamplerCube:
            return "isamplerCube";
        case SamplerType::ISampler1DArray:
            return "isampler1DArray";
        case SamplerType::ISampler2DArray:
            return "isampler2DArray";
        case SamplerType::ISampler2DMultisample:
            return "isampler2DMS";
        case SamplerType::ISampler2DMultisampleArray:
            return "isampler2DMSArray";
        case SamplerType::ISamplerBuffer:
            return "isamplerBuffer";
        case SamplerType::ISampler2DRect:
            return "isampler2DRect";
        case SamplerType::ISamplerCubeArray:
            return "isamplerCubeArray";
        case SamplerType::USampler1D:
            return "usampler1D";
        case SamplerType::USampler2D:
            return "usampler2D";
        case SamplerType::USampler3D:
            return "usampler3D";
        case SamplerType::USamplerCube:
            return "usamplerCube";
        case SamplerType::USampler1DArray:
            return "usampler1DArray";
        case SamplerType::USampler2DArray:
            return "usampler2DArray";
        case SamplerType::USampler2DMultisample:
            return "usampler2DMS";
        case SamplerType::USampler2DMultisampleArray:
            return "usampler2DMSArray";
        case SamplerType::USamplerBuffer:
            return "usamplerBuffer";
        case SamplerType::USampler2DRect:
            return "usampler2DRect";
        case SamplerType::USamplerCubeArray:
            return "usamplerCubeArray";
        case SamplerType::Unknown:
            return "unknown";
    }
    return "unknown";
}
} // namespace

ValidationResult ValidateReflectedLayout(const ReflectedLayout& reflected,
                                         const ExpectedLayout& expected) {
    ValidationResult res;
    std::string errs;
    std::string warns;

    for (const auto& es : expected.samplers) {
        const ReflectedSampler* rs = reflected.find_sampler(es.name);
        if (!rs) {
            // The linker strips declared-but-unused uniforms -> not a hard fail.
            warns += "  sampler '" + es.name + "' (" + SamplerName(es.type) +
                     ") not active in the linked program (stripped-unused?)\n";
            continue;
        }
        if (es.type != SamplerType::Unknown && rs->type != es.type) {
            errs += "  sampler '" + es.name + "' TYPE mismatch: shader declares " +
                    SamplerName(rs->type) + ", pass adopts it as " + SamplerName(es.type) + "\n";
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
