#include "app/HeldDraws.h"

#include "core/Log.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <exception>
#include <limits>
#include <span>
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

constexpr double kMaxGpuScalar = 1e6;

bool ValidScalar(double value) {
    return std::isfinite(value) && std::abs(value) <= kMaxGpuScalar;
}

bool ComputeAffine(const glm::dmat4& model, glm::dmat3& normal, double& det) {
    for (int col = 0; col < 4; ++col)
        for (int row = 0; row < 4; ++row)
            if (!ValidScalar(model[col][row]))
                return false;
    if (model[0][3] != 0.0 || model[1][3] != 0.0 || model[2][3] != 0.0 || model[3][3] != 1.0)
        return false;
    const glm::dmat3 linear(model);
    det = glm::determinant(linear);
    if (!std::isfinite(det) || std::abs(det) <= 1e-12)
        return false;
    normal = glm::transpose(glm::inverse(linear));
    for (int col = 0; col < 3; ++col)
        for (int row = 0; row < 3; ++row)
            if (!ValidScalar(normal[col][row]))
                return false;
    return true;
}

} // namespace

bool HeldDraws::Part::Place(const glm::dmat4& placement) {
    const auto& source = std::get<Source>(binding);
    if (!source || !source->mesh || !source->material)
        return false;
    model = placement * glm::make_mat4(source->model.data());
    storyY = source->story_origin_y + placement[3].y;
    double det = 0.0;
    if (!ComputeAffine(model, normal, det) || !ValidScalar(storyY))
        return false;
    reversed = det < 0.0;
    return true;
}

// Recompute bounds from the original mesh, including any figure scale.
void HeldDraws::Part::Write(StaticDraw& draw) const {
    std::copy_n(glm::value_ptr(model), draw.model.size(), draw.model.begin());
    std::copy_n(glm::value_ptr(normal), draw.normal.size(), draw.normal.begin());
    draw.reverse_front_face = reversed;
    draw.world_bounds.minimum.fill((std::numeric_limits<double>::max)());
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
            draw.world_bounds.minimum[axis] = (std::min)(draw.world_bounds.minimum[axis], value);
            draw.world_bounds.maximum[axis] = (std::max)(draw.world_bounds.maximum[axis], value);
        }
    }
    draw.story_origin_y = storyY;
    draw.shadow_only = shadow_only;
    draw.cast_shadow = cast_shadow;
    draw.motion_generation = generation;
}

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

const KitPlacement& HeldDraws::RestingModel(std::uint32_t type) {
    const auto& model = Model(type);
    if (model && model->draws)
        return *model;
    static const auto standIn = [] {
        KitPlacement part;
        part.draws = Box();
        part.position = {0.0, -kBoxHalf, 0.0}; // It stands on the ground.
        return part;
    }();
    return standIn;
}

void HeldDraws::Lay(const world::GroundObjectStore& lying,
                    const glm::dvec3& eye,
                    KitGroundDraws& ground,
                    const std::deque<world::GroundObject>& waiting) {
    ground.SetWaiting(waiting, eye, kRange, [this](std::uint32_t type) -> const KitPlacement& {
        return RestingModel(type);
    });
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
            ground.TrackFound(item.id, RestingModel(item.type));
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
    m_items.resize(held.size());
    for (std::size_t i = 0; i < held.size(); ++i) {
        const auto& part = held[i];
        const auto* known = ground.Tracked(part.id);
        auto& item = m_items[i];
        const auto& model = known && known->draws ? known->draws : Box();
        const auto pivot = known && model != Box() ? known->pivot : glm::dvec3(0.0);
        item = {part.id, model, pivot, part.position, part.yaw};
    }
    ground.SetHeld(std::move(held));
}

void HeldDraws::Wear(std::uint64_t body,
                     const std::shared_ptr<const StaticDraw>& model,
                     const glm::dmat4& placement,
                     bool shadow_only,
                     bool cast_shadow,
                     std::uint32_t generation) {
    auto& part = m_worn.emplace_back();
    part.binding = {true, body, model};
    part.shadow_only = shadow_only;
    part.cast_shadow = cast_shadow;
    part.generation = generation;
    if (!part.Place(placement))
        m_worn.pop_back();
}

