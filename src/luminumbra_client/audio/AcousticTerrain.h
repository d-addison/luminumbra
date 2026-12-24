#pragma once

// Reads streamed terrain chunks into the sound grid. Client owner thread only: it
// is the thread that commits chunk data. Never writes to the world.

#include "AcousticGrid.h"

namespace Luminumbra::Systems {
class SHIELD_WorldSystem;
}

namespace Luminumbra::Client::Audio {

class AcousticTerrain final : public IAcousticTerrain {
public:
    // `world` must outlive this object.
    explicit AcousticTerrain(const Systems::SHIELD_WorldSystem& world)
        : world_(world) {}

    [[nodiscard]] std::optional<std::uint64_t> Revision(const glm::ivec3& brick) override;
    [[nodiscard]] bool Fill(const glm::ivec3& brick,
                            std::array<std::uint8_t, AcousticBrick::kCells>& cells) override;

private:
    const Systems::SHIELD_WorldSystem& world_;
};

} // namespace Luminumbra::Client::Audio
