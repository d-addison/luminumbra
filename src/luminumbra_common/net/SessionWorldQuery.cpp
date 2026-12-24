#include "SessionWorldQuery.h"

#include "LockstepSession.h"

#include <algorithm>
#include <thread>

namespace Luminumbra::Net {
namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
// A connect cannot be interrupted, so it runs in short pieces.
constexpr auto kConnectSlice = 500ms;
constexpr auto kPause = 20ms;

WorldQueryResult Read(const SessionFrame& frame) {
    SessionWorldInfo world;
    if (DecodeSessionWorld(frame, world)) {
        if (world.version != kSessionJoinVersion)
            return {.state = WorldQueryState::Refused, .refusal = SessionJoinRefusal::Version};
        return {.state = WorldQueryState::Answered, .world = std::move(world)};
    }
    SessionJoinRefusal refusal{};
    if (!DecodeSessionJoinRefuse(frame, refusal))
        return {.state = WorldQueryState::NotAHost};
    // A host that does not know the question is an older one.
    if (refusal == SessionJoinRefusal::Protocol)
        refusal = SessionJoinRefusal::Version;
    return {.state = WorldQueryState::Refused, .refusal = refusal};
}
} // namespace

WorldQueryResult QuerySessionWorld(const std::string& address,
                                   std::uint16_t port,
                                   std::chrono::milliseconds patience,
                                   const std::stop_token& stop) {
    TcpTransport link;
    const auto connect_until = Clock::now() + patience;
    while (true) {
        if (stop.stop_requested())
            return {.state = WorldQueryState::Stopped};
        const auto left =
            std::chrono::duration_cast<std::chrono::milliseconds>(connect_until - Clock::now());
        if (left <= 0ms)
            return {.state = WorldQueryState::Unreachable};
        if (link.Connect(address, port, static_cast<int>(std::min(left, kConnectSlice).count())))
            break;
        std::this_thread::sleep_for(kPause);
    }
    const auto answer_until = Clock::now() + patience;
    if (!link.SendFrame(EncodeSessionAsk()))
        return {.state = WorldQueryState::NotAHost};
    SessionFrame frame;
    while (!stop.stop_requested()) {
        if (link.TryReceiveFrame(frame))
            return Read(frame);
        if (!link.IsPeerConnected() || Clock::now() >= answer_until)
            return {.state = WorldQueryState::NotAHost};
        std::this_thread::sleep_for(kPause);
    }
    return {.state = WorldQueryState::Stopped};
}

} // namespace Luminumbra::Net
