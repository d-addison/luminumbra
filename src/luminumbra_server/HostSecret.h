#pragma once

// The secret of a player that hosts worlds. The credentials of its guests are made from it, so
// a world can remember its guests without holding anything that lets a reader pass for one.

#include "luminumbra_common/net/SessionJoinProtocol.h"

#include <filesystem>
#include <string>

namespace Luminumbra::Server {

// Reads the secret, or makes one in a file that only its owner can read. Two runs that start at
// once get the same one. False with a reason when the file is damaged, a link or no regular file,
// or cannot be written. Such a file is left as it is.
[[nodiscard]] bool OpenHostSecret(const std::filesystem::path& file,
                                  Net::SessionCredential& secret,
                                  std::string& error);

} // namespace Luminumbra::Server
