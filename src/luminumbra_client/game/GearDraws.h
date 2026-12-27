#pragma once

// The visible contents of a pack, read after both the inventory and the figures have moved.

#include "app/HeldDraws.h"
#include "app/LocalBodySession.h"
#include "app/PlayerStandIns.h"
#include "app/StandInShapes.h"
#include "game/OwnBody.h"
#include "luminumbra_common/world/BodyPacks.h"
#include "player/BodyView.h"
#include "rendering/Camera.h"

#include <entt/entity/registry.hpp>
#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <string>
#include <vector>

namespace Luminumbra::Client::App {

class GearDraws {
public:
    static constexpr double kEnterRange = 38.0; // metres to admit a newly visible wearer
    static constexpr double kRange = 40.0;      // metres to keep an already visible wearer
    static constexpr std::size_t kMaxWearers = 64;
    static constexpr std::size_t kMaxDraws = 4;
    static constexpr std::size_t kMaxTriangles = 120;

    void Clear() {
        m_candidates.clear();
        m_inRange.clear();
        m_nextInRange.clear();
    }

    void Frame(HeldDraws& held,
               const world::BodyPacks* packs,
               const Rendering::Camera& camera,
               const LocalBodySession* player,
               const OwnBody& own,
               const PlayerStandIns* others,
               const entt::registry& scene,
               const CharacterFigure* ownFigure = nullptr,
               double aspect = 16.0 / 9.0) {
        held.BeginWear();
        if (!packs || packs->All().empty()) {
            m_inRange.clear();
            return;
        }
        m_candidates.clear();
        m_nextInRange.clear();
        const glm::dvec3 eye(camera.Position);
        const auto addCandidate = [&](const auto& key, const FigureTorso& torso, bool castShadow) {
            const glm::dvec3 pos(torso.model[3]);
            const glm::dvec3 delta = pos - eye;
            const double distSq = glm::dot(delta, delta);
            if (!std::isfinite(distSq))
                return;
            const bool active = std::ranges::binary_search(m_inRange, key.id);
            const double limit = active ? kRange : kEnterRange;
            if (distSq <= limit * limit)
                m_candidates.push_back({distSq, key, torso, castShadow});
        };
        if (player && player->Walking() && player->View()) {
            const auto& state = player->State();
            const bool shown = own.ShownIn(scene, state.key);
            addCandidate(
                state.key, own.Torso(scene, player->View()->model, state, ownFigure), shown);
        }
        if (others) {
            others->ForEachTorso(scene, [&](const auto& key, const FigureTorso& torso) {
                addCandidate(key, torso, true);
            });
        }
        std::ranges::sort(m_candidates, [](const Candidate& a, const Candidate& b) {
            if (a.distanceSq != b.distanceSq)
                return a.distanceSq < b.distanceSq;
            return a.key.id < b.key.id;
        });

        const double clearance = NearClearance(camera, aspect);
        std::size_t emitted = 0;
        for (const auto& candidate : m_candidates) {
            if (emitted >= kMaxWearers)
                break;
            if (std::ranges::find(m_nextInRange, candidate.key.id) != m_nextInRange.end())
                continue;
            if (Show(held,
                     *packs,
                     camera,
                     clearance,
                     candidate.key,
                     candidate.torso,
                     candidate.castShadow)) {
                m_nextInRange.push_back(candidate.key.id);
                ++emitted;
            }
        }
        std::ranges::sort(m_nextInRange);
        m_inRange.swap(m_nextInRange);
    }

private:
    using Model = std::shared_ptr<const Rendering::StaticDraw>;
    struct Models {
        Model pouch, pack, log, straps;
    };
    struct Candidate {
        double distanceSq = 0.0;
        luminumbra::body::BodyKey key;
        FigureTorso torso;
        bool castShadow = true;
    };

