#pragma once

// Lets hosts recognise this copy of the game, at any address. The key is random and made here: it
// says nothing about the player or the computer. It never leaves the computer and must not reach
// a log. Each world, by its seed and preset, sees another identity. Two hosts can find out that they
// had the same visitor only when their worlds have the same seed and preset.

#include "luminumbra_common/net/SessionJoinProtocol.h"

#include <filesystem>
#include <optional>
#include <string_view>

namespace Luminumbra::Client {

class PlayerKey {
public:
    // Nothing is read or written before the first visit.
    explicit PlayerKey(std::filesystem::path file);

    // The secret for SessionJoinClientConfig::identity. Empty when the key file is damaged or
    // cannot be made: the player can visit then, but only as somebody new each time.
    [[nodiscard]] std::optional<Net::SessionCredential> For(std::string_view seed,
                                                            std::string_view preset) const;

private:
    std::filesystem::path m_file;
};

} // namespace Luminumbra::Client
