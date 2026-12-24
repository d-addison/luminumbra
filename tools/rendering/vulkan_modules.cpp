// Compiles every shader of the Vulkan backend while the game is built, or checks that a
// module file still matches the shaders. Each text is put together as the client does it.
//
//   luminumbra_vulkan_modules --root SOURCE --out FILE
//   luminumbra_vulkan_modules --root SOURCE --check FILE

#include "luminumbra_client/rendering/ShaderSource.h"
#include "luminumbra_client/rendering/rhi/AtlasBake.h"
#include "luminumbra_client/rendering/rhi/EmbeddedShaders.h"
#include "luminumbra_client/rendering/rhi/TerrainCulling.h"
#include "luminumbra_client/rendering/rhi/diligent/BuiltinShaders.h"
#include "luminumbra_client/rendering/rhi/diligent/ShaderModules.h"
#include "luminumbra_client/rendering/rhi/diligent/VulkanGlsl.h"

#include "DataBlob.h"
#include "GLSLangUtils.hpp"
#include "RefCntAutoPtr.hpp"

#include <nlohmann/json.hpp>
#include <spirv-tools/libspirv.hpp>

#include <algorithm>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {
namespace fs = std::filesystem;
namespace Rhi = Luminumbra::Rendering::Rhi;
namespace Vk = Rhi::DiligentBackend;
using Json = nlohmann::json;

// Programs that Vulkan does not run, by their name in shader_programs.json and after a dot
// that of the variant. An entry that
// could be compiled after all is an error too, so the list cannot outlive its reasons.
const std::map<std::string, std::string, std::less<>> left_out{
    {"magical_particles", "has a geometry stage; the client draws magical_particles_billboards"},
    {"debug_view.views", "writes a storage buffer; Vulkan shows the same views without it"},
};

[[noreturn]] void fail(const std::string& message) {
    throw std::runtime_error(message);
}

std::string read(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file)
        fail("cannot read " + path.string());
    return {std::istreambuf_iterator<char>(file), {}};
}

// As Shader::buildProgram applies the defines and the wrapper.
void apply_variant(const Json& manifest,
                   const std::string& variant,
                   bool fragment,
                   std::string& source) {
    const auto& entry = manifest.at("variants").at(variant);
    auto defines = entry.at("defines").get<std::vector<std::string>>();
    if (fragment && entry.contains("fragment_defines"))
        for (const auto& define : entry.at("fragment_defines"))
            defines.push_back(define.get<std::string>());
    std::string error;
    if (!Luminumbra::Rendering::InjectShaderDefines(source, defines, error))
        fail(variant + ": " + error);
    if (fragment && entry.value("wrapper", false))
        source += manifest.at("wrapper_tail").get<std::string>();
}

std::string load(const Json& manifest, const fs::path& path, const std::string& variant) {
    const auto extension = path.extension();
    std::string source, error;
    // The client reads compute files as they are.
    if (extension == ".comp")
        source = read(path);
    else if (!Luminumbra::Rendering::LoadShaderSource(path.string().c_str(), source, error))
        fail(path.string() + ": " + error);
    if (!variant.empty())
        apply_variant(manifest, variant, extension == ".frag", source);
    return source;
}

struct Program {
    Rhi::EmbeddedShader text;
    std::string refusal; // Known before the rewrite.
    bool rewritten = false;
};

void add_listed(const Json& manifest, const fs::path& shaders, std::vector<Program>& programs) {
    for (const auto& entry : manifest.at("programs")) {
        std::vector<std::string> variants{""};
        for (const auto& name : entry.at("variants")) {
            const auto variant = name.get<std::string>();
            // The others are put into their text by a test.
            if (!manifest.at("variants").at(variant).contains("placement"))
                variants.push_back(variant);
        }
        for (const auto& variant : variants) {
            Program program;
            program.text.name = entry.at("name").get<std::string>();
            if (!variant.empty())
                program.text.name += "." + variant;
            for (const auto& stage : entry.at("stages")) {
                const auto path = shaders / stage.get<std::string>();
                const auto extension = path.extension();
                if (extension == ".geom")
                    program.refusal = "it has a geometry stage";
                else if (extension == ".vert")
                    program.text.vertex = load(manifest, path, variant);
                else if (extension == ".frag")
                    program.text.fragment = load(manifest, path, variant);
                else
                    program.text.compute = load(manifest, path, variant);
            }
            if (entry.contains("feedback")) {
                auto measured = program;
                measured.text.name += ".feedback";
                measured.text.vertex = Vk::foliage_feedback_vertex(program.text.vertex);
                if (measured.text.vertex.empty())
                    fail(program.text.name + " has no main function to measure");
                programs.push_back(std::move(measured));
            }
            programs.push_back(std::move(program));
        }
    }
}

