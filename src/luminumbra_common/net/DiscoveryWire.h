#pragma once

#include "ServerDiscovery.h"

#include <charconv>
#include <string>
#include <string_view>
#include <system_error>

namespace Luminumbra::Net::DiscoveryWire {

// An absent separator is an invalid (empty) field. Only the last field consumes the rest.
inline std::string_view Take(std::string_view& input, char separator = '\t') {
    const auto end = input.find(separator);
    if (end == std::string_view::npos)
        return {};
    const auto field = input.substr(0, end);
    input.remove_prefix(end + 1);
    return field;
}

template<typename UInt>
bool Number(std::string_view text, UInt& value) {
    if (text.empty() || (text.size() > 1 && text.front() == '0'))
        return false;
    const auto* end = text.data() + text.size();
    const auto result = std::from_chars(text.data(), end, value);
    return result.ec == std::errc{} && result.ptr == end;
}

[[nodiscard]] bool ValidIdentity(const DiscoveryIdentity& identity);
[[nodiscard]] bool ReadIdentity(std::string_view input, DiscoveryIdentity& identity);
[[nodiscard]] std::string WriteIdentity(const DiscoveryIdentity& identity);

} // namespace Luminumbra::Net::DiscoveryWire