    static const Models& Shapes() {
        using Rendering::StaticGrain;
        static const Models models = [] {
            const auto leather =
                StandInMaterial("gear/leather", {0.16, 0.069, 0.027}, 0.82, StaticGrain::Leather);
            const auto cloth =
                StandInMaterial("gear/canvas", {0.21, 0.24, 0.13}, 0.9, StaticGrain::Cloth);
            const auto bark =
                StandInMaterial("gear/bark", {0.3, 0.19, 0.11}, 0.85, StaticGrain::Wood);
            const auto part = [](const char* name,
                                 const auto& material,
                                 std::initializer_list<StandInBox> boxes) {
                return std::make_shared<const Rendering::StaticDraw>(
                    StandInDraw(name, StandInMesh(std::string("gear/") + name, boxes), material));
            };
            return Models{part("pouch",
                               leather,
                               {{{}, {0.075f, 0.075f, 0.05f}},
                                {{0, 0.048f, 0.015f}, {0.079f, 0.035f, 0.047f}},
                                {{0, 0.01f, 0.06f}, {0.014f, 0.031f, 0.008f}}}),
                          part("pack",
                               cloth,
                               {{{}, {0.17f, 0.19f, 0.085f}},
                                {{0, 0.134f, -0.012f}, {0.178f, 0.065f, 0.089f}}}),
                          part("log", bark, {{{}, {0.055f, 0.30f, 0.055f}}}),
                          part("straps",
                               leather,
                               {{{0, 0.15f, 0}, {0.063f, 0.022f, 0.063f}},
                                {{0, -0.14f, 0}, {0.063f, 0.022f, 0.063f}},
                                {{-0.12f, 0.15f, 0}, {0.085f, 0.022f, 0.025f}},
                                {{-0.07f, 0.005f, 0}, {0.012f, 0.15f, 0.022f}}})};
        }();
        return models;
    }

    static glm::dmat4 Mount(const FigureTorso& torso, const FigureMount& at) {
        glm::dmat4 frame(torso.model);
        if (at.joint >= 0 && static_cast<std::size_t>(at.joint) < torso.palette.size() / 16)
            frame *= glm::dmat4(
                glm::make_mat4(torso.palette.data() + 16 * static_cast<std::size_t>(at.joint)));
        return glm::translate(frame, glm::dvec3(at.bind));
    }

    static double ProneAmount(const glm::dmat4& frame) {
        const glm::dvec3 forward(frame[2]);
        const double length = glm::length(forward);
        if (!std::isfinite(length) || length <= 1e-9)
            return 0.0;
        const double down = -forward.y / length;
        return glm::clamp((down - 0.75) / 0.2, 0.0, 1.0);
    }

    // Distance from the eye to the corners of the near plane, with a small margin so high FOV
    // or wide viewports never slice worn parts against the frustum edges.
    static double NearClearance(const Rendering::Camera& camera, double aspect) {
        const double nearPlane = static_cast<double>(camera.GetNearPlane());
        const double fovY = glm::radians(glm::clamp(static_cast<double>(camera.Zoom), 1.0, 150.0));
        const double tanHalf = std::tan(0.5 * fovY);
        const double safeAspect = std::isfinite(aspect) && aspect > 0.0 ? aspect : (16.0 / 9.0);
        const double corner =
            nearPlane * std::sqrt(1.0 + tanHalf * tanHalf * (1.0 + safeAspect * safeAspect));
        return (std::max)(1.6 * nearPlane, 1.05 * corner);
    }

    // The camera retracts against walls and can pass through the torso during a stance change.
    static bool Clear(const Rendering::Camera& camera,
                      double clearance,
                      const Model& part,
                      const glm::dmat4& at) {
        const auto& bounds = part->mesh->bounds;
        const auto low = glm::make_vec3(bounds.minimum.data());
        const auto high = glm::make_vec3(bounds.maximum.data());
        const glm::dvec3 centre(at * glm::dvec4((low + high) * 0.5, 1.0));
        const auto half = (high - low) * 0.5;
        const auto extent = glm::abs(glm::dvec3(at[0])) * half.x +
                            glm::abs(glm::dvec3(at[1])) * half.y +
                            glm::abs(glm::dvec3(at[2])) * half.z;
        const auto gap = glm::abs(centre - glm::dvec3(camera.Position)) - extent;
        const double distance = glm::length((glm::max)(gap, glm::dvec3(0.0)));
        return std::isfinite(distance) && distance > clearance;
    }