void add_terrain(const fs::path& shaders, std::vector<Program>& programs) {
    constexpr std::pair<const char*, const char*> variants[] = {
        {"hiz_pyramid.comp", "HIZ_CAMERA"},
        {"hiz_pyramid.comp", "HIZ_CASCADES"},
        {"instance_cull.comp", "TERRAIN_CULL"},
    };
    for (const auto& [file, define] : variants) {
        Program program;
        program.text.name = std::string(file) + " " + define;
        program.text.compute = Rhi::terrain_variant_source(shaders / file, define);
        if (program.text.compute.empty())
            fail("cannot read " + (shaders / file).string());
        programs.push_back(std::move(program));
    }
}

std::vector<Program> client_programs(const fs::path& root) {
    std::vector<Program> programs;
    const auto manifest = Json::parse(read(root / "tools/ci/shader_programs.json"));
    const auto shaders = root / "res/shaders";
    add_listed(manifest, shaders, programs);
    add_terrain(shaders, programs);
    const auto add = [&](Rhi::EmbeddedShader text, bool rewritten = false) {
        programs.push_back({std::move(text), {}, rewritten});
    };
    for (auto& text : Rhi::ui_shaders())
        add(std::move(text));
    for (auto& text : Rhi::atmosphere_shaders())
        add(std::move(text));
    add(Rhi::imgui_shader());
    add(Rhi::far_sun_shader());
    const auto [vertex, fragment] = Rhi::atlas_shader();
    add({"atlas_bake", vertex, fragment, {}});
    add({"scaled_copy", Vk::scaled_vertex, Vk::scaled_fragment, {}});
    add({"ui_fill", Vk::scaled_vertex, Vk::fill_fragment, {}});
    add({"ui_copy", Vk::scaled_vertex, Vk::copy_fragment, {}});
    add({"window", Vk::window_vertex, Vk::window_fragment, {}}, true);
    return programs;
}

struct Text {
    std::string program, source;
    Vk::ModuleStage stage = Vk::ModuleStage::Vertex;
};
using Texts = std::map<Vk::ShaderModules::Key, Text>;

// The rewritten text of each stage. Programs that share one get one entry.
Texts vulkan_texts(const fs::path& root) {
    Texts texts;
    std::string problems;
    std::set<std::string, std::less<>> refused;
    for (const auto& program : client_programs(root)) {
        const auto& text = program.text;
        std::string error = program.refusal;
        std::optional<Vk::VulkanProgram> result;
        if (program.rewritten) {
            result.emplace();
            result->vertex = text.vertex;
            result->fragment = text.fragment;
        } else if (error.empty()) {
            result = text.compute.empty() ? Vk::to_vulkan(text.vertex, text.fragment, error)
                                          : Vk::to_vulkan_compute(text.compute, error);
        }
        if (!result) {
            refused.insert(text.name);
            if (!left_out.contains(text.name))
                problems += "\n  " + text.name + ": " + error;
            continue;
        }
        const auto add = [&](Vk::ModuleStage stage, const std::string& source) {
            if (!source.empty())
                texts.try_emplace(Vk::ShaderModules::key(stage, source),
                                  Text{text.name, source, stage});
        };
        add(Vk::ModuleStage::Vertex, result->vertex);
        add(Vk::ModuleStage::Fragment, result->fragment);
        add(Vk::ModuleStage::Compute, result->compute);
    }
    for (const auto& [name, reason] : left_out)
        if (!refused.contains(name))
            problems += "\n  " + name + ": left out because it " + reason + ", but it compiles";
    if (!problems.empty())
        fail("these programs cannot be compiled for Vulkan:" + problems);
    return texts;
}

const char* stage_name(Vk::ModuleStage stage) {
    switch (stage) {
        case Vk::ModuleStage::Vertex:
            return "vertex";
        case Vk::ModuleStage::Fragment:
            return "fragment";
        case Vk::ModuleStage::Compute:
            return "compute";
    }
    return "unknown";
}