void HeldDraws::Admit(std::size_t capacity) {
    m_admitted.clear();
    m_seen.clear();
    for (const auto& item : m_items) {
        if (!item.model || item.model->draws.empty() ||
            std::ranges::find(m_seen, item.id) != m_seen.end())
            continue;
        m_seen.push_back(item.id);
        const auto first = m_admitted.size();
        if (item.model->draws.size() > capacity - first)
            return;
        const double c = std::cos(item.yaw), s = std::sin(item.yaw);
        glm::dmat4 placement(1.0);
        placement[0] = {c, 0.0, -s, 0.0};
        placement[2] = {s, 0.0, c, 0.0};
        placement[3] = glm::dvec4(item.position - glm::dmat3(placement) * item.pivot, 1.0);
        for (const auto& source : item.model->draws) {
            auto& part = m_admitted.emplace_back();
            part.binding = {false, item.id, Source(item.model, &source)};
            part.cast_shadow = source.cast_shadow;
            part.shadow_only = source.shadow_only;
            if (!part.Place(placement)) {
                m_admitted.resize(first);
                break;
            }
        }
    }

    // Distance decides admission only. Keep every outfit whole and each node unique.
    m_seen.clear();
    for (std::size_t first = 0; first < m_worn.size();) {
        const auto body = std::get<std::uint64_t>(m_worn[first].binding);
        std::size_t end = first + 1;
        while (end < m_worn.size() && std::get<std::uint64_t>(m_worn[end].binding) == body)
            ++end;
        if (std::ranges::find(m_seen, body) == m_seen.end()) {
            m_seen.push_back(body);
            const auto start = m_admitted.size();
            for (std::size_t i = first; i < end; ++i) {
                const auto& key = std::get<Source>(m_worn[i].binding)->key;
                const auto outfit = std::span(m_admitted).subspan(start);
                const bool duplicate = std::ranges::any_of(outfit, [&](const Part& part) {
                    const auto& other = std::get<Source>(part.binding)->key;
                    return key.node_id == other.node_id &&
                           key.primitive_index == other.primitive_index;
                });
                if (!duplicate)
                    m_admitted.push_back(m_worn[i]);
            }
            if (m_admitted.size() > capacity) {
                m_admitted.resize(start);
                return;
            }
        }
        first = end;
    }
}

HeldDraws::Draws HeldDraws::AddTo(Draws world) {
    const auto count = world ? world->draws.size() : 0;
    if (count > kDrawLimit) {
        if (m_list && m_world == world)
            return m_list;
        // World placements are contiguous. Back up to the start of the first one that
        // didn't fit. Never submit its leading primitives or copy the rejected tail.
        auto end = kDrawLimit;
        const auto& rejected = world->draws[end].key.instance_id;
        while (end && world->draws[end - 1].key.instance_id == rejected)
            --end;
        auto capped = std::make_shared<StaticDrawSnapshot>();
        capped->draws.assign(world->draws.begin(), world->draws.begin() + end);
        capped->revision = ++m_revision;
        m_world = std::move(world);
        m_list = std::move(capped);
        m_slots.clear();
        m_admitted.clear();
        return m_list;
    }

    Admit(kDrawLimit - count);
    if (m_admitted.empty()) {
        m_world.reset();
        m_list.reset();
        m_slots.clear();
        return world;
    }

    // Reuse the original output slots even when the hands or distance order change.
    bool reuse = m_list && m_world == world && m_slots.size() == m_admitted.size();
    if (reuse) {
        for (auto& part : m_admitted) {
            const auto found = m_slots.find(part.binding);
            if (found == m_slots.end()) {
                reuse = false;
                break;
            }
            part.slot = found->second;
        }
    }
    if (!reuse) {
        auto list = std::make_shared<StaticDrawSnapshot>();
        list->draws.reserve(count + m_admitted.size());
        if (world)
            list->draws = world->draws;
        list->revision = ++m_revision;
        list->equipment_count = m_admitted.size();
        m_slots.clear();
        for (auto& part : m_admitted) {
            const auto& [worn, id, source] = part.binding;
            part.slot = list->draws.size();
            m_slots.emplace(part.binding, part.slot);
            auto& draw = list->draws.emplace_back(*source);
            draw.key.instance_id = (worn ? "worn_" : "held_") + std::to_string(id);
        }
        m_world = std::move(world);
        m_list = std::move(list);
    }
    for (const auto& part : m_admitted)
        part.Write(m_list->draws[part.slot]);
    return m_list;
}

void HeldDraws::Clear() {
    m_preloaded = false;
    m_models.clear();
    m_items.clear();
    m_worn.clear();
    m_slots.clear();
    m_admitted.clear();
    m_seen.clear();
    m_world.reset();
    m_list.reset();
}

} // namespace Luminumbra::Client::App
