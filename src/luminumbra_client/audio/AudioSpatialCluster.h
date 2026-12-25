#pragma once

#include "../../../include/luminumbra/core/Types.h"
#include "luminumbra_common/components/audio/AudioTypes.h"
#include <cstddef>
#include <functional>
#include <glm/glm.hpp>
#include <memory>
#include <optional>
#include <unordered_map>
#include <vector>

namespace Luminumbra::Systems {
class PhysicsSystem;
}

namespace Luminumbra::Client {

// Forward declarations
class MiniaudioManager;

struct AudioSource {
    glm::vec3 position;
    float volume;
    float min_distance;
    float max_distance;
    bool is_active;
    // Full MiniaudioManager handle. Keep it 64-bit: narrowing it to 32 bits would let two
    // live voices whose handles differ only in the high word share one slot.
    Luminumbra::Common::AudioEventHandle event_handle;
    float last_calculated_attenuation;
    int cluster_id = -1; // Which cluster this source belongs to
};

struct ClusterNode {
    struct AABB {
        glm::vec3 min;
        glm::vec3 max;

        AABB() = default;
        AABB(const glm::vec3& min_point, const glm::vec3& max_point)
            : min(min_point)
            , max(max_point) {}

        bool contains(const glm::vec3& point) const {
            return point.x >= min.x && point.x <= max.x && point.y >= min.y && point.y <= max.y &&
                   point.z >= min.z && point.z <= max.z;
        }

        float distance_to(const glm::vec3& point) const {
            glm::vec3 closest = glm::clamp(point, min, max);
            return glm::distance(point, closest);
        }
    };

    AABB bounds;
    std::vector<AudioSource*> sources;
    std::unique_ptr<ClusterNode> children[8]; // Octree
    bool is_leaf = true;

    // Cluster properties
    float combined_volume = 0.0f;
    glm::vec3 center_of_mass = glm::vec3(0.0f);
    int cluster_id = -1;

    ClusterNode() = default;
    ClusterNode(const AABB& node_bounds)
        : bounds(node_bounds) {}
};

enum class AudioDetailLevel {
    Off = 0,    // No processing
    Low = 1,    // Simple distance attenuation only
    Medium = 2, // Distance + basic occlusion
    High = 3,   // Full 3D processing
    Ultra = 4   // Full processing + reverb/effects
};

class AudioSpatialCluster {
public:
    AudioSpatialCluster();
    ~AudioSpatialCluster();

    // Main update function - call once per frame
    void Update(const glm::vec3& listener_pos, float delta_time);

    // Source management
    void AddAudioSource(Luminumbra::Common::AudioEventHandle event_handle,
                        const glm::vec3& position,
                        float volume,
                        float min_distance,
                        float max_distance);
    void RemoveAudioSource(Luminumbra::Common::AudioEventHandle event_handle);
    // Shutdown has no next update to retire inactive sources or cached pointers.
    void ClearSources() {
        m_root_cluster.reset();
        m_cluster_count = 0;
        m_sources_to_process.clear();
        m_active_sources.clear();
        m_time_since_last_update = 0.0f;
    }
    void UpdateSourcePosition(Luminumbra::Common::AudioEventHandle event_handle,
                              const glm::vec3& position);
    void UpdateSourceVolume(Luminumbra::Common::AudioEventHandle event_handle, float volume);

    // Clustering system
    void BuildClusters();
    void ProcessClusteredAudio(const glm::vec3& listener_pos);

    // Occlusion system
    void CalculateBatchedOcclusion(const std::vector<AudioSource*>& sources,
                                   const glm::vec3& listener_pos);
    void SetPhysicsRaycastCallback(
        std::function<bool(const glm::vec3&, const glm::vec3&, float&)> callback);
    void SetPhysicsSystem(::Luminumbra::Systems::PhysicsSystem* physics_system) {
        m_physics_system = physics_system;
    }

