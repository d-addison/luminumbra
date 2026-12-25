#include "LockstepResume.h"

#include <algorithm>
#include <span>
#include <string_view>
#include <type_traits>

namespace Luminumbra::Net {
namespace {
constexpr std::size_t kHeader = 5;
constexpr std::size_t kRequestBytes = 2 + 4 + 4 + 8 + 8 + 32;
static_assert(kHeader + kRequestBytes <= kLockstepResumeFrameBytes);

template<typename T>
void Put(std::vector<std::uint8_t>& out, T value) {
    static_assert(std::is_unsigned_v<T>);
    for (std::size_t i = 0; i < sizeof(T); ++i)
        out.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
}

template<typename T>
T Take(std::span<const std::uint8_t>& in) {
    static_assert(std::is_unsigned_v<T>);
    T value = 0;
    for (std::size_t i = 0; i < sizeof(T); ++i)
        value = static_cast<T>(value | static_cast<T>(static_cast<T>(in[i]) << (8 * i)));
    in = in.subspan(sizeof(T));
    return value;
}

// The frame of the lockstep protocol: type, payload length, payload.
std::vector<std::uint8_t> Frame(MessageType type, std::span<const std::uint8_t> payload) {
    std::vector<std::uint8_t> out{static_cast<std::uint8_t>(type)};
    out.reserve(kHeader + payload.size());
    Put(out, static_cast<std::uint32_t>(payload.size()));
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

// Empty unless the frame is exactly one message of this type and size.
std::span<const std::uint8_t>
Open(const std::vector<std::uint8_t>& frame, MessageType type, std::size_t bytes) {
    if (frame.size() != kHeader + bytes || frame[0] != static_cast<std::uint8_t>(type))
        return {};
    auto rest = std::span(frame).subspan(1);
    if (Take<std::uint32_t>(rest) != bytes)
        return {};
    return rest;
}

template<typename Secret>
bool OpenSecret(const std::vector<std::uint8_t>& frame, MessageType type, Secret& out) {
    const auto payload = Open(frame, type, out.size());
    if (payload.empty())
        return false;
    std::ranges::copy(payload, out.begin());
    return true;
}

void Append(std::vector<std::uint8_t>& out, std::span<const std::uint8_t> bytes) {
    out.insert(out.end(), bytes.begin(), bytes.end());
}
} // namespace

std::vector<std::uint8_t> EncodeLockstepTicket(const SessionCredential& ticket) {
    return Frame(MessageType::Ticket, ticket);
}

bool DecodeLockstepTicket(const std::vector<std::uint8_t>& frame, SessionCredential& ticket) {
    return OpenSecret(frame, MessageType::Ticket, ticket);
}

std::vector<std::uint8_t> EncodeLockstepResumeRequest(const LockstepResumeRequest& request) {
    std::vector<std::uint8_t> payload;
    payload.reserve(kRequestBytes);
    Put(payload, kLockstepResumeVersion);
    Put(payload, request.client_id);
    Put(payload, request.epoch);
    Put(payload, request.agreed_tick);
    Put(payload, request.confirmed_tick);
    Append(payload, request.nonce);
    return Frame(MessageType::ResumeRequest, payload);
}

bool DecodeLockstepResumeRequest(const std::vector<std::uint8_t>& frame,
                                 LockstepResumeRequest& request) {
    auto payload = Open(frame, MessageType::ResumeRequest, kRequestBytes);
    if (payload.empty() || Take<std::uint16_t>(payload) != kLockstepResumeVersion)
        return false;
    request.client_id = Take<std::uint32_t>(payload);
    request.epoch = Take<std::uint32_t>(payload);
    request.agreed_tick = Take<std::uint64_t>(payload);
    request.confirmed_tick = Take<std::uint64_t>(payload);
    std::ranges::copy(payload, request.nonce.begin());
    return true;
}

std::vector<std::uint8_t> EncodeLockstepResumeProof(const SessionProof& proof) {
    return Frame(MessageType::ResumeProof, proof);
}

bool DecodeLockstepResumeProof(const std::vector<std::uint8_t>& frame, SessionProof& proof) {
    return OpenSecret(frame, MessageType::ResumeProof, proof);
}

SessionCredential LockstepSessionKey(const SessionCredential& lower,
                                     const SessionCredential& higher) {
    constexpr std::string_view kLabel = "luminumbra lockstep key";
    std::vector<std::uint8_t> message(kLabel.begin(), kLabel.end());
    Append(message, higher);
    return HmacSha256(lower, message);
}

SessionProof ProveLockstepResume(const SessionCredential& key,
                                 const LockstepResumeRequest& prover,
                                 const LockstepResumeRequest& other) {
    constexpr std::string_view kLabel = "luminumbra lockstep resume";
    std::vector<std::uint8_t> message(kLabel.begin(), kLabel.end());
    Append(message, EncodeLockstepResumeRequest(prover));
    Append(message, EncodeLockstepResumeRequest(other));
    return HmacSha256(key, message);
}

} // namespace Luminumbra::Net
