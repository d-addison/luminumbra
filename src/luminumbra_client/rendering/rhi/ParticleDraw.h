#pragma once

#include "GraphicsDevice.h"

#include <array>
#include <cstdint>
#include <vector>

namespace Luminumbra::Rendering {
class Shader;
namespace Rhi {

#pragma pack(push, 1)
struct ParticleInstance {
    float pos[3];
    float size;
    std::uint8_t color[4];
    std::uint16_t atlas_layer;
    std::int8_t rotation;
    std::uint8_t streak;
};
#pragma pack(pop)
static_assert(sizeof(ParticleInstance) == 24);

// Fixed-capacity per-instance motion history stream paired with ParticleInstance.
#pragma pack(push, 1)
struct ParticleMotionHistory {
    float prev_pos[3];
    float has_history;
};
#pragma pack(pop)
static_assert(sizeof(ParticleMotionHistory) == 16);

enum class ParticleTopology : std::uint8_t {
    BillboardStrip = 0,
    GeometryPoints = 1,
};

// Persistent mappings for instances, motion history and the shared vertex layout
// retire as one generation. No per-frame storage allocations occur after init().
class ParticleBuffers {
public:
    static constexpr std::size_t kMaxInstances = 65536;
    static constexpr std::size_t kRingFrames = 2;
    static constexpr std::size_t kHistoryRingBytes = kMaxInstances * sizeof(ParticleMotionHistory);
    static constexpr std::size_t kTotalHistoryBytes = kRingFrames * kHistoryRingBytes;
    ParticleBuffers() = default;
    ParticleBuffers(const ParticleBuffers&) = delete;
    ParticleBuffers& operator=(const ParticleBuffers&) = delete;
    ~ParticleBuffers();
    void init();
    void reset();
    GeometryHandle handle() const {
        return handle_;
    }
    // Hands the first records of a slot to the device. OpenGL reads them where they are.
    void publish(std::size_t ring, std::size_t count) const;
    ParticleInstance* mapping(std::size_t ring) const {
        return mappings_.at(ring);
    }
    ParticleMotionHistory* history_mapping(std::size_t ring) const {
        return history_mappings_.at(ring);
    }
    std::uint64_t history_allocations() const {
        return history_allocations_;
    }
    std::uint64_t history_storage_bytes() const {
        return handle_ ? kTotalHistoryBytes : 0u;
    }

    // Read-only inventory bridge for RenderPipeline's shutdown counters.
    u32 vao() const;
    u32 instance_buffer(std::size_t ring) const;
    u32 history_buffer(std::size_t ring) const;

private:
    GeometryHandle handle_;
    std::vector<ParticleInstance> kept_; // Both slots, when no memory is shared.
    std::vector<ParticleMotionHistory> kept_history_;
    std::array<ParticleInstance*, kRingFrames> mappings_{};
    std::array<ParticleMotionHistory*, kRingFrames> history_mappings_{};
    std::uint64_t history_allocations_ = 0;
};

struct ParticleDraw {
    static constexpr HistoryClass history_class = HistoryClass::Particles;

    const RenderResourceRegistry& resources;
    TargetHandle target;
    Extent extent;
    ProgramHandle program;
    GeometryHandle geometry;
    std::size_t ring, count;
    bool cull_enabled;
    std::array<SampledTexture, 4> textures;
    ParameterWriter write;
    Shader* diagnostic_source;
    TextureHandle motion_target{};
    ParticleTopology topology = ParticleTopology::BillboardStrip;
};

void apply_particle_blend(bool mark_coverage = false);

} // namespace Rhi
} // namespace Luminumbra::Rendering
