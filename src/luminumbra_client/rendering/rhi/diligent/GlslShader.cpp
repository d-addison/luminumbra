#include "GlslShader.h"

#include "../../ProgramBinaryCache.h"
#include "DataBlob.h"
#include "core/Log.h"

#include <optional>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {
using namespace Diligent;

namespace {
std::optional<ModuleStage> module_stage(SHADER_TYPE type) {
    switch (type) {
        case SHADER_TYPE_VERTEX:
            return ModuleStage::Vertex;
        case SHADER_TYPE_PIXEL:
            return ModuleStage::Fragment;
        case SHADER_TYPE_COMPUTE:
            return ModuleStage::Compute;
        default:
            return {};
    }
}

RefCntAutoPtr<IShader>
create(DeviceVk& device, const ShaderCreateInfo& info, const char* name, std::string& error) {
    RefCntAutoPtr<IShader> shader;
    RefCntAutoPtr<IDataBlob> output;
    device.device().CreateShader(info, &shader, &output);
    if (!shader) {
        error = std::string(name) + " did not compile";
        if (output && output->GetSize())
            error += ": " + std::string(static_cast<const char*>(output->GetConstDataPtr()),
                                        output->GetSize());
    }
    return shader;
}
} // namespace

Diligent::RefCntAutoPtr<Diligent::IShader> compile_glsl(DeviceVk& device,
                                                        Diligent::SHADER_TYPE type,
                                                        const char* name,
                                                        const std::string& source,
                                                        std::string& error) {
    ShaderCreateInfo info;
    info.Desc.Name = name;
    info.Desc.ShaderType = type;
    info.EntryPoint = "main";
    const auto stage = module_stage(type);
    auto& shaders = device.shaders();
    const auto* module = stage ? shaders.modules.find(*stage, source) : nullptr;
    if (module) {
        info.ByteCode = module->words.data();
        info.ByteCodeSize = module->words.size() * sizeof(std::uint32_t);
        ++shaders.from_modules;
        return create(device, info, name, error);
    }
    if (shaders.policy == ModulePolicy::Require) {
        error = std::string(name) + " has no compiled module in this build";
        if (stage)
            error +=
                " (key " + ProgramBinaryCache::KeyToHex(ShaderModules::key(*stage, source)) + ")";
        return {};
    }
    if (!shaders.modules.all().empty())
        LUMINUMBRA_CORE_WARN("[Vulkan] {} is not in {}, so it is compiled now. The file is older "
                             "than the shaders, or its program list lacks this one.",
                             name,
                             module_file_name);
    // Verbatim keeps the version line and the numbers the rewrite chose.
    info.SourceLanguage = SHADER_SOURCE_LANGUAGE_GLSL_VERBATIM;
    info.Source = source.c_str();
    info.SourceLength = source.size();
    ++shaders.compiled_here;
    return create(device, info, name, error);
}

} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
