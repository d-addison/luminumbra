#pragma once

// What loose props sound like: hands that take them or let go, hits and drags
// from the contacts of their solver islands, and
// a crack or a break from the damage they take. Presentation only.

#include "audio/PropAudio.h"
#include "audio/PropIslandSounds.h"
#include "luminumbra_common/world/LooseProps.h"

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Materials {
class PhysicalMaterialRegistry;
}

namespace Luminumbra::Client::App {

class PropSounds final : public world::PropListener {
public:
    // The physical material of the ground at a place, or empty.
    using GroundMaterial = Audio::PropGround;

    PropSounds() = default;
    ~PropSounds() override;
    PropSounds(const PropSounds&) = delete;
    PropSounds& operator=(const PropSounds&) = delete;

    // Listens to these props from now on, or to none. Call it with null before they go away.
    void Attach(world::LooseProps* props,
                const Materials::PhysicalMaterialRegistry* materials = nullptr,
                GroundMaterial ground = {});
    [[nodiscard]] const world::LooseProps* Attached() const {
        return m_props;
    }
    // Once per frame. Hands over what happened since the last one, and the drags that go on.
    // Without `playing` it is forgotten.
    void Play(bool playing, std::vector<Audio::WorldSound>& handed, PropAudio::Queue& queue);

    void OnPropStep(const world::PropStepReport& report) override;
    void OnPropHands(const world::PropHandsReport& report) override;
    void OnPropDamage(const world::PropDamageReport& report) override;
    // A closed island has no contacts left: its drags stop with it and never overlap its successor.
    void OnPropIslandClosed(std::uint64_t island) override;

private:
    struct Island {
        Audio::PropIslandSounds sounds;
        unsigned idle = 0; // frames since its last step
    };

    world::LooseProps* m_props = nullptr;
    const Materials::PhysicalMaterialRegistry* m_materials = nullptr;
    GroundMaterial m_ground;
    std::map<std::uint64_t, Island> m_islands;
    std::vector<Audio::WorldSound> m_sounds;
    std::vector<PropAudio::Cue> m_cues;
    std::uint64_t m_handled = 0; // reports of hands so far
};

} // namespace Luminumbra::Client::App
