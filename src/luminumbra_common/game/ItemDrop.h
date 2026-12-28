#pragma once

#include <string>
#include <string_view>

namespace luminumbra::game {

// Read the original bounded metadata bytes so duplicate keys cannot change the balance.
// An absent block keeps the caller's default. Failure leaves the count untouched.
[[nodiscard]] bool ParseFarmingInventory(std::string_view metadata, int& seeds, std::string& error);

} // namespace luminumbra::game
