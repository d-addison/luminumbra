#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Client::Platform {

// What friends see. It never carries world names, seeds or addresses.
enum class Presence {
    InMenus,
    LoadingWorld,
    InWorld
};

struct Lobby {
    std::string id;
    std::uint32_t max_members = 0;
};

// An accepted invite or "Join game". The text comes from another player: validate it.
struct JoinRequest {
    std::string lobby_id;
    std::string connect;
};

// The store platform behind lobbies, presence, achievements and cloud files. A platform
// adapter keeps its SDK types in its own source file. Call everything on the main thread.
// A false or empty result means "not done": the game must keep working without it.
class PlatformServices {
public:
    virtual ~PlatformServices() = default;

    virtual std::string_view name() const = 0;
    // False when there is no platform, or its client is not running.
    virtual bool available() const = 0;
    // Delivers platform callbacks. Called once per frame.
    virtual void poll() = 0;

    virtual bool set_presence(Presence presence) = 0;

    // Asynchronous: lobby() returns the lobby once the platform has made it.
    virtual bool create_lobby(std::uint32_t max_members, std::string_view connect) = 0;
    virtual std::optional<Lobby> lobby() const = 0;
    virtual void leave_lobby() = 0;
    virtual bool show_invite_dialog() = 0;
    // Each accepted invite is returned once.
    virtual std::optional<JoinRequest> take_join_request() = 0;

    virtual bool unlock_achievement(std::string_view id) = 0;
    virtual bool set_stat(std::string_view id, std::int64_t value) = 0;
    // Sends unlocked achievements and stats to the platform.
    virtual bool store_stats() = 0;

    virtual bool cloud_enabled() const = 0;
    // Tells "no such file" apart from a failed read, so a failure never looks like a deletion.
    struct CloudFile {
        enum class Status {
            Found,
            Missing,
            Failed
        } status = Status::Failed;
        std::vector<std::uint8_t> bytes;
    };
    virtual CloudFile read_cloud_file(std::string_view name) = 0;
    virtual bool write_cloud_file(std::string_view name,
                                  const std::vector<std::uint8_t>& bytes) = 0;
};

// Every build without a platform SDK, and every automated run.
class NullPlatformServices final : public PlatformServices {
public:
    std::string_view name() const override {
        return "none";
    }
    bool available() const override {
        return false;
    }
    void poll() override {}
    bool set_presence(Presence) override {
        return false;
    }
    bool create_lobby(std::uint32_t, std::string_view) override {
        return false;
    }
    std::optional<Lobby> lobby() const override {
        return std::nullopt;
    }
    void leave_lobby() override {}
    bool show_invite_dialog() override {
        return false;
    }
    std::optional<JoinRequest> take_join_request() override {
        return std::nullopt;
    }
    bool unlock_achievement(std::string_view) override {
        return false;
    }
    bool set_stat(std::string_view, std::int64_t) override {
        return false;
    }
    bool store_stats() override {
        return false;
    }
    bool cloud_enabled() const override {
        return false;
    }
    CloudFile read_cloud_file(std::string_view) override {
        return {};
    }
    bool write_cloud_file(std::string_view, const std::vector<std::uint8_t>&) override {
        return false;
    }
};

// The only place that picks an implementation. A Steam adapter goes here, for interactive
// runs only, once the owner has settled the SDK terms and the app ID (#284).
inline std::unique_ptr<PlatformServices> CreatePlatformServices() {
    return std::make_unique<NullPlatformServices>();
}

} // namespace Luminumbra::Client::Platform
