#include "luminumbra_client/rendering/rhi/SceneTextures.h"

#include "../support/UniqueTempPath.h"

#include <gtest/gtest.h>

#include <fstream>

namespace Luminumbra::Rendering {
struct TextureFileTestPeer {
    static bool Load(const std::filesystem::path& path) {
        Rhi::SceneTextures::LtexCpuImage image;
        return Rhi::SceneTextures::load_ltex_cpu_image(path, image);
    }
};
} // namespace Luminumbra::Rendering

TEST(TextureFile, RejectsOversizedTruncatedTrailingAndExcessMipPayloads) {
    const Luminumbra::TestSupport::ScopedTempFile file("luminumbra-texture-", ".ltex");
    const auto& path = file.Path();
    const auto write = [&](uint32_t width, uint16_t mips, size_t payload) {
        std::ofstream out(path, std::ios::binary);
        const auto pod = [&](auto value) {
            out.write(reinterpret_cast<const char*>(&value), sizeof(value));
        };
        pod(uint32_t{0x5845544c});
        pod(uint16_t{1});
        pod(mips);
        pod(width);
        pod(uint32_t{1});
        pod(uint8_t{4});
        out << std::string(payload, '\0');
    };
    using Luminumbra::Rendering::TextureFileTestPeer;
    write(1, 1, 4);
    EXPECT_TRUE(TextureFileTestPeer::Load(path));
    write(1, 1, 3);
    EXPECT_FALSE(TextureFileTestPeer::Load(path));
    write(1, 1, 5);
    EXPECT_FALSE(TextureFileTestPeer::Load(path));
    write(1, 2, 8);
    EXPECT_FALSE(TextureFileTestPeer::Load(path));
    write(0xffffffffu, 1, 4);
    EXPECT_FALSE(TextureFileTestPeer::Load(path));
}
