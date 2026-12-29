#pragma once

#include "audio/PropAudio.h"
#include "luminumbra_common/components/CombustionComponents.h"
#include "luminumbra_common/components/LightingComponents.h"

#include <glm/mat3x3.hpp>

#include <optional>

namespace Luminumbra::Client::PropAudio {

struct Surface {
    Site site;
    std::string material_id;
    float inverse_kg = 0; // zero for fixed supports
    glm::vec3 center{};
    glm::mat3 inverse_inertia{0}; // world space
    float wet = 0;
    float size = 1;
    float damping = 1;
};

struct Contact {
    Surface striker, receiver;
    glm::vec3 normal, point;
    float closing_mps;
    float slip_mps = 0;
    float rim_mps = 0;
    float load_n = 0;
    float seam_pitch_m = 0;
    bool footstep = false;
};

[[nodiscard]] float ImpactEnergy(const Contact& contact);

class ContactMixer {
public:
    // Complete post-step manifold for this tick. Missing pairs separate.
    std::vector<Cue> Advance(const SoundMaterials& rows,
                             std::uint64_t revision,
                             std::uint64_t tick,
                             std::span<const Contact> contacts);

private:
    struct Motion {
        std::optional<Layer> layer;
        unsigned quiet = 0;
        unsigned phase = 0;
    };
    using Pair = std::pair<Site, Site>;
    std::map<Pair, Motion> touching;
    std::optional<std::uint64_t> last_tick;
};

enum class Mode {
    Stopped,
    Loaded,
    Coasting,
    Jammed
};
struct Machine {
    Mode mode;
    float turns; // signed, unwrapped shaft position at interval start
    float turns_per_second;
    float effort; // normalized
};

[[nodiscard]] std::vector<Cue> Drive(const PartSound& sound,
                                     const Site& site,
                                     glm::vec3 point,
                                     std::uint64_t tick,
                                     std::optional<Mode> previous,
                                     Machine shaft);
[[nodiscard]] std::optional<Cue> Bed(const PartSound& sound,
                                     const Site& site,
                                     glm::vec3 point,
                                     std::uint64_t tick,
                                     Layer layer,
                                     float strength);

struct DestructionEvent {
    Event event;
    Layer layer;
    std::uint64_t sample;
    glm::vec3 point;
    bool support_lost = false;
};
[[nodiscard]] std::vector<Cue> Destruction(const PartSound& sound,
                                           std::span<const DestructionEvent> events);

struct FirePresentation {
    float flame = 0, smoke = 0, char_fraction = 0;
    float ember_glow = 0;
    std::optional<Components::PointLightComponent> light;
    std::optional<Cue> crackle;
};

[[nodiscard]] FirePresentation PresentFire(const PartSound& sound,
                                           const Site& site,
                                           glm::vec3 point,
                                           std::uint64_t tick,
                                           const Components::CombustibleComponent& fuel,
                                           const Components::PropCombustionComponent& prop,
                                           bool draw,
                                           bool light_available);

[[nodiscard]] Cue FireChange(const PartSound& sound,
                             const Site& site,
                             glm::vec3 point,
                             const Components::FireTransition& change);

} // namespace Luminumbra::Client::PropAudio
