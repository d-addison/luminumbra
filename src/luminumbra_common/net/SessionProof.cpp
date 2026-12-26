#include "SessionProof.h"

#include "../authoring/PrefabDigest.h"

#include <monocypher-ed25519.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
// windows.h comes first: bcrypt.h needs its types.
#include <windows.h>

#include <bcrypt.h>
#else
#include <cerrno>
#ifdef __linux__
#include <sys/random.h>
#else
#include <unistd.h>
#endif
#endif

namespace Luminumbra::Net {
namespace {
std::atomic<Detail::RandomSource>& TestRandom() {
    static std::atomic<Detail::RandomSource> source{nullptr};
    return source;
}

bool SystemRandom(std::span<std::uint8_t> bytes) {
#ifdef _WIN32
    return ::BCryptGenRandom(nullptr,
                             bytes.data(),
                             static_cast<ULONG>(bytes.size()),
                             BCRYPT_USE_SYSTEM_PREFERRED_RNG) >= 0;
#elif defined(__linux__)
    while (!bytes.empty()) {
        const auto count = ::getrandom(bytes.data(), bytes.size(), 0);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            return false;
        bytes = bytes.subspan(static_cast<std::size_t>(count));
    }
    return true;
#else
    return ::getentropy(bytes.data(), bytes.size()) == 0;
#endif
}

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

// The label keeps signatures apart from any other use of the same key.
std::vector<std::uint8_t> ProvenMessage(std::string_view label,
                                        SessionProofSide side,
                                        const SessionJoinRequest& request,
                                        const SessionProofContext& context) {
    std::vector<std::uint8_t> message(label.begin(), label.end());
    message.push_back(static_cast<std::uint8_t>(side));
    const auto put = [&](std::span<const std::uint8_t> bytes) {
        message.insert(message.end(), bytes.begin(), bytes.end());
    };
    put(context.link);
    put(context.nonce);
    for (std::size_t i = 0; i < sizeof(std::uint64_t); ++i)
        message.push_back(static_cast<std::uint8_t>(context.world.seed >> (8 * i)));
    // Its size first, so that it cannot run into the request.
    const auto size = static_cast<std::uint32_t>(context.world.preset.size());
    for (std::size_t i = 0; i < sizeof(size); ++i)
        message.push_back(static_cast<std::uint8_t>(size >> (8 * i)));
    message.insert(message.end(), context.world.preset.begin(), context.world.preset.end());
    put(EncodeSessionJoinRequest(request));
    return message;
}
constexpr std::string_view kSignatureLabel = "luminumbra session identity";

struct KeyPair {
    explicit KeyPair(SessionCredential secret) {
        // Clears its copy of the secret.
        crypto_ed25519_key_pair(private_key.data(), public_key.data(), secret.data());
    }
    ~KeyPair() {
        crypto_wipe(private_key.data(), private_key.size());
    }
    KeyPair(const KeyPair&) = delete;
    KeyPair& operator=(const KeyPair&) = delete;

    std::array<std::uint8_t, 64> private_key{};
    SessionIdentity public_key{};
};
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
        const auto digest = Sha256(bytes);
        WipeSecret(std::span(bytes).first(kBlock));
        return digest;
    };
    const auto result = pass(0x5c, pass(0x36, message));
    WipeSecret(padded);
    return result;
}

SessionProof ProveSession(const SessionCredential& credential,
                          SessionProofSide side,
                          const SessionJoinRequest& request,
                          const SessionProofContext& context) {
    return HmacSha256(credential,
                      ProvenMessage("luminumbra session return", side, request, context));
}

SessionIdentity PublicIdentity(const SessionCredential& secret) {
    return KeyPair(secret).public_key;
}

SessionSignature SignSession(const SessionCredential& secret,
                             const SessionJoinRequest& request,
                             const SessionProofContext& context) {
    const KeyPair keys(secret);
    const auto message = ProvenMessage(kSignatureLabel, SessionProofSide::Player, request, context);
    SessionSignature signature{};
    crypto_ed25519_sign(signature.data(), keys.private_key.data(), message.data(), message.size());
    return signature;
}

bool CheckSessionSignature(const SessionSignature& signature,
                           const SessionJoinRequest& request,
                           const SessionProofContext& context) {
    const auto message = ProvenMessage(kSignatureLabel, SessionProofSide::Player, request, context);
    return crypto_ed25519_check(
               signature.data(), request.identity.data(), message.data(), message.size()) == 0;
}

bool SameProof(const SessionProof& a, const SessionProof& b) {
    unsigned difference = 0;
    for (std::size_t i = 0; i < a.size(); ++i)
        difference |= static_cast<unsigned>(a[i] ^ b[i]);
    return difference == 0;
}

std::optional<std::array<std::uint8_t, 32>> TryMakeSessionSecret() {
    std::array<std::uint8_t, 32> secret{};
    const auto test = TestRandom().load();
    if (test ? test(secret) : SystemRandom(secret))
        return secret;
    return std::nullopt;
}

std::array<std::uint8_t, 32> MakeSessionSecret() {
    const auto secret = TryMakeSessionSecret();
    if (!secret)
        throw std::runtime_error("The system gave no random bytes");
    return *secret;
}

void Detail::SetSessionRandomForTests(RandomSource source) {
    TestRandom() = source;
}

void WipeSecret(std::span<std::uint8_t> secret) {
    crypto_wipe(secret.data(), secret.size());
}

} // namespace Luminumbra::Net
