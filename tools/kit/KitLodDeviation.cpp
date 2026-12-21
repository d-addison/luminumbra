#include "KitLod.h"

#include <glm/common.hpp>
#include <glm/geometric.hpp>
#include <glm/vec3.hpp>

#include <algorithm>
#include <cmath>
#include <limits>

namespace Luminumbra::Kit {
namespace {
using Point = glm::dvec3;

double Squared(Point v) {
    return glm::dot(v, v);
}

double EdgeDistanceSquared(Point p, Point a, Point b) {
    const Point edge = b - a;
    const double lengthSquared = Squared(edge);
    if (lengthSquared == 0)
        return Squared(p - a);
    const double t = std::clamp(glm::dot(p - a, edge) / lengthSquared, 0.0, 1.0);
    return Squared(p - a - t * edge);
}

struct Triangle {
    Point a, b, c;

    double DistanceSquared(Point p) const {
        const Point normal = glm::cross(b - a, c - a);
        const double areaSquared = Squared(normal);
        if (areaSquared > 0 && glm::dot(glm::cross(b - a, p - a), normal) >= 0 &&
            glm::dot(glm::cross(c - b, p - b), normal) >= 0 &&
            glm::dot(glm::cross(a - c, p - c), normal) >= 0) {
            const double height = glm::dot(normal, p - a);
            return height * height / areaSquared;
        }
        // This also handles collapsed edges and zero-area faces.
        return std::min({EdgeDistanceSquared(p, a, b),
                         EdgeDistanceSquared(p, b, c),
                         EdgeDistanceSquared(p, c, a)});
    }
};

// A median split bounds the cost of repeated nearest-surface queries on large
// props. Only distances escape the search, never the identity of a tied face.
class Surface {
    struct Node {
        Point low, high;
        std::span<Triangle> faces;
        std::size_t left = 0;
        std::size_t right = 0;

        double LowerBound(Point p) const {
            return Squared(p - glm::clamp(p, low, high));
        }
    };

    std::vector<Triangle> triangles;
    std::vector<Node> nodes;

    std::size_t Build(std::span<Triangle> faces) {
        Node node{faces.front().a, faces.front().a, faces};
        for (const auto& face : faces) {
            node.low = glm::min(node.low, glm::min(face.a, glm::min(face.b, face.c)));
            node.high = glm::max(node.high, glm::max(face.a, glm::max(face.b, face.c)));
        }
        if (faces.size() > 8) {
            const auto extent = node.high - node.low;
            int axis = extent.x > extent.y ? 0 : 1;
            if (extent.z > extent[axis])
                axis = 2;
            const auto mid = faces.size() / 2;
            const auto center = [axis](const Triangle& t) {
                return t.a[axis] + t.b[axis] + t.c[axis];
            };
            std::nth_element(
                faces.begin(),
                faces.begin() + static_cast<std::ptrdiff_t>(mid),
                faces.end(),
                [&](const Triangle& a, const Triangle& b) { return center(a) < center(b); });
            node.left = Build(faces.first(mid));
            node.right = Build(faces.subspan(mid));
        }
        nodes.push_back(node);
        return nodes.size() - 1;
    }

    double Nearest(const Node& node, Point p, double best, double worst) const {
        if (node.right == 0) {
            for (const auto& face : node.faces)
                best = std::min(best, face.DistanceSquared(p));
            return best;
        }
        auto first = node.left;
        auto second = node.right;
        if (nodes[first].LowerBound(p) > nodes[second].LowerBound(p))
            std::swap(first, second);
        for (auto child : {first, second}) {
            // Once this sample cannot raise the running maximum, stop searching.
            if (best > worst && nodes[child].LowerBound(p) < best)
                best = Nearest(nodes[child], p, best, worst);
        }
        return best;
    }

public:
    Surface(std::span<const LodVertex> vertices, std::span<const std::uint32_t> indices) {
        const auto position = [&](std::size_t i) {
            const auto& v = vertices[indices[i]];
            return Point(v.pos[0], v.pos[1], v.pos[2]);
        };
        triangles.reserve(indices.size() / 3);
        for (std::size_t i = 0; i < indices.size(); i += 3)
            triangles.push_back({position(i), position(i + 1), position(i + 2)});
        Build(triangles);
    }

    double MaxDistanceSquared(const Surface& target) const {
        double worst = 0;
        const auto sample = [&](Point p) {
            const double distance = target.Nearest(
                target.nodes.back(), p, std::numeric_limits<double>::infinity(), worst);
            worst = std::max(worst, distance);
        };
        for (const auto& [a, b, c] : triangles) {
            sample(a);
            sample(b);
            sample(c);
            sample((a + b) * 0.5);
            sample((b + c) * 0.5);
            sample((c + a) * 0.5);
            sample((a + b + c) / 3.0);
        }
        return worst;
    }
};
} // namespace

double MeasureDeviation(std::span<const LodVertex> vertices,
                        std::span<const std::uint32_t> previous,
                        std::span<const std::uint32_t> simplified) {
    // The weighted meshoptimizer cost contains UV and normal penalties. Measure
    // positions independently in both directions, including the new face interiors.
    const Surface fine(vertices, previous);
    const Surface coarse(vertices, simplified);
    return std::sqrt(std::max(fine.MaxDistanceSquared(coarse), coarse.MaxDistanceSquared(fine)));
}
} // namespace Luminumbra::Kit
