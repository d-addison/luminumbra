#pragma once

#include "luminumbra_common/animation/AnimationRuntime.h"
#include "luminumbra_common/body/BodyState.h"
#include "luminumbra_common/components/CoreComponents.h"

#include <entt/entity/registry.hpp>
#include <memory>
#include <utility>

namespace Luminumbra::Client::App {

// The scene holds the only strong reference. Destroying the registry or recycling the
// entity invalidates the handle, even if the next scene uses the same address and ids.
class FigureEntity {
    struct Identity {
        entt::registry& scene;
        entt::entity entity;
        luminumbra::body::BodyKey key;
    };
    struct Marker {
        std::shared_ptr<const Identity> identity;
    };

public:
    FigureEntity() = default;
    FigureEntity(const FigureEntity&) = delete;
    FigureEntity& operator=(const FigureEntity&) = delete;
    FigureEntity(FigureEntity&&) noexcept = default;
    FigureEntity& operator=(FigureEntity&& other) noexcept {
        if (this != &other) {
            Retire();
            m_identity = std::move(other.m_identity);
        }
        return *this;
    }
    ~FigureEntity() {
        Retire();
    }

    [[nodiscard]] bool Matches(const entt::registry& scene,
                               const luminumbra::body::BodyKey& key) const {
        const auto id = m_identity.lock();
        return id && &id->scene == &scene && id->key == key && Attached(*id) &&
               scene.all_of<Components::TransformComponent,
                            Components::SkinnedMeshComponent,
                            luminumbra::animation::AnimationPlayerComponent>(id->entity);
    }

    [[nodiscard]] entt::entity Get() const {
        const auto id = m_identity.lock();
        return id ? id->entity : entt::null;
    }

    void Create(entt::registry& scene, const luminumbra::body::BodyKey& key) {
        Retire();
        const auto entity = scene.create();
        const auto id = std::make_shared<Identity>(Identity{scene, entity, key});
        scene.emplace<Marker>(entity, id);
        m_identity = id;
        scene.emplace<Components::TransformComponent>(entity);
        scene.emplace<Components::SkinnedMeshComponent>(entity);
        scene.emplace<luminumbra::animation::AnimationPlayerComponent>(entity);
    }

    void Retire() {
        const auto id = m_identity.lock();
        m_identity.reset();
        if (id && Attached(*id))
            id->scene.destroy(id->entity);
    }

private:
    static bool Attached(const Identity& id) {
        const auto* marker = id.scene.try_get<Marker>(id.entity);
        return marker && marker->identity.get() == &id;
    }
    std::weak_ptr<const Identity> m_identity;
};

} // namespace Luminumbra::Client::App
