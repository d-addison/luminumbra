// Textures of moving models that have a size of their own: which size each gets, what the memory
// limit does, and that a file that cannot be used is reported and shown as a fault.
#include "../performance/shieldrt_gl_harness.h"
#include "../support/UniqueTempPath.h"
#include "pass_resource_probe.h"
#include "rendering/SkinnedPages.h"
#include "rendering/rhi/SceneTextures.h"

#include <array>
#include <bit>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <memory>
#include <string>
#include <tuple>
#include <vector>

namespace {
using namespace Luminumbra::Rendering;
using luminumbra::core::GraphicsPreset;
using Pixel = std::array<unsigned char, 4>;
constexpr Pixel red{255, 0, 0, 255};
constexpr Pixel up{128, 128, 255, 255};
constexpr Pixel rough{255, 200, 0, 255};

SkinnedPageDemand demand(std::uint32_t side, float pixels) {
    SkinnedPageDemand page;
    page.authored = side;
    page.pixels = pixels;
    for (std::size_t power = 0; power < page.bytes.size(); ++power)
        page.bytes[power] = std::uint64_t{4} << (2 * std::min<std::size_t>(power, 12));
    return page;
}

// The size follows the tier, the file and the height on the screen.
TEST(SkinnedPages, SizeFollowsTierModelAndDistance) {
    const auto side = [](const SkinnedPageDemand& page, GraphicsPreset tier) {
        return WantedSkinnedSide(page, SkinnedPageLimitFor(tier, 8192 * kTextureMiB).side);
    };
    const auto close = demand(4096, 2000);
    EXPECT_EQ(side(close, GraphicsPreset::Low), 512u);
    EXPECT_EQ(side(close, GraphicsPreset::Medium), 1024u);
    EXPECT_EQ(side(close, GraphicsPreset::High), 2048u);
    EXPECT_EQ(side(close, GraphicsPreset::Ultra), 4096u);
    EXPECT_EQ(side(demand(1024, 2000), GraphicsPreset::Ultra), 1024u);
    EXPECT_EQ(side(demand(4096, 200), GraphicsPreset::Ultra), 512u);
    EXPECT_EQ(side(demand(4096, 10), GraphicsPreset::Ultra), kSkinnedPageFloor);
    auto unseen = close;
    unseen.idle = kSkinnedPageIdle;
    EXPECT_EQ(side(unseen, GraphicsPreset::Ultra), kSkinnedPageFloor);
    EXPECT_EQ(SkinnedPageLimitFor(GraphicsPreset::Ultra, 256 * kTextureMiB).budget,
              64 * kTextureMiB);
}

TEST(SkinnedPages, BudgetTakesFromTheModelWithTexelsToSpare) {
    const std::vector pages{demand(2048, 1500), demand(2048, 600)};
    const auto full = pages[0].cost(2048);
    EXPECT_EQ(PlanSkinnedPages(pages, {4096, 2 * full}), (std::vector{2048u, 2048u}));
    EXPECT_EQ(PlanSkinnedPages(pages, {4096, full + full / 2}), (std::vector{2048u, 1024u}));
    // Nothing fits, so everyone keeps the smallest size.
    EXPECT_EQ(PlanSkinnedPages(pages, {4096, 1}),
              (std::vector{kSkinnedPageFloor, kSkinnedPageFloor}));
}

void write_plate(const std::filesystem::path& path,
                 std::uint32_t width,
                 std::uint32_t height,
                 std::uint16_t levels,
                 Pixel color) {
    std::ofstream file(path, std::ios::binary);
    const auto write = [&](auto value) {
        file.write(reinterpret_cast<const char*>(&value), sizeof(value));
    };
    write(std::uint32_t{0x5845544c});
    write(std::uint16_t{1});
    write(levels);
    write(width);
    write(height);
    write(std::uint8_t{4});
    for (unsigned level = 0; level < levels; ++level) {
        const std::vector<Pixel> plane(
            std::size_t{std::max(width >> level, 1u)} * std::max(height >> level, 1u), color);
        file.write(reinterpret_cast<const char*>(plane.data()),
                   static_cast<std::streamsize>(plane.size() * sizeof(Pixel)));
    }
}

class SkinnedPageGpu : public testing::Test {
protected:
    void SetUp() override {
        if (!context.ready())
            GTEST_SKIP() << "OpenGL is unavailable";
        std::error_code error;
        folder = Luminumbra::TestSupport::CreateUniqueTempDirectory("skinned-page-", error);
        ASSERT_FALSE(folder.empty()) << error.message();
        textures = std::make_unique<Rhi::SceneTextures>(registry);
        textures->skinned_pages().configure({4096, 64 * kTextureMiB});
    }
    void TearDown() override {
        textures.reset();
        std::error_code ignored;
        if (!folder.empty())
            std::filesystem::remove_all(folder, ignored);
    }
    std::filesystem::path plate(const std::string& name,
                                std::uint32_t side,
                                Pixel color,
                                std::uint16_t levels = 0) const {
        const auto path = folder / name;
        write_plate(path,
                    side,
                    side,
                    levels ? levels : static_cast<std::uint16_t>(std::bit_width(side)),
                    color);
        return path;
    }
    GLuint name(Rhi::TextureHandle handle) {
        return Rhi::Gl::Resources::sampled_name(registry, handle, Rhi::ViewDimension::Array2D);
    }
    static Pixel first_texel(GLuint texture, int layer, int level = 0) {
        Pixel texel{};
        glGetTextureSubImage(
            texture, level, 0, 0, layer, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, 4, texel.data());
        return texel;
    }
    // Shows a set at this height until nothing changes any more. The upload of each frame is kept
    // small.
    void settle(std::uint32_t set, float pixels) {
        auto& pages = textures->skinned_pages();
        for (int frame = 0; frame < 400; ++frame) {
            pages.request(set, pixels);
            pages.update();
            EXPECT_LE(pages.uploaded(), kSkinnedPageUpload + 4096 * 4 * 4);
            EXPECT_LE(pages.bytes(), pages.limit().budget);
        }
    }

