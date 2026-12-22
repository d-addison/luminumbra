#pragma once

#include <luminumbra/rendering/StaticScene.h>

#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <utility>

namespace Luminumbra::Rendering {

// One immutable, admitted generation. Draws retain the shared pixels even
// after the owner replaces or releases its library. No GL context required.
class MaterialLibrary {
public:
    struct Surface {
        std::string finish, physical_id;
        std::shared_ptr<const StaticMaterial> material;
    };

    // Check the pinned layout without loading the maps or allocating the arrays.
    static std::uint64_t TextureBytes(const std::filesystem::path& directory,
                                      const std::string& manifest_sha256);
    static MaterialLibrary Load(const std::filesystem::path& directory,
                                const std::string& manifest_sha256,
                                const std::filesystem::path& physical_registry);
    const Surface& Resolve(const std::string& id, const std::string& strip) const;
    std::vector<StaticDraw> LoadPart(const std::filesystem::path& mesh,
                                     const std::string& instance,
                                     const std::string& bindings_sha256 = {}) const;

private:
    std::string pin_;
    std::map<std::pair<std::string, std::string>, Surface> surfaces_;
};
} // namespace Luminumbra::Rendering
