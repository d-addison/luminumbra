#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <initializer_list>
#include <nlohmann/json.hpp>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Authoring::KitJson {
using Json = nlohmann::json;
using Names = std::set<std::string>;

inline void Require(bool condition, const std::string& error) {
    if (!condition) {
        throw std::invalid_argument(error);
    }
}

// cgltf matches property names against the original JSON tokens. Walk strings in
// parsed JSON so escapes in values (including quoted text) remain legal.
inline bool HasEscapedKey(std::string_view text) {
    if (text.find('\\') == std::string_view::npos) {
        return false;
    }
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '"') {
            continue;
        }
        bool escaped = false;
        while (++i < text.size() && text[i] != '"') {
            if (text[i] == '\\') {
                escaped = true;
                ++i;
            }
        }
        if (escaped && i < text.size()) {
            const auto next = text.find_first_not_of(" \t\r\n", i + 1);
            if (next != std::string_view::npos && text[next] == ':') {
                return true;
            }
        }
    }
    return false;
}

inline Json Parse(std::string_view bytes) {
    // The parser otherwise treats an embedded zero byte as end of input.
    Require(bytes.find('\0') == std::string_view::npos, "embedded zero byte in kit JSON");
    // Reject ambiguous documents before the JSON library overwrites duplicate keys.
    std::vector<Names> objects;
    return Json::parse(bytes, [&](int depth, Json::parse_event_t event, const Json& value) {
        Require(depth <= 32, "kit JSON nesting exceeds limit");
        if (event == Json::parse_event_t::object_start) {
            objects.emplace_back();
        } else if (event == Json::parse_event_t::object_end) {
            objects.pop_back();
        } else if (event == Json::parse_event_t::key) {
            const auto& key = value.get_ref<const std::string&>();
            Require(objects.back().insert(key).second, "duplicate JSON key " + key);
        }
        return true;
    });
}

inline void Fields(const Json& object, std::initializer_list<const char*> keys) {
    Require(object.is_object() && object.size() == keys.size(), "unexpected kit fields");
    for (const auto* key : keys) {
        Require(object.contains(key), std::string("missing field ") + key);
    }
}

// Exact field check with optional keys: every required key present, nothing else allowed.
inline void FieldsOptional(const Json& object,
                           std::initializer_list<const char*> required,
                           std::initializer_list<const char*> optional) {
    Require(object.is_object(), "unexpected kit fields");
    for (const auto* key : required) {
        Require(object.contains(key), std::string("missing field ") + key);
    }
    for (const auto& item : object.items()) {
        const std::string& key = item.key();
        bool known = false;
        for (const char* name : required) {
            known = known || key == name;
        }
        for (const char* name : optional) {
            known = known || key == name;
        }
        Require(known, "unexpected kit fields");
    }
}

inline bool Identifier(std::string_view id, bool surface = false) {
    const auto lower = [](char c) {
        return c >= 'a' && c <= 'z';
    };
    const auto upper = [](char c) {
        return c >= 'A' && c <= 'Z';
    };
    return !id.empty() && id.size() <= 64 && (surface ? upper(id.front()) : lower(id.front())) &&
           std::all_of(id.begin(), id.end(), [&](char c) {
               return lower(c) || (surface && upper(c)) || (c >= '0' && c <= '9') || c == '_';
           });
}

inline std::string Id(const Json& object, const char* field) {
    auto id = object.at(field).get<std::string>();
    Require(Identifier(id), std::string("invalid ") + field);
    return id;
}

inline double Number(const Json& value, double lo, double hi, const char* what) {
    Require(value.is_number(), std::string(what) + " must be a number");
    const auto number = value.get<double>();
    Require(std::isfinite(number) && number >= lo && number <= hi,
            std::string(what) + " out of range");
    return number;
}

inline std::array<double, 3> Vec3(const Json& value, double lo, double hi, const char* what) {
    Require(value.is_array() && value.size() == 3, std::string(what) + " must have 3 numbers");
    return {Number(value[0], lo, hi, what),
            Number(value[1], lo, hi, what),
            Number(value[2], lo, hi, what)};
}

} // namespace Luminumbra::Authoring::KitJson
