#include "PlayerKey.h"

#include "luminumbra_common/core/Log.h"
#include "luminumbra_common/net/SessionProof.h"
#include "luminumbra_server/HostSecret.h"

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace Luminumbra::Client {

PlayerKey::PlayerKey(std::filesystem::path file)
    : m_file(std::move(file)) {}

std::optional<Net::SessionCredential> PlayerKey::For(std::string_view seed,
                                                     std::string_view preset) const {
    Net::SessionCredential key{};
    std::string ignored;
    if (!Server::OpenHostSecret(m_file, key, ignored)) {
        LUMINUMBRA_CORE_WARN("Session visit: the player key cannot be used. Hosts will not "
                             "recognise this player. Remove the file to make a new one.");
        return std::nullopt;
    }
    constexpr std::string_view kLabel = "luminumbra visitor";
    std::vector<std::uint8_t> message(kLabel.begin(), kLabel.end());
    for (const auto part : {seed, preset}) {
        message.push_back(0);
        message.insert(message.end(), part.begin(), part.end());
    }
    const auto secret = Net::HmacSha256(key, message);
    Net::WipeSecret(key);
    return secret;
}

} // namespace Luminumbra::Client
