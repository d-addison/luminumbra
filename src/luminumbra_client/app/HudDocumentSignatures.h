#pragma once

#include <cstdint>
#include <string>

namespace Luminumbra::Client::App {

// Clears every cached signature when the UI document generation changed since the last call,
// so text cached for a destroyed document is rewritten into its replacement. Returns true if it
// cleared.
template<typename... Signatures>
bool InvalidateHudSignaturesOnDocumentChange(std::uint64_t& seen_generation,
                                             std::uint64_t current_generation,
                                             Signatures&... signatures) {
    if (seen_generation == current_generation) {
        return false;
    }
    seen_generation = current_generation;
    (signatures.clear(), ...);
    return true;
}

} // namespace Luminumbra::Client::App
