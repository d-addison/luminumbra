#pragma once

// Where the restored worlds of a SessionGuest keep their files. Declare it before the guest.

#include <chrono>
#include <filesystem>
#include <string>

namespace Luminumbra::Server {

struct SessionScratch {
    // Empty when no directory could be made.
    std::filesystem::path path;

    SessionScratch() {
        const auto stamp = std::chrono::system_clock::now().time_since_epoch().count();
        for (int i = 0; i < 16 && path.empty(); ++i) {
            std::error_code error;
            const auto candidate =
                std::filesystem::temp_directory_path(error) /
                ("luminumbra-session-" + std::to_string(stamp) + "-" + std::to_string(i));
            if (!error && std::filesystem::create_directory(candidate, error) && !error)
                path = candidate;
        }
    }
    ~SessionScratch() {
        std::error_code error;
        if (!path.empty())
            std::filesystem::remove_all(path, error);
    }
    SessionScratch(const SessionScratch&) = delete;
    SessionScratch& operator=(const SessionScratch&) = delete;
};

} // namespace Luminumbra::Server
