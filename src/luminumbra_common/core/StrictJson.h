#pragma once

#include <algorithm>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <nlohmann/json.hpp>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// For small data files that must mean the same to every reader. Each function throws
// std::invalid_argument, or a JSON error, for what it refuses.
namespace Luminumbra::strict_json {

using Json = nlohmann::json;

[[noreturn]] inline void Refuse(const std::string& reason) {
    throw std::invalid_argument(reason);
}

// Refuses repeated keys and deeper nesting.
inline Json ParseStrict(std::string_view source, int max_depth) {
    std::vector<std::set<std::string>> keys;
    const auto check = [&keys, max_depth](int depth, Json::parse_event_t event, Json& value) {
        if (depth > max_depth)
            Refuse("nested too deeply");
        if (event == Json::parse_event_t::object_start) {
            keys.emplace_back();
        } else if (event == Json::parse_event_t::object_end) {
            keys.pop_back();
        } else if (event == Json::parse_event_t::key) {
            auto key = value.get<std::string>();
            if (keys.back().contains(key))
                Refuse("repeated key '" + key + "'");
            keys.back().insert(std::move(key));
        }
        return true;
    };
    return Json::parse(source.begin(), source.end(), check);
}

// Every name in `names`, and nothing else except what `optional` lists.
inline void RequireKeys(const Json& object,
                        std::initializer_list<std::string_view> names,
                        std::initializer_list<std::string_view> optional = {}) {
    if (!object.is_object())
        Refuse("must be an object");
    for (const auto name : names) {
        if (!object.contains(name))
            Refuse("has no '" + std::string(name) + "'");
    }
    for (const auto& [key, value] : object.items()) {
        if (std::ranges::find(names, key) == names.end() &&
            std::ranges::find(optional, key) == optional.end())
            Refuse("has an unknown key '" + key + "'");
    }
}

inline std::string Text(const Json& object, const char* key) {
    const auto& value = object.at(key);
    if (!value.is_string())
        Refuse("'" + std::string(key) + "' must be a string");
    return value.get<std::string>();
}

inline bool Flag(const Json& object, const char* key) {
    const auto& value = object.at(key);
    if (!value.is_boolean())
        Refuse("'" + std::string(key) + "' must be true or false");
    return value.get<bool>();
}

inline std::int64_t
Number(const Json& object, const char* key, std::int64_t minimum, std::int64_t maximum) {
    const auto& value = object.at(key);
    // A literal above the signed range would wrap in get<int64_t>.
    const bool fits = value.is_number_unsigned()
                          ? value.get<std::uint64_t>() <=
                                static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())
                          : value.is_number_integer();
    const auto number = fits ? value.get<std::int64_t>() : 0;
    if (!fits || number < minimum || number > maximum)
        Refuse("'" + std::string(key) + "' must be an integer from " + std::to_string(minimum) +
               " to " + std::to_string(maximum));
    return number;
}

} // namespace Luminumbra::strict_json
