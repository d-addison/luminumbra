#pragma once

#include "../../luminumbra_common/core/Log.h"
#include "../rendering/rhi/AssetTexture.h"
#include "luminumbra_common/core/CaptureContentPaths.h"
#include <limits>
#include <memory>
#include <stb_image.h>
#include <string>

class AssetManager {
public:
    [[nodiscard]] static std::unique_ptr<Luminumbra::Rendering::Rhi::AssetTexture>
    LoadTexture(const char* path) {
        int width = 0, height = 0, nrComponents = 0;
        unsigned char* data = nullptr;
        if (Luminumbra::Filesystem::capture_content_paths().active()) {
            std::string bytes;
            if (Luminumbra::Filesystem::capture_content_paths().read_file(
                    path,
                    bytes,
                    static_cast<std::size_t>(std::numeric_limits<int>::max()),
                    Luminumbra::Filesystem::MissingContent::Optional))
                data = stbi_load_from_memory(reinterpret_cast<const stbi_uc*>(bytes.data()),
                                             static_cast<int>(bytes.size()),
                                             &width,
                                             &height,
                                             &nrComponents,
                                             0);
        } else {
            data = stbi_load(path, &width, &height, &nrComponents, 0);
        }
        if (!data) {
            LUMINUMBRA_CORE_ERROR("Texture failed to load at path: {}", path);
            return {};
        }

        const std::unique_ptr<stbi_uc, decltype(&stbi_image_free)> pixels(data, stbi_image_free);
        const auto size = static_cast<std::size_t>(width) * static_cast<std::size_t>(height) *
                          static_cast<std::size_t>(nrComponents);
        return Luminumbra::Rendering::Rhi::AssetTexture::upload(
            width, height, nrComponents, {pixels.get(), size});
    }
};
