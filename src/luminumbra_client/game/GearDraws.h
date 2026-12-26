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

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <initializer_list>
#include <memory>
#include <string>

namespace Luminumbra::Client::App {

class GearDraws {
public:
    static constexpr double kRange = 40.0; // metres from the eye to the figure
    static constexpr std::size_t kMaxDraws = 4;
    static constexpr std::size_t kMaxTriangles = 120;

    static void Frame(HeldDraws& held,
                      const world::BodyPacks* packs,
                      const Rendering::Camera& camera,
                      const LocalBodySession* player,
                      const OwnBody& own,
                      const PlayerStandIns* others,
                      const entt::registry& scene) {
        held.BeginWear();
        if (!packs || packs->All().empty())
            return;
        if (player && player->Walking() && player->View()) {
            const auto& state = player->State();
            Show(held, *packs, camera, state.key.id, own.Torso(player->View()->model, state));
        }
        if (others)
            others->ForEachTorso(scene, [&](const auto& key, const FigureTorso& torso) {
                Show(held, *packs, camera, key.id, torso);
            });
    }

private:
    using Model = std::shared_ptr<const Rendering::StaticDraw>;
    struct Models {
        Model pouch, pack, log, straps;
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

    // The camera retracts against walls and can pass through the torso during a stance change.
    static bool Clear(const Rendering::Camera& camera, const Model& part, const glm::dmat4& at) {
        const auto& bounds = part->mesh->bounds;
        const auto low = glm::make_vec3(bounds.minimum.data());
        const auto high = glm::make_vec3(bounds.maximum.data());
        const glm::dvec3 centre(at * glm::dvec4((low + high) * 0.5, 1.0));
        const auto half = (high - low) * 0.5;
        const auto extent = glm::abs(glm::dvec3(at[0])) * half.x +
                            glm::abs(glm::dvec3(at[1])) * half.y +
                            glm::abs(glm::dvec3(at[2])) * half.z;
        const auto gap = glm::abs(centre - glm::dvec3(camera.Position)) - extent;
        return glm::length((glm::max)(gap, glm::dvec3(0.0))) > 1.6 * camera.GetNearPlane();
    }

    static void Show(HeldDraws& held,
                     const world::BodyPacks& packs,
                     const Rendering::Camera& camera,
                     std::uint64_t body,
                     const FigureTorso& torso) {
        if (glm::distance(glm::dvec3(torso.model[3]), glm::dvec3(camera.Position)) > kRange)
            return;
        const auto all = packs.All();
        const auto pack = std::ranges::lower_bound(all, body, {}, &world::BodyPack::body);
        if (pack == all.end() || pack->body != body)
            return;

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
        // Positive X is the wearer's left. Give each place a distinct fit on its side.
        constexpr std::array<double, world::BodyPacks::kPlaces> kBelt{
            0.11, -0.11, 0.12, 0.13, -0.13, -0.12, 0.14, -0.14, 0.15, 0.16, -0.16, -0.15};
        const auto& models = Shapes();
        if (pouch < slots.size()) {
            const auto belt = Mount(torso, torso.pelvis);
            const double count = slots[pouch].count;
            const double depth = 0.8 + 0.75 * count / (count + 10.0);
            const auto at =
                glm::scale(glm::translate(belt, glm::dvec3(kBelt[pouch], 0.0, 0.11 + 0.05 * depth)),
                           glm::dvec3(1.0, 1.0, depth));
            if (Clear(camera, models.pouch, at))
                held.Wear(body, models.pouch, at);
        }
        if (log < slots.size()) {
            const auto spine = Mount(torso, torso.spine);
            // Spare logs fill the pack outwards, taking the straps with them.
            const double extra = 0.01 * ((std::min)(slots[log].count, std::uint32_t{4}) - 1u);
            const auto back =
                glm::scale(glm::translate(spine, glm::dvec3(0.0, 0.055, -0.19 - extra)),
                           glm::dvec3(1.0, 1.0, 1.0 + extra / 0.085));
            const double side = kBelt[log] > 0.0 ? 1.0 : -1.0;
            // The lower end comes forward beside the hip, clear of the swinging arm.
            const glm::dvec3 offset(side * 0.36, std::abs(kBelt[log]) - 0.19, -0.065 - extra);
            const auto timber = glm::rotate(
                glm::translate(spine, offset), glm::radians(-42.0), glm::dvec3(1, 0, 0));
            const auto straps = glm::scale(timber, glm::dvec3(side, 1.0, side));
            if (Clear(camera, models.pack, back) && Clear(camera, models.log, timber) &&
                Clear(camera, models.straps, straps)) {
                held.Wear(body, models.pack, back);
                held.Wear(body, models.log, timber);
                held.Wear(body, models.straps, straps);
            }
        }
    }
};

} // namespace Luminumbra::Client::App
