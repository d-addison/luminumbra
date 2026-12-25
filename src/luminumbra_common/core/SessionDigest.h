#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <type_traits>

namespace Luminumbra::Core {

// Fast binary digest for the multiplayer session check, and nothing else.
//
// The host and every guest exchange one 64-bit value every few ticks to prove that their
// worlds are equal. That value only has to be equal across peers running the same build, so
// it does not need the canonical JSON text that saves, replays, checkpoints and golden world
// hashes are built from (those keep their bytes and are not touched by this class).
//
// The value is XXH64 (Yann Collet's xxHash, BSD-2-Clause; the algorithm and its constants are
// public) over a byte stream defined entirely by the calls made on this object:
//   * every integer is written as little-endian bytes of its own width,
//   * arrays are written as a u64 element count followed by the packed elements,
//   * strings are written as a u64 byte count followed by the bytes,
//   * floating point values are written as their IEEE-754 bit pattern, see CanonicalBits,
//   * Label() writes a fixed ASCII domain tag so that two fields cannot swap contents.
// The stream is cut into 32-byte stripes by the algorithm, so splitting a write across several
// calls never changes the result. Nothing depends on struct padding, pointer order, hash-map
// order, thread count or host endianness. The result is a pure function of the byte stream.
class SessionDigest {
public:
    explicit SessionDigest(std::uint64_t seed = 0) noexcept
        : m_seed(seed)
        , m_v{seed + kPrime1 + kPrime2, seed + kPrime2, seed, seed - kPrime1} {}

    // Raw bytes, exactly as given.
    void Bytes(const void* data, std::size_t size) noexcept {
        const auto* input = static_cast<const unsigned char*>(data);
        m_total += size;
        if (m_filled + size < kStripe) {
            if (size != 0)
                std::memcpy(m_buffer.data() + m_filled, input, size);
            m_filled += size;
            return;
        }
        if (m_filled != 0) {
            const std::size_t fill = kStripe - m_filled;
            std::memcpy(m_buffer.data() + m_filled, input, fill);
            Stripe(m_buffer.data());
            input += fill;
            size -= fill;
            m_filled = 0;
        }
        while (size >= kStripe) {
            Stripe(input);
            input += kStripe;
            size -= kStripe;
        }
        if (size != 0)
            std::memcpy(m_buffer.data(), input, size);
        m_filled = size;
    }

    void U8(std::uint8_t value) noexcept {
        Bytes(&value, 1);
    }
    void Bool(bool value) noexcept {
        U8(value ? 1 : 0);
    }
    void U32(std::uint32_t value) noexcept {
        const auto little = ToLittle(value);
        Bytes(&little, sizeof little);
    }
    void I32(std::int32_t value) noexcept {
        U32(static_cast<std::uint32_t>(value));
    }
    void U64(std::uint64_t value) noexcept {
        const auto little = ToLittle(value);
        Bytes(&little, sizeof little);
    }
    void I64(std::int64_t value) noexcept {
        U64(static_cast<std::uint64_t>(value));
    }
    void F32(float value) noexcept {
        U32(CanonicalBits(value));
    }
    void F64(double value) noexcept {
        U64(CanonicalBits(value));
    }

    // Up to eight ASCII characters, written as one fixed-width word.
    template<std::size_t N>
    void Label(const char (&text)[N]) noexcept {
        static_assert(N <= 9, "a label is at most eight characters");
        std::uint64_t word = 0;
        for (std::size_t index = 0; index + 1 < N; ++index)
            word |= static_cast<std::uint64_t>(static_cast<unsigned char>(text[index]))
                    << (8 * index);
        U64(word);
    }

    void String(std::string_view text) noexcept {
        U64(text.size());
        Bytes(text.data(), text.size());
    }

    // Count, then the packed elements. Returns the number of elements digested.
    template<class T>
    std::size_t Array(const T* data, std::size_t count) noexcept {
        static_assert(std::is_arithmetic_v<T>, "arrays of numbers only");
        U64(count);
        constexpr std::size_t kBlock = 2048 / sizeof(T);
        if constexpr (sizeof(T) == 1 || (std::endian::native == std::endian::little &&
                                         !std::is_floating_point_v<T>)) {
            Bytes(data, count * sizeof(T));
        } else {
            // Floats are canonicalised and big-endian hosts swapped in small blocks that stay in
            // the L1 cache, so the digest stays one pass over the data.
            std::array<Word<T>, kBlock> block;
            for (std::size_t first = 0; first < count; first += kBlock) {
                const std::size_t length = count - first < kBlock ? count - first : kBlock;
                for (std::size_t index = 0; index < length; ++index)
                    block[index] = ToLittle(Bits(data[first + index]));
                Bytes(block.data(), length * sizeof(T));
            }
        }
        return count;
    }

    // Bytes folded so far. Deterministic work measure; independent of timing and threads.
    [[nodiscard]] std::uint64_t Length() const noexcept {
        return m_total;
    }

