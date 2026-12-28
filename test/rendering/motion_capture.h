#pragma once

#include "luminumbra_common/core/Environment.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>

namespace Luminumbra::Rendering::Motion {

inline bool SavePlane(const std::filesystem::path& root,
                      const std::string& name,
                      unsigned width,
                      unsigned height,
                      std::span<const std::uint8_t> pixels) {
    std::ofstream stream(root / (name + ".pgm"), std::ios::binary);
    stream << "P5\n" << width << ' ' << height << "\n255\n";
    stream.write(reinterpret_cast<const char*>(pixels.data()),
                 static_cast<std::streamsize>(pixels.size()));
    stream.close();
    return stream.good();
}

} // namespace Luminumbra::Rendering::Motion
