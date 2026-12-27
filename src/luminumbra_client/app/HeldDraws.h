#pragma once

// Draws what is held, thrown or worn. Moving a part updates its transform in the existing list.

#include "app/KitGroundDraws.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <vector>

namespace Luminumbra::Client::App {

class HeldDraws {
public:
    static constexpr double kRange = 48.0;        // metres
    static constexpr std::size_t kMaxLying = 256; // drawn at once
    static constexpr std::size_t kDrawLimit = 65536;
    using Draws = std::shared_ptr<const Rendering::StaticDrawSnapshot>;
    // The model of an item type. Empty when it has none; it may throw with the reason.
    using FindModel = std::function<std::optional<KitPlacement>(std::uint32_t type)>;

    explicit HeldDraws(FindModel find)
        : m_find(std::move(find)) {}

    // The parts that are in a hand now. One that `ground` does not know, as after loading a
    // save, gets the model of its type there. Without a model it shows as a plain box. Call it
    // before `ground` takes its snapshot.
    void Update(std::vector<HeldPart> held, KitGroundDraws& ground);

    // Start a fresh set of worn parts before AddTo. Each model has a distinct node name on
    // its wearer. A wearer is never a ground object, even when their numbers coincide.
    void BeginWear() {
        m_wornCount = 0;
    }
    void Wear(std::uint64_t body,
              const std::shared_ptr<const Rendering::StaticDraw>& model,
              const glm::dmat4& placement,
              bool shadow_only = false,
              bool cast_shadow = true);

    // Every item that lies near `eye` and that `ground` does not know yet, as after a load or in
    // somebody else's world: with the model of its type, or as a plain box. Call it before
    // `ground` takes its snapshot.
    void Lay(const world::GroundObjectStore& lying, const glm::dvec3& eye, KitGroundDraws& ground);

    // Reads the models of these types now, once per world, so that the first item of a type does
    // not stop the game. `types` may throw with the reason.
    void Preload(const std::function<std::vector<std::uint32_t>()>& types);

    // Add held and worn parts to `world`, which may be null. Reuse the list while the
    // world and the set of parts stay the same.
    Draws AddTo(Draws world);

    // The world is gone. Models are looked up again, so reloaded kits count.
    void Clear();

private:
    struct Item {
        std::uint64_t id = 0;
        Draws model;
        glm::dvec3 pivot{};
        glm::dvec3 position{};
        float yaw = 0.0f;
    };
    struct Worn {
        std::uint64_t body = 0;
        std::shared_ptr<const Rendering::StaticDraw> model;
        glm::dmat4 placement{1.0};
        bool shadow_only = false;
        bool cast_shadow = true;
    };
    const std::optional<KitPlacement>& Model(std::uint32_t type);
    void Move();

    FindModel m_find;
    std::map<std::uint32_t, std::optional<KitPlacement>> m_models; // by item type
    bool m_preloaded = false;
    std::vector<Item> m_items;
    std::vector<Worn> m_worn;
    std::size_t m_wornCount = 0;
    std::vector<std::size_t> m_admittedHeld;
    std::vector<std::size_t> m_admittedWorn;
    Draws m_world;
    // No one else writes to it, and the renderer reads it between two calls of AddTo.
    std::shared_ptr<Rendering::StaticDrawSnapshot> m_list;
    std::size_t m_first = 0; // the first held draw in the list
    std::uint64_t m_revision = 0;
};

} // namespace Luminumbra::Client::App
