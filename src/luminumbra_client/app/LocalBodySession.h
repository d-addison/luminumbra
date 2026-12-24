#pragma once

// The local player: one Balanced biped in the session's body roster, the input host that
// commands it and the first-person view that follows it. main_client owns one per world.
//
// Input reaches the body only inside a simulation tick, through the session's body tick
// hooks. Presentation and sound read copies of the committed states and never write back.

#include "luminumbra_common/animation/BodyPose.h"
#include "luminumbra_common/body/BodyRegistry.h"
#include "luminumbra_common/body/IntentLedger.h"
#include "player/BodySounds.h"
#include "player/LocalBodyHost.h"

#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Luminumbra::world {
class GameSession;
}
namespace luminumbra::game {
struct BipedPolicy;
}

namespace Luminumbra::Client::App {

// The body of a player in a world that another process hosts. Its session ticks elsewhere,
// so the body is only read here and commands leave through Act.
class RemoteBody {
public:
    struct Look {
        std::int32_t yaw = 0;
        std::int32_t pitch = 0;
    };
    virtual ~RemoteBody() = default;
    // As of the newest tick. Null while the player has none.
    [[nodiscard]] virtual const luminumbra::body::BodyEntry* Body() const = 0;
    // The host takes commands now.
    [[nodiscard]] virtual bool Active() const = 0;
    virtual void Act(const luminumbra::body::PollInput& poll) = 0;
    // The sequence that the next accepted edge of Act gets.
    [[nodiscard]] virtual std::uint32_t NextEdge() const = 0;
    // What Act turned and Body does not show yet.
    [[nodiscard]] virtual Look Unapplied() const = 0;
};

class LocalBodySession {
public:
    // A capture or scenario drives its own camera. Its player stays parked at the spawn
    // point: it has a position and bindings, but no body joins the simulation.
    enum class Mode {
        Live,
        Parked
    };

    // Restored feet win over the camera, which stands at the spawn eye. The camera and the
    // session must outlive the result. Null and `error` on refusal.
    [[nodiscard]] static std::unique_ptr<LocalBodySession>
    Create(world::GameSession& session,
           Rendering::Camera& camera,
           const std::optional<glm::vec3>& restored_feet,
           Mode mode,
           std::string& error);
    // Follows a body that is already in the session and never writes to the session. `body`
    // must outlive the result. Null and `error` when there is no body yet.
    [[nodiscard]] static std::unique_ptr<LocalBodySession> CreateRemote(world::GameSession& session,
                                                                        Rendering::Camera& camera,
                                                                        RemoteBody& body,
                                                                        std::string& error);
    ~LocalBodySession();
    LocalBodySession(const LocalBodySession&) = delete;
    LocalBodySession& operator=(const LocalBodySession&) = delete;

    // Stable for the lifetime of this object. The input callbacks keep its address.
    [[nodiscard]] LocalBodyHost& Host() {
        return *m_host;
    }
    [[nodiscard]] const LocalBodyHost& Host() const {
        return *m_host;
    }
    [[nodiscard]] PlayerCommands& Commands() {
        return m_host->Commands();
    }
    [[nodiscard]] bool Walking() const {
        return !m_host->Detached();
    }
    [[nodiscard]] bool Grounded() const {
        return Walking() && m_current.support.kind != luminumbra::body::SupportKind::None;
    }
    [[nodiscard]] const luminumbra::body::BodyState& State() const {
        return m_current;
    }

    // Only for CreateRemote: takes over the ticks since the last call and sends the player's
    // input. Call it after the host's messages were read. False when the player has another
    // body now, or none. Then make a new object.
    [[nodiscard]] bool Follow();

    // Points the camera at the newest view, between the last two committed ticks. Call it
    // after the frame's ticks. A parked or detached player leaves the camera alone.
    void Present(float seconds);

    // Sounds started and rejected since the last call.
    [[nodiscard]] BodySoundUpdate TakeSounds();

private:
    LocalBodySession(world::GameSession& session,
                     Rendering::Camera& camera,
                     std::shared_ptr<const luminumbra::game::BipedPolicy> policy,
                     bool live);

    // Builds the idle body at `eye` and, when live, adds it to the roster. `like` carries the
    // command cursor, view and reserves of the body it replaces.
    [[nodiscard]] bool
    Join(const glm::vec3& eye, const luminumbra::body::BodyState& like, std::string& error);
    [[nodiscard]] bool Gather(const luminumbra::body::SweepPose& pose,
                              luminumbra::body::CandidateSet& scene,
                              luminumbra::body::WorkBudget& work);
    [[nodiscard]] bool Relocate(const luminumbra::body::SweepPose& pose);
    void BeforeTick(std::uint64_t tick);
    void AfterTick(std::uint64_t tick);
    // Previous and current state, sounds and cover after a tick.
    void Observe(const luminumbra::body::BodyState& state);
    void GatherCover();
    [[nodiscard]] bool SendRemote(const luminumbra::body::BodyIntentV1& intent);
    [[nodiscard]] float TickShare(float seconds);

    world::GameSession& m_session;
    Rendering::Camera& m_camera;
    std::shared_ptr<const luminumbra::game::BipedPolicy> m_policy;
    std::unique_ptr<LocalBodyHost> m_host;
    RemoteBody* m_remote = nullptr;
    // Edges of the capture that the host knows under another number, newest last.
    std::vector<std::pair<std::uint32_t, std::uint32_t>> m_remoteEdges;
    float m_sinceTick = 0.0f; // seconds
    bool m_live = false;
    bool m_joined = false;

    luminumbra::body::BodyState m_previous;
    luminumbra::body::BodyState m_current;
    luminumbra::body::CandidateSet m_cover;

    luminumbra::animation::BodyRoleMap m_roles;
    luminumbra::animation::Skeleton m_skeleton;
    float m_eyeDrop = 0.0f; // metres below the standing eye

    BodySoundTimeline m_timeline;
    BodySoundUpdate m_sounds;
};

} // namespace Luminumbra::Client::App
