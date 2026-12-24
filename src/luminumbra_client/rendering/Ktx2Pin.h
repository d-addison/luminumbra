#pragma once

#include <cstdint>
#include <filesystem>
#include <nlohmann/json_fwd.hpp>
#include <span>
#include <string>
#include <vector>

namespace Luminumbra::Rendering {

// Width, height and mip count in the header of a KTX2 file.
struct Ktx2Size {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t levels = 0;
};

// Reads the KTX2 file that `entry` ({"path", "sha256"}) names below `directory`. The path must be
// relative and plain, the size between 80 bytes and `maxBytes`, and the digest must match.
// Throws std::invalid_argument naming `what`.
std::vector<std::uint8_t> ReadKtx2Pin(const nlohmann::json& entry,
                                      const std::filesystem::path& directory,
                                      const std::string& what,
                                      std::uintmax_t maxBytes);

// The header fields of bytes ReadKtx2Pin returned.
Ktx2Size ReadKtx2Size(std::span<const std::uint8_t> bytes);

} // namespace Luminumbra::Rendering
