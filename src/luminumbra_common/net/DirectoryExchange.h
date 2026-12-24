#pragma once

#include "DirectoryService.h"
#include "DiscoverySocket.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace Luminumbra::Net {

// A full page of 32 rows fits with room to spare.
inline constexpr std::size_t kDirectoryReplyBytes = 16384;

// One nonblocking request to a directory on the local network. Poll never waits, so the owner
// can run it from a simulation or render loop. The whole exchange ends within the timeout.
class DirectoryExchange {
public:
    enum class State {
        Idle,
        Running,
        Done,
        Failed
    };

    bool Start(const Ipv4Endpoint& directory, std::string request, std::uint64_t now_ms);
    State Poll(std::uint64_t now_ms);
    void Cancel();
    [[nodiscard]] State Status() const {
        return m_state;
    }
    // Complete only after Done.
    [[nodiscard]] std::string_view Reply() const {
        return m_reply;
    }

private:
    State Finish(State state);

    DiscoverySocket m_socket;
    State m_state = State::Idle;
    std::string m_request;
    std::string m_reply;
    std::size_t m_sent = 0;
    std::uint64_t m_started_ms = 0;
};

[[nodiscard]] std::optional<DirectoryResult> DecodeDirectoryResult(std::string_view reply);

// Accepts only a complete, ordered and bounded answer to this query. Compatibility and
// fullness are recomputed from the advertisement instead of trusting the directory's labels.
[[nodiscard]] std::optional<DirectoryPage> DecodeDirectoryPage(std::string_view reply,
                                                               const DirectoryQuery& query);

} // namespace Luminumbra::Net
