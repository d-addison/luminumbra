#pragma once

#include "../app/WorldContentKit.h"
#include "luminumbra_common/core/DeterministicRng.h"

#include <glm/glm.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <vector>

namespace Luminumbra::Rendering {

// World XZ in metres. The vista ends at the plane through the landmark
// perpendicular to the axis. Slope is half-width per metre along that axis.
struct VistaCone {
    glm::vec2 eye;
    glm::vec2 landmark;
    float slope;
};

// Build on the content thread, then publish a const snapshot to scatter workers.
// Rules only remove candidates. A scene's authored instances never enter this pass.
class LandmarkVolumes {
public:
    void protect_radius(glm::vec2 center, float radius, float max_height) {
        if (!finite(center) || !positive(radius))
            throw std::invalid_argument("invalid landmark radius");
        check_height(max_height);
        m_discs.push_back({glm::dvec2(center), radius, max_height});
    }

    void protect_cone(VistaCone cone, float max_height) {
        check_height(max_height);
        m_protected.push_back({compile(cone), max_height});
    }

    void frame(VistaCone cone) {
        m_frames.push_back(compile(cone));
    }

    bool empty() const {
        return m_discs.empty() && m_protected.empty() && m_frames.empty();
    }

    // Reuse one independent rank across all frames. Overlaps take the
    // minimum density, and moving a site closer to the axis can only thin it.
    bool allows(glm::dvec2 point, double height, std::uint64_t site) const {
        if (!clear(point, height, 0))
            return false;
        if (m_frames.empty())
            return true;
        const auto hash = Rng::mix(site ^ 0x4652414d45584a31ULL);
        const double rank = static_cast<double>(hash >> 32) / 4294967296.0;
        for (const auto& cone : m_frames) {
            const auto offset = point - cone.eye;
            const double along = glm::dot(offset, cone.axis);
            if (along < 0 || along > cone.length_squared)
                continue;
            const double side = std::abs(glm::dot(offset, cone.normal));
            if (side <= rank * (along * cone.slope))
                return false;
        }
        return true;
    }

    // Explicit protection-only query for a v2 prop at its world contact centroid.
    // Enclose the admitted footprint for every yaw. No frame or RNG participates.
    bool allows_prop(const Client::App::KitProp& prop, glm::dvec2 contact, double height) const {
        if (prop.footprint.size() < 3 ||
            prop.footprint.size() > Client::App::KitProp::maxFootprintVertices)
            return false;
        double radius_squared = 0;
        for (const auto& vertex : prop.footprint) {
            const double x = vertex[0] - prop.contactCentroid[0];
            const double z = vertex[1] - prop.contactCentroid[1];
            const double squared = x * x + z * z;
            if (!std::isfinite(squared))
                return false;
            radius_squared = std::max(radius_squared, squared);
        }
        return clear(contact, height, std::sqrt(radius_squared));
    }

    // Each segment gets ordered strata. Seed and ordinal select the lateral
    // offset independently of any earlier rejection. The caller supplies
    // terrain support and the breadcrumb part at the returned XZ anchors.
    std::vector<glm::dvec2> attract(std::span<const glm::vec2> path,
                                    float corridor,
                                    std::uint32_t per_segment,
                                    std::uint64_t seed,
                                    float height) const {
        constexpr std::size_t max_sites = 4096;
        check_height(height);
        if (!positive(corridor) || path.size() < 2 || per_segment == 0 ||
            path.size() - 1 > max_sites / per_segment || !finite(path.front()))
            throw std::invalid_argument("invalid landmark trail");
        for (std::size_t i = 1; i < path.size(); ++i)
            if (!finite(path[i]) || path[i] == path[i - 1])
                throw std::invalid_argument("degenerate landmark trail segment");

        std::vector<glm::dvec2> result;
        result.reserve((path.size() - 1) * per_segment);
        std::uint64_t ordinal = 0;
        for (std::size_t i = 1; i < path.size(); ++i) {
            const glm::dvec2 start(path[i - 1]);
            const auto delta = glm::dvec2(path[i]) - start;
            const glm::dvec2 normal(-delta.y, delta.x);
            const double length = std::sqrt(glm::dot(delta, delta));
            for (std::uint32_t j = 0; j < per_segment; ++j, ++ordinal) {
                const auto site = Rng::mix(seed ^ (ordinal * 0x9E3779B97F4A7C15ULL));
                const double t = (j + 0.5) / per_segment;
                // Leave one quantization step of slack at both corridor edges.
                const auto sample = std::max<std::uint64_t>(1, site >> 48);
                const double jitter = static_cast<double>(sample) / 32768.0 - 1;
                const double scale = jitter * corridor / length;
                const glm::dvec2 point{std::fma(scale, normal.x, std::fma(t, delta.x, start.x)),
                                       std::fma(scale, normal.y, std::fma(t, delta.y, start.y))};
                if (allows(point, height, site))
                    result.push_back(point);
            }
        }
        return result;
    }

private:
    using Rng = luminumbra::core::DeterministicRng;
    struct Disc {
        glm::dvec2 center;
        double radius;
        double ceiling;
    };
    struct Cone {
        glm::dvec2 eye;
        glm::dvec2 axis;
        glm::dvec2 normal;
        double length_squared;
        double slope;
    };
    struct Protection {
        Cone cone;
        double ceiling;
    };

    template<class Point>
    static bool finite(Point point) {
        return std::isfinite(point.x) && std::isfinite(point.y);
    }
    static bool positive(float value) {
        return std::isfinite(value) && value > 0;
    }
    static void check_height(float height) {
        if (!std::isfinite(height) || height < 0)
            throw std::invalid_argument("invalid landmark height");
    }
    static Cone compile(VistaCone vista) {
        if (!finite(vista.eye) || !finite(vista.landmark) || vista.eye == vista.landmark ||
            !positive(vista.slope))
            throw std::invalid_argument("invalid landmark vista");
        const auto axis = glm::dvec2(vista.landmark) - glm::dvec2(vista.eye);
        return {glm::dvec2(vista.eye), axis, {-axis.y, axis.x}, glm::dot(axis, axis), vista.slope};
    }

    bool clear(glm::dvec2 point, double height, double margin) const {
        if (!finite(point) || !std::isfinite(height) || height < 0)
            return false;
        for (const auto& disc : m_discs) {
            const auto offset = point - disc.center;
            const double radius = disc.radius + margin;
            if (height > disc.ceiling && glm::dot(offset, offset) <= radius * radius)
                return false;
        }
        for (const auto& [cone, ceiling] : m_protected) {
            if (height <= ceiling)
                continue;
            const auto offset = point - cone.eye;
            const double along = glm::dot(offset, cone.axis);
            // Expand the cap and both side planes by the footprint radius.
            const double pad = margin == 0 ? 0 : margin * std::sqrt(cone.length_squared);
            if (along < -pad || along > cone.length_squared + pad)
                continue;
            const double side_pad = pad == 0 ? 0 : pad * std::sqrt(1 + cone.slope * cone.slope);
            if (std::abs(glm::dot(offset, cone.normal)) <= along * cone.slope + side_pad)
                return false;
        }
        return true;
    }

    std::vector<Disc> m_discs;
    std::vector<Protection> m_protected;
    std::vector<Cone> m_frames;
};
} // namespace Luminumbra::Rendering
