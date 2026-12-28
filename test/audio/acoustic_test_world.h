#pragma once

// Block terrain for the sound tests: solid everywhere except the carved boxes.

#include "audio/AcousticGrid.h"

#include <map>
#include <tuple>
#include <vector>

namespace Luminumbra::Client::Audio::AcousticTest {

struct Box {
    glm::ivec3 low{0};
    glm::ivec3 high{0}; // Exclusive.
    std::uint8_t material = 0;
};

class BlockWorld final : public IAcousticTerrain {
public:
    explicit BlockWorld(std::uint8_t ground = 1)
        : ground_(ground) {}

    void Set(const Box& box) {
        boxes_.push_back(box);
        const auto brick = [](int cell) {
            return cell >= 0 ? cell / 16 : -((15 - cell) / 16);
        };
        for (int z = brick(box.low.z); z <= brick(box.high.z - 1); ++z)
            for (int y = brick(box.low.y); y <= brick(box.high.y - 1); ++y)
                for (int x = brick(box.low.x); x <= brick(box.high.x - 1); ++x)
                    ++revisions_[{x, y, z}];
    }
    std::uint8_t At(const glm::ivec3& cell) const {
        std::uint8_t material = ground_;
        for (const Box& box : boxes_)
            if (cell.x >= box.low.x && cell.y >= box.low.y && cell.z >= box.low.z &&
                cell.x < box.high.x && cell.y < box.high.y && cell.z < box.high.z)
                material = box.material;
        return material;
    }

    std::optional<std::uint64_t> Revision(const glm::ivec3& brick) override {
        const auto found = revisions_.find({brick.x, brick.y, brick.z});
        return found == revisions_.end() ? 1u : 1u + found->second;
    }
    bool Fill(const glm::ivec3& brick,
              std::array<std::uint8_t, AcousticBrick::kCells>& cells) override {
        ++fills;
        for (int z = 0; z < 16; ++z)
            for (int y = 0; y < 16; ++y)
                for (int x = 0; x < 16; ++x)
                    cells[AcousticBrick::Index(x, y, z)] = At(brick * 16 + glm::ivec3(x, y, z));
        return true;
    }

    std::size_t fills = 0;

private:
    std::uint8_t ground_;
    std::vector<Box> boxes_;
    std::map<std::tuple<int, int, int>, std::uint64_t> revisions_;
};

// Shares one world between a test and the spatializer that owns its terrain.
class BlockWorldView final : public IAcousticTerrain {
public:
    explicit BlockWorldView(BlockWorld& world)
        : world_(world) {}
    std::optional<std::uint64_t> Revision(const glm::ivec3& brick) override {
        return world_.Revision(brick);
    }
    bool Fill(const glm::ivec3& brick,
              std::array<std::uint8_t, AcousticBrick::kCells>& cells) override {
        return world_.Fill(brick, cells);
    }

private:
    BlockWorld& world_;
};

} // namespace Luminumbra::Client::Audio::AcousticTest
