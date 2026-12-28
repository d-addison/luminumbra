#pragma once

#include <optional>

#include <gtest/gtest.h>

namespace Luminumbra::TestSupport {

// The value, or a failed test and a default value.
template<typename T>
T Value(const std::optional<T>& optional) {
    EXPECT_TRUE(optional.has_value());
    return optional.value_or(T{});
}

} // namespace Luminumbra::TestSupport
