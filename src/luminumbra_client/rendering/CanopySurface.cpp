#include "CanopySurface.h"

#include "luminumbra_common/authoring/KitJson.h"
#include "luminumbra_common/authoring/PrefabDigest.h"
#include "luminumbra_common/core/CaptureContentPaths.h"

#include <algorithm>
#include <bit>
#include <iterator>
#include <optional>
#include <stdexcept>

namespace Luminumbra::Rendering {
namespace {
using Authoring::KitJson::Json;
using Authoring::KitJson::Require;

constexpr auto kMaps = std::to_array<const char*>({"base_color", "normal", "orm"});
constexpr std::uintmax_t kMaxImageBytes = 24u << 20; // An uncompressed 2048 chain is 22 MiB.

// leaves, leaves_0 and bark_0 name the leaves, leaves and trunk meshes.
std::optional<std::size_t> Role(std::string_view material) {
    const auto digit = [](char c) {
        return c >= '0' && c <= '9';
    };
    if (const auto split = material.rfind('_');
        split != std::string_view::npos && split + 1 < material.size() &&
        std::all_of(
            material.begin() + static_cast<std::ptrdiff_t>(split) + 1, material.end(), digit))
        material = material.substr(0, split);
    if (material == "bark")
        return 0;
    for (std::size_t role = 0; role < Canopy::roles.size(); ++role)
        if (material == Canopy::roles[role])
            return role;
    return std::nullopt;
}

std::uint32_t Word(std::span<const std::uint8_t> bytes, std::size_t at) {
    return bytes[at] | static_cast<std::uint32_t>(bytes[at + 1]) << 8 |
           static_cast<std::uint32_t>(bytes[at + 2]) << 16 |
           static_cast<std::uint32_t>(bytes[at + 3]) << 24;
}

std::vector<std::uint8_t>
Image(const Json& entry, const std::filesystem::path& directory, const std::string& what) {
    Authoring::KitJson::Fields(entry, {"path", "sha256"});
    const auto relative = entry.at("path").get<std::string>();
    const std::filesystem::path path(relative);
    Require(!relative.empty() && !path.is_absolute() && path.generic_string() == relative &&
                relative.find_first_of("\\:") == std::string::npos &&
                std::none_of(
                    path.begin(),
                    path.end(),
                    [](const auto& part) { return part.empty() || part == "." || part == ".."; }),
            what + " has an invalid path");
    const auto file = directory / path;
    std::error_code error;
    const auto size = std::filesystem::file_size(file, error);
    Require(!error && size >= 80 && size <= kMaxImageBytes, what + " is missing or oversized");
    Filesystem::ContentInput stream(file, std::ios::binary);
    std::vector<std::uint8_t> bytes{std::istreambuf_iterator<char>(stream), {}};
    Require(bytes.size() == size &&
                Authoring::Detail::Sha256(bytes) == entry.at("sha256").get<std::string>(),
            what + " does not match its sha256");
    constexpr auto magic = std::to_array<std::uint8_t>(
        {0xab, 0x4b, 0x54, 0x58, 0x20, 0x32, 0x30, 0xbb, 0x0d, 0x0a, 0x1a, 0x0a});
    Require(std::equal(magic.begin(), magic.end(), bytes.begin()), what + " is not a KTX2 image");
    return bytes;
}

// The leaf share lives in the normal's length; see --leaf-light in asset_processor.
bool CarriesLight(std::span<const Canopy> trees, std::size_t role) {
    return std::all_of(trees.begin(), trees.end(), [role](const Canopy& tree) {
        return std::ranges::any_of(tree.meshes.front()[role].vertices, [](const auto& vertex) {
            return glm::length(vertex.norm) > 1.f + .5f / 255;
        });
    });
}
} // namespace

std::vector<CanopyPage> LoadCanopySurface(std::string_view document,
                                          std::string_view expectedSha256,
                                          std::span<const Canopy> trees,
                                          const std::filesystem::path& directory) {
    Require(Authoring::Detail::Sha256({reinterpret_cast<const std::uint8_t*>(document.data()),
                                       document.size()}) == expectedSha256,
            "tree surface does not match its sha256");
    const auto root = Authoring::KitJson::Parse(document);
    Authoring::KitJson::Fields(root, {"schema", "pages"});
    Require(root.at("schema") == "canopy_kit_surface.v1", "unsupported tree surface schema");
    const auto& list = root.at("pages");
    Require(list.is_array() && !list.empty(), "a tree surface needs pages");

    const auto used = [trees](std::size_t role) {
        return std::ranges::any_of(trees, [role](const Canopy& tree) { return tree.has(role); });
    };
    std::vector<CanopyPage> pages;
    std::array<std::size_t, Canopy::roles.size()> count{};
    for (const auto& entry : list) {
        Authoring::KitJson::FieldsOptional(
            entry,
            {"material", "base_color", "normal", "orm"},
            {"transmitted_light", "transmitted_tint", "alpha_test", "double_sided"});
        CanopyPage page;
        page.material = entry.at("material").get<std::string>();
        const auto name = "surface page " + page.material;
        const auto role = Role(page.material);
        if (!role)
            throw std::invalid_argument(name +
                                        " must be named after trunk, bark, branches or leaves");
        Require(used(*role), name + " has no mesh in these trees");
        page.role = *role;
        ++count[page.role];
        page.alphaTest = page.doubleSided = page.role == 2;
        if (entry.contains("alpha_test"))
            page.alphaTest = entry.at("alpha_test").get<bool>();
        if (entry.contains("double_sided"))
            page.doubleSided = entry.at("double_sided").get<bool>();
        if (entry.contains("transmitted_light"))
            page.transmittedLight = static_cast<float>(Authoring::KitJson::Number(
                entry.at("transmitted_light"), 0, 1, (name + " transmitted_light").c_str()));
        if (entry.contains("transmitted_tint")) {
            const auto tint = Authoring::KitJson::Vec3(
                entry.at("transmitted_tint"), 0, 1, (name + " transmitted_tint").c_str());
            page.transmittedTint = glm::vec3(tint[0], tint[1], tint[2]);
        }
        Require(page.transmittedLight == 0 || CarriesLight(trees, page.role),
                name + " passes light, but a mesh has no COLOR_0 alpha from --leaf-light");
        for (std::size_t map = 0; map < kMaps.size(); ++map) {
            const auto what = name + " " + kMaps[map];
            page.maps[map] = Image(entry.at(kMaps[map]), directory, what);
            const auto width = Word(page.maps[map], 20);
            const auto height = Word(page.maps[map], 24);
            const auto levels = Word(page.maps[map], 40);
            const auto size = std::to_string(width) + "x" + std::to_string(height);
            Require(width == height && std::has_single_bit(width) && width >= 4 &&
                        width <= CanopyPage::kMaxSide,
                    what + " is " + size +
                        "; it must be a square power of two from 4 to 2048 pixels");
            Require(levels == static_cast<std::uint32_t>(std::bit_width(width)),
                    what + " has " + std::to_string(levels) + " of " +
                        std::to_string(std::bit_width(width)) + " mip levels");
            page.side = std::max(page.side, width);
        }
        pages.push_back(std::move(page));
    }
    for (std::size_t role = 0; role < count.size(); ++role) {
        // Every further page would add one draw for each variant and mesh level.
        Require(count[role] <= 1,
                std::to_string(count[role]) + " surface pages for " + Canopy::roles[role] +
                    "; each mesh takes one, or the forest passes its limit of " +
                    std::to_string(Canopy::kForestDraws) + " draws");
        Require(count[role] == 1 || !used(role),
                std::string("no surface page for ") + Canopy::roles[role]);
    }
    std::ranges::sort(pages, {}, &CanopyPage::role);
    return pages;
}

} // namespace Luminumbra::Rendering
