#pragma once

#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Systems {
using PropVector = std::array<float, 3>;
using PropRotation = std::array<float, 4>; // XYZW
struct PropMaterial {
    std::uint32_t density_kg_m3;
    std::uint16_t friction_milli, restitution_milli;
};
using ResolvePropMaterial = std::function<std::optional<PropMaterial>(std::string_view)>;

struct PropSolid {
    enum class Kind : std::uint8_t {
        Box,
        Sphere,
        Capsule
    };
    Kind kind{};
    std::string material_id;
    PropVector offset{}, half_extent{}; // sphere radius X, capsule radius X and half-height Y
    PropRotation rotation{0, 0, 0, 1};
    // Closed primitive by default. Compiled hollow solids supply an effective volume.
    std::optional<float> volume_m3;
};
struct PropBody {
    std::uint64_t id{}, group{}, part{};
    std::uint32_t mass_g{}, part_mass_g{};
    PropVector position{}, velocity{}, spin{};
    PropRotation rotation{0, 0, 0, 1};
    std::vector<PropSolid> solids;
    bool asleep{};
};
struct PropLink {
    std::uint64_t parent{}, child{};
    PropVector pivot{}; // shared anchor in the island's local metre frame
};
// Solid ground beside the floor, such as a boulder. It never moves.
struct PropObstacle {
    PropVector center{}, half_extent{}; // of a box
    PropRotation rotation{0, 0, 0, 1};
    std::string material_id;
};
struct PropScene {
    std::vector<PropBody> bodies;
    std::vector<PropLink> links;
    std::string floor_material_id;
    float floor_y{}; // of the plane above the island's own origin
    // Unit length and mostly up, for an island that rests on a slope.
    PropVector floor_normal{0, 1, 0};
    // Contacts name them as solids 1, 2, … of the floor, which is body 0 and its own solid 0.
    std::vector<PropObstacle> obstacles;
};
enum class PropWake : std::uint8_t {
    None,
    Impulse,
    Support,
    Grab,
    Buoyancy,
    Drive
};
struct PropInput {
    std::uint64_t body{}, actor{}, sequence{};
    PropWake cause{};
    PropVector impulse{}, lever{};
};
struct PropHorizon {
    // Shared host work already reserved this tick. The callback only probes frozen data.
    std::size_t characters{}, non_prop_bodies{}, pairs{}, contacts{};
    using Column = std::array<std::int32_t, 2>;
    std::span<const Column> reserved;
    std::function<bool(Column)> available;
};
struct PropMotion {
    PropVector position{}, velocity{}, spin{};
    PropRotation rotation{};
    bool active{}, suspended{};
    PropWake pending{};
};
struct PropContact {
    std::uint64_t first{}, second{};
    std::uint32_t first_solid{}, second_solid{};
    std::array<std::int32_t, 3> point_mm{};
    std::int16_t normal_y_milli{};
    bool onset{};
    auto operator<=>(const PropContact&) const = default;
};
struct PropStep {
    std::uint64_t tick{};
    std::size_t columns{}, pairs{}, awake{}, suspended{};
    std::vector<PropContact> contacts;
    std::vector<std::uint64_t> woke, settled, paused, resumed;
};

// Isolated fixed-step owner. The immutable, verified scene must be supplied again on restore.
// No runtime handles or callback addresses are durable identities.
class PropIsland {
public:
    static constexpr std::uint32_t kCodecVersion = 1;
    static constexpr std::size_t kBodies = 1024, kAwake = 128, kLinks = 256, kPairs = 4096,
                                 kContacts = 4096, kObstacles = 63;
    static constexpr std::size_t kMaxBytes = 8u * 1024 * 1024;
    static std::string Profile();
    struct Attachment {
        struct Member {
            std::uint64_t group, part;
            std::uint32_t mass_g;
        };
        std::uint64_t tick{};
        std::vector<Member> bodies; // ascending body ID
        std::size_t links{};
    };
    // Validate the bounded solver section before page adoption. Matching the
    // complete scene recipe and building Jolt are separate restore operations.
    static std::optional<Attachment> Inspect(std::string_view bytes);
    // For a scene with obstacles.
    static std::optional<Attachment> Inspect(std::string_view bytes, std::size_t obstacles);
    PropIsland();
    ~PropIsland();
    [[nodiscard]] bool Open(const PropScene&, const ResolvePropMaterial&, unsigned workers = 1);
    [[nodiscard]] bool Restore(const PropScene&,
                               const ResolvePropMaterial&,
                               std::string_view snapshot,
                               unsigned workers = 1);
    [[nodiscard]] bool
    Step(std::uint64_t tick, std::span<const PropInput>, const PropHorizon&, PropStep&);
    [[nodiscard]] std::string Capture() const;
    [[nodiscard]] std::optional<PropMotion> Motion(std::uint64_t body) const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};
} // namespace Luminumbra::Systems
