#pragma once

#include "DeviceVk.h"

#include "Shader.h"

#include <string>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {

// Takes the module that came with the game, or compiles the text here where the device
// allows that. The text went through the rewrite. Null on failure, with the log in `error`.
Diligent::RefCntAutoPtr<Diligent::IShader> compile_glsl(DeviceVk& device,
                                                        Diligent::SHADER_TYPE type,
                                                        const char* name,
                                                        const std::string& source,
                                                        std::string& error);

} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