Diligent::SHADER_TYPE shader_type(Vk::ModuleStage stage) {
    switch (stage) {
        case Vk::ModuleStage::Vertex:
            return Diligent::SHADER_TYPE_VERTEX;
        case Vk::ModuleStage::Fragment:
            return Diligent::SHADER_TYPE_PIXEL;
        case Vk::ModuleStage::Compute:
            return Diligent::SHADER_TYPE_COMPUTE;
    }
    return Diligent::SHADER_TYPE_UNKNOWN;
}

// The compiler of the Vulkan device, for the oldest Vulkan that the client accepts.
std::vector<std::uint32_t> compile(const Text& text) {
    Diligent::RefCntAutoPtr<Diligent::IDataBlob> output;
    Diligent::GLSLangUtils::GLSLtoSPIRVAttribs attributes;
    attributes.ShaderType = shader_type(text.stage);
    attributes.ShaderSource = text.source.c_str();
    attributes.SourceCodeLen = static_cast<int>(text.source.size());
    attributes.Version = Diligent::GLSLangUtils::SpirvVersion::Vk110;
    attributes.ppCompilerOutput = &output;
    const auto words = Diligent::GLSLangUtils::GLSLtoSPIRV(attributes);
    const auto label = text.program + " " + stage_name(text.stage);
    if (words.empty()) {
        std::string log = "no reason given";
        if (output && output->GetSize())
            log.assign(static_cast<const char*>(output->GetConstDataPtr()), output->GetSize());
        fail(label + " does not compile: " + log);
    }
    std::vector<std::uint32_t> result(words.begin(), words.end());
    spvtools::SpirvTools checker(SPV_ENV_VULKAN_1_1);
    std::string report;
    checker.SetMessageConsumer(
        [&](spv_message_level_t, const char*, const spv_position_t&, const char* message) {
            report += "\n  " + std::string(message);
        });
    if (!checker.Validate(result))
        fail(label + " is not valid SPIR-V:" + report);
    return result;
}

void build(const Texts& texts, const fs::path& out) {
    struct Compiler {
        Compiler() {
            Diligent::GLSLangUtils::InitializeGlslang();
        }
        ~Compiler() {
            Diligent::GLSLangUtils::FinalizeGlslang();
        }
    } const compiler;
    Vk::ShaderModules modules;
    for (const auto& [key, text] : texts)
        modules.add(key, {text.stage, text.program, compile(text)});
    const auto bytes = modules.encode();
    auto partial = out;
    partial += ".partial";
    {
        std::ofstream file(partial, std::ios::binary | std::ios::trunc);
        file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        file.close();
        if (!file)
            fail("cannot write " + partial.string());
    }
    fs::rename(partial, out);
    std::cout << modules.all().size() << " Vulkan modules, " << bytes.size() / 1024 << " KiB\n";
}

void check(const Texts& texts, const fs::path& path) {
    std::string error;
    const auto modules = Vk::ShaderModules::load(path, error);
    if (!modules)
        fail(path.string() + ": " + error);
    std::string problems;
    for (const auto& [key, text] : texts)
        if (!modules->find(key))
            problems += "\n  " + text.program + " " + stage_name(text.stage) +
                        ": changed or new since the file was built";
    for (const auto& [key, module] : modules->all())
        if (!texts.contains(key))
            problems += "\n  " + module.program + " " + stage_name(module.stage) +
                        ": in the file, but no shader has this text now";
    if (!problems.empty())
        fail(path.string() + " is stale. Build the target vulkan_modules again." + problems);
    std::cout << modules->all().size() << " Vulkan modules match the shaders\n";
}

template<class Character>
int run(int count, Character** arguments) {
    std::optional<fs::path> root, out, checked;
    for (int i = 1; i + 1 < count; i += 2) {
        const fs::path option(arguments[i]);
        if (option == "--root")
            root = arguments[i + 1];
        else if (option == "--out")
            out = arguments[i + 1];
        else if (option == "--check")
            checked = arguments[i + 1];
    }
    if (count != 5 || !root || out.has_value() == checked.has_value()) {
        std::cerr << "usage: luminumbra_vulkan_modules --root SOURCE (--out FILE | --check FILE)\n";
        return 2;
    }
    try {
        const auto texts = vulkan_texts(*root);
        if (out)
            build(texts, *out);
        else
            check(texts, *checked);
    } catch (const std::exception& error) {
        std::cerr << "vulkan_modules: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
} // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
#else
int main(int argc, char** argv) {
#endif
    return run(argc, argv);
}
