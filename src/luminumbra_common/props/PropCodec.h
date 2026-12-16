#pragma once

#include "../authoring/PrefabDigest.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <type_traits>

namespace Luminumbra::Props {
inline bool Identifier(std::string_view value) {
    return !value.empty() && value.size() <= 64 && value.front() >= 'a' && value.front() <= 'z' &&
           std::all_of(value.begin(), value.end(), [](char c) {
               return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
           });
}

inline bool IsDigest(std::string_view value) {
    return value.size() == 64 && std::all_of(value.begin(), value.end(), [](char c) {
               return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
           });
}

inline std::string Digest(std::string_view value) {
    return Authoring::Detail::Sha256(
        {reinterpret_cast<const std::uint8_t*>(value.data()), value.size()});
}

namespace Codec {
// Only caught at the outer staging boundary. Never publish a partially read record.
struct Invalid {};
inline void Require(bool ok) {
    if (!ok)
        throw Invalid{};
}

struct Writer {
    std::string bytes;
    template<class T>
    void put(T value) {
        static_assert(std::is_integral_v<T> && !std::is_same_v<T, bool>);
        const auto bits = static_cast<std::make_unsigned_t<T>>(value);
        for (std::size_t i = 0; i < sizeof(T); ++i)
            bytes.push_back(static_cast<char>((bits >> (8 * i)) & 255u));
    }
    void count(std::size_t n, std::size_t limit) {
        Require(n <= limit && n <= UINT32_MAX);
        put(static_cast<std::uint32_t>(n));
    }
    void blob(std::string_view value, std::size_t limit) {
        count(value.size(), limit);
        bytes.append(value);
    }
    void id(std::string_view value) {
        Require(Identifier(value));
        blob(value, 64);
    }
    void digest(std::string_view value) {
        Require(IsDigest(value));
        bytes.append(value);
    }
    void real(float v) {
        Require(std::isfinite(v));
        put(std::bit_cast<std::uint32_t>(v));
    }
};

struct Reader {
    std::string_view bytes;
    std::string_view take(std::size_t n) {
        Require(n <= bytes.size());
        const auto result = bytes.substr(0, n);
        bytes.remove_prefix(n);
        return result;
    }
    template<class T>
    T get() {
        static_assert(std::is_integral_v<T> && !std::is_same_v<T, bool>);
        const auto part = take(sizeof(T));
        std::uint64_t value = 0;
        for (std::size_t i = 0; i < part.size(); ++i)
            value |= static_cast<std::uint64_t>(static_cast<unsigned char>(part[i])) << (8 * i);
        return std::bit_cast<T>(static_cast<std::make_unsigned_t<T>>(value));
    }
    std::uint32_t count(std::size_t limit) {
        const auto n = get<std::uint32_t>();
        Require(n <= limit);
        return n;
    }
    std::string_view blob(std::size_t limit) {
        return take(count(limit));
    }
    std::string id() {
        const auto s = blob(64);
        Require(Identifier(s));
        return std::string(s);
    }
    std::string digest() {
        const auto s = take(64);
        Require(IsDigest(s));
        return std::string(s);
    }
    float real() {
        const auto v = std::bit_cast<float>(get<std::uint32_t>());
        Require(std::isfinite(v));
        return v;
    }
    void finish() const {
        Require(bytes.empty());
    }
};

} // namespace Codec
} // namespace Luminumbra::Props
