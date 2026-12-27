#include "ClothSolver.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <stdexcept>
#include <utility>

#include <glm/common.hpp>
#include <glm/geometric.hpp>

namespace Luminumbra::Rendering::Cloth {
namespace {
using Vec = glm::vec3;
constexpr std::size_t kMaxActiveCapsules = 32;
constexpr int kMaxPointContactPasses = 8;
constexpr int kMaxOuterContactPasses = 4;
constexpr float kMinDepth = 1e-7f;
constexpr float kMaxEdgeLeverage = 4.0f;

float Squared(Vec v) noexcept {
    return glm::dot(v, v);
}

bool Valid(Vec v) noexcept {
    return std::abs(v.x) <= 1e6f && std::abs(v.y) <= 1e6f && std::abs(v.z) <= 1e6f;
}

Vec Interpolate(Vec a, Vec b, float t) noexcept {
    return t == 1 ? b : a + (b - a) * t;
}

bool BoxesOverlap(Vec low_a, Vec high_a, Vec low_b, Vec high_b) noexcept {
    return !(high_a.x < low_b.x || low_a.x > high_b.x || high_a.y < low_b.y || low_a.y > high_b.y ||
             high_a.z < low_b.z || low_a.z > high_b.z);
}

bool PointInBox(Vec p, Vec low, Vec high) noexcept {
    return p.x >= low.x && p.x <= high.x && p.y >= low.y && p.y <= high.y && p.z >= low.z &&
           p.z <= high.z;
}

Vec Radial(Vec axis) noexcept {
    if (Squared(axis) < 1e-18f)
        return {0, 1, 0};
    const auto basis = std::abs(axis.x) < std::abs(axis.y) ? Vec{1, 0, 0} : Vec{0, 1, 0};
    return glm::normalize(glm::cross(axis, basis));
}

// Canonicalize sign into a fixed half-space so opposing normals select the same
// escape axis regardless of capsule order.
Vec CanonicalDirection(Vec v) noexcept {
    if (v.x < -1e-7f ||
        (std::abs(v.x) <= 1e-7f && (v.y < -1e-7f || (std::abs(v.y) <= 1e-7f && v.z < 0.0f))))
        return -v;
    return v;
}

Vec ClosestPointOnSegment(Vec p, Vec a, Vec b, float& parameter) noexcept {
    const Vec axis = b - a;
    const float len_sq = Squared(axis);
    parameter = len_sq > 1e-18f ? std::clamp(glm::dot(p - a, axis) / len_sq, 0.0f, 1.0f) : 0.0f;
    return a + axis * parameter;
}

// Closest parameters (s on [p0, p1], t on [q0, q1]). Parallel overlapping segments
// pick the midpoint of their overlap so both endpoints share the correction.
void ClosestSegments(Vec p0, Vec p1, Vec q0, Vec q1, float& s, float& t) noexcept {
    const Vec d1 = p1 - p0;
    const Vec d2 = q1 - q0;
    const Vec r = p0 - q0;
    const float a = Squared(d1);
    const float e = Squared(d2);
    const float f = glm::dot(d2, r);
    constexpr float kEps = 1e-18f;
    if (a <= kEps && e <= kEps) {
        s = 0.0f;
        t = 0.0f;
        return;
    }
    if (a <= kEps) {
        s = 0.0f;
        t = std::clamp(f / e, 0.0f, 1.0f);
        return;
    }
    const float c = glm::dot(d1, r);
    if (e <= kEps) {
        t = 0.0f;
        s = std::clamp(-c / a, 0.0f, 1.0f);
        return;
    }
    const float b = glm::dot(d1, d2);
    const float denom = a * e - b * b;
    if (denom > kEps * a * e) {
        s = std::clamp((b * f - c * e) / denom, 0.0f, 1.0f);
    } else {
        const float sq0 = glm::dot(q0 - p0, d1) / a;
        const float sq1 = glm::dot(q1 - p0, d1) / a;
        const float lo = std::max(0.0f, std::min(sq0, sq1));
        const float hi = std::min(1.0f, std::max(sq0, sq1));
        s = lo <= hi ? 0.5f * (lo + hi) : std::clamp(0.5f * (sq0 + sq1), 0.0f, 1.0f);
    }
    t = (b * s + f) / e;
    if (t < 0.0f) {
        t = 0.0f;
        s = std::clamp(-c / a, 0.0f, 1.0f);
    } else if (t > 1.0f) {
        t = 1.0f;
        s = std::clamp((b - c) / a, 0.0f, 1.0f);
    }
}

// Re-orient an impact normal onto the current capsule surface at parameter beta so
// Interpolate(a1, b1, beta) + radius * n lies strictly on the capsule surface.
Vec OrientNormalOnCapsule(Vec n_hit, Vec a1, Vec b1, float& beta) noexcept {
    const Vec axis = b1 - a1;
    const float len_sq = Squared(axis);
    if (len_sq <= 1e-18f)
        return n_hit;
    const float proj = glm::dot(n_hit, axis);
    if ((beta <= 0.0f && proj <= 0.0f) || (beta >= 1.0f && proj >= 0.0f))
        return n_hit;
    const Vec perp = n_hit - axis * (proj / len_sq);
    const float perp_sq = Squared(perp);
    if (perp_sq > 1e-12f)
        return perp / std::sqrt(perp_sq);
    beta = proj >= 0.0f ? 1.0f : 0.0f;
    return n_hit;
}

struct SweptHit {
    bool hit = false;
    float alpha = 0;
    float beta = 0;
    Vec normal{};
    // The pair was already closer than the radius at the start of the sweep (u = 0).
    bool at_start = false;
};

// A swept hit needs no swept correction when the end of the motion stays on the side of
// its normal and either is still overlapping (the static passes resolve that together with
// all other contacts) or the hit began as an existing contact. Static passes leave resting
// points up to kContactTolerance inside the radius, so such a point that slides or leaves
// ends outside, and snapping it back to its start surface would discard that motion.
// Contacts that begin outside still need the correction when they end outside, because
// that is how they cross the capsule.
bool EndStaysOnHitSide(const SweptHit& hit, Vec delta_end, float radius) noexcept {
    if (!(glm::dot(delta_end, hit.normal) > 0.0f))
        return false;
    return hit.at_start || Squared(delta_end) < radius * radius;
}

// Conservative chronological search for the earliest impact u in [0, 1] where
// Eval(u) drops below radius. Evaluators return separation distance and fill
// (alpha, beta, delta). Fixed stack, zero heap allocations.
template<typename Eval>
SweptHit FindEarliestImpact(Eval&& eval, float vmax, float radius, Vec fallback_axis) noexcept {
    float alpha0 = 0;
    float beta0 = 0;
    Vec delta0{};
    const float dist0 = eval(0.0f, alpha0, beta0, delta0);
    if (dist0 < radius) {
        Vec normal;
        if (dist0 > 1e-9f) {
            normal = delta0 / dist0;
        } else {
            float alpha1 = 0;
            float beta1 = 0;
            Vec delta1{};
            const float dist1 = eval(1.0f, alpha1, beta1, delta1);
            normal = dist1 > 1e-9f ? delta1 / dist1 : Radial(fallback_axis);
        }
        return {true, alpha0, beta0, normal, true};
    }
    if (vmax <= 1e-9f)
        return {};

    float alpha_m = 0;
    float beta_m = 0;
    Vec delta_m{};
    const float dist_m = eval(0.5f, alpha_m, beta_m, delta_m);
    if (dist_m >= radius + 0.5f * vmax)
        return {};

    const float tol = std::max(1e-5f * radius, 1e-6f);
    bool found = dist_m < radius;
    float best_u = found ? 0.5f : 2.0f;
    float best_lo = 0.0f;

    std::array<std::pair<float, float>, 32> stack{};
    std::size_t top = 0;
    if (found) {
        stack[top++] = {0.0f, 0.5f};
    } else {
        stack[top++] = {0.5f, 1.0f};
        stack[top++] = {0.0f, 0.5f};
    }

    for (int iter = 0; top > 0 && iter < 64; ++iter) {
        const auto [u_lo, u_hi] = stack[--top];
        if (found && u_lo >= best_u)
            continue;
        const float u_mid = 0.5f * (u_lo + u_hi);
        const float half_span = 0.5f * (u_hi - u_lo) * vmax;
        float al = 0;
        float be = 0;
        Vec d{};
        const float dist = eval(u_mid, al, be, d);
        if (dist < radius) {
            found = true;
            best_u = u_mid;
            best_lo = u_lo;
            if (half_span > tol && top < stack.size())
                stack[top++] = {u_lo, u_mid};
        } else if (dist < radius + half_span) {
            if (half_span > tol && top + 1 < stack.size()) {
                if (!(found && u_mid >= best_u))
                    stack[top++] = {u_mid, u_hi};
                stack[top++] = {u_lo, u_mid};
            } else {
                const float dist_hi = eval(u_hi, al, be, d);
                if (dist_hi < radius) {
                    found = true;
                    best_u = u_hi;
                    best_lo = u_mid;
                }
            }
        }
    }

    if (!found) {
        float al1 = 0;
        float be1 = 0;
        Vec d1{};
        if (eval(1.0f, al1, be1, d1) >= radius)
            return {};
        best_u = 1.0f;
        best_lo = 0.0f;
    }

    float lo = best_lo;
    float hi = best_u;
    float al = 0;
    float be = 0;
    Vec d{};
    if (eval(lo, al, be, d) < radius)
        lo = 0.0f;
    for (int step = 0; step < 16 && (hi - lo) * vmax > tol; ++step) {
        const float mid = 0.5f * (lo + hi);
        if (eval(mid, al, be, d) < radius)
            hi = mid;
        else
            lo = mid;
    }
    const float safe_dist = eval(lo, al, be, d);
    const Vec normal = safe_dist > 1e-9f ? d / safe_dist : Radial(fallback_axis);
    return {true, al, be, normal};
}

SweptHit SweptPointCapsule(Vec p0, Vec p1, Segment prev, Segment cur, float radius) noexcept {
    const Vec vp = p1 - p0;
    const Vec va = cur.a - prev.a;
    const Vec vb = cur.b - prev.b;
    const float vmax = std::sqrt(std::max(Squared(vp - va), Squared(vp - vb)));
    const auto eval = [&](float u, float& alpha, float& beta, Vec& delta) noexcept {
        alpha = 0.0f;
        const Vec p = Interpolate(p0, p1, u);
        const Vec ca = Interpolate(prev.a, cur.a, u);
        const Vec cb = Interpolate(prev.b, cur.b, u);
        const Vec center = ClosestPointOnSegment(p, ca, cb, beta);
        delta = p - center;
        return glm::length(delta);
    };
    return FindEarliestImpact(eval, vmax, radius, cur.b - cur.a);
}

SweptHit SweptSegmentCapsule(
    Vec p0, Vec q0, Vec p1, Vec q1, Segment prev, Segment cur, float radius) noexcept {
    const Vec vp = p1 - p0;
    const Vec vq = q1 - q0;
    const Vec va = cur.a - prev.a;
    const Vec vb = cur.b - prev.b;
    const float vmax = std::sqrt(
        std::max({Squared(vp - va), Squared(vp - vb), Squared(vq - va), Squared(vq - vb)}));
    const auto eval = [&](float u, float& alpha, float& beta, Vec& delta) noexcept {
        const Vec pa = Interpolate(p0, p1, u);
        const Vec pb = Interpolate(q0, q1, u);
        const Vec ca = Interpolate(prev.a, cur.a, u);
        const Vec cb = Interpolate(prev.b, cur.b, u);
        ClosestSegments(pa, pb, ca, cb, alpha, beta);
        delta = Interpolate(pa, pb, alpha) - Interpolate(ca, cb, beta);
        return glm::length(delta);
    };
    return FindEarliestImpact(eval, vmax, radius, cur.b - cur.a);
}

void Slide(Vec& point, Vec start, Vec normal, float depth, Vec motion, float friction) noexcept {
    const Vec slip = point - start - motion;
    const Vec tangent = slip - normal * glm::dot(slip, normal);
    const float factor = std::min(1.0f, friction * depth / std::max(glm::length(tangent), 1e-12f));
    point += normal * depth - tangent * factor;
}

// Enforce the excursion sphere around target. When a floor is active and both
// floor clearance and excursion can hold simultaneously, preserve floor height
// and clamp lateral offset to the remaining radius.
void ClampToSkin(Vec& point, Vec target, float limit, std::optional<float> floor) noexcept {
    if (limit <= 0.0f) {
        point = target;
        return;
    }
    const Vec offset = point - target;
    const float squared = Squared(offset);
    if (squared <= limit * limit)
        return;
    const float scale = limit / std::sqrt(squared);
    if (floor && point.y >= *floor - 1e-6f && target.y + offset.y * scale < *floor) {
        const float required_y = *floor - target.y;
        if (required_y <= limit) {
            const float lateral_sq_max =
                std::max(0.0f, (limit - required_y) * (limit + required_y));
            const float lateral_sq = offset.x * offset.x + offset.z * offset.z;
            float lateral_scale = 1.0f;
            if (lateral_sq > lateral_sq_max)
                lateral_scale =
                    lateral_sq_max > 0.0f ? std::sqrt(lateral_sq_max / lateral_sq) : 0.0f;
            point = {
                target.x + offset.x * lateral_scale, *floor, target.z + offset.z * lateral_scale};
            return;
        }
    }
    point = target + offset * scale;
}

// No default member initializers: the per-point buffer of these is filled by count and only
// the filled prefix is read, so it must not be zeroed on every pass.
struct ActiveContact {
    std::uint32_t index;
    Vec center;
    Vec normal;
    Vec motion;
    float radius;
    float depth;
    bool is_floor;
};

// Choose a deterministic, capsule-order-independent escape direction when two or
// more constraints act simultaneously on one point.
Vec MultiContactEscapeDirection(std::span<const ActiveContact> hits,
                                Vec point,
                                Vec target,
                                std::optional<float> floor) noexcept {
    Vec weighted_sum(0);
    Vec normal_sum(0);
    for (const auto& h : hits) {
        weighted_sum += h.normal * h.depth;
        normal_sum += h.normal;
    }
    const auto aligns = [&](Vec candidate, float minimum_dot) noexcept {
        for (const auto& h : hits)
            if (glm::dot(candidate, h.normal) < minimum_dot)
                return false;
        return true;
    };
    if (Squared(weighted_sum) > 1e-14f) {
        const Vec candidate = glm::normalize(weighted_sum);
        if (aligns(candidate, 0.1f))
            return candidate;
    }
    if (Squared(normal_sum) > 1e-10f) {
        const Vec candidate = glm::normalize(normal_sum);
        if (aligns(candidate, -0.05f))
            return candidate;
    }

    // Order-independent 3x3 normal covariance M = sum(n_i n_i^T).
    std::array<Vec, 3> cols{};
    for (const auto& h : hits) {
        cols[0] += h.normal * h.normal.x;
        cols[1] += h.normal * h.normal.y;
        cols[2] += h.normal * h.normal.z;
    }
    const std::array<Vec, 3> crosses{
        glm::cross(cols[0], cols[1]), glm::cross(cols[1], cols[2]), glm::cross(cols[2], cols[0])};
    Vec best_cross = crosses[0];
    for (std::size_t i = 1; i < 3; ++i)
        if (Squared(crosses[i]) > Squared(best_cross))
            best_cross = crosses[i];

    const auto normal_energy = [&](Vec u) noexcept {
        float sum = 0;
        for (const auto& h : hits) {
            const float d = glm::dot(u, h.normal);
            sum += d * d;
        }
        return sum;
    };

    if (Squared(best_cross) > 1e-10f) {
        Vec candidate = glm::normalize(CanonicalDirection(best_cross));
        if (normal_energy(candidate) < 1e-3f * static_cast<float>(hits.size())) {
            const float pref = glm::dot(target - point, candidate);
            if (pref < -1e-6f)
                candidate = -candidate;
            else if (std::abs(pref) <= 1e-6f && floor && candidate.y < -1e-6f)
                candidate = -candidate;
            return candidate;
        }
        // Full-rank enclosed contacts: choose the canonical axis minimizing exit distance.
        constexpr std::array<Vec, 6> kAxes{
            Vec{0, 1, 0}, Vec{1, 0, 0}, Vec{-1, 0, 0}, Vec{0, 0, 1}, Vec{0, 0, -1}, Vec{0, -1, 0}};
        Vec best_axis = kAxes[0];
        float best_exit = 1e30f;
        for (const Vec u : kAxes) {
            float max_exit = 0;
            bool blocked = false;
            for (const auto& h : hits) {
                if (h.is_floor) {
                    if (u.y < -1e-6f) {
                        blocked = true;
                        break;
                    }
                    continue;
                }
                const Vec w = point - h.center;
                const float rem = h.radius * h.radius - Squared(w);
                if (rem > 0.0f) {
                    const float b = glm::dot(w, u);
                    max_exit = std::max(max_exit, -b + std::sqrt(std::max(0.0f, b * b + rem)));
                }
            }
            if (!blocked && max_exit < best_exit) {
                best_exit = max_exit;
                best_axis = u;
            }
        }
        return best_axis;
    }

    // Single-axis opposing normals along one direction.
    Vec best_col = cols[0];
    for (std::size_t i = 1; i < 3; ++i)
        if (Squared(cols[i]) > Squared(best_col))
            best_col = cols[i];
    const Vec axis = glm::normalize(CanonicalDirection(best_col));
    const Vec pref = target - point;
    const Vec perp = pref - axis * glm::dot(pref, axis);
    if (Squared(perp) > 1e-12f)
        return glm::normalize(perp);
    Vec candidate = Radial(axis);
    if (floor && candidate.y < -1e-6f)
        candidate = -candidate;
    return candidate;
}

void ApplyEdgeDisplacement(Vec& xa,
                           Vec& xb,
                           float wa,
                           float wb,
                           float alpha,
                           Vec displacement,
                           Vec target_a,
                           Vec target_b,
                           float limit_a,
                           float limit_b,
                           std::optional<float> floor) noexcept {
    const float one_minus = 1.0f - alpha;
    const float weight = wa * one_minus * one_minus + wb * alpha * alpha;
    if (weight <= 1e-12f)
        return;
    const float ka = std::min(wa * one_minus / weight, kMaxEdgeLeverage);
    const float kb = std::min(wb * alpha / weight, kMaxEdgeLeverage);
    if (wa > 0.0f) {
        xa += displacement * ka;
        ClampToSkin(xa, target_a, limit_a, floor);
    }
    if (wb > 0.0f) {
        xb += displacement * kb;
        ClampToSkin(xb, target_b, limit_b, floor);
    }
}
} // namespace

std::uint32_t Accumulator::consume(double dt_seconds) noexcept {
    static_assert(kStep == 1.0 / static_cast<double>(Solver::kRate));
    if (!std::isfinite(dt_seconds) || dt_seconds <= 0.0)
        return 0;
    m_ticks += dt_seconds * static_cast<double>(Solver::kRate);
    const double whole = std::floor(m_ticks + 1e-9);
    if (whole >= static_cast<double>(kMaxTicks)) {
        m_ticks = 0.0;
        return kMaxTicks;
    }
    const auto ticks = static_cast<std::uint32_t>(whole);
    m_ticks = std::max(0.0, m_ticks - static_cast<double>(ticks));
    return ticks;
}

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
    m_refitted = false;
    if (!frame.visible) {
        m_reset = true;
        return m_result = Result::Frozen;
    }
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
        prepare_contacts(body, origin, t, s == 1);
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
        contacts(floor, -origin_step, true);
        if (s == level->substeps) {
            for (std::uint32_t pass = 0; pass < level->strain_passes; ++pass) {
                if (!limit_strain(level->detail))
                    break;
                contacts(floor, -origin_step, false);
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
    m_refitted = reset;
    m_reset = false;
    compute_normals();
    return m_result = Result::Simulated;
}

// A single XPBD projection per small step starts with zero multipliers. Scale compliance
// by mass / h^2 so the stored mobilities can stay dimensionless.
void Solver::project(float scale, float h, bool detail) noexcept {
    auto* x = m_x.data();
    const auto* w = m_asset->m_mobility.data();
    const auto& data = m_asset->data();
    const auto& material = data.material;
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
    const auto& points = data.points;
    const float compression = material.compression * scale;
    const auto distances = [&](const auto& links, float alpha) {
        for (const auto& [a, b, rest] : links) {
            const Vec d = x[a] - x[b];
            const float length = glm::length(d);
            Vec delta;
            if (length < 1e-10f) {
                const Vec previous = m_start[a] - m_start[b];
                const float previous_sq = Squared(previous);
                const Vec direction = previous_sq > 1e-20f
                                          ? previous / std::sqrt(previous_sq)
                                          : (points[a].rest - points[b].rest) / rest;
                delta = direction * ((rest - length) / (w[a] + w[b] + compression));
            } else {
                const float compliance = length < rest ? compression : alpha;
                delta = d * ((rest - length) / (length * (w[a] + w[b] + compliance)));
            }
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

void Solver::prepare_contacts(std::span<const Segment> body,
                              Vec origin,
                              float t,
                              bool first_substep) noexcept {
    for (std::size_t j = 0; j < body.size(); ++j) {
        auto& c = m_contacts[j];
        c.previous = first_substep ? m_body[j] : c.current;
        c.current = {Interpolate(m_body[j].a, body[j].a - origin, t),
                     Interpolate(m_body[j].b, body[j].b - origin, t)};
        c.axis = c.current.b - c.current.a;
        c.inverse_length_squared = 1 / std::max(Squared(c.axis), 1e-18f);
        c.radius = m_asset->data().capsules[j].radius;
        c.low = glm::min(c.current.a, c.current.b) - c.radius;
        c.high = glm::max(c.current.a, c.current.b) + c.radius;
        c.swept_low =
            glm::min(glm::min(c.previous.a, c.previous.b), glm::min(c.current.a, c.current.b)) -
            c.radius;
        c.swept_high =
            glm::max(glm::max(c.previous.a, c.previous.b), glm::max(c.current.a, c.current.b)) +
            c.radius;
    }
}

void Solver::contacts(std::optional<float> floor, Vec floor_motion, bool swept) noexcept {
    const auto& data = m_asset->data();
    const float friction = data.material.friction;
    const auto* w = m_asset->m_mobility.data();
    const std::size_t capsule_count = m_contacts.size();
    constexpr std::size_t group = 16;

    // 1. Continuous swept point and structural-edge pass catches tunneling and
    // centerline crossings before simultaneous static convergence runs.
    if (swept && capsule_count > 0) {
        Vec cloth_swept_low = glm::min(m_start.front(), m_x.front());
        Vec cloth_swept_high = glm::max(m_start.front(), m_x.front());
        for (std::size_t first = 0; first < m_x.size(); first += group) {
            const auto end = std::min(first + group, m_x.size());
            Vec g_low = glm::min(m_start[first], m_x[first]);
            Vec g_high = glm::max(m_start[first], m_x[first]);
            for (auto i = first; i < end; ++i) {
                ClampToSkin(m_x[i], m_target[i], data.points[i].excursion, floor);
                g_low = glm::min(g_low, glm::min(m_start[i], m_x[i]));
                g_high = glm::max(g_high, glm::max(m_start[i], m_x[i]));
            }
            std::uint32_t mask = 0;
            for (std::size_t j = 0; j < capsule_count; ++j)
                if (BoxesOverlap(g_low, g_high, m_contacts[j].swept_low, m_contacts[j].swept_high))
                    mask |= std::uint32_t{1} << j;
            if (mask != 0) {
                for (auto i = first; i < end; ++i) {
                    if (w[i] == 0.0f)
                        continue;
                    auto& x = m_x[i];
                    Vec p_low = glm::min(m_start[i], x);
                    Vec p_high = glm::max(m_start[i], x);
                    for (std::uint32_t bits = mask; bits != 0; bits &= bits - 1) {
                        const auto j = static_cast<std::size_t>(std::countr_zero(bits));
                        const auto& c = m_contacts[j];
                        if (!BoxesOverlap(p_low, p_high, c.swept_low, c.swept_high))
                            continue;
                        const auto hit =
                            SweptPointCapsule(m_start[i], x, c.previous, c.current, c.radius);
                        if (!hit.hit)
                            continue;
                        const float t_cur =
                            std::clamp(glm::dot(x - c.current.a, c.axis) * c.inverse_length_squared,
                                       0.0f,
                                       1.0f);
                        const Vec delta_cur = x - (c.current.a + c.axis * t_cur);
                        if (EndStaysOnHitSide(hit, delta_cur, c.radius))
                            continue;
                        float beta = hit.beta;
                        const Vec normal =
                            OrientNormalOnCapsule(hit.normal, c.current.a, c.current.b, beta);
                        const Vec center = Interpolate(c.current.a, c.current.b, beta);
                        if (glm::dot(x - center, normal) < c.radius) {
                            x = center + normal * c.radius;
                            ClampToSkin(x, m_target[i], data.points[i].excursion, floor);
                            p_low = glm::min(m_start[i], x);
                            p_high = glm::max(m_start[i], x);
                            g_low = glm::min(g_low, p_low);
                            g_high = glm::max(g_high, p_high);
                        }
                    }
                }
            }
            cloth_swept_low = glm::min(cloth_swept_low, g_low);
            cloth_swept_high = glm::max(cloth_swept_high, g_high);
        }

        std::uint32_t edge_mask = 0;
        for (std::size_t j = 0; j < capsule_count; ++j)
            if (BoxesOverlap(cloth_swept_low,
                             cloth_swept_high,
                             m_contacts[j].swept_low,
                             m_contacts[j].swept_high))
                edge_mask |= std::uint32_t{1} << j;
        if (edge_mask != 0) {
            for (const auto& [a, b, rest] : m_asset->m_edges) {
                (void)rest;
                Vec e_low = glm::min(glm::min(m_start[a], m_x[a]), glm::min(m_start[b], m_x[b]));
                Vec e_high = glm::max(glm::max(m_start[a], m_x[a]), glm::max(m_start[b], m_x[b]));
                for (std::uint32_t bits = edge_mask; bits != 0; bits &= bits - 1) {
                    const auto j = static_cast<std::size_t>(std::countr_zero(bits));
                    const auto& c = m_contacts[j];
                    if (!BoxesOverlap(e_low, e_high, c.swept_low, c.swept_high))
                        continue;
                    const auto hit = SweptSegmentCapsule(
                        m_start[a], m_start[b], m_x[a], m_x[b], c.previous, c.current, c.radius);
                    if (!hit.hit)
                        continue;
                    float alpha_cur = 0;
                    float beta_cur = 0;
                    ClosestSegments(m_x[a], m_x[b], c.current.a, c.current.b, alpha_cur, beta_cur);
                    const Vec delta_cur = Interpolate(m_x[a], m_x[b], alpha_cur) -
                                          Interpolate(c.current.a, c.current.b, beta_cur);
                    if (EndStaysOnHitSide(hit, delta_cur, c.radius))
                        continue;
                    float beta = hit.beta;
                    const Vec normal =
                        OrientNormalOnCapsule(hit.normal, c.current.a, c.current.b, beta);
                    const Vec center = Interpolate(c.current.a, c.current.b, beta);
                    const Vec edge_point = Interpolate(m_x[a], m_x[b], hit.alpha);
                    if (glm::dot(edge_point - center, normal) < c.radius) {
                        const Vec displacement = (center + normal * c.radius) - edge_point;
                        ApplyEdgeDisplacement(m_x[a],
                                              m_x[b],
                                              w[a],
                                              w[b],
                                              hit.alpha,
                                              displacement,
                                              m_target[a],
                                              m_target[b],
                                              data.points[a].excursion,
                                              data.points[b].excursion,
                                              floor);
                        e_low =
                            glm::min(glm::min(m_start[a], m_x[a]), glm::min(m_start[b], m_x[b]));
                        e_high =
                            glm::max(glm::max(m_start[a], m_x[a]), glm::max(m_start[b], m_x[b]));
                    }
                }
            }
        }
    }

    // 2. Repeated simultaneous static point, edge and floor passes until residual
    // penetration falls within kContactTolerance (or pass cap is reached).
    const int outer_passes = capsule_count > 0 ? kMaxOuterContactPasses : 1;
    bool edges_displaced = false;
    for (int outer = 0; outer < outer_passes; ++outer) {
        Vec cloth_low = m_x.front();
        Vec cloth_high = cloth_low;
        for (std::size_t first = 0; first < m_x.size(); first += group) {
            const auto end = std::min(first + group, m_x.size());
            Vec g_low = m_x[first];
            Vec g_high = g_low;
            for (auto i = first; i < end; ++i) {
                ClampToSkin(m_x[i], m_target[i], data.points[i].excursion, floor);
                g_low = glm::min(g_low, m_x[i]);
                g_high = glm::max(g_high, m_x[i]);
            }
            std::uint32_t group_mask = 0;
            for (std::size_t j = 0; j < capsule_count; ++j)
                if (BoxesOverlap(g_low, g_high, m_contacts[j].low, m_contacts[j].high))
                    group_mask |= std::uint32_t{1} << j;
            const bool group_hits_floor = floor && g_low.y < *floor;
            if (group_mask != 0 || group_hits_floor) {
                for (auto i = first; i < end; ++i) {
                    if (w[i] == 0.0f)
                        continue;
                    auto& x = m_x[i];
                    const float limit = data.points[i].excursion;
                    const Vec target = m_target[i];
                    for (int pass = 0; pass < kMaxPointContactPasses; ++pass) {
                        std::array<ActiveContact, kMaxActiveCapsules + 1> hits;
                        std::size_t hit_count = 0;
                        float max_depth = 0.0f;
                        for (std::uint32_t bits = group_mask; bits != 0; bits &= bits - 1) {
                            const auto j = static_cast<std::size_t>(std::countr_zero(bits));
                            const auto& c = m_contacts[j];
                            if (!PointInBox(x, c.low, c.high))
                                continue;
                            const float param = std::clamp(glm::dot(x - c.current.a, c.axis) *
                                                               c.inverse_length_squared,
                                                           0.0f,
                                                           1.0f);
                            const Vec center = c.current.a + c.axis * param;
                            const Vec delta = x - center;
                            const float squared = Squared(delta);
                            if (squared >= c.radius * c.radius)
                                continue;
                            const float distance = std::sqrt(squared);
                            const float depth = c.radius - distance;
                            if (depth <= kMinDepth)
                                continue;
                            const Vec normal = distance > 1e-9f ? delta / distance : Radial(c.axis);
                            const Vec motion =
                                center - Interpolate(c.previous.a, c.previous.b, param);
                            hits[hit_count++] = {static_cast<std::uint32_t>(j),
                                                 center,
                                                 normal,
                                                 motion,
                                                 c.radius,
                                                 depth,
                                                 false};
                            max_depth = std::max(max_depth, depth);
                        }
                        if (floor && x.y < *floor)
                            max_depth = std::max(max_depth, *floor - x.y);
                        if ((pass > 0 && max_depth <= kContactTolerance) || max_depth <= kMinDepth)
                            break;

                        // If pushing out of a single capsule lands inside another capsule or
                        // below the floor, promote to simultaneous resolution immediately so
                        // opposing contacts cannot ping-pong.
                        if (hit_count == 1) {
                            const auto& primary = hits[0];
                            const Vec candidate = x + primary.normal * primary.depth;
                            for (std::size_t j = 0; j < capsule_count; ++j) {
                                if (j == primary.index)
                                    continue;
                                const auto& c = m_contacts[j];
                                if (!PointInBox(candidate, c.low, c.high))
                                    continue;
                                const float param =
                                    std::clamp(glm::dot(candidate - c.current.a, c.axis) *
                                                   c.inverse_length_squared,
                                               0.0f,
                                               1.0f);
                                const Vec center = c.current.a + c.axis * param;
                                const Vec delta = candidate - center;
                                const float squared = Squared(delta);
                                if (squared >= c.radius * c.radius)
                                    continue;
                                const float distance = std::sqrt(squared);
                                const Vec normal =
                                    distance > 1e-9f ? delta / distance : Radial(c.axis);
                                hits[hit_count++] = {static_cast<std::uint32_t>(j),
                                                     center,
                                                     normal,
                                                     {},
                                                     c.radius,
                                                     c.radius - distance,
                                                     false};
                            }
                            if (floor && candidate.y < *floor && hit_count < hits.size()) {
                                hits[hit_count++] = {static_cast<std::uint32_t>(capsule_count),
                                                     {candidate.x, *floor, candidate.z},
                                                     {0, 1, 0},
                                                     floor_motion,
                                                     0.0f,
                                                     *floor - candidate.y,
                                                     true};
                            }
                        }

                        if (hit_count == 1) {
                            const auto& h = hits[0];
                            Slide(x, m_start[i], h.normal, h.depth, h.motion, friction);
                            ClampToSkin(x, target, limit, floor);
                        } else if (hit_count >= 2) {
                            const Vec escape = MultiContactEscapeDirection(
                                std::span<const ActiveContact>(hits.data(), hit_count),
                                x,
                                target,
                                floor);
                            float exit_t = 0.0f;
                            for (std::size_t k = 0; k < hit_count; ++k) {
                                if (hits[k].is_floor)
                                    continue;
                                const Vec offset = x - hits[k].center;
                                const float rem = hits[k].radius * hits[k].radius - Squared(offset);
                                if (rem > 0.0f) {
                                    const float b = glm::dot(offset, escape);
                                    exit_t = std::max(exit_t,
                                                      -b + std::sqrt(std::max(0.0f, b * b + rem)));
                                }
                            }
                            if (exit_t > 0.0f) {
                                x += escape * exit_t;
                                ClampToSkin(x, target, limit, floor);
                            }
                        }
                        if (floor && x.y < *floor) {
                            Slide(x, m_start[i], {0, 1, 0}, *floor - x.y, floor_motion, friction);
                            x.y = *floor;
                            ClampToSkin(x, target, limit, floor);
                        }
                        // Extend group capsule mask if point moved into another capsule's reach.
                        for (std::size_t j = 0; j < capsule_count; ++j)
                            if (PointInBox(x, m_contacts[j].low, m_contacts[j].high))
                                group_mask |= std::uint32_t{1} << j;
                    }
                    g_low = glm::min(g_low, x);
                    g_high = glm::max(g_high, x);
                }
            }
            cloth_low = glm::min(cloth_low, g_low);
            cloth_high = glm::max(cloth_high, g_high);
        }

        if (capsule_count == 0)
            break;

        std::uint32_t edge_mask = 0;
        for (std::size_t j = 0; j < capsule_count; ++j)
            if (BoxesOverlap(cloth_low, cloth_high, m_contacts[j].low, m_contacts[j].high))
                edge_mask |= std::uint32_t{1} << j;
        if (edge_mask == 0)
            break;

        float max_edge_depth = 0.0f;
        const bool apply_edge_friction = swept && outer == 0 && friction > 0.0f;
        for (const auto& [a, b, rest] : m_asset->m_edges) {
            (void)rest;
            Vec e_low = glm::min(m_x[a], m_x[b]);
            Vec e_high = glm::max(m_x[a], m_x[b]);
            for (std::uint32_t bits = edge_mask; bits != 0; bits &= bits - 1) {
                const auto j = static_cast<std::size_t>(std::countr_zero(bits));
                const auto& c = m_contacts[j];
                if (!BoxesOverlap(e_low, e_high, c.low, c.high))
                    continue;
                float alpha = 0;
                float beta = 0;
                ClosestSegments(m_x[a], m_x[b], c.current.a, c.current.b, alpha, beta);
                const Vec edge_point = Interpolate(m_x[a], m_x[b], alpha);
                const Vec center = Interpolate(c.current.a, c.current.b, beta);
                const Vec delta = edge_point - center;
                const float squared = Squared(delta);
                if (squared >= c.radius * c.radius)
                    continue;
                const float distance = std::sqrt(squared);
                const float depth = c.radius - distance;
                if (depth <= kMinDepth)
                    continue;
                max_edge_depth = std::max(max_edge_depth, depth);
                edges_displaced = true;
                const Vec normal = distance > 1e-9f ? delta / distance : Radial(c.axis);
                Vec displacement = normal * depth;
                if (apply_edge_friction) {
                    const Vec edge_start = Interpolate(m_start[a], m_start[b], alpha);
                    const Vec motion = center - Interpolate(c.previous.a, c.previous.b, beta);
                    const Vec slip = edge_point - edge_start - motion;
                    const Vec tangent = slip - normal * glm::dot(slip, normal);
                    const float factor =
                        std::min(1.0f, friction * depth / std::max(glm::length(tangent), 1e-12f));
                    displacement -= tangent * factor;
                }
                ApplyEdgeDisplacement(m_x[a],
                                      m_x[b],
                                      w[a],
                                      w[b],
                                      alpha,
                                      displacement,
                                      m_target[a],
                                      m_target[b],
                                      data.points[a].excursion,
                                      data.points[b].excursion,
                                      floor);
                e_low = glm::min(m_x[a], m_x[b]);
                e_high = glm::max(m_x[a], m_x[b]);
            }
        }
        if (max_edge_depth <= kContactTolerance)
            break;
    }

    // Edge passes move endpoints with no floor constraint of their own, so the last one can
    // leave an endpoint below the floor that the next point pass would have restored.
    if (floor && edges_displaced) {
        for (std::size_t i = 0; i < m_x.size(); ++i) {
            if (w[i] == 0.0f || m_x[i].y >= *floor)
                continue;
            m_x[i].y = *floor;
            ClampToSkin(m_x[i], m_target[i], data.points[i].excursion, floor);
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
