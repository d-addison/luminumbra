#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// Vulkan shaders compiled when the game was built. The rewritten text is the key, so a
// module can never stand in for a shader that has changed since.
namespace Luminumbra::Rendering::Rhi::DiligentBackend {

inline constexpr const char* module_file_name = "vulkan.modules";

enum class ModuleStage : std::uint32_t {
    Vertex = 1,
    Fragment = 2,
    Compute = 3
};

enum class ModulePolicy {
    Prefer, // Compile what the file lacks, and say so in the log.
    Require // Refuse a shader that the file lacks.
};

struct ShaderModule {
    ModuleStage stage = ModuleStage::Vertex;
    std::string program; // For messages. Shaders with equal text share one module.
    std::vector<std::uint32_t> words;
};

class ShaderModules {
public:
    using Key = std::array<std::uint8_t, 32>;
    static Key key(ModuleStage stage, std::string_view text);

    // False if the key is taken already.
    bool add(const Key& key, ShaderModule module);
    const ShaderModule* find(const Key& key) const;
    const ShaderModule* find(ModuleStage stage, std::string_view text) const {
        return find(key(stage, text));
    }
    const std::map<Key, ShaderModule>& all() const {
        return modules_;
    }

    // The same modules always give the same bytes.
    std::string encode() const;
    // Refuse anything cut short, changed or of another version, with the reason in `error`.
    static std::optional<ShaderModules> decode(std::string_view bytes, std::string& error);
    static std::optional<ShaderModules> load(const std::filesystem::path& path, std::string& error);

private:
    std::map<Key, ShaderModule> modules_;
};

} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
