#pragma once

// The containers of the world: what stands where, how much fits in, and what lies in it when
// a player first comes near. Data, read together with the item catalogue.

#include "containers/ContainerPersistence.h"
#include "game/CellCharge.h"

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

// A container that charges the one power cell lying in it. The rate is progress per eligible
// tick; the source decides which ticks are eligible.
struct ChargerRules {
    ChargeSource source = ChargeSource::Sun;
    std::uint32_t rate = 0;
};

struct ContainerLoot {
    std::string item; // the container id of the item
    std::uint32_t min = 0;
    std::uint32_t max = 0;
    // Only for an individual item (a power cell or a socketed tool). Such loot is "recovered":
    // every piece gets a serial of its own from the world's allocator when its place is first
    // stocked. A cell starts with `charge` whole units and is `damaged` when set; a tool starts
    // at `condition` percent with an empty socket.
    std::uint32_t charge = 0;
    bool damaged = false;
    std::uint32_t condition = 100;
    bool recovered = false;
};

// One container beside every structure of a kind.
struct ContainerPlace {
    std::string pool;
    std::string container;
    std::vector<ContainerLoot> loot;
};

// A container that stands on dry, level ground beside generated river water, found on a grid of
// `cell_m` metre cells. Each cell has at most one, chosen by the seed alone: the cell is probed
// for river water every `probe_m` metres from a seeded start, and the first few wet probes are
// searched up to `search_m` metres around; the water must lie within `reach_m` metres of the
// place.
struct ContainerBank {
    std::string container;
    std::uint32_t cell_m = 0;
    std::uint32_t probe_m = 0;  // spacing of the first look for water inside the cell
    std::uint32_t search_m = 0; // how far from a wet probe a dry, level place is looked for
    std::uint32_t reach_m = 0;
};

struct ItemContainers {
    // The container screen has this many rows.
    static constexpr std::size_t kMaxSlots = 16;
    static constexpr std::uint32_t kMaxChargeRate = 4096;
    static constexpr std::size_t kMaxBanks = 4;
    static constexpr const char* kSchema = "luminumbra.game.containers.v1";
    static constexpr const char* kRelativePath = "data/common/items/containers.json";

    std::shared_ptr<const Luminumbra::Containers::ContainerTables> tables;
    std::map<std::string, ContainerBody, std::less<>> bodies; // by definition id
    std::vector<ContainerPlace> places;
    std::vector<ContainerBank> banks;
    std::map<std::string, ChargerRules, std::less<>> chargers; // by definition id

    // Strict: refuses an unknown item, pool rows without a container, and loot that could
    // not fit. A failure leaves `out` unchanged.
    static bool parse(std::string_view bytes,
                      const ItemCatalogue& items,
                      ItemContainers& out,
                      std::string& error);
};
} // namespace luminumbra::game