    luminumbra_shieldrt::HiddenGlContext context{"skinned-pages"};
    std::filesystem::path folder;
    RenderResourceRegistry registry;
    std::unique_ptr<Rhi::SceneTextures> textures;
};

// The fault that this covers: a texture of any size but 256 left a flat colour and no word in the
// result.
TEST_F(SkinnedPageGpu, UsesATextureLargerThanTheSharedArray) {
    ASSERT_TRUE(textures->load_skinned_texture_sets({{plate("small.ltex", 256, up), {}, {}},
                                                     {plate("color.ltex", 1024, red),
                                                      plate("normal.ltex", 1024, up),
                                                      plate("orm.ltex", 512, rough)}}));
    EXPECT_TRUE(textures->skinned_errors().empty());
    EXPECT_EQ(textures->skinned_set_layer(0), 0);
    EXPECT_EQ(textures->skinned_set_layer(1), -1);
    EXPECT_EQ(textures->skinned_set_count(), 1u);
    auto& pages = textures->skinned_pages();
    EXPECT_FALSE(pages.view(0));
    ASSERT_TRUE(pages.view(1));
    // It can be drawn at once.
    EXPECT_EQ(pages.view(1)->side, kSkinnedPageFloor);
    EXPECT_EQ(first_texel(name(pages.view(1)->maps[0]), 0), red);
    settle(1, 1000);
    ASSERT_EQ(pages.view(1)->side, 1024u);
    for (const auto& [map, want, side] :
         {std::tuple{0, red, 1024}, {1, up, 1024}, {2, rough, 512}}) {
        const auto texture = name(pages.view(1)->maps[static_cast<std::size_t>(map)]);
        GLint width = 0;
        glGetTextureLevelParameteriv(texture, 0, GL_TEXTURE_WIDTH, &width);
        EXPECT_EQ(width, side);
        EXPECT_EQ(first_texel(texture, 0), want);
        EXPECT_EQ(first_texel(texture, 0, 5), want);
    }
    const auto large = pages.bytes();
    // Far away, then out of sight.
    settle(1, 60);
    EXPECT_EQ(pages.view(1)->side, 128u);
    EXPECT_LT(pages.bytes(), large / 8);
    settle(1, 0);
    EXPECT_EQ(pages.view(1)->side, 128u);
    // A lower tier takes effect at once, and a higher one reads the files again.
    settle(1, 1000);
    pages.configure({512, 64 * kTextureMiB});
    EXPECT_LE(pages.view(1)->side, 512u);
    settle(1, 1000);
    EXPECT_EQ(pages.view(1)->side, 512u);
    pages.configure({4096, 64 * kTextureMiB});
    settle(1, 1000);
    EXPECT_EQ(pages.view(1)->side, 1024u);
    textures->destroy();
    EXPECT_EQ(registry.allocated_bytes(), 0u);
}

TEST_F(SkinnedPageGpu, ReportsWhatItCannotUseAndShowsAFault) {
    const auto good = plate("good.ltex", 512, red);
    write_plate(folder / "wide.ltex", 512, 256, 10, red);
    std::ofstream(folder / "broken.ktx2") << "not a texture";
    struct Case {
        Rhi::SceneTextures::SkinnedTextureFiles files;
        std::string says;
    };
    const std::vector<Case> cases{
        {{plate("odd.ltex", 300, red), {}, {}}, "300x300"},
        {{folder / "wide.ltex", {}, {}}, "512x256"},
        {{plate("flat.ltex", 512, red, 1), {}, {}}, "mip levels"},
        {{good, folder / "missing.ltex", {}}, "missing.ltex"},
        {{good, {}, folder / "broken.ktx2"}, "broken.ktx2"},
        {{{}, good, {}}, "no albedo"},
    };
    std::vector<Rhi::SceneTextures::SkinnedTextureFiles> sets;
    for (const auto& entry : cases)
        sets.push_back(entry.files);
    sets.push_back({good, {}, {}});
    EXPECT_FALSE(textures->load_skinned_texture_sets(sets));
    ASSERT_EQ(textures->skinned_errors().size(), cases.size());
    RenderContext ctx;
    textures->populate_gbuffer(ctx);
    for (std::size_t i = 0; i < cases.size(); ++i) {
        SCOPED_TRACE(cases[i].says);
        EXPECT_NE(textures->skinned_errors()[i].find(cases[i].says), std::string::npos)
            << textures->skinned_errors()[i];
        const auto layer = textures->skinned_set_layer(static_cast<std::uint32_t>(i));
        ASSERT_GE(layer, 0);
        EXPECT_EQ(first_texel(name(ctx.skinned_textures), layer), (Pixel{255, 0, 220, 255}));
    }
    // The faults of others do not cost this one its texture.
    EXPECT_TRUE(textures->skinned_pages().view(static_cast<std::uint32_t>(cases.size())));
}

TEST_F(SkinnedPageGpu, StaysWithinItsBudget) {
    std::vector<Rhi::SceneTextures::SkinnedTextureFiles> sets;
    for (int i = 0; i < 4; ++i)
        sets.push_back({plate("color" + std::to_string(i) + ".ltex", 1024, red), {}, {}});
    ASSERT_TRUE(textures->load_skinned_texture_sets(sets));
    auto& pages = textures->skinned_pages();
    // Room for one and a half pages of the full size.
    pages.configure({4096, 8 * kTextureMiB});
    for (int frame = 0; frame < 900; ++frame) {
        for (std::uint32_t set = 0; set < sets.size(); ++set)
            pages.request(set, set ? 300.0f : 900.0f);
        pages.update();
        ASSERT_LE(pages.bytes(), pages.limit().budget) << frame;
    }
    EXPECT_GE(pages.view(0)->side, 512u);
    for (std::uint32_t set = 0; set < sets.size(); ++set)
        EXPECT_GE(pages.view(set)->side, kSkinnedPageFloor);
    EXPECT_LE(pages.reserve(), pages.limit().budget);
    const auto settled = pages.bytes();
    for (int frame = 0; frame < 200; ++frame) {
        for (std::uint32_t set = 0; set < sets.size(); ++set)
            pages.request(set, set ? 300.0f : 900.0f);
        pages.update();
        ASSERT_EQ(pages.uploaded(), 0u) << "it must not trade places for ever";
    }
    EXPECT_EQ(pages.bytes(), settled);
}

// The animal that ships has small plates, and they stay where they were.
TEST_F(SkinnedPageGpu, ShippedPlatesStayInTheSharedArray) {
    const std::filesystem::path creature =
        std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "data/textures/creatures/grovestrider";
    ASSERT_TRUE(textures->load_skinned_texture_sets({{creature / "grovestrider_albedo_256.ltex",
                                                      creature / "grovestrider_normal_256.ltex",
                                                      {}}}));
    EXPECT_EQ(textures->skinned_set_layer(0), 0);
    EXPECT_EQ(textures->skinned_pages().bytes(), 0u);
}
} // namespace
