#include "SessionProof.h"

#include "../authoring/PrefabDigest.h"

#include <algorithm>
#include <array>
#include <random>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Net {
namespace {
SessionProof Sha256(std::span<const std::uint8_t> bytes) {
    const std::string text = Authoring::Detail::Sha256(bytes);
    const auto digit = [](char c) {
        return static_cast<unsigned>(c <= '9' ? c - '0' : c - 'a' + 10);
    };
    SessionProof digest{};
    for (std::size_t i = 0; i < digest.size(); ++i)
        digest[i] = static_cast<std::uint8_t>(digit(text[2 * i]) << 4 | digit(text[2 * i + 1]));
    return digest;
}
} // namespace

SessionProof HmacSha256(std::span<const std::uint8_t> key, std::span<const std::uint8_t> message) {
    constexpr std::size_t kBlock = 64;
    std::array<std::uint8_t, kBlock> padded{};
    if (key.size() > kBlock)
        std::ranges::copy(Sha256(key), padded.begin());
    else
        std::ranges::copy(key, padded.begin());
    const auto pass = [&](std::uint8_t pad, std::span<const std::uint8_t> data) {
        std::vector<std::uint8_t> bytes;
        bytes.reserve(kBlock + data.size());
        for (const auto byte : padded)
            bytes.push_back(static_cast<std::uint8_t>(byte ^ pad));
        bytes.insert(bytes.end(), data.begin(), data.end());
        return Sha256(bytes);
    };
    return pass(0x5c, pass(0x36, message));
}

SessionProof ProveSession(const SessionCredential& credential,
                          SessionProofSide side,
                          const SessionJoinRequest& request,
                          const SessionNonce& host_nonce) {
    constexpr std::string_view kLabel = "luminumbra session return";
    std::vector<std::uint8_t> message(kLabel.begin(), kLabel.end());
    message.push_back(static_cast<std::uint8_t>(side));
    const auto frame = EncodeSessionJoinRequest(request);
    message.insert(message.end(), frame.begin(), frame.end());
    message.insert(message.end(), host_nonce.begin(), host_nonce.end());
    return HmacSha256(credential, message);
}

bool SameProof(const SessionProof& a, const SessionProof& b) {
    unsigned difference = 0;
    for (std::size_t i = 0; i < a.size(); ++i)
        difference |= static_cast<unsigned>(a[i] ^ b[i]);
    return difference == 0;
}

std::array<std::uint8_t, 32> MakeSessionSecret() {
    std::array<std::uint8_t, 32> secret{};
    std::random_device entropy;
    for (std::size_t i = 0; i < secret.size(); i += 4) {
        const std::uint32_t word = entropy();
        for (std::size_t byte = 0; byte < 4; ++byte)
            secret[i + byte] = static_cast<std::uint8_t>(word >> (8 * byte));
    }
    return secret;
}

} // namespace Luminumbra::Net
