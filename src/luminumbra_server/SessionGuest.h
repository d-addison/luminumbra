#pragma once

// A player's own world in a session that another process hosts. It joins over a link,
// follows the host's ticks, and keeps its world while it is disconnected so that a return
// only needs the ticks it missed.

#include "GuestForecast.h"
#include "ServerWorldRunner.h"
#include "luminumbra_common/body/IntentLedger.h"
#include "luminumbra_common/net/SessionJoin.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

namespace Luminumbra::world {
enum class SessionActionKind : std::uint8_t;
enum class SessionActionResult : std::uint8_t;
struct SessionDeed;
struct SessionGuard;
struct SessionHands;
} // namespace Luminumbra::world

namespace Luminumbra::Server {

class SessionGuest {
public:
    // world names the same preset, seed, configuration and modules as the host.
    // scratch_parent must exist. Restored worlds keep their files below it.
    SessionGuest(ServerWorldRunnerConfig world, std::filesystem::path scratch_parent);
    ~SessionGuest();
    SessionGuest(const SessionGuest&) = delete;
    SessionGuest& operator=(const SessionGuest&) = delete;

    // Builds the empty world that the first checkpoint goes into, which takes seconds. Call
    // it before opening the link: the host does not wait that long for a silent connection.
    [[nodiscard]] bool Prepare();
    // The first join, or a return after the earlier link closed. False when this process
    // cannot build the world at all, or the limits refuse the link. config.resume names a
    // player that an earlier process kept. Only the first Connect uses it.
    [[nodiscard]] bool Connect(std::shared_ptr<Net::ILockstepTransport> link,
                               Net::SessionJoinClientConfig config = {});
    // Advances the join or the world. Call it more often than the host ticks.
    void Poll();
    // Walks the player's body in this direction, -1..1, until the next Move or Act. False
    // while the player is not active. Poll sends one command per tick of the host.
    bool Move(float x, float z);
    // Everything else that a body can do. Axes, pace and held verbs last until the next call.
    // Look and edges count once. False while the player is not active, or when the body does
    // not take one of the edges.
    bool Act(const luminumbra::body::PollInput& poll);
    // The number that the next edge of Act gets, for an edge that names an earlier one.
    [[nodiscard]] std::uint32_t next_edge_sequence() const {
        return m_input ? m_input->next_edge_sequence() : 0;
    }
    struct Look {
        std::int32_t yaw = 0;
        std::int32_t pitch = 0;
    };
    // The look of Act, in 1/256 degree, that body() has not turned by yet. A view adds it so
    // that turning does not wait for the host.
    [[nodiscard]] Look unapplied_look() const;
    // body() as it will be once the host has applied everything sent so far, for a view that
    // answers at once. It carries the tick of body() and takes corrections back smoothly.
    // Nothing in the world reads it. Null while the player is not active.
    [[nodiscard]] const luminumbra::body::BodyState* forecast() const;
    // The look of Act that forecast() has not turned by yet.
    [[nodiscard]] Look forecast_look() const;
    // Asks the host for something beyond moving the body. The answer comes with a later tick,
    // through TakeAnswer. False while the player is not active or enough requests wait.
    bool Do(Luminumbra::world::SessionActionKind kind, const Vec3& aim, std::uint32_t subject = 0);
    // The same for an action on the exact items the player selected: what it expected to find
    // is captured now and sent again with every retry, never read again. False for a kind or
    // guard that may not travel together, and once the action numbers have run out.
    bool DoGuarded(Luminumbra::world::SessionActionKind kind,
                   const Vec3& aim,
                   std::uint32_t subject,
                   const Luminumbra::world::SessionGuard& guard);
    struct Answer {
        Luminumbra::world::SessionActionKind kind{};
        Luminumbra::world::SessionActionResult result{};
        Vec3 aim{0.0f};
    };
    [[nodiscard]] std::optional<Answer> TakeAnswer();
    // What the other players did in the last second. Each once, oldest first. The world has
    // applied it already. Where throws came down is in ThrownItems::landed.
    [[nodiscard]] std::vector<Luminumbra::world::SessionDeed> TakeDeeds();
    // What the player carries. Null before its first action.
    [[nodiscard]] const Luminumbra::world::SessionHands* hands() const;
    // The player's body as of completed_tick(). Null while the player has none.
    [[nodiscard]] const luminumbra::body::BodyEntry* body() const;
    // Kept over reconnects. Net::SessionJoinClient resets it with every new epoch. Poll
    // reconciles it with every state of the player's body and records the sent commands.
    // Its proxy revision for tick t is {t, t, t}, its profile epoch that of the body plan.
    void BindPrediction(std::weak_ptr<Net::BodyPrediction> prediction);
    // Leaves for good. Keep polling until the phase is Failed.
    void Leave();

