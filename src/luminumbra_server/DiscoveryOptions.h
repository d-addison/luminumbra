#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

struct ServerCliOptions;

// Local network discovery. Everything is off by default.
struct DiscoveryOptions {
    bool announce_lan = false;
    std::string server_name = "Luminumbra server";
    // Stored in the hosted world's metadata. Empty keeps the mode's own name.
    std::string world_name;
    std::string interface_address;
    std::uint16_t lan_port = 27841;
    std::string directory;
    // A path, so the credential never appears in a process list or a log.
    std::string directory_token_file;
    bool directory_plaintext = false;
    // --net-join: find a compatible server instead of using --host and --port.
    bool find_lan_server = false;

    [[nodiscard]] bool Publishes() const {
        return announce_lan || !directory.empty();
    }

    // Consumes one discovery flag. `next` returns null after reporting a missing value.
    // Returns false for a flag that belongs to someone else.
    bool Parse(std::string_view flag, const std::function<const char*()>& next, bool& error);

    // Empty when the flags fit the selected mode.
    [[nodiscard]] std::string Refusal(const ServerCliOptions& options) const;
};
