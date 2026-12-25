#pragma once

// A player's own world in a session that another process hosts. It joins over a link,
// follows the host's ticks, and keeps its world while it is disconnected so that a return
// only needs the ticks it missed.

#include "ServerWorldRunner.h"
#include "luminumbra_common/net/SessionJoin.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>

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
    // cannot build the world at all, or the limits refuse the link.
    [[nodiscard]] bool Connect(std::shared_ptr<Net::ILockstepTransport> link,
                               Net::SessionJoinClientConfig config = {});
    // Advances the join or the world. Call it more often than the host ticks.
    void Poll();
    // The movement of the player's avatar, in -1..1. False while it is not active.
    bool Move(float x, float z);
    // Kept over reconnects. Net::SessionJoinClient resets it with every new epoch.
    void BindPrediction(std::weak_ptr<Net::BodyPrediction> prediction);
    // Leaves for good. Keep polling until the phase is Failed.
    void Leave();

    [[nodiscard]] Net::SessionJoinPhase phase() const {
        return m_join ? m_join->phase() : Net::SessionJoinPhase::Failed;
    }
    // The next Connect joins as a new player.
    // Zero without a join attempt.
    [[nodiscard]] std::size_t staged_bytes() const {
        return m_join ? m_join->staged_bytes() : 0;
    }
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

private:
    struct Restore {
        std::uint64_t tick;
        std::stop_source stop;
        // Null when the checkpoint was refused.
        std::future<std::unique_ptr<ServerWorldRunner>> world;
        std::shared_ptr<std::string> error;
    };

    [[nodiscard]] Net::JoinWork Advance(std::uint64_t tick, const std::string& bytes);
    void CancelRestore();

    ServerWorldRunnerConfig m_config;
    std::filesystem::path m_scratch;
    // Booted, but not restored yet.
    std::unique_ptr<ServerWorldRunner> m_candidate;
    std::unique_ptr<ServerWorldRunner> m_world;
    std::optional<Restore> m_restore;
    std::unique_ptr<Net::SessionJoinClient> m_join;
    std::weak_ptr<Net::BodyPrediction> m_prediction;
    std::string m_error;
    std::uint32_t m_restores = 0;
};

} // namespace Luminumbra::Server
