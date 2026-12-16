#include "ShaderReflectionSpirv.h"

#include <nlohmann/json.hpp>

namespace Luminumbra::Rendering {

SamplerType ReflectedImageShapeToSampler(const std::string& shape) {
    if (shape == "texture2D")
        return SamplerType::Sampler2D;
    if (shape == "texture2DArray")
        return SamplerType::Sampler2DArray;
    if (shape == "textureCube")
        return SamplerType::SamplerCube;
    if (shape == "textureCubeArray")
        return SamplerType::SamplerCubeArray;
    if (shape == "texture3D")
        return SamplerType::Sampler3D;
    if (shape == "texture1D")
        return SamplerType::Sampler1D;
    return SamplerType::Unknown;
}

ReflectedLayout ReflectSlangReflectionJson(const std::string& json_text) {
    ReflectedLayout layout;
    const nlohmann::json doc =
        nlohmann::json::parse(json_text, nullptr, /*allow_exceptions=*/false);
    if (doc.is_discarded() || !doc.is_object() || !doc.contains("parameters")) {
        return layout;
    }

    for (const auto& param : doc["parameters"]) {
        if (!param.contains("type") || !param["type"].is_object()) {
            continue;
        }
        const auto& type = param["type"];
        const std::string kind = type.value("kind", std::string{});

        if (kind == "resource") {
            // Only sampled textures map to the GL combined-sampler set; structured/RW
            // buffers (shape != texture*) return Unknown and are skipped.
            const SamplerType sampler =
                ReflectedImageShapeToSampler(type.value("baseShape", std::string{}));
            if (sampler != SamplerType::Unknown) {
                ReflectedSampler s;
                s.name = param.value("name", std::string{});
                s.type = sampler;
                if (param.contains("binding") && param["binding"].is_object()) {
                    s.unit = param["binding"].value("index", 0);
                }
                layout.samplers.push_back(s);
            }
        } else if (kind == "constantBuffer") {
            ReflectedBlock block;
            block.name = param.value("name", std::string{});
            if (param.contains("binding") && param["binding"].is_object()) {
                block.binding = param["binding"].value("index", 0);
            }
            layout.uniform_blocks.push_back(block);
        }
        // kind == "samplerState": ignored -- the split-binding-model artifact, not
        // part of the GL-comparable interface (GL sees combined samplers).
    }

    return layout;
}

} // namespace Luminumbra::Rendering