    [[nodiscard]] Net::SessionJoinPhase phase() const {
        return m_join ? m_join->phase() : Net::SessionJoinPhase::Failed;
    }
    // The next Connect joins as a new player.
    [[nodiscard]] bool forgotten() const {
        return m_join && m_join->forgotten();
    }
    [[nodiscard]] Net::SessionJoinRefusal refusal() const {
        return m_join ? m_join->refusal() : Net::SessionJoinRefusal::Closed;
    }
    // More about the refusal, such as the package that differs. Often empty.
    [[nodiscard]] std::string refusal_detail() const {
        return m_join ? m_join->refusal_detail() : std::string();
    }
    [[nodiscard]] std::uint64_t player() const {
        return m_join ? m_join->player() : 0;
    }
    [[nodiscard]] std::uint32_t epoch() const {
        return m_join ? m_join->epoch() : 0;
    }
    [[nodiscard]] std::uint64_t completed_tick() const {
        return m_join ? m_join->completed_tick() : 0;
    }
    // What a later process needs to return as the same player. Its credential is a secret.
    // Empty until the host has accepted the player, after Leave, and when forgotten().
    [[nodiscard]] std::optional<Net::SessionResume> resume() const {
        return m_join ? m_join->resume() : std::nullopt;
    }
    // Bytes of the checkpoint so far, and in all. Zero bytes in all without a transfer.
    [[nodiscard]] std::size_t staged_bytes() const {
        return m_join ? m_join->staged_bytes() : 0;
    }
    [[nodiscard]] std::size_t transfer_bytes() const {
        return m_join ? m_join->checkpoint_bytes() : 0;
    }
    // Null until the first checkpoint is restored.
    [[nodiscard]] ServerWorldRunner* world() const {
        return m_world.get();
    }
    [[nodiscard]] const std::string& error() const {
        return m_error;
    }
    // Checkpoints restored so far. A return within the host's history adds none.
    [[nodiscard]] std::uint32_t restores() const {
        return m_restores;
    }
    // Called after every verified tick.
    std::function<void(std::uint64_t tick, std::uint64_t hash)> on_hash;
    // Called inside Poll just before a new checkpoint destroys world(). Drop every reference
    // to it, and wait for the jobs that read it.
    std::function<void()> before_replace;

private:
    // Reaches the join, for tests that send frames that a guest never would.
    friend struct SessionGuestTestPeer;
    struct Restore {
        std::uint64_t tick;
        std::stop_source stop;
        // Null when the checkpoint was refused.
        std::future<std::unique_ptr<ServerWorldRunner>> world;
        std::shared_ptr<std::string> error;
    };

    [[nodiscard]] Net::JoinWork Advance(std::uint64_t tick, const std::string& bytes);
    void CancelRestore();
    // Input for the epochs that the body has now. Null while the player is not active.
    [[nodiscard]] luminumbra::body::IntentCapture* Input();
    void SendInput();
    void SettleActions();
    void KeepDeeds();
    [[nodiscard]] Look LookAfter(std::uint32_t sequence) const;
    bool Capture(luminumbra::body::IntentCapture& input, const luminumbra::body::PollInput& poll);

    ServerWorldRunnerConfig m_config;
    std::filesystem::path m_scratch;
    // Booted, but not restored yet.
    std::unique_ptr<ServerWorldRunner> m_candidate;
    std::unique_ptr<ServerWorldRunner> m_world;
    std::optional<Restore> m_restore;
    std::unique_ptr<Net::SessionJoinClient> m_join;
    std::weak_ptr<Net::BodyPrediction> m_prediction;
    std::optional<luminumbra::body::IntentCapture> m_input;
    std::uint32_t m_inputSession = 0;
    std::uint32_t m_inputControl = 0;
    std::uint64_t m_inputTick = 0;
    std::optional<std::array<float, 2>> m_wish;
    std::vector<luminumbra::body::BodyIntentV1> m_sent;
    // Captured but not sealed, and sealed but not in the body's state yet.
    Look m_look;
    struct SentLook {
        std::uint32_t sequence;
        Look look;
    };
    std::vector<SentLook> m_looks;
    GuestForecast m_forecast;
    // The first one goes with every input until the world has decided about it.
    struct Request;
    struct Requests;
    bool Queue(Luminumbra::world::SessionActionKind kind,
               const Vec3& aim,
               std::uint32_t subject,
               const std::optional<Luminumbra::world::SessionGuard>& guard);
    std::unique_ptr<Requests> m_requests;
    std::string m_error;
    std::uint32_t m_restores = 0;
};

} // namespace Luminumbra::Server
