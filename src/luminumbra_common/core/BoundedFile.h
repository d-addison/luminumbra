#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <istream>
#include <limits>
#include <string>
#include <system_error>
#include <utility>

namespace Luminumbra::Filesystem {

// Never follow growth past the admitted size. Reject shrinkage and trailing bytes too.
inline bool ReadExactImage(std::istream& stream, std::uintmax_t size, std::string& out) {
    if (!stream || size > (std::numeric_limits<std::size_t>::max)() ||
        size > static_cast<std::uintmax_t>((std::numeric_limits<std::streamsize>::max)())) {
        return false;
    }
    std::string data(static_cast<std::size_t>(size), '\0');
    if (!stream.read(data.data(), static_cast<std::streamsize>(size)) ||
        stream.peek() != std::char_traits<char>::eof() || stream.bad()) {
        return false;
    }
    out = std::move(data);
    return true;
}

inline bool
ReadBoundedFile(const std::filesystem::path& path, std::uintmax_t limit, std::string& out) {
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec || size > limit) {
        return false;
    }
    std::ifstream stream(path, std::ios::binary);
    return ReadExactImage(stream, size, out);
}

} // namespace Luminumbra::Filesystem
