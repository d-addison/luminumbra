#pragma once

// The containers of the world: what stands where, how much fits in, and what lies in it when
// a player first comes near. Data, read together with the item catalogue.

#include "containers/ContainerPersistence.h"

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace luminumbra::game {
class ItemCatalogue;

// The outside of a container. The inside is its ContainerDefinition.
struct ContainerBody {
    std::array<std::int32_t, 3> half_mm{};
    std::string sound; // the physical material that it sounds like; empty is silent
    std::string model; // "<kit key>:<part id>"; empty draws a plain chest of this size
};

struct ContainerLoot {
    std::string item; // the container id of the item
    std::uint32_t min = 0;
    std::uint32_t max = 0;
};

// One container beside every structure of a kind.
struct ContainerPlace {
    std::string pool;
    std::string container;
    std::vector<ContainerLoot> loot;
};

struct ItemContainers {
    // The container screen has this many rows.
    static constexpr std::size_t kMaxSlots = 16;
    static constexpr const char* kSchema = "luminumbra.game.containers.v1";
    static constexpr const char* kRelativePath = "data/common/items/containers.json";

    std::shared_ptr<const Luminumbra::Containers::ContainerTables> tables;
    std::map<std::string, ContainerBody, std::less<>> bodies; // by definition id
    std::vector<ContainerPlace> places;

    // Strict: refuses an unknown item, pool rows without a container, and loot that could
    // not fit. A failure leaves `out` unchanged.
    static bool parse(std::string_view bytes,
                      const ItemCatalogue& items,
                      ItemContainers& out,
                      std::string& error);
};
} // namespace luminumbra::game