    // The digest of everything written so far. Does not consume the stream.
    [[nodiscard]] std::uint64_t Finish() const noexcept {
        std::uint64_t hash;
        if (m_total >= kStripe) {
            hash = std::rotl(m_v[0], 1) + std::rotl(m_v[1], 7) + std::rotl(m_v[2], 12) +
                   std::rotl(m_v[3], 18);
            for (const auto lane : m_v)
                hash = Merge(hash, lane);
        } else {
            hash = m_seed + kPrime5;
        }
        hash += m_total;
        const unsigned char* tail = m_buffer.data();
        std::size_t left = m_filled;
        for (; left >= 8; left -= 8, tail += 8) {
            hash ^= Round(0, Read<std::uint64_t>(tail));
            hash = std::rotl(hash, 27) * kPrime1 + kPrime4;
        }
        if (left >= 4) {
            hash ^= static_cast<std::uint64_t>(Read<std::uint32_t>(tail)) * kPrime1;
            hash = std::rotl(hash, 23) * kPrime2 + kPrime3;
            tail += 4;
            left -= 4;
        }
        for (; left != 0; --left, ++tail) {
            hash ^= static_cast<std::uint64_t>(*tail) * kPrime5;
            hash = std::rotl(hash, 11) * kPrime1;
        }
        hash ^= hash >> 33;
        hash *= kPrime2;
        hash ^= hash >> 29;
        hash *= kPrime3;
        hash ^= hash >> 32;
        return hash;
    }

    // Floats compare by bit pattern, with two rules written down here because the canonical
    // JSON text this replaces behaves differently:
    //   * -0.0 and +0.0 stay different (the text spells them "-0.0" and "0.0" too).
    //   * Every NaN, whatever its sign and payload, becomes the one quiet NaN. The text printed
    //     every NaN as null, and payload bits are not portable across compilers and CPUs, so
    //     hosts that disagree only on a payload must not look desynchronised. Infinities keep
    //     their own bits, which is finer than the text (it printed them as null too).
    [[nodiscard]] static constexpr std::uint32_t CanonicalBits(float value) noexcept {
        const auto bits = std::bit_cast<std::uint32_t>(value);
        return (bits & 0x7fffffffu) > 0x7f800000u ? 0x7fc00000u : bits;
    }
    [[nodiscard]] static constexpr std::uint64_t CanonicalBits(double value) noexcept {
        const auto bits = std::bit_cast<std::uint64_t>(value);
        return (bits & 0x7fffffffffffffffull) > 0x7ff0000000000000ull ? 0x7ff8000000000000ull
                                                                      : bits;
    }

private:
    template<class T>
    using Word = std::conditional_t<
        sizeof(T) == 8,
        std::uint64_t,
        std::conditional_t<sizeof(T) == 4,
                           std::uint32_t,
                           std::conditional_t<sizeof(T) == 2, std::uint16_t, std::uint8_t>>>;

    // The unsigned word whose little-endian bytes represent one array element.
    template<class T>
    [[nodiscard]] static constexpr Word<T> Bits(T value) noexcept {
        if constexpr (std::is_floating_point_v<T>)
            return CanonicalBits(value);
        else
            return static_cast<Word<T>>(value);
    }

    static constexpr std::size_t kStripe = 32;
    static constexpr std::uint64_t kPrime1 = 11400714785074694791ull;
    static constexpr std::uint64_t kPrime2 = 14029467366897019727ull;
    static constexpr std::uint64_t kPrime3 = 1609587929392839161ull;
    static constexpr std::uint64_t kPrime4 = 9650029242287828579ull;
    static constexpr std::uint64_t kPrime5 = 2870177450012600261ull;

    template<class Integer>
    [[nodiscard]] static constexpr Integer ToLittle(Integer value) noexcept {
        if constexpr (std::endian::native == std::endian::little || sizeof(Integer) == 1) {
            return value;
        } else {
            Integer swapped = 0;
            for (std::size_t index = 0; index < sizeof(Integer); ++index) {
                swapped = static_cast<Integer>((swapped << 8) | (value & 0xffu));
                value = static_cast<Integer>(value >> 8);
            }
            return swapped;
        }
    }
    template<class Integer>
    [[nodiscard]] static Integer Read(const unsigned char* at) noexcept {
        Integer value;
        std::memcpy(&value, at, sizeof value);
        return ToLittle(value);
    }
    [[nodiscard]] static std::uint64_t Round(std::uint64_t lane, std::uint64_t input) noexcept {
        return std::rotl(lane + input * kPrime2, 31) * kPrime1;
    }
    [[nodiscard]] static std::uint64_t Merge(std::uint64_t hash, std::uint64_t lane) noexcept {
        return (hash ^ Round(0, lane)) * kPrime1 + kPrime4;
    }
    void Stripe(const unsigned char* at) noexcept {
        for (std::size_t lane = 0; lane < 4; ++lane)
            m_v[lane] = Round(m_v[lane], Read<std::uint64_t>(at + 8 * lane));
    }

    std::uint64_t m_seed;
    std::array<std::uint64_t, 4> m_v;
    std::array<unsigned char, kStripe> m_buffer{};
    std::size_t m_filled = 0;
    std::uint64_t m_total = 0;
};

} // namespace Luminumbra::Core
