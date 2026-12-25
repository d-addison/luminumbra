#include "CoverSurface.h"

#include "Ktx2Pin.h"
#include "luminumbra_common/authoring/KitJson.h"
#include "luminumbra_common/authoring/PrefabDigest.h"

#include <algorithm>
#include <bit>
#include <stdexcept>

namespace Luminumbra::Rendering {
namespace {
using Authoring::KitJson::Json;
using Authoring::KitJson::Require;

constexpr auto kMaps = std::to_array<const char*>({"base_color", "normal", "orm"});
constexpr std::uintmax_t kMaxImageBytes = 8u << 20; // An uncompressed 1024 chain is 5.5 MiB.

glm::vec3 Tint(const Json& value, const std::string& name) {
    const auto tint = Authoring::KitJson::Vec3(value, 0, 1, name.c_str());
    return {tint[0], tint[1], tint[2]};
}

void ReadFields(const Json& entry, const std::string& name, CoverPage& page) {
    if (entry.contains("transmitted_light"))
        page.transmittedLight = static_cast<float>(Authoring::KitJson::Number(
            entry.at("transmitted_light"), 0, 1, (name + " transmitted_light").c_str()));
    if (entry.contains("transmitted_tint"))
        page.transmittedTint = Tint(entry.at("transmitted_tint"), name + " transmitted_tint");
    if (entry.contains("back_tint"))
        page.backTint = Tint(entry.at("back_tint"), name + " back_tint");
    if (entry.contains("alpha_cutoff"))
        page.alphaCutoff = static_cast<float>(Authoring::KitJson::Number(
            entry.at("alpha_cutoff"), 0.05, 0.95, (name + " alpha_cutoff").c_str()));
    if (entry.contains("thickness")) {
        const auto& kind = entry.at("thickness");
        Require(kind.is_string() && (kind == "none" || kind == "orm_alpha"),
                name + " thickness must be none or orm_alpha");
        page.thicknessInAlpha = kind == "orm_alpha";
    }
    if (entry.contains("double_sided")) {
        Require(entry.at("double_sided").is_boolean(), name + " double_sided must be a boolean");
        page.doubleSided = entry.at("double_sided").get<bool>();
    }
    Require(!page.thicknessInAlpha || page.transmittedLight > 0,
            name + " has a thickness map but passes no light");
}
} // namespace

std::uint32_t CoverSurface::slot(std::string_view part) const {
    const auto found = std::ranges::find(pages, part, &CoverPage::part);
    return found == pages.end() ? 0 : static_cast<std::uint32_t>(found - pages.begin()) + 1;
}

std::size_t CoverSurface::bytes(bool blockCompressed) const {
    return pages.size() * kMaps.size() * side * side * 4 / 3 * (blockCompressed ? 1 : 4);
}

CoverSurface LoadCoverSurface(std::string_view document,
                              std::string_view expectedSha256,
                              const std::set<std::string>& scatterParts,
                              const std::filesystem::path& directory) {
    Require(Authoring::Detail::Sha256({reinterpret_cast<const std::uint8_t*>(document.data()),
                                       document.size()}) == expectedSha256,
            "cover surface does not match its sha256");
    const auto root = Authoring::KitJson::Parse(document);
    Authoring::KitJson::Fields(root, {"schema", "pages"});
    Require(root.at("schema") == "cover_kit_surface.v1", "unsupported cover surface schema");
    const auto& list = root.at("pages");
    Require(list.is_array() && !list.empty() && list.size() <= CoverPage::kMaxPages,
            "a cover surface needs 1 to " + std::to_string(CoverPage::kMaxPages) + " pages");
    CoverSurface surface;
    for (const auto& entry : list) {
        Authoring::KitJson::FieldsOptional(entry,
                                           {"part", "base_color", "normal", "orm"},
                                           {"transmitted_light",
                                            "transmitted_tint",
                                            "back_tint",
                                            "alpha_cutoff",
                                            "thickness",
                                            "double_sided"});
        CoverPage page;
        page.part = entry.at("part").get<std::string>();
        const auto name = "cover surface page " + page.part;
        Require(scatterParts.contains(page.part), name + " is not a scatter part of the kit");
        Require(surface.slot(page.part) == 0, "two " + name + "s");
        ReadFields(entry, name, page);
        for (std::size_t map = 0; map < kMaps.size(); ++map) {
            const auto what = name + " " + kMaps[map];
            page.maps[map] = ReadKtx2Pin(entry.at(kMaps[map]), directory, what, kMaxImageBytes);
            const auto [width, height, levels] = ReadKtx2Size(page.maps[map]);
            Require(width == height && std::has_single_bit(width) && width >= CoverPage::kMinSide &&
                        width <= CoverPage::kMaxSide,
                    what + " is " + std::to_string(width) + "x" + std::to_string(height) +
                        "; it must be a square power of two from " +
                        std::to_string(CoverPage::kMinSide) + " to " +
                        std::to_string(CoverPage::kMaxSide) + " pixels");
            Require(levels == static_cast<std::uint32_t>(std::bit_width(width)),
                    what + " has " + std::to_string(levels) + " of " +
                        std::to_string(std::bit_width(width)) + " mip levels");
            Require(surface.side == 0 || surface.side == width,
                    what + " is " + std::to_string(width) +
                        " pixels wide; every page of a kit shares one side (" +
                        std::to_string(surface.side) + ")");
            surface.side = width;
        }
        surface.pages.push_back(std::move(page));
    }
    return surface;
}

} // namespace Luminumbra::Rendering
