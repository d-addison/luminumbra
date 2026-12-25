#include "ItemStandIns.h"

#include "BoxFigure.h"
#include "luminumbra_common/animation/SkinnedMeshFormat.h"
#include "luminumbra_common/components/CoreComponents.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

#include <glm/geometric.hpp>

namespace Luminumbra::Client::App {
namespace {
namespace anim = luminumbra::animation;
constexpr float kHalf = 0.09f; // metres

glm::vec3 PlaceOf(const world::GroundObject& item) {
    const auto metres = [](std::int64_t mm) {
        return static_cast<float>(static_cast<double>(mm) / 1000.0);
    };
    return {metres(item.x_mm), metres(item.y_mm), metres(item.z_mm)};
}
} // namespace

bool ItemStandIns::Prepare(const std::filesystem::path& directory, std::string& error) {
    const std::array bones{BoxFigure::Joint{"stand_in_item", -1, {0, 0, 0}}};
    const std::array boxes{BoxFigure::Box{{-kHalf, -kHalf, -kHalf}, {kHalf, kHalf, kHalf}, 0}};
    const auto path = directory / "item_stand_in.lmesh";
    anim::SkinnedMeshAsset loaded;
    if (directory.empty() || !BoxFigure::Write(path, bones, boxes, {0, 0, 0}, 2.0f * kHalf) ||
        !anim::LoadSkinnedMeshAsset(path.string(), loaded)) {
        error = "The box for items could not be written.";
        return false;
    }
    m_skeleton = anim::BuildSkeleton(loaded);
    m_mesh = path.string();
    return true;
}

void ItemStandIns::See(entt::registry& scene,
                       const world::GroundObject& object,
                       float lift,
                       bool new_tick) {
    if (has_model && has_model(object))
        return;
    auto place = PlaceOf(object);
    place.y += lift;
    auto found = m_items.find(object.id);
    if (found == m_items.end()) {
        if (m_items.size() >= kMaxItems)
            return;
        Item item;
        item.before = item.now = place;
        item.entity = scene.create();
        scene.emplace<Components::TransformComponent>(item.entity);
        scene.emplace<Components::SkinnedMeshComponent>(item.entity).meshPath = m_mesh;
        auto& figure = scene.emplace<anim::AnimationPlayerComponent>(item.entity);
        figure.skeleton = &m_skeleton;
        figure.pose = anim::MakeBindPose(m_skeleton);
        anim::ComputeJointPalette(m_skeleton, figure.pose, figure.palette);
        found = m_items.emplace(object.id, item).first;
    } else if (new_tick) {
        found->second.before = found->second.now;
        found->second.now = place;
    }
    found->second.seen = true;
}

void ItemStandIns::Update(entt::registry& scene,
                          const world::GroundObjectStore& ground,
                          std::span<const world::ThrownItem> thrown,
                          std::uint64_t tick,
                          const glm::vec3& eye,
                          float seconds,
                          float tick_seconds) {
    if (m_mesh.empty())
        return;
    const bool new_tick = tick != m_tick;
    m_tick = tick;
    m_since_tick = new_tick ? 0.0f : m_since_tick + std::max(0.0f, seconds);
    for (auto& [id, item] : m_items)
        item.seen = false;
    // What flies comes first, so that a full list never hides it.
    for (const auto& flying : thrown)
        if (glm::distance(PlaceOf(flying.item), eye) < kRange)
            See(scene, flying.item, 0.0f, new_tick);
    std::vector<world::RegionKey> regions;
    for (const float x : {-kRange, kRange}) {
        for (const float z : {-kRange, kRange}) {
            world::GroundObject probe;
            probe.x_mm = std::llround((eye.x + x) * 1000.0f);
            probe.z_mm = std::llround((eye.z + z) * 1000.0f);
            const auto key = world::GroundObjectStore::region_of(probe);
            if (std::ranges::find(regions, key) == regions.end())
                regions.push_back(key);
        }
    }
    for (const auto& key : regions)
        ground.for_each_in_region(key, [&](const world::GroundObject& item) {
            if (glm::distance(PlaceOf(item), eye) < kRange)
                See(scene, item, kHalf, new_tick);
        });
    const float share = tick_seconds > 0.0f ? std::min(m_since_tick / tick_seconds, 1.0f) : 1.0f;
    std::erase_if(m_items, [&](const auto& entry) {
        const auto& item = entry.second;
        if (item.seen)
            scene.get<Components::TransformComponent>(item.entity).position =
                glm::mix(item.before, item.now, share);
        else
            scene.destroy(item.entity);
        return !item.seen;
    });
}

} // namespace Luminumbra::Client::App
