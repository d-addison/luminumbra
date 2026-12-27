#pragma once

// Draws what is held, thrown or worn. Moving a part updates its transform in the existing list.

#include "app/KitGroundDraws.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <tuple>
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
        m_worn.clear();
    }
    void Wear(std::uint64_t body,
              const std::shared_ptr<const Rendering::StaticDraw>& model,
              const glm::dmat4& placement,
              bool shadow_only = false,
              bool cast_shadow = true,
              std::uint32_t generation = 0);

    // Nearby ground items and drops awaiting room use the same models and separate budgets.
    // Call it before `ground` takes its snapshot.
    void Lay(const world::GroundObjectStore& lying,
             const glm::dvec3& eye,
             KitGroundDraws& ground,
             const std::deque<world::GroundObject>& waiting = {});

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
    using Source = std::shared_ptr<const Rendering::StaticDraw>;
    using Binding = std::tuple<bool, std::uint64_t, Source>;
    struct Part {
        Binding binding;
        std::size_t slot = 0;
        std::uint32_t generation = 0;
        glm::dmat4 model{1.0};
        glm::dmat3 normal{1.0};
        double storyY = 0.0;
        bool reversed = false;
        bool shadow_only = false;
        bool cast_shadow = true;

        bool Place(const glm::dmat4& placement);
        void Write(Rendering::StaticDraw& draw) const;
    };
    const std::optional<KitPlacement>& Model(std::uint32_t type);
    const KitPlacement& RestingModel(std::uint32_t type);
    void Admit(std::size_t capacity);

    FindModel m_find;
    std::map<std::uint32_t, std::optional<KitPlacement>> m_models; // by item type
    bool m_preloaded = false;
    std::vector<Item> m_items;
    std::vector<Part> m_worn, m_admitted;
    std::vector<std::uint64_t> m_seen;
    std::map<Binding, std::size_t> m_slots;
    Draws m_world;
    // No one else writes to it, and the renderer reads it between two calls of AddTo.
    std::shared_ptr<Rendering::StaticDrawSnapshot> m_list;
    std::uint64_t m_revision = 0;
};

} // namespace Luminumbra::Client::App
