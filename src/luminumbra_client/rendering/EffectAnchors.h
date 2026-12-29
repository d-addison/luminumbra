#pragma once

// Places in the world that carry a particle emitter: a lit landmark, a dressed
// cave, an animal, a biome patch. Producers offer their anchors every frame for
// as long as the parent exists and is visible; an anchor that is not offered
// again retires with its particles. Selection is a pure function of the offers
// and the camera, independent of the order in which producers run.
//
// ONE-WAY RULE: anchors are read from world state and never written back.

#include <cstddef>
#include <cstdint>
#include <glm/glm.hpp>
#include <span>
#include <string>
#include <vector>

namespace Luminumbra::Rendering {

// In overflow order: a lower value keeps its emitter. Waterfall spray outranks
// them all; ParticlePass binds it first through bind_waterfall_frame.
enum class EffectSource : std::uint8_t {
    Landmark = 0, // a lit site; parent = Landmark::site
    CaveDressing, // parent = the cave's cluster id
    Wildlife,     // parent = the animal or group id
    Biome,        // parent = the biome id
    Count
};

struct EffectAnchor {
    // Identity: stable while the parent lives, unique within the source.
    EffectSource source = EffectSource::Landmark;
    std::uint64_t parent = 0;
    std::uint32_t index = 0; // several anchors of one parent

    std::string emitter; // file in data/common/particles
    glm::vec3 position{0.0f};
    glm::vec3 tint{1.0f};  // multiplies the emitter's colour curves
    float strength = 1.0f; // [0, 1] share of the authored spawn rate

    bool same_place(const EffectAnchor& other) const {
        return source == other.source && parent == other.parent && index == other.index;
    }
};

class EffectAnchorSet {
public:
    // Beyond this a mote covers less than a pixel.
    static constexpr float kReachM = 64.0f;
    // A misbehaving producer cannot grow the set without bound.
    static constexpr std::size_t kMaxOffers = 256;

    // Ignores anchors without an emitter, strength or finite place.
    void offer(const EffectAnchor& anchor);

    // Visible anchors, most important first: by source, then distance, then
    // identity. A repeated identity keeps its first place in that order. Ends
    // the frame: the next offer starts a new set. Valid until then.
    std::span<const EffectAnchor> select(const glm::vec3& camera);

    // Offers turned away at kMaxOffers in the selected frame.
    std::size_t refused_offers() const {
        return m_refused;
    }

private:
    std::vector<EffectAnchor> m_anchors;
    std::size_t m_refused = 0;
    bool m_selected = false;
};

} // namespace Luminumbra::Rendering
