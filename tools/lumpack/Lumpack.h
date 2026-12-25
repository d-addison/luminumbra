#pragma once

#include <filesystem>
#include <iosfwd>
#include <span>

namespace Luminumbra::Lumpack {

// Arguments exclude the executable name. A <mod> is a package folder or an .lmpak archive:
//   validate <mod> [<mod> ...]             refuses a package changed after signing
//   sign <mod> <key-file>                  adds mod.signature.json with the author's key
//   verify <mod> [<public-key> ...]        valid only if one of these keys signed it
//   pack <mod-dir> <new-file>              refuses an existing file
//   unpack <file> <new-dir> [<public-key> ...]  with keys, refuses any other signer
// Emits one JSON object, with diagnostics sorted by UTF-8 path, code and message.
// Returns 0 for valid input, 1 for invalid input or output failure, 2 for usage.
int Run(std::span<const std::filesystem::path> arguments, std::ostream& output);

} // namespace Luminumbra::Lumpack
