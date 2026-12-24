#pragma once

#include "IntegerPrimitives.h"

#include <iomanip>
#include <locale>
#include <sstream>
#include <string>
#include <string_view>

namespace Luminumbra::Core {

// Diagnostic and extension slots omit empty state. Populated slots use the
// same fixed-width FNV-1a representation as persistence's StableChecksum.
inline std::string CanonicalStateHash(std::string_view bytes) {
    if (bytes.empty()) {
        return {};
    }
    std::ostringstream stream;
    stream.imbue(std::locale::classic());
    stream << std::hex << std::setw(16) << std::setfill('0')
           << Fnv1a64(bytes.data(), bytes.size(), kFnv1a64StandardBasis);
    return stream.str();
}

} // namespace Luminumbra::Core