    // public, read-only occlusion query (0 = clear line of sight,
    // rising toward ~1 = fully blocked). When a physics system is set it casts a
    // ray through the world geometry (real occlusion); otherwise it uses the
    // mockable raycast callback; with neither it returns 0. Thin wrapper over the
    // internal CalculateOcclusion — exists so tests/diagnostics can probe a
    // source->listener pair without driving the whole Update pipeline.
    float QueryOcclusion(const glm::vec3& source_pos, const glm::vec3& listener_pos) const {
        return CalculateOcclusion(source_pos, listener_pos);
    }

    // Performance tuning
    void SetMaxAudioSources(int max_sources) {
        m_max_audio_sources = max_sources;
    }
    void SetClusteringEnabled(bool enabled) {
        m_clustering_enabled = enabled;
    }
    void SetOcclusionEnabled(bool enabled) {
        m_occlusion_enabled = enabled;
    }

    // Debug information
    std::size_t GetActiveSourceCount() const {
        return m_active_sources.size();
    }
    // Stored attenuation, including inactive sources until the next update retires them.
    // Returns no value after retirement or for an unknown handle.
    std::optional<float>
    GetSourceAttenuation(Luminumbra::Common::AudioEventHandle event_handle) const;
    int GetClusterCount() const {
        return m_cluster_count;
    }

private:
    // Audio source storage
    // Source changes and physics batch callbacks run on the main thread. Only this
    // map owns sources between calls; queued callbacks retain weak identities.
    std::unordered_map<Luminumbra::Common::AudioEventHandle, std::shared_ptr<AudioSource>>
        m_active_sources;
    std::vector<AudioSource*> m_sources_to_process; // Cached for performance

    // Clustering system
    std::unique_ptr<ClusterNode> m_root_cluster;
    int m_cluster_count = 0;
    static constexpr int MAX_SOURCES_PER_CLUSTER = 8;
    static constexpr int MAX_CLUSTER_DEPTH = 4;
    static constexpr float CLUSTER_MERGE_DISTANCE = 20.0f;

    // LOD system
    AudioDetailLevel CalculateDetailLevel(const AudioSource& source, const glm::vec3& listener_pos);
    void
    ApplyLODProcessing(AudioSource& source, AudioDetailLevel detail, const glm::vec3& listener_pos);

    // Clustering internals
    void BuildRecursive(ClusterNode* node, const std::vector<AudioSource*>& sources, int depth);
    void ProcessClusterRecursive(ClusterNode* node, const glm::vec3& listener_pos);
    void CalculateClusterProperties(ClusterNode* node);
    void ApplyClusterAttenuation(ClusterNode* node, float attenuation);

    // Occlusion system
    std::function<bool(const glm::vec3&, const glm::vec3&, float&)> m_raycast_callback;
    ::Luminumbra::Systems::PhysicsSystem* m_physics_system = nullptr;
    float CalculateOcclusion(const glm::vec3& source_pos, const glm::vec3& listener_pos) const;
    float CalculateDistanceAttenuation(const AudioSource& source, float distance);
    float CalculateAttenuation(const AudioSource& source,
                               const glm::vec3& listener_pos,
                               bool include_occlusion);

    // Performance settings
    int m_max_audio_sources = 128;
    bool m_clustering_enabled = true;
    bool m_occlusion_enabled = true;
    float m_update_interval = 1.0f / 30.0f; // Update at 30Hz
    float m_time_since_last_update = 0.0f;

    // Distance-based culling
    static constexpr float MAX_AUDIO_DISTANCE = 500.0f;
    static constexpr float PRIORITY_DISTANCE = 50.0f; // High detail within 50m
    static constexpr float MEDIUM_DISTANCE = 100.0f;  // Medium detail within 100m
    static constexpr float LOW_DISTANCE = 200.0f;     // Low detail within 200m
};

} // namespace Luminumbra::Client
