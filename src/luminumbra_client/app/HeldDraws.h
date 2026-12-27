#pragma once

// Draws what is in the hands, or flies after a throw. The draw list changes only when a hand takes
// or gives something or the world around it changes; a moving hand only moves the draws that are in
// the list.

#include "app/KitGroundDraws.h"

#include <cstddef>
#include <cstdint>
#include <deque>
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
    using Draws = std::shared_ptr<const Rendering::StaticDrawSnapshot>;
    // The model of an item type. Empty when it has none; it may throw with the reason.
    using FindModel = std::function<std::optional<KitPlacement>(std::uint32_t type)>;

    explicit HeldDraws(FindModel find)
        : m_find(std::move(find)) {}

    // The parts that are in a hand now. One that `ground` does not know, as after loading a
    // save, gets the model of its type there. Without a model it shows as a plain box. Call it
    // before `ground` takes its snapshot.
    void Update(const std::vector<HeldPart>& held, KitGroundDraws& ground);

    // Nearby ground items and drops awaiting room use the same models and separate budgets.
    // Call it before `ground` takes its snapshot.
    void Lay(const world::GroundObjectStore& lying,
             const glm::dvec3& eye,
             KitGroundDraws& ground,
             const std::deque<world::GroundObject>& waiting = {});

    // Reads the models of these types now, once per world, so that the first item of a type does
    // not stop the game. `types` may throw with the reason.
    void Preload(const std::function<std::vector<std::uint32_t>()>& types);

    // `world`, which may be null, with the held parts at their places. The result stays the same
    // object while `world` and the held items do. Only the transforms of its held draws change.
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
    const std::optional<KitPlacement>& Model(std::uint32_t type);
    const KitPlacement& RestingModel(std::uint32_t type);
    void Move();

    FindModel m_find;
    std::map<std::uint32_t, std::optional<KitPlacement>> m_models; // by item type
    bool m_preloaded = false;
    std::vector<Item> m_items;
    Draws m_world;
    // No one else writes to it, and the renderer reads it between two calls of AddTo.
    std::shared_ptr<Rendering::StaticDrawSnapshot> m_list;
    std::size_t m_first = 0; // the first held draw in the list
    std::uint64_t m_revision = 0;
};

} // namespace Luminumbra::Client::App
