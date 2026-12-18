#pragma once

#include <string>
#include <string_view>

namespace Luminumbra::Core {

// True when `value` is a json string holding exactly `text`; any other json type compares
// unequal without throwing. Use it in place of `value == text` whenever `text` is a
// std::string_view: MSVC rejects that comparison under C++20 with error C2666 because the json
// converts to a string_view and the string_view converts to a json with equal rank.
// tools/ci/check_json_string_view_compare.py scans the tree for the rejected spelling.
template<class Json>
[[nodiscard]] bool JsonEquals(const Json& value, std::string_view text) {
    return value.is_string() &&
           std::string_view(value.template get_ref<const std::string&>()) == text;
}

} // namespace Luminumbra::Core
