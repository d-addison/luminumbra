#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>

namespace Luminumbra::Client {

// Presentation-only deadlines delay entry, never simulation time or authority.
// Benchmarks size their fixed storage with this frame count. The gate below ignores it: a
// frame limit would give a faster PC less time for the same work.
inline constexpr unsigned kWorldPresentationFrameDeadline = 1800;
inline constexpr auto kWorldPresentationWallDeadline = std::chrono::seconds(120);
inline constexpr unsigned kWorldPresentationMinimumFrames = 3;

// A published empty mesh is complete. Vertex counts cannot distinguish it from
// unfinished terrain; Ready state and a known LOD can.
constexpr bool NearTerrainPrepared(std::size_t expected,
                                   std::size_t ready,
                                   std::size_t pending,
                                   std::size_t unknown_lod) {
    return expected > 0 && ready == expected && pending == 0 && unknown_lod == 0;
}

constexpr bool InitialWaterPrepared(bool prepared, std::size_t deferred_uploads) {
    return prepared && deferred_uploads == 0;
}

// Regional boot has already settled the column owners. Seeding each render
// layer would publish competing water grids when capture synchronizes them.
constexpr bool InitializeTimelapseWater(bool networked, bool active_regions) {
    return !networked && !active_regions;
}

// A capture camera inside the spawn band shows the water admission loaded there. Streaming
// around the camera may evict part of that band later, so one success is enough.
constexpr bool CameraInSpawnBand(
    int camera_chunk_x, int camera_chunk_z, int spawn_chunk_x, int spawn_chunk_z, int radius) {
    const int dx = camera_chunk_x - spawn_chunk_x, dz = camera_chunk_z - spawn_chunk_z;
    return dx >= -radius && dx <= radius && dz >= -radius && dz <= radius;
}

class TimelapseWater {
public:
    // Both callables prepare a band and report success. The spawn band is tried on every
    // frame, as its meshes may need another pass. A camera elsewhere needs its own band.
    template<typename Spawn, typename Camera>
    constexpr bool prepare(bool camera_in_spawn_band, Spawn&& spawn, Camera&& camera) {
        m_spawn_prepared = spawn() || m_spawn_prepared;
        return (camera_in_spawn_band && m_spawn_prepared) || camera();
    }

private:
    bool m_spawn_prepared = false;
};

struct WorldPresentationReadiness {
    bool terrain = false;
    bool horizon = false;
    bool water = false;
    bool foliage = false;
    bool uploads = false;
    bool streaming = false;

    [[nodiscard]] constexpr std::uint32_t missing() const {
        return (terrain ? 0u : 1u) | (horizon ? 0u : 2u) | (water ? 0u : 4u) | (foliage ? 0u : 8u) |
               (uploads ? 0u : 16u) | (streaming ? 0u : 32u);
    }
    [[nodiscard]] constexpr bool ready() const {
        return missing() == 0;
    }
};

// What the loading screen says while the first view is prepared.
struct WorldPresentationStep {
    const char* text = "Preparing world presentation";
    float fraction = 0.0f;
    std::size_t done = 0, total = 1;
    const char* unit = "Streaming terrain";
};
constexpr WorldPresentationStep
DescribeWorldPresentation(bool preparing_far_land, std::size_t planned, std::size_t wanted) {
    if (!preparing_far_land)
        return {};
    if (wanted == 0)
        return {"Building distant land", 0.0f, 0, 1, "Distant land"};
    return {"Planning distant land",
            static_cast<float>(planned) / static_cast<float>(wanted),
            planned,
            wanted,
            "Distant tiles"};
}

enum class WorldPresentationState {
    Waiting,
    Ready,
    TimedOut
};

// Clock-free policy: the owner supplies elapsed steady-clock time and one
// observation per rendered frame. A new view shares the original deadline;
// timeout latches until world replacement. Only time bounds the wait: a fast PC
// draws thousands of loading frames while the same background work runs.
class WorldPresentationGate {
public:
    constexpr WorldPresentationState observe(const WorldPresentationReadiness& readiness,
                                             std::chrono::steady_clock::duration elapsed) {
        if (m_state != WorldPresentationState::Waiting) {
            return m_state;
        }
        ++m_frames;
        ++m_view_frames;
        m_waited = elapsed;
        m_missing = readiness.missing();
        if (readiness.ready() && m_view_frames >= kWorldPresentationMinimumFrames) {
            m_state = WorldPresentationState::Ready;
        } else if (elapsed >= kWorldPresentationWallDeadline) {
            m_state = WorldPresentationState::TimedOut;
        }
        return m_state;
    }
    constexpr void restart_for_view() {
        if (!timed_out()) {
            m_state = WorldPresentationState::Waiting;
            m_view_frames = 0;
            m_missing = 0;
        }
    }
    [[nodiscard]] constexpr bool waiting() const {
        return m_state == WorldPresentationState::Waiting;
    }
    [[nodiscard]] constexpr bool timed_out() const {
        return m_state == WorldPresentationState::TimedOut;
    }
    // The parts still unfinished at the last observation, one bit each.
    [[nodiscard]] constexpr std::uint32_t missing() const {
        return m_missing;
    }
    // How long the wait lasted, and the frames drawn meanwhile. Frames never end the wait.
    [[nodiscard]] constexpr double waited_seconds() const {
        return std::chrono::duration<double>(m_waited).count();
    }
    [[nodiscard]] constexpr unsigned frames() const {
        return m_frames;
    }
    // Automated readiness failures survive presentation deadlines. Normal play
    // can proceed on a presentation timeout without declaring automation ready.
    [[nodiscard]] constexpr bool permits_entry(bool automated, bool runtime_ready) const {
        return !waiting() && (!automated || (!timed_out() && runtime_ready));
    }
    [[nodiscard]] std::string missing_parts() const {
        constexpr std::array names{
            "terrain", "horizon", "water", "foliage", "uploads", "streaming"};
        std::string result;
        // Six fixed parts; allocate diagnostics only when requested on timeout.
        for (unsigned i = 0; i < names.size(); ++i) {
            if ((m_missing & (1u << i)) != 0) {
                if (!result.empty()) {
                    result += ',';
                }
                result += names[i];
            }
        }
        return result.empty() ? "minimum_frames" : result;
    }

private:
    unsigned m_frames = 0;
    unsigned m_view_frames = 0;
    std::chrono::steady_clock::duration m_waited{};
    std::uint32_t m_missing = 0;
    WorldPresentationState m_state = WorldPresentationState::Waiting;
};

// Tells the player that the world opened before everything had loaded. Each part that was
// missing has to be observed finished once; walking on may start new streaming, which is
// not the load they were told about. Capture and --no-ui runs never show it.
class LateWorldNotice {
public:
    static constexpr const char* kText =
        "The world is still loading. Some places may look unfinished for a moment.";

    constexpr void begin(const WorldPresentationGate& gate, bool player_sees_ui) {
        m_pending = player_sees_ui && gate.timed_out() ? gate.missing() : 0;
    }
    constexpr void observe(const WorldPresentationReadiness& now) {
        m_pending &= now.missing();
    }
    [[nodiscard]] constexpr bool pending() const {
        return m_pending != 0;
    }
    [[nodiscard]] constexpr const char* text() const {
        return pending() ? kText : "";
    }

private:
    std::uint32_t m_pending = 0;
};

} // namespace Luminumbra::Client
