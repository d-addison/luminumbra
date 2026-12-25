#include "Ktx2Pin.h"

#include "luminumbra_common/authoring/KitJson.h"
#include "luminumbra_common/authoring/PrefabDigest.h"
#include "luminumbra_common/core/CaptureContentPaths.h"

#include <algorithm>
#include <array>
#include <iterator>

namespace Luminumbra::Rendering {
namespace {
using Authoring::KitJson::Json;
using Authoring::KitJson::Require;

std::uint32_t Word(std::span<const std::uint8_t> bytes, std::size_t at) {
    return bytes[at] | static_cast<std::uint32_t>(bytes[at + 1]) << 8 |
           static_cast<std::uint32_t>(bytes[at + 2]) << 16 |
           static_cast<std::uint32_t>(bytes[at + 3]) << 24;
}
} // namespace

std::vector<std::uint8_t> ReadKtx2Pin(const Json& entry,
                                      const std::filesystem::path& directory,
                                      const std::string& what,
                                      std::uintmax_t maxBytes) {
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
    Require(!error && size >= 80 && size <= maxBytes, what + " is missing or oversized");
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

Ktx2Size ReadKtx2Size(std::span<const std::uint8_t> bytes) {
    return {Word(bytes, 20), Word(bytes, 24), Word(bytes, 40)};
}

} // namespace Luminumbra::Rendering
