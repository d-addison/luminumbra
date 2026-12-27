#include "ClothSolver.h"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <utility>

#include <glm/common.hpp>
#include <glm/geometric.hpp>

namespace Luminumbra::Rendering::Cloth {
namespace {
using Vec = glm::vec3;

float Squared(Vec v) noexcept {
    return glm::dot(v, v);
}

bool Valid(Vec v) noexcept {
    return std::abs(v.x) <= 1e6f && std::abs(v.y) <= 1e6f && std::abs(v.z) <= 1e6f;
}

Vec Interpolate(Vec a, Vec b, float t) noexcept {
    return t == 1 ? b : a + (b - a) * t;
}

Vec Radial(Vec axis) noexcept {
    if (Squared(axis) < 1e-18f)
        return {0, 1, 0};
    const auto basis = std::abs(axis.x) < std::abs(axis.y) ? Vec{1, 0, 0} : Vec{0, 1, 0};
    return glm::normalize(glm::cross(axis, basis));
}

void Slide(Vec& point, Vec start, Vec normal, float depth, Vec motion, float friction) noexcept {
    const Vec slip = point - start - motion;
    const Vec tangent = slip - normal * glm::dot(slip, normal);
    const float factor = std::min(1.0f, friction * depth / std::max(glm::length(tangent), 1e-12f));
    point += normal * depth - tangent * factor;
}

void ClampToSkin(Vec& point, Vec target, float limit) noexcept {
    const Vec offset = point - target;
    const float squared = Squared(offset);
    if (squared > limit * limit)
        point = target + offset * (limit / std::sqrt(squared));
}
} // namespace

Solver::Solver(Asset::Ptr asset)
    : m_asset(std::move(asset)) {
    if (!m_asset)
        throw std::invalid_argument("cloth solver requires a validated asset");
    const auto& data = m_asset->data();
    const auto n = data.points.size();
    m_x.resize(n);
    m_start.resize(n);
    m_velocity.resize(n);
    m_skin.resize(n);
    m_next.resize(n);
    m_target.resize(n);
    m_normals.resize(n);
    m_world.reserve(n);
    for (const auto& point : data.points)
        m_world.push_back(point.rest);
    m_body.resize(data.capsules.size());
    m_contacts.resize(data.capsules.size());
}

Result Solver::step(const Frame& frame,
                    std::span<const Vec> skin,
                    std::span<const Segment> body) noexcept {
    m_reset |= frame.teleport;
    if (!frame.visible)
        return m_result = Result::Frozen;
    const auto* level = m_asset->level(frame.distance);
    if (!level) {
        m_reset = true;
        return m_result = frame.distance >= 0 && std::isfinite(frame.distance) ? Result::Skinned
                                                                               : Result::Invalid;
    }
    m_result = Result::Invalid;
    if (skin.size() != m_x.size() || body.size() != m_body.size() || !Valid(frame.gravity) ||
        !Valid(frame.wind) || !(frame.wetness >= 0 && frame.wetness <= 1) ||
        (frame.floor && !(std::abs(*frame.floor) <= 1e6f)))
        return m_result;
    for (const auto& segment : body)
        if (!Valid(segment.a) || !Valid(segment.b))
            return m_result;

    const auto& data = m_asset->data();
    const auto& material = data.material;
    // Translate the coordinate system with the first sample. Small relative offsets keep
    // the distance constraints well conditioned even far from the world origin.
    const Vec origin = skin.front();
    const Vec movement = origin - m_origin;
    bool reset = m_reset || Squared(movement) > data.teleport * data.teleport;
    for (std::size_t i = 0; i < skin.size(); ++i) {
        if (!Valid(skin[i]))
            return m_result;
        m_next[i] = skin[i] - origin;
        if (!reset && m_asset->m_mobility[i] == 0 &&
            Squared(m_next[i] - m_skin[i] + movement) > data.teleport * data.teleport)
            reset = true;
    }
    if (reset) {
        std::copy(m_next.begin(), m_next.end(), m_x.begin());
        std::copy(m_next.begin(), m_next.end(), m_skin.begin());
        std::fill(m_velocity.begin(), m_velocity.end(), Vec(0));
        for (std::size_t j = 0; j < body.size(); ++j) {
            m_body[j] = {body[j].a - origin, body[j].b - origin};
            m_contacts[j].current = m_body[j];
        }
        m_origin = origin;
    }
    const float steps = static_cast<float>(level->substeps);
    const float inv_h = kRate * steps;
    const float h = 1 / inv_h;
    const Vec origin_step = (origin - m_origin) / steps;
    const Vec shift = origin_step * data.inertia;
    const float mass = material.weight * (1 + frame.wetness * material.wetness_factor);
    const float drag = material.air_drag / mass;
    const float decay = 1 / (1 + h * (material.damping + drag));
    const Vec acceleration = frame.gravity + frame.wind * drag;
    for (std::uint32_t s = 1; s <= level->substeps; ++s) {
        const float t = static_cast<float>(s) / steps;
        prepare_contacts(body, origin, t);
        std::optional<float> floor;
        if (frame.floor)
            floor = *frame.floor - Interpolate(m_origin, origin, t).y;
        for (std::size_t i = 0; i < skin.size(); ++i) {
            const Vec target = Interpolate(m_skin[i], m_next[i], t);
            m_target[i] = target;
            m_start[i] = m_x[i];
            const Vec force = acceleration + material.recovery * (target - m_x[i]);
            const Vec prediction = m_x[i] + (m_velocity[i] + h * force) * (h * decay) - shift;
            const float mobility = m_asset->m_mobility[i];
            m_x[i] = mobility == 1 ? prediction : target + (prediction - target) * mobility;
        }

        project(mass * inv_h * inv_h, h, level->detail);
        contacts(floor, -origin_step);
        if (s == level->substeps) {
            for (std::uint32_t pass = 0; pass < level->strain_passes; ++pass) {
                if (!limit_strain(level->detail))
                    break;
                contacts(floor, -origin_step);
            }
        }
        // A fit may displace a point a long way. Never turn that into launch velocity.
        if (!reset)
            for (std::size_t i = 0; i < skin.size(); ++i)
                m_velocity[i] = (m_x[i] - m_start[i] + shift) * inv_h;
    }

    for (std::size_t i = 0; i < skin.size(); ++i) {
        if (!Valid(m_x[i]) || !Valid(m_velocity[i])) {
            m_reset = true;
            return m_result;
        }
        m_world[i] = m_asset->m_mobility[i] == 0 ? skin[i] : origin + m_x[i];
    }
    for (std::size_t j = 0; j < body.size(); ++j)
        m_body[j] = m_contacts[j].current;
    m_skin.swap(m_next);
    m_origin = origin;
    m_reset = false;
    compute_normals();
    return m_result = Result::Simulated;
}

// A single XPBD projection per small step starts with zero multipliers. Scale compliance
// by mass / h^2 so the stored mobilities can stay dimensionless.
void Solver::project(float scale, float h, bool detail) noexcept {
    auto* x = m_x.data();
    const auto* w = m_asset->m_mobility.data();
    const auto& material = m_asset->data().material;
    if (detail) {
        const float alpha = material.bend * scale;
        // Damp the middle point's motion relative to the endpoints' midpoint. The
        // second difference is twice that offset, so its squared rate needs a factor
        // of 1/4. Solve the damper implicitly with the bend, preserving translation.
        const float viscosity = 0.25f * h * material.damping * alpha;
        for (const auto& [a, b, c, rest] : m_asset->m_bends) {
            const Vec d = (x[a] - x[b]) + (x[c] - x[b]);
            const float length = glm::length(d);
            const float weight = w[a] + 4 * w[b] + w[c];
            Vec delta;
            if (viscosity > 0) {
                const Vec start = (m_start[a] - m_start[b]) + (m_start[c] - m_start[b]);
                const float elastic = length < 1e-10f ? 0 : (rest - length) / length;
                delta = (d * elastic + viscosity * (start - d)) *
                        (1 / (alpha + weight * (1 + viscosity)));
            } else {
                if (length < 1e-10f)
                    continue;
                delta = d * ((rest - length) / (length * (weight + alpha)));
            }
            x[a] += w[a] * delta;
            x[b] -= (2 * w[b]) * delta;
            x[c] += w[c] * delta;
        }
    }
    const float compression = material.compression * scale;
    const auto distances = [&](const auto& links, float alpha) {
        for (const auto& [a, b, rest] : links) {
            const Vec d = x[a] - x[b];
            const float length = glm::length(d);
            if (length < 1e-10f)
                continue;
            const float compliance = length < rest ? compression : alpha;
            const Vec delta = d * ((rest - length) / (length * (w[a] + w[b] + compliance)));
            x[a] += w[a] * delta;
            x[b] -= w[b] * delta;
        }
    };
    if (detail)
        distances(m_asset->m_shears, material.shear * scale);
    distances(m_asset->m_edges, material.stretch * scale);
    // Unilateral long-range links stop accumulated extension down long strips.
    for (const auto& [a, b, rest] : m_asset->m_tethers) {
        const Vec d = x[a] - x[b];
        const float squared = Squared(d);
        if (squared > rest * rest) {
            const Vec delta = d * ((rest / std::sqrt(squared) - 1) / (w[a] + w[b]));
            x[a] += w[a] * delta;
            x[b] -= w[b] * delta;
        }
    }
}

bool Solver::limit_strain(bool detail) noexcept {
    const auto* w = m_asset->m_mobility.data();
    const float bound = 1 + m_asset->data().strain_limit;
    bool changed = false;
    const auto correct = [&](const auto& links) {
        for (const auto& [a, b, rest] : links) {
            const Vec d = m_x[a] - m_x[b];
            const float squared = Squared(d);
            const float maximum = rest * bound;
            if (squared <= maximum * maximum)
                continue;
            const Vec delta = d * ((maximum / std::sqrt(squared) - 1) / (w[a] + w[b]));
            m_x[a] += w[a] * delta;
            m_x[b] -= w[b] * delta;
            changed = true;
        }
    };
    if (detail)
        correct(m_asset->m_shears);
    correct(m_asset->m_edges);
    return changed;
}

void Solver::prepare_contacts(std::span<const Segment> body, Vec origin, float t) noexcept {
    for (std::size_t j = 0; j < body.size(); ++j) {
        auto& c = m_contacts[j];
        c.previous = c.current;
        c.current = {Interpolate(m_body[j].a, body[j].a - origin, t),
                     Interpolate(m_body[j].b, body[j].b - origin, t)};
        c.axis = c.current.b - c.current.a;
        c.inverse_length_squared = 1 / std::max(Squared(c.axis), 1e-18f);
        c.radius = m_asset->data().capsules[j].radius;
        c.low = glm::min(c.current.a, c.current.b) - c.radius;
        c.high = glm::max(c.current.a, c.current.b) + c.radius;
    }
}

void Solver::contacts(std::optional<float> floor, Vec floor_motion) noexcept {
    const auto& data = m_asset->data();
    const float friction = data.material.friction;
    // Neighbouring samples in author order usually share only a few possible contacts.
    // Extend the bounds when a shape moves a point into another shape's reach.
    constexpr std::size_t group = 16;
    for (std::size_t first = 0; first < m_x.size(); first += group) {
        const auto end = std::min(first + group, m_x.size());
        Vec low = m_x[first], high = low;
        for (auto i = first; i < end; ++i) {
            ClampToSkin(m_x[i], m_target[i], data.points[i].excursion);
            low = glm::min(low, m_x[i]);
            high = glm::max(high, m_x[i]);
        }
        for (const auto& c : m_contacts) {
            if (high.x < c.low.x || low.x > c.high.x || high.y < c.low.y || low.y > c.high.y ||
                high.z < c.low.z || low.z > c.high.z)
                continue;
            for (auto i = first; i < end; ++i) {
                auto& x = m_x[i];
                const float t = std::clamp(
                    glm::dot(x - c.current.a, c.axis) * c.inverse_length_squared, 0.0f, 1.0f);
                const Vec center = c.current.a + c.axis * t;
                const Vec delta = x - center;
                const float squared = Squared(delta);
                if (squared >= c.radius * c.radius || m_asset->m_mobility[i] == 0)
                    continue;
                const float distance = std::sqrt(squared);
                const Vec normal = distance > 1e-9f ? delta / distance : Radial(c.axis);
                Slide(x,
                      m_start[i],
                      normal,
                      c.radius - distance,
                      center - Interpolate(c.previous.a, c.previous.b, t),
                      friction);
                ClampToSkin(x, m_target[i], data.points[i].excursion);
                low = glm::min(low, x);
                high = glm::max(high, x);
            }
        }
        if (floor && low.y < *floor) {
            for (auto i = first; i < end; ++i) {
                auto& x = m_x[i];
                if (x.y < *floor && m_asset->m_mobility[i] > 0) {
                    Slide(x, m_start[i], {0, 1, 0}, *floor - x.y, floor_motion, friction);
                    ClampToSkin(x, m_target[i], data.points[i].excursion);
                }
            }
        }
    }
}

void Solver::compute_normals() noexcept {
    std::fill(m_normals.begin(), m_normals.end(), Vec(0));
    for (const auto& [a, b, c] : m_asset->data().triangles) {
        const Vec n = glm::cross(m_x[b] - m_x[a], m_x[c] - m_x[a]);
        m_normals[a] += n;
        m_normals[b] += n;
        m_normals[c] += n;
    }
    for (auto& n : m_normals) {
        const float squared = Squared(n);
        if (squared > 1e-20f)
            n *= 1 / std::sqrt(squared);
    }
}

bool Solver::displacements(std::span<Vec> output) const noexcept {
    const auto& bindings = m_asset->data().bindings;
    if (m_result != Result::Simulated || output.size() != bindings.size())
        return false;
    for (std::size_t i = 0; i < bindings.size(); ++i) {
        const auto& binding = bindings[i];
        const auto [a, b, c] = binding.points;
        const auto w = binding.weights;
        output[i] =
            w.x * (m_x[a] - m_skin[a]) + w.y * (m_x[b] - m_skin[b]) + w.z * (m_x[c] - m_skin[c]);
    }
    return true;
}
} // namespace Luminumbra::Rendering::Cloth
