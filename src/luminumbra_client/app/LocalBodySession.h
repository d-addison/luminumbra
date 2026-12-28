#pragma once

// The local player: one Balanced biped in the session's body roster, the input host that
// commands it and the first-person view that follows it. main_client owns one per world.
//
// Input reaches the body only inside a simulation tick, through the session's body tick
// hooks. Presentation and sound read copies of the committed states and never write back.

#include "luminumbra_common/animation/BodyPose.h"
#include "luminumbra_common/body/BodyRegistry.h"
#include "luminumbra_common/body/IntentLedger.h"
#include "luminumbra_common/game/RaceBodies.h"
#include "luminumbra_common/game/SettledEye.h"
#include "player/BodySounds.h"
#include "player/CameraClearance.h"
#include "player/LocalBodyHost.h"
#include "session/RemoteBody.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Luminumbra::world {
class GameSession;
}
namespace Luminumbra::Rendering {
struct BodyViewFrame;
}
namespace luminumbra::game {
struct BipedPolicy;
}

namespace Luminumbra::Client::App {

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
           std::string& error,
           const luminumbra::game::RaceBody& race = luminumbra::game::DefaultRaceBody(),
           bool allow_noclip = false);
    // Follows a body that is already in the session and never writes to the session. `body`
    // must outlive the result. Null and `error` when there is no body yet.
    [[nodiscard]] static std::unique_ptr<LocalBodySession>
    CreateRemote(world::GameSession& session,
                 Rendering::Camera& camera,
                 RemoteBody& body,
                 std::string& error,
                 const luminumbra::game::RaceBody& race = luminumbra::game::DefaultRaceBody());
    ~LocalBodySession();
    // The key of the body that Create gives the local player in its world. Other avatars may
    // share the world; this one is ours.
    [[nodiscard]] static luminumbra::body::BodyKey PlayerKey();
    LocalBodySession(const LocalBodySession&) = delete;
    LocalBodySession& operator=(const LocalBodySession&) = delete;

    // Unique among all sessions of this process and never reused, unlike the address: a
    // session built where an earlier one stood still reads as another one.
    [[nodiscard]] std::uint64_t Instance() const {
        return m_instance;
    }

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

    // The profile that every player of this build has.
    [[nodiscard]] const luminumbra::body::BodyProfile& Profile() const;

    // Only for CreateRemote: takes over the ticks since the last call and sends the player's
    // input. Call it after the host's messages were read. False when the player has another
    // body now, or none. Then make a new object.
    [[nodiscard]] bool Follow();

    // Points the camera at the newest view, between the last two committed ticks. Call it
    // after the frame's ticks. A parked or detached player leaves the camera alone.
    void Present(float seconds);

    // Where the player's action ray starts: the eye after the stance and the pitch have settled,
    // held back from walls, as the host works it out from the same body. The camera is only
    // smoothed on the way to it. Empty without a presented view.
    [[nodiscard]] const std::optional<glm::vec3>& RayOrigin() const {
        return m_rayOrigin;
    }

    // The view of the last Present that was drawn from a committed body, or null when none was.
    // It carries the model matrix of the body, which a drawn body of the player follows.
    [[nodiscard]] const std::shared_ptr<const Rendering::BodyViewFrame>& View() const {
        return m_view;
    }

    // Sounds started and rejected since the last call.
    [[nodiscard]] BodySoundUpdate TakeSounds();

private:
    LocalBodySession(world::GameSession& session,
                     Rendering::Camera& camera,
                     std::shared_ptr<const luminumbra::game::BipedPolicy> policy,
                     const luminumbra::game::RaceBody& race,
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
    void Hear(const luminumbra::body::BodyState& state);
    // What the hands hold and which item the next grab names.
    void Reach(const luminumbra::body::BodyState& state);
    void ShowRemote(const luminumbra::body::BodyState& state);
    void GatherCover();
    [[nodiscard]] bool SendRemote(const luminumbra::body::BodyIntentV1& intent);
    [[nodiscard]] float TickShare(float seconds);

    std::uint64_t m_instance = 0;
    world::GameSession& m_session;
    Rendering::Camera& m_camera;
    std::shared_ptr<const luminumbra::game::BipedPolicy> m_policy;
    luminumbra::game::RaceBody m_race; // the view part is read every frame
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
    float m_eyeDrop = 0.0f;     // metres below the standing eye
    float m_eyeForward = -1.0f; // metres ahead of the body centre at a level view, <0 not set
    Rendering::ForwardHold m_forwardHold; // how far of that the camera is given, see Present
    std::shared_ptr<const Rendering::BodyViewFrame> m_view;
    std::optional<glm::vec3> m_rayOrigin;
    bool m_coverReadable = false;

    BodySoundTimeline m_timeline;
    BodySoundUpdate m_sounds;
};

} // namespace Luminumbra::Client::App
