#pragma once

// What hands and weapons sound like: picking up, putting down, throwing and landing
// of objects, swings, hits and blocks, and equipment. Each function reads the report
// of a finished simulation step and returns requests for SendWorldSound.

#include "audio/WorldSounds.h"

#include <functional>
#include <map>
#include <variant>

namespace luminumbra::body {
enum class Strike : std::uint8_t;
enum class Defense : std::uint8_t;
struct BodyKey;
struct BodyImpact;
struct CarryGraph;
struct CustodyReport;
struct MeleeState;
} // namespace luminumbra::body

namespace Luminumbra::world {
enum class PropHandling : std::uint8_t;
enum class SessionActionKind : std::uint8_t;
struct PropHandsReport;
} // namespace Luminumbra::world

namespace Luminumbra::Client::Audio {

// One lookup for committed actions, whichever controller produced them. Null means that
// another source (e.g. a material contact) owns the sound or the action is unknown.
using ActionSource = std::variant<world::SessionActionKind,
                                  world::PropHandling,
                                  luminumbra::body::Strike,
                                  luminumbra::body::Defense,
                                  AnimalMovement,
                                  AnimalDoing>;
[[nodiscard]] const char* ActionCue(ActionSource source, unsigned technology = 0);

// The physical material ID of an object, or empty when nobody knows it.
using ObjectMaterial = std::function<std::string(const luminumbra::body::BodyKey&)>;

// Follows carried and thrown objects from step to step. An object first seen in a hand
// was not picked up just now.
class CustodySounds {
public:
    // `graph` is the one the step left, `report` what it published.
    [[nodiscard]] std::vector<WorldSound> Step(std::uint64_t tick,
                                               const luminumbra::body::CustodyReport& report,
                                               const luminumbra::body::CarryGraph& graph,
                                               const ObjectMaterial& material);

private:
    struct Seen {
        bool held = false;
        bool flying = false;
        float speed_mps = 0.0f;
    };
    std::map<std::uint64_t, Seen> m_seen;
};

// The swing itself, once, as the weapon starts to move.
[[nodiscard]] std::vector<WorldSound> SwingSounds(const luminumbra::body::BodyKey& who,
                                                  const luminumbra::body::MeleeState& before,
                                                  const luminumbra::body::MeleeState& now,
                                                  const glm::vec3& at);

struct ImpactMaterials {
    std::string weapon; // Physical material IDs; empty when unknown.
    std::string target; // Of the ground, wall, prop or shield. Unused for a hit on a body.
};
// A loose prop comes into the hands or leaves them. What it touches is heard from its own
// contacts. `serial` differs for every report.
[[nodiscard]] WorldSound PropHandsSound(const world::PropHandsReport& report, std::uint64_t serial);
// What the weapon met: a body, a guard, a loose prop, or the world. At most two sounds.
[[nodiscard]] std::vector<WorldSound> ImpactSounds(const luminumbra::body::BodyImpact& impact,
                                                   const ImpactMaterials& materials);

// A confirmed change of the item readied in a hand.
struct EquipChange {
    std::uint64_t owner = 0;
    std::uint64_t tick = 0;
    std::uint32_t slot = 0;
    bool on = true;
    glm::vec3 position{0.0f};
};
[[nodiscard]] WorldSound EquipSound(const EquipChange& change);

} // namespace Luminumbra::Client::Audio
