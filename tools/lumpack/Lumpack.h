#pragma once

#include <filesystem>
#include <iosfwd>
#include <span>

namespace Luminumbra::Lumpack {

// Arguments exclude the executable name:
//   validate <mod-dir> [<mod-dir> ...]     refuses a package changed after signing
//   sign <mod-dir> <key-file>              writes mod.signature.json with the author's key
//   verify <mod-dir> [<public-key> ...]    valid only if one of these keys signed it
// Emits one JSON object, with diagnostics sorted by UTF-8 path, code and message.
// Returns 0 for valid input, 1 for invalid input or output failure, 2 for usage.
int Run(std::span<const std::filesystem::path> arguments, std::ostream& output);

} // namespace Luminumbra::Lumpack
