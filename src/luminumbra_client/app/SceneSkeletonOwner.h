#pragma once

// Single owner for one scene entity's skinned-mesh and skeleton lifetime.
// Guarantees that any selected view is detached and the entity is destroyed
// in its still-live originating scene before the figure owning its skeleton
// is released, and invalidates handles safely if that scene is already gone.

#include "app/PlayerFigure.h"
#include "luminumbra_common/animation/AnimationRuntime.h"
#include "luminumbra_common/components/CoreComponents.h"

#include <entt/entt.hpp>

#include <cstdint>
#include <memory>
#include <string>
#include <utility>

namespace Luminumbra::Client::App {

class SceneSkeletonOwner {
public:
    struct SceneLifetime {
        entt::registry* registry = nullptr;
    };

    // Takes the selected view away again. `owner` is the entity this owner bound: the callback
    // clears the selection only while it still names that entity, so a view that another owner
    // selected in the meantime stays.
    struct ViewDetach {
        std::weak_ptr<const void> token;
        void* target = nullptr;
        void (*detach)(void* target, entt::entity owner) = nullptr;
    };

    SceneSkeletonOwner() = default;
    ~SceneSkeletonOwner() {
        Release();
    }
    SceneSkeletonOwner(const SceneSkeletonOwner&) = delete;
    SceneSkeletonOwner& operator=(const SceneSkeletonOwner&) = delete;
    SceneSkeletonOwner(SceneSkeletonOwner&& other) noexcept
        : m_scene(std::move(other.m_scene))
        , m_entity(std::exchange(other.m_entity, entt::null))
        , m_skeleton(std::exchange(other.m_skeleton, nullptr))
        , m_view(std::move(other.m_view))
        , m_owner(std::move(other.m_owner)) {
        other.m_scene.reset();
        other.m_view = {};
        other.m_owner.reset();
    }
    SceneSkeletonOwner& operator=(SceneSkeletonOwner&& other) noexcept {
        if (this != &other) {
            Release();
            m_scene = std::move(other.m_scene);
            m_entity = std::exchange(other.m_entity, entt::null);
            m_skeleton = std::exchange(other.m_skeleton, nullptr);
            m_view = std::move(other.m_view);
            m_owner = std::move(other.m_owner);
            other.m_scene.reset();
            other.m_view = {};
            other.m_owner.reset();
        }
        return *this;
    }

    [[nodiscard]] bool Attached() const noexcept {
        return m_entity != entt::null;
    }
    [[nodiscard]] entt::entity Entity() const noexcept {
        return m_entity;
    }
    [[nodiscard]] bool SameScene(const entt::registry& scene) const noexcept {
        const auto token = m_scene.lock();
        return token && token->registry == &scene;
    }
    [[nodiscard]] bool Owns(const entt::registry& scene) const noexcept {
        if (!SameScene(scene) || m_entity == entt::null || !scene.valid(m_entity))
            return false;
        const auto* player =
            scene.try_get<luminumbra::animation::AnimationPlayerComponent>(m_entity);
        return player && m_skeleton && player->skeleton == m_skeleton;
    }
    [[nodiscard]] const std::shared_ptr<const PlayerFigure>& Owner() const noexcept {
        return m_owner;
    }

    entt::entity Bind(entt::registry& scene,
                      const std::string& meshPath,
                      std::int32_t textureSet,
                      const luminumbra::animation::Skeleton* skeleton,
                      std::shared_ptr<const PlayerFigure> owner) {
        return Bind(scene, meshPath, textureSet, skeleton, std::move(owner), ViewDetach{});
    }

    entt::entity Bind(entt::registry& scene,
                      const std::string& meshPath,
                      std::int32_t textureSet,
                      const luminumbra::animation::Skeleton* skeleton,
                      std::shared_ptr<const PlayerFigure> owner,
                      ViewDetach view) {
        if (Attached() && !SameScene(scene)) {
            Release();
        }
        const auto token = Track(scene);
        if (!Owns(scene)) {
            // Detach any stale view before creating a replacement entity.
            DetachView();
            if (m_entity != entt::null && SameScene(scene) && scene.valid(m_entity)) {
                scene.destroy(m_entity);
            }
            m_entity = scene.create();
            scene.emplace<Components::TransformComponent>(m_entity);
            scene.emplace<Components::SkinnedMeshComponent>(m_entity);
            scene.emplace<luminumbra::animation::AnimationPlayerComponent>(m_entity);
            m_scene = token;
        }
        auto& mesh = scene.get<Components::SkinnedMeshComponent>(m_entity);
        mesh.meshPath = meshPath;
        mesh.textureSet = textureSet;
        auto& player = scene.get<luminumbra::animation::AnimationPlayerComponent>(m_entity);
        // Point the scene component at the new skeleton before dropping the previous owner.
        if (owner && &owner->skeleton() == skeleton) {
            player.BindSkeleton(owner->SkeletonOwner());
        } else {
            player.skeleton_owner.reset();
            player.skeleton = skeleton;
        }
        m_skeleton = skeleton;
        // A bound entity that is kept still hands over its view: the old one is detached unless
        // the new one is the same, so no selection outlives the call that made it.
        if (m_view.detach && (m_view.target != view.target || m_view.detach != view.detach)) {
            DetachView();
        }
        m_view = std::move(view);
        m_owner = std::move(owner);
        return m_entity;
    }

    void Release() noexcept {
        DetachView();
        if (const auto token = m_scene.lock(); token && token->registry && Owns(*token->registry)) {
            token->registry->destroy(m_entity);
        }
        m_entity = entt::null;
        m_skeleton = nullptr;
        m_scene.reset();
        // Release figure ownership strictly after view detach and scene teardown.
        m_owner.reset();
    }

private:
    static std::shared_ptr<SceneLifetime> Track(entt::registry& scene) {
        using Token = std::shared_ptr<SceneLifetime>;
        auto* token = scene.ctx().find<Token>();
        if (!token) {
            token = &scene.ctx().emplace<Token>(std::make_shared<SceneLifetime>(&scene));
        }
        (*token)->registry = &scene;
        return *token;
    }

    void DetachView() noexcept {
        const auto detach = std::exchange(m_view.detach, nullptr);
        void* const target = std::exchange(m_view.target, nullptr);
        const auto token = std::move(m_view.token);
        m_view.token.reset();
        if (detach && target && !token.expired()) {
            detach(target, m_entity);
        }
    }

    std::weak_ptr<SceneLifetime> m_scene;
    entt::entity m_entity = entt::null;
    const luminumbra::animation::Skeleton* m_skeleton = nullptr;
    ViewDetach m_view;
    std::shared_ptr<const PlayerFigure> m_owner;
};

} // namespace Luminumbra::Client::App
