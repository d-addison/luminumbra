#pragma once

#include "GraphicsDevice.h"

#include <array>
#include <cstdint>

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

// Both persistent mappings and the shared vertex layout retire as one generation.
class ParticleBuffers {
public:
    static constexpr std::size_t kMaxInstances = 65536;
    static constexpr std::size_t kRingFrames = 2;
    ParticleBuffers() = default;
    ParticleBuffers(const ParticleBuffers&) = delete;
    ParticleBuffers& operator=(const ParticleBuffers&) = delete;
    ~ParticleBuffers();
    void init();
    void reset();
    GeometryHandle handle() const {
        return handle_;
    }
    ParticleInstance* mapping(std::size_t ring) const {
        return mappings_.at(ring);
    }

    // Read-only inventory bridge for RenderPipeline's shutdown counters.
    u32 vao() const;
    u32 instance_buffer(std::size_t ring) const;

private:
    GeometryHandle handle_;
    std::array<ParticleInstance*, kRingFrames> mappings_{};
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
};

void apply_particle_blend(bool mark_coverage = false);

} // namespace Rhi
} // namespace Luminumbra::Rendering
