#include "../support/UniqueTempPath.h"
#include "luminumbra_common/authoring/PrefabDigest.h"
#include "rendering/CoverSurface.h"

#include <bit>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <set>
#include <string>
#include <vector>

namespace CoverSurfaceTest {
namespace {
using namespace Luminumbra::Rendering;
using Json = nlohmann::json;
namespace fs = std::filesystem;

std::string Digest(std::string_view text) {
    return Luminumbra::Authoring::Detail::Sha256(
        {reinterpret_cast<const std::uint8_t*>(text.data()), text.size()});
}

class CoverSurfaceFiles : public ::testing::Test {
protected:
    fs::path folder =
        Luminumbra::TestSupport::CreateUniqueTempDirectory("luminumbra_cover_surface_");
    std::set<std::string> parts{"fern", "moss"};
    Json surface;

    void SetUp() override {
        surface = {{"schema", "cover_kit_surface.v1"}, {"pages", {page("fern")}}};
    }
    ~CoverSurfaceFiles() override {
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
    Json page(const std::string& part, unsigned side = 64) {
        Json entry{{"part", part}};
        for (const std::string map : {"base_color", "normal", "orm"})
            entry[map] = image(part + "_" + map + ".ktx2",
                               side,
                               side,
                               static_cast<unsigned>(std::bit_width(side)));
        return entry;
    }
    CoverSurface read(const std::string& text) const {
        return LoadCoverSurface(text, Digest(text), parts, folder);
    }
    void refuses(const std::string& reason, const Json& document) const {
        const auto text = document.dump();
        try {
            (void)read(text);
            FAIL() << "accepted: " << reason;
        } catch (const std::exception& e) {
            EXPECT_NE(std::string_view(e.what()).find(reason), std::string_view::npos) << e.what();
        }
    }
};

TEST_F(CoverSurfaceFiles, AbsentFieldsMeanNoLightNoBackTintAndAHalfCutoff) {
    const auto cover = read(surface.dump());
    ASSERT_EQ(cover.pages.size(), 1u);
    const auto& page = cover.pages.front();
    EXPECT_EQ(cover.side, 64u);
    EXPECT_EQ(page.part, "fern");
    EXPECT_EQ(page.transmittedLight, 0.f);
    EXPECT_EQ(page.transmittedTint, glm::vec3(1));
    EXPECT_EQ(page.backTint, glm::vec3(1));
    EXPECT_EQ(page.alphaCutoff, 0.5f);
    EXPECT_FALSE(page.thicknessInAlpha);
    EXPECT_TRUE(page.doubleSided);
}

TEST_F(CoverSurfaceFiles, ReadsEveryOptionalField) {
    auto& entry = surface["pages"][0];
    entry["transmitted_light"] = 0.6;
    entry["transmitted_tint"] = {0.9, 1, 0.4};
    entry["back_tint"] = {0.8, 0.9, 0.8};
    entry["alpha_cutoff"] = 0.4;
    entry["thickness"] = "orm_alpha";
    entry["double_sided"] = false;
    const auto cover = read(surface.dump());
    const auto& page = cover.pages.front();
    EXPECT_FLOAT_EQ(page.transmittedLight, 0.6f);
    EXPECT_EQ(page.transmittedTint, glm::vec3(0.9f, 1, 0.4f));
    EXPECT_EQ(page.backTint, glm::vec3(0.8f, 0.9f, 0.8f));
    EXPECT_FLOAT_EQ(page.alphaCutoff, 0.4f);
    EXPECT_TRUE(page.thicknessInAlpha);
    EXPECT_FALSE(page.doubleSided);
}

TEST_F(CoverSurfaceFiles, SlotsAreOneBasedAndZeroMeansNoPage) {
    surface["pages"].push_back(page("moss"));
    const auto cover = read(surface.dump());
    EXPECT_EQ(cover.slot("fern"), 1u);
    EXPECT_EQ(cover.slot("moss"), 2u);
    EXPECT_EQ(cover.slot("reed"), 0u);
}

TEST_F(CoverSurfaceFiles, MemoryIsThreeImagesPerPageWithAFullChain) {
    surface["pages"].push_back(page("moss"));
    const auto cover = read(surface.dump());
    EXPECT_EQ(cover.bytes(true), 2u * 3u * 64u * 64u * 4u / 3u);
    EXPECT_EQ(cover.bytes(false), 4 * cover.bytes(true));
}

TEST_F(CoverSurfaceFiles, RefusesWhatTheCheckerRefuses) {
    auto wrong = surface;
    wrong["schema"] = "canopy_kit_surface.v1";
    refuses("unsupported cover surface schema", wrong);
    wrong = surface;
    wrong["pages"][0]["part"] = "ghost";
    refuses("is not a scatter part of the kit", wrong);
    wrong = surface;
    wrong["pages"].push_back(page("fern"));
    refuses("two cover surface page ferns", wrong);
    wrong = surface;
    wrong["pages"] = Json::array();
    refuses("needs 1 to 16 pages", wrong);
    wrong = surface;
    wrong["pages"][0]["emissive"] = Json::object();
    refuses("unexpected kit fields", wrong);
    wrong = surface;
    wrong["pages"][0]["thickness"] = "orm_alpha";
    refuses("has a thickness map but passes no light", wrong);
    wrong = surface;
    wrong["pages"][0]["thickness"] = "map";
    refuses("thickness must be none or orm_alpha", wrong);
    for (const auto& [field, value] :
         std::vector<std::pair<std::string, Json>>{{"transmitted_light", 1.5},
                                                   {"transmitted_tint", Json::array({1, 2, 1})},
                                                   {"back_tint", Json::array({-1, 0, 0})},
                                                   {"alpha_cutoff", 0.0},
                                                   {"alpha_cutoff", 1.0}}) {
        wrong = surface;
        wrong["pages"][0][field] = value;
        refuses(field, wrong);
    }
}

TEST_F(CoverSurfaceFiles, RefusesImagesThatDoNotFit) {
    auto wrong = surface;
    wrong["pages"][0]["normal"]["sha256"] = std::string(64, '0');
    refuses("normal does not match its sha256", wrong);
    wrong = surface;
    wrong["pages"][0]["normal"]["path"] = "../normal.ktx2";
    refuses("normal has an invalid path", wrong);
    wrong = surface;
    wrong["pages"][0]["orm"] = image("o.ktx2", 64, 64, 3);
    refuses("orm has 3 of 7 mip levels", wrong);
    for (const unsigned side : {2u, 48u, 2048u}) {
        wrong = surface;
        wrong["pages"][0]["base_color"] =
            image("c.ktx2", side, side, static_cast<unsigned>(std::bit_width(side)));
        refuses("it must be a square power of two from 4 to 1024 pixels", wrong);
    }
    wrong = surface;
    wrong["pages"][0]["base_color"] = image("c.ktx2", 64, 32, 7);
    refuses("base_color is 64x32", wrong);
    wrong = surface;
    wrong["pages"].push_back(page("moss", 128));
    refuses("every page of a kit shares one side (64)", wrong);
}

TEST_F(CoverSurfaceFiles, RefusesAWrongDocumentDigest) {
    EXPECT_THROW((void)LoadCoverSurface(surface.dump(), std::string(64, '0'), parts, folder),
                 std::invalid_argument);
}

} // namespace
} // namespace CoverSurfaceTest