    static bool Show(HeldDraws& held,
                     const world::BodyPacks& packs,
                     const Rendering::Camera& camera,
                     double clearance,
                     const luminumbra::body::BodyKey& key,
                     const FigureTorso& torso,
                     bool castShadow) {
        const auto body = key.id;
        const auto all = packs.All();
        const auto pack = std::ranges::lower_bound(all, body, {}, &world::BodyPack::body);
        if (pack == all.end() || pack->body != body)
            return false;

        // The first stack of each kind gets the exterior mount. The rest ride inside.
        const auto& slots = pack->store.slots;
        std::size_t pouch = slots.size(), log = slots.size();
        for (std::size_t i = 0; i < slots.size(); ++i) {
            if (slots[i].empty())
                continue;
            auto& place = slots[i].item_id == "log" ? log : pouch;
            if (place == slots.size())
                place = i;
        }
        if (pouch == slots.size() && log == slots.size())
            return false;
        // Positive X is the wearer's left. Give each place a distinct fit on its side.
        constexpr std::array<double, world::BodyPacks::kPlaces> kBelt{
            0.11, -0.11, 0.12, 0.13, -0.13, -0.12, 0.14, -0.14, 0.15, 0.16, -0.16, -0.15};
        const auto& models = Shapes();
        if (pouch < slots.size()) {
            const auto belt = Mount(torso, torso.pelvis);
            const double count = slots[pouch].count;
            const double depth = 0.8 + 0.75 * count / (count + 10.0);
            const double prone = ProneAmount(belt);
            const double side = kBelt[pouch] >= 0.0 ? 1.0 : -1.0;
            // While face-down, fasten the pouch below the arm and the end of the timber.
            const glm::dvec3 standingAt(kBelt[pouch], 0.0, 0.11 + 0.05 * depth);
            const glm::dvec3 proneAt(side * (0.18 + 0.05 * depth), -0.30, -0.02);
            glm::dmat4 at = glm::translate(belt, glm::mix(standingAt, proneAt, prone));
            if (prone > 0.0)
                at = glm::rotate(at, glm::radians(side * 90.0 * prone), glm::dvec3(0.0, 1.0, 0.0));
            at = glm::scale(at, glm::dvec3(1.0, 1.0, depth));
            const bool visible = Clear(camera, clearance, models.pouch, at);
            if (visible || castShadow)
                held.Wear(body, models.pouch, at, !visible, castShadow, key.generation);
        }
        if (log < slots.size()) {
            const auto spine = Mount(torso, torso.spine);
            const double prone = ProneAmount(spine);
            // Spare logs fill the pack outwards, taking the straps with them.
            const double extra = 0.01 * ((std::min)(slots[log].count, std::uint32_t{4}) - 1u);
            const auto back =
                glm::scale(glm::translate(spine, glm::dvec3(0.0, 0.055, -0.19 - extra)),
                           glm::dvec3(1.0, 1.0, 1.0 + extra / 0.085));
            const double side = kBelt[log] > 0.0 ? 1.0 : -1.0;
            // The lower end comes forward beside the hip while upright, and tucks parallel to
            // the spine while face-down so it stays clear of the ground.
            const glm::dvec3 offset(
                side * 0.36, std::abs(kBelt[log]) - 0.19, -0.065 - 0.055 * prone - extra);
            const auto timber = glm::rotate(glm::translate(spine, offset),
                                            glm::radians(-42.0 * (1.0 - prone)),
                                            glm::dvec3(1.0, 0.0, 0.0));
            const auto straps = glm::scale(timber, glm::dvec3(side, 1.0, side));
            const bool visible = Clear(camera, clearance, models.pack, back) &&
                                 Clear(camera, clearance, models.log, timber) &&
                                 Clear(camera, clearance, models.straps, straps);
            if (visible || castShadow) {
                held.Wear(body, models.pack, back, !visible, castShadow, key.generation);
                held.Wear(body, models.log, timber, !visible, castShadow, key.generation);
                held.Wear(body, models.straps, straps, !visible, castShadow, key.generation);
            }
        }
        return true;
    }

    std::vector<Candidate> m_candidates;
    std::vector<std::uint64_t> m_inRange;
    std::vector<std::uint64_t> m_nextInRange;
};

} // namespace Luminumbra::Client::App
