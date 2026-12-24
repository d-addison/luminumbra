#pragma once

// Remembers who the player was in a world that another program hosts, so that a later start of
// the game can return as the same player. Each file holds a secret: only the current user may
// read it, and nothing in it may reach a log.

#include "luminumbra_common/net/SessionJoin.h"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace Luminumbra::Client {

class SessionCredentials {
public:
    // The directory is made with the first Save.
    explicit SessionCredentials(std::filesystem::path directory);

    // server names one host and its world. The result asks for a checkpoint, because a new
    // process has no world to continue. Empty when nothing valid is stored.
    [[nodiscard]] std::optional<Net::SessionResume> Load(std::string_view server) const;
    // False when it could not be written. The visit goes on, but only this process can return.
    bool Save(std::string_view server, const Net::SessionResume& resume) const;
    void Forget(std::string_view server) const;

private:
    [[nodiscard]] std::filesystem::path PathOf(std::string_view server) const;

    std::filesystem::path m_directory;
};

} // namespace Luminumbra::Client
