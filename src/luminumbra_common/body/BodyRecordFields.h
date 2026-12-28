#pragma once

// Field order shared by the binary records that carry a body between ticks. Player
// and creature continuations write the same bytes for the same shape or impulse.

#include "body/BodyRegistry.h"
#include "body/BodySweep.h"
#include "props/PropCodec.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <type_traits>

namespace luminumbra::body::record_fields {
namespace binary = Luminumbra::Props::Codec;

inline std::span<const std::uint8_t> Bytes(std::string_view text) {
    return {reinterpret_cast<const std::uint8_t*>(text.data()), text.size()};
}

template<class Codec, class T>
void Scalar(Codec& codec, T& value) {
    if constexpr (std::is_same_v<Codec, binary::Reader>)
        value = codec.template get<T>();
    else
        codec.put(value);
}

template<class Codec, class Key>
void Address(Codec& codec, Key& key) {
    auto kind = static_cast<std::uint8_t>(key.kind);
    Scalar(codec, kind);
    if constexpr (std::is_same_v<Codec, binary::Reader>)
        key.kind = static_cast<BodyKind>(kind);
    Scalar(codec, key.id);
    Scalar(codec, key.generation);
}

template<class Codec, class Shape>
void ShapeFields(Codec& codec, Shape& shape) {
    Scalar(codec, shape.role);
    Scalar(codec, shape.index);
    for (auto* point : {&shape.a, &shape.b}) {
        Scalar(codec, point->x);
        Scalar(codec, point->y);
        Scalar(codec, point->z);
        for (auto v : {point->x, point->y, point->z})
            binary::Require(v >= -kSweepLocalRangeMm && v <= kSweepLocalRangeMm);
    }
    Scalar(codec, shape.radius);
    // Scalar 3 reserves radius zero for an oriented box. Positive radii
    // retain the capsule fields and cannot conceal an unencoded transform.
    binary::Require(shape.radius >= 0 && shape.radius <= kSweepLocalRangeMm);
    if (shape.radius == 0) {
        Scalar(codec, shape.half_mm.x);
        Scalar(codec, shape.half_mm.y);
        Scalar(codec, shape.half_mm.z);
        Scalar(codec, shape.orientation.x);
        Scalar(codec, shape.orientation.y);
        Scalar(codec, shape.orientation.z);
        Scalar(codec, shape.orientation.w);
        binary::Require(shape.a == shape.b && ValidSweepBox(shape.half_mm, shape.orientation));
    } else {
        binary::Require(!shape.box() && shape.orientation == QQuat{});
    }
}

template<class Codec, class Impulse>
void ImpulseFields(Codec& codec, Impulse& impulse) {
    Scalar(codec, impulse.tick);
    Address(codec, impulse.source);
    for (auto& v : impulse.delta_mm_s)
        Scalar(codec, v);
}

inline void
WriteBlock(binary::Writer& writer, std::span<const std::uint8_t> bytes, std::size_t limit) {
    writer.blob({reinterpret_cast<const char*>(bytes.data()), bytes.size()}, limit);
}

} // namespace luminumbra::body::record_fields
