#pragma once

#include "DataBlob.h"
#include "RefCntAutoPtr.hpp"
#include "RenderDevice.h"
#include "Shader.h"

#include <string>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {

// Compiles text that went through the rewrite. Null on failure, with the log in `error`.
inline Diligent::RefCntAutoPtr<Diligent::IShader> compile_glsl(Diligent::IRenderDevice& device,
                                                               Diligent::SHADER_TYPE type,
                                                               const char* name,
                                                               const std::string& source,
                                                               std::string& error) {
    Diligent::ShaderCreateInfo info;
    // Verbatim keeps the version line and the numbers the rewrite chose.
    info.SourceLanguage = Diligent::SHADER_SOURCE_LANGUAGE_GLSL_VERBATIM;
    info.Desc.Name = name;
    info.Desc.ShaderType = type;
    info.Source = source.c_str();
    info.SourceLength = source.size();
    info.EntryPoint = "main";
    Diligent::RefCntAutoPtr<Diligent::IShader> shader;
    Diligent::RefCntAutoPtr<Diligent::IDataBlob> output;
    device.CreateShader(info, &shader, &output);
    if (!shader) {
        error = std::string(name) + " did not compile";
        if (output && output->GetSize())
            error += ": " + std::string(static_cast<const char*>(output->GetConstDataPtr()),
                                        output->GetSize());
    }
    return shader;
}

} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
