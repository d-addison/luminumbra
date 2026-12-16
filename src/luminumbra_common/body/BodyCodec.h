#pragma once

// Canonical bytes for body intent, body state and receipts.
//
// Every field is little-endian, in declared order, with explicit lengths and no
// padding, handles or floating point. Decoding checks every length against the
// remaining input before it allocates, validates every range, and refuses
// trailing bytes. A refused encode or decode never touches the destination.

#include "body/BodyIntent.h"
#include "body/BodyState.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace luminumbra::body {

inline constexpr std::uint8_t kIntentWireVersion = 1;
inline constexpr std::uint8_t kStateWireVersion = 1;
inline constexpr std::uint8_t kReceiptWireVersion = 1;
inline constexpr std::size_t kEncodedKeyBytes = 13;
inline constexpr std::size_t kEncodedReceiptBytes = 23;
inline constexpr std::size_t kMaxReceiptsPerBlock = 4096;

enum class CodecStatus : std::uint8_t {
    Ok = 0,
    TooLarge,
    Truncated,
    TrailingBytes,
    BadVersion,
    BadKey,
    AxisOutOfRange,
    LookOutOfRange,
    TooManyEdges,
    BadEdge,
    BadRange,
    BadOrder,
};

// The first failing field is recorded so a refusal can be pinned exactly.
struct CodecResult {
    CodecStatus status = CodecStatus::Ok;
    const char* field = "";

    [[nodiscard]] bool ok() const noexcept {
        return status == CodecStatus::Ok;
    }
};

// Validates one edge against the verb table (payload combinations, sector,
// module, release rules). Used by both the codec and the ledger.
[[nodiscard]] CodecResult ValidateEdge(const BodyEdge& edge);

[[nodiscard]] std::size_t EncodedEdgeSize(const BodyEdge& edge) noexcept;
[[nodiscard]] std::size_t EncodedIntentSize(const BodyIntentV1& intent) noexcept;

// Checked encode: on failure `out` is unchanged. On success `out` is replaced.
[[nodiscard]] CodecResult EncodeIntent(const BodyIntentV1& intent, std::vector<std::uint8_t>& out);
[[nodiscard]] CodecResult DecodeIntent(std::span<const std::uint8_t> bytes, BodyIntentV1& out);

[[nodiscard]] CodecResult EncodeState(const BodyState& state, std::vector<std::uint8_t>& out);
[[nodiscard]] CodecResult DecodeState(std::span<const std::uint8_t> bytes, BodyState& out);

[[nodiscard]] CodecResult EncodeReceipts(std::span<const EdgeReceipt> receipts,
                                         std::vector<std::uint8_t>& out);
[[nodiscard]] CodecResult DecodeReceipts(std::span<const std::uint8_t> bytes,
                                         std::vector<EdgeReceipt>& out);

// FNV-1a 64-bit over canonical bytes: the repeat-hash used by fixtures.
[[nodiscard]] std::uint64_t HashBytes(std::span<const std::uint8_t> bytes) noexcept;

} // namespace luminumbra::body
