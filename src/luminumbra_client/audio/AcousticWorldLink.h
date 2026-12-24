#pragma once

// Lets one spatializer follow the player from world to world. The spatializer lives
// as long as the sound engine; the game replaces worlds while it runs. Client owner
// thread only.

#include "AcousticGrid.h"

#include <cstdint>
#include <memory>
#include <utility>

namespace Luminumbra::Client::Audio {

class AcousticWorldLink {
public:
    // `terrain` may use `owner`. The link does not keep the owner alive, and does not
    // touch the terrain once the owner is gone.
    void Attach(std::weak_ptr<const void> owner, std::unique_ptr<IAcousticTerrain> terrain) {
        owner_ = std::move(owner);
        terrain_ = std::move(terrain);
        ++world_;
    }
    void Detach() {
        if (terrain_)
            Attach({}, nullptr);
    }
    [[nodiscard]] bool AttachedTo(const std::weak_ptr<const void>& owner) const {
        return terrain_ && !owner_.owner_before(owner) && !owner.owner_before(owner_);
    }

    // What the spatializer reads. Everything is open while no world is attached.
    [[nodiscard]] static std::unique_ptr<IAcousticTerrain>
    Terrain(std::shared_ptr<const AcousticWorldLink> link) {
        return std::make_unique<Follower>(std::move(link));
    }

private:
    class Follower final : public IAcousticTerrain {
    public:
        explicit Follower(std::shared_ptr<const AcousticWorldLink> link)
            : link_(std::move(link)) {}
        [[nodiscard]] std::uint64_t World() const override {
            return link_->world_;
        }
        [[nodiscard]] std::optional<std::uint64_t> Revision(const glm::ivec3& brick) override {
            const auto alive = link_->owner_.lock();
            return alive ? link_->terrain_->Revision(brick) : std::nullopt;
        }
        [[nodiscard]] bool Fill(const glm::ivec3& brick,
                                std::array<std::uint8_t, AcousticBrick::kCells>& cells) override {
            const auto alive = link_->owner_.lock();
            return alive && link_->terrain_->Fill(brick, cells);
        }

    private:
        std::shared_ptr<const AcousticWorldLink> link_;
    };

    std::weak_ptr<const void> owner_;
    std::unique_ptr<IAcousticTerrain> terrain_;
    std::uint64_t world_ = 0;
};

} // namespace Luminumbra::Client::Audio
