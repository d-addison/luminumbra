#include "app/HeldDraws.h"

#include "core/Log.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <exception>
#include <limits>
#include <string>
#include <utility>

#include <glm/glm.hpp>
#include <glm/gtc/type_ptr.hpp>

namespace Luminumbra::Client::App {
namespace {

using Rendering::StaticDraw;
using Rendering::StaticDrawSnapshot;
using Rendering::StaticMaterial;
using Rendering::StaticMesh;

constexpr float kBoxHalf = 0.06f; // metres

// A plain box around the grip, for an item without a model.
HeldDraws::Draws MakeBox() {
    StaticMesh mesh;
    mesh.identity = "held/standin/box";
    constexpr std::array<std::array<float, 2>, 4> kCorners{{{-1, -1}, {1, -1}, {1, 1}, {-1, 1}}};
    for (int axis = 0; axis < 3; ++axis) {
        for (const float side : {-1.0f, 1.0f}) {
            glm::vec3 normal(0.0f), along(0.0f);
            normal[axis] = side;
            along[(axis + 1) % 3] = 1.0f;
            // Seen from outside, the corners go counter-clockwise on every face.
            const glm::vec3 across = glm::cross(normal, along);
            const auto base = static_cast<std::uint32_t>(mesh.vertices.size());
            for (const auto& [u, v] : kCorners) {
                const glm::vec3 at = kBoxHalf * (normal + u * along + v * across);
                mesh.vertices.push_back({{at.x, at.y, at.z},
                                         {normal.x, normal.y, normal.z},
                                         {0.5f + 0.5f * u, 0.5f + 0.5f * v}});
            }
            for (const std::uint32_t corner : {0u, 1u, 2u, 0u, 2u, 3u})
                mesh.indices.push_back(base + corner);
        }
    }
    mesh.bounds.minimum.fill(-kBoxHalf);
    mesh.bounds.maximum.fill(kBoxHalf);

    StaticMaterial material;
    material.identity = "held/standin/plain";
    material.base_color = {0.42, 0.4, 0.37, 1.0};
    material.metallic = 0.0;
    material.roughness = 0.9;

    StaticDraw draw;
    draw.key.node_id = "box";
    draw.material_id = material.identity;
    draw.mesh = std::make_shared<const StaticMesh>(std::move(mesh));
    draw.material = std::make_shared<const StaticMaterial>(std::move(material));
    auto box = std::make_shared<StaticDrawSnapshot>();
    box->draws.push_back(std::move(draw));
    return box;
}

const HeldDraws::Draws& Box() {
    static const auto box = MakeBox();
    return box;
}

// Recompute normals and bounds from the original mesh, including any scale from the figure.
void Place(StaticDraw& draw, const StaticDraw& source, const glm::dmat4& placement, double lift) {
    const glm::dmat4 model = placement * glm::make_mat4(source.model.data());
    std::copy_n(glm::value_ptr(model), draw.model.size(), draw.model.begin());
    const glm::dmat3 normal = glm::transpose(glm::inverse(glm::dmat3(model)));
    std::copy_n(glm::value_ptr(normal), draw.normal.size(), draw.normal.begin());
    draw.world_bounds.minimum.fill(std::numeric_limits<double>::max());
    draw.world_bounds.maximum.fill(std::numeric_limits<double>::lowest());
    const auto& box = draw.mesh->bounds;
    for (unsigned corner = 0; corner < 8; ++corner) {
        const glm::dvec4 at((corner & 1u) ? box.maximum[0] : box.minimum[0],
                            (corner & 2u) ? box.maximum[1] : box.minimum[1],
                            (corner & 4u) ? box.maximum[2] : box.minimum[2],
                            1.0);
        const glm::dvec4 point = model * at;
        for (std::size_t axis = 0; axis < 3; ++axis) {
            const double value = point[static_cast<int>(axis)];
            draw.world_bounds.minimum[axis] = std::min(draw.world_bounds.minimum[axis], value);
            draw.world_bounds.maximum[axis] = std::max(draw.world_bounds.maximum[axis], value);
        }
    }
    draw.story_origin_y = source.story_origin_y + lift;
}

} // namespace

const std::optional<KitPlacement>& HeldDraws::Model(std::uint32_t type) {
    const auto [found, added] = m_models.try_emplace(type);
    if (!added)
        return found->second;
    try {
        if (m_find)
            found->second = m_find(type);
    } catch (const std::exception& error) {
        LUMINUMBRA_CORE_WARN("An item shows as a plain box: {}", error.what());
    }
    return found->second;
}

void HeldDraws::Preload(const std::function<std::vector<std::uint32_t>()>& types) {
    if (std::exchange(m_preloaded, true))
        return;
    try {
        for (const auto type : types())
            (void)Model(type);
    } catch (const std::exception& error) {
        LUMINUMBRA_CORE_WARN("The models of the items are not read ahead: {}", error.what());
    }
}

void HeldDraws::Lay(const world::GroundObjectStore& lying,
                    const glm::dvec3& eye,
                    KitGroundDraws& ground) {
    ground.ForgetFar(eye, 1.25 * kRange);
    std::array<world::RegionKey, 4> regions{};
    auto end = regions.begin();
    for (const double x : {-kRange, kRange}) {
        for (const double z : {-kRange, kRange}) {
            world::GroundObject probe;
            probe.x_mm = std::llround((eye.x + x) * 1000.0);
            probe.z_mm = std::llround((eye.z + z) * 1000.0);
            const auto key = world::GroundObjectStore::region_of(probe);
            if (std::find(regions.begin(), end, key) == end)
                *end++ = key;
        }
    }
    for (auto region = regions.begin(); region != end; ++region) {
        lying.for_each_in_region(*region, [&](const world::GroundObject& item) {
            const auto at = glm::dvec3(item.x_mm, item.y_mm, item.z_mm) / 1000.0;
            if (glm::distance(at, eye) > kRange || ground.size() >= kMaxLying ||
                ground.Tracked(item.id))
                return;
            const auto& model = Model(item.type);
            KitPlacement found = model && model->draws ? *model : KitPlacement{};
            if (!found.draws) {
                found.draws = Box();
                found.position = {0.0, -kBoxHalf, 0.0}; // It stands on the ground.
            }
            ground.TrackFound(item.id, found);
        });
    }
}

void HeldDraws::Update(std::vector<HeldPart> held, KitGroundDraws& ground) {
    for (const auto& part : held) {
        if (ground.Tracked(part.id))
            continue;
        if (const auto& model = Model(part.type); model && model->draws)
            ground.Track(part.id, *model);
    }
    if (m_items.size() != held.size()) {
        m_list.reset();
        m_items.resize(held.size());
    }
    for (std::size_t i = 0; i < held.size(); ++i) {
        const auto& part = held[i];
        const auto* known = ground.Tracked(part.id);
        auto& item = m_items[i];
        const auto& model = known && known->draws ? known->draws : Box();
        const auto pivot = known && model != Box() ? known->pivot : glm::dvec3(0.0);
        if (item.id != part.id || item.model != model || item.pivot != pivot)
            m_list.reset();
        item = {part.id, model, pivot, part.position, part.yaw};
    }
    ground.SetHeld(std::move(held));
}

void HeldDraws::Wear(std::uint64_t body,
                     const std::shared_ptr<const StaticDraw>& model,
                     const glm::dmat4& placement) {
    if (m_wornCount == m_worn.size()) {
        m_worn.push_back({body, model, placement});
        m_list.reset();
    } else {
        auto& part = m_worn[m_wornCount];
        if (part.body != body || part.model != model) {
            m_list.reset();
            part.body = body;
            part.model = model;
        }
        part.placement = placement;
    }
    ++m_wornCount;
}

HeldDraws::Draws HeldDraws::AddTo(Draws world) {
    if (m_worn.size() != m_wornCount) {
        m_worn.resize(m_wornCount);
        m_list.reset();
    }
    if (m_items.empty() && m_worn.empty()) {
        m_world.reset();
        m_list.reset();
        return world;
    }
    if (!m_list || m_world != world) {
        auto list = world ? std::make_shared<StaticDrawSnapshot>(*world)
                          : std::make_shared<StaticDrawSnapshot>();
        list->revision = ++m_revision;
        m_first = list->draws.size();
        for (const auto& item : m_items) {
            for (const auto& source : item.model->draws) {
                auto& draw = list->draws.emplace_back(source);
                draw.key.instance_id = "held_" + std::to_string(item.id);
            }
        }
        // Leave the world and hands first claim on the static pass. Admit a whole outfit.
        constexpr std::size_t kDrawLimit = 65536;
        for (std::size_t first = 0; first < m_worn.size();) {
            std::size_t end = first + 1;
            while (end < m_worn.size() && m_worn[end].body == m_worn[first].body)
                ++end;
            if (list->draws.size() + (end - first) > kDrawLimit)
                break;
            const auto id = "worn_" + std::to_string(m_worn[first].body);
            for (; first < end; ++first)
                list->draws.emplace_back(*m_worn[first].model).key.instance_id = id;
        }
        m_world = std::move(world);
        m_list = std::move(list);
    }
    Move();
    return m_list;
}

void HeldDraws::Move() {
    std::size_t next = m_first;
    for (const auto& item : m_items) {
        const double c = std::cos(item.yaw), s = std::sin(item.yaw);
        glm::dmat4 placement(1.0);
        placement[0] = {c, 0.0, -s, 0.0};
        placement[2] = {s, 0.0, c, 0.0};
        placement[3] = glm::dvec4(item.position - glm::dmat3(placement) * item.pivot, 1.0);
        const double lift = item.position.y - item.pivot.y;
        for (const auto& source : item.model->draws)
            Place(m_list->draws[next++], source, placement, lift);
    }
    for (const auto& part : m_worn) {
        if (next == m_list->draws.size())
            break;
        Place(m_list->draws[next++], *part.model, part.placement, part.placement[3].y);
    }
}

void HeldDraws::Clear() {
    m_preloaded = false;
    m_models.clear();
    m_items.clear();
    m_worn.clear();
    m_wornCount = 0;
    m_world.reset();
    m_list.reset();
}

} // namespace Luminumbra::Client::App
