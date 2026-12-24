#include "../support/UniqueTempPath.h"
#include "canopy_fixture.h"
#include "luminumbra_common/authoring/PrefabDigest.h"
#include "rendering/CanopySurface.h"

#include <bit>
#include <gtest/gtest.h>
#include <limits>
#include <nlohmann/json.hpp>
#include <vector>

namespace CanopyTest {
namespace {
using namespace Luminumbra::Rendering;
using Json = nlohmann::json;

std::string Digest(std::string_view text) {
    return Luminumbra::Authoring::Detail::Sha256(
        {reinterpret_cast<const std::uint8_t*>(text.data()), text.size()});
}

class CanopySurface : public ::testing::Test {
protected:
    fs::path folder =
        Luminumbra::TestSupport::CreateUniqueTempDirectory("luminumbra_canopy_surface_");
    std::vector<Canopy> trees{Load()};
    Json surface;

    void SetUp() override {
        // The importer stores the light a leaf passes as extra length of its normal.
        for (auto& vertex : trees.front().meshes[0][2].vertices)
            vertex.norm *= 1.5f;
        surface = {{"schema", "canopy_kit_surface.v1"},
                   {"pages", {page("trunk"), page("branches"), page("leaves_0")}}};
    }
    ~CanopySurface() override {
        std::error_code error;
        fs::remove_all(folder, error);
    }
    // Only the KTX2 header matters here. The renderer decodes the rest.
    Json image(const std::string& name, unsigned width, unsigned height, unsigned levels) {
        std::string bytes(80, '\0');
        bytes.replace(0, 12, "\xabKTX 20\xbb\r\n\x1a\n", 12);
        const auto word = [&bytes](std::size_t at, unsigned value) {
            for (std::size_t i = 0; i < 4; ++i)
                bytes[at + i] = static_cast<char>(value >> (8 * i));
        };
        word(20, width);
        word(24, height);
        word(40, levels);
        std::ofstream(folder / name, std::ios::binary) << bytes;
        return {{"path", name}, {"sha256", Digest(bytes)}};
    }
    Json page(const std::string& material, unsigned side = 64) {
        Json entry{{"material", material}};
        for (const std::string map : {"base_color", "normal", "orm"})
            entry[map] = image(material + "_" + map + ".ktx2",
                               side,
                               side,
                               static_cast<unsigned>(std::bit_width(side)));
        return entry;
    }
    std::vector<CanopyPage> read(const std::string& text) const {
        return LoadCanopySurface(text, Digest(text), trees, folder);
    }
    void refuses(const std::string& reason, const Json& document) const {
        refuses_text(reason, document.dump());
    }
    void refuses_text(const std::string& reason, const std::string& text) const {
        try {
            (void)read(text);
            FAIL() << "accepted: " << reason;
        } catch (const std::exception& e) {
            EXPECT_NE(std::string_view(e.what()).find(reason), std::string_view::npos) << e.what();
        }
    }
};

TEST_F(CanopySurface, AbsentLightFieldsMeanNoLightAndWhite) {
    const auto pages = read(surface.dump());
    ASSERT_EQ(pages.size(), 3u);
    for (std::size_t role = 0; role < pages.size(); ++role) {
        EXPECT_EQ(pages[role].role, role);
        EXPECT_EQ(pages[role].side, 64u);
        EXPECT_EQ(pages[role].transmittedLight, 0.f);
        EXPECT_EQ(pages[role].transmittedTint, glm::vec3(1));
        EXPECT_EQ(pages[role].alphaTest, role == 2);
        EXPECT_EQ(pages[role].doubleSided, role == 2);
        for (const auto& map : pages[role].maps)
            EXPECT_EQ(map.size(), 80u);
    }
}

TEST_F(CanopySurface, ReadsLightOfAnyValueInRange) {
    for (const float share : {0.f, .3f, 1.f}) {
        surface["pages"][2]["transmitted_light"] = share;
        surface["pages"][2]["transmitted_tint"] = {.25, 1, 0};
        const auto leaves = read(surface.dump())[2];
        EXPECT_FLOAT_EQ(leaves.transmittedLight, share);
        EXPECT_EQ(leaves.transmittedTint, glm::vec3(.25f, 1, 0));
    }
}

// Kit builds write their receipt under the shorter name.
TEST_F(CanopySurface, RefusesABuildReceipt) {
    surface["schema"] = "canopy_surface.v1";
    refuses("unsupported tree surface schema", surface);
}

TEST_F(CanopySurface, RefusesLightOutsideItsRange) {
    const auto with = [this](const char* field, const Json& value) {
        auto changed = surface;
        changed["pages"][2][field] = value;
        return changed;
    };
    for (const Json& value : {Json(-.01), Json(1.01), Json("0.5"), Json(nullptr), Json(true)})
        refuses("transmitted_light", with("transmitted_light", value));
    for (const Json& value : {Json({1, 1}),
                              Json({1, 1, 1, 1}),
                              Json({1, -.1, 1}),
                              Json({1, 1.1, 1}),
                              Json({1, nullptr, 1}),
                              Json(1)})
        refuses("transmitted_tint", with("transmitted_tint", value));
    // A number too large for a double is the only way JSON can spell infinity.
    auto text = with("transmitted_light", .5).dump();
    text.replace(text.find("0.5"), 3, "1e999");
    EXPECT_ANY_THROW((void)read(text));
}

TEST_F(CanopySurface, LightNeedsTheShareInTheMesh) {
    surface["pages"][2]["transmitted_light"] = .5;
    trees.push_back(Load());
    refuses("--leaf-light", surface);
}

TEST_F(CanopySurface, EveryMeshHasOnePage) {
    auto changed = surface;
    changed["pages"].push_back(page("leaves_1"));
    refuses("2 surface pages for leaves", changed);
    refuses("24 draws", changed);
    changed = surface;
    changed["pages"].erase(0);
    refuses("no surface page for trunk", changed);
    changed = surface;
    changed["pages"].push_back(page("flowers"));
    refuses("flowers must be named after", changed);
    // The kit joined its branches to the trunk, so a page for them has no mesh.
    for (auto& level : trees.front().meshes)
        level[1] = {};
    refuses("branches has no mesh", surface);
    surface["pages"].erase(1);
    EXPECT_EQ(read(surface.dump()).size(), 2u);
}

TEST_F(CanopySurface, NamesTheSizeThatIsOverTheLimit) {
    surface["pages"][2] = page("leaves_0", 2048);
    EXPECT_EQ(read(surface.dump())[2].side, 2048u);
    surface["pages"][2] = page("leaves_0", 4096);
    refuses("4096x4096", surface);
    surface["pages"][2] = page("leaves_0", 2048);
    surface["pages"][2]["orm"] = image("bad.ktx2", 512, 256, 10);
    refuses("512x256", surface);
    surface["pages"][2]["orm"] = image("bad.ktx2", 512, 512, 1);
    refuses("1 of 10 mip levels", surface);
}

TEST_F(CanopySurface, RefusesDamagedAndEscapingFiles) {
    auto changed = surface;
    changed["pages"][0]["normal"]["sha256"] = std::string(64, '0');
    refuses("does not match its sha256", changed);
    changed = surface;
    changed["pages"][0]["normal"]["path"] = "../trunk_normal.ktx2";
    refuses("invalid path", changed);
    changed = surface;
    changed["pages"][0]["normal"]["path"] = "missing.ktx2";
    refuses("missing or oversized", changed);
    const auto text = surface.dump();
    EXPECT_THROW((void)LoadCanopySurface(text, std::string(64, '0'), trees, folder),
                 std::invalid_argument);
}
} // namespace
} // namespace CanopyTest
