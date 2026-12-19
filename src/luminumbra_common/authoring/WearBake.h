#pragma once

// Deterministic per-vertex wear bake for static kit meshes (LMS3 wear channel).
//
// For every vertex the bake stores four unsigned bytes:
//   [0] convex  - strongest convex edge turn touching the position
//   [1] concave - strongest concave edge turn touching the position
//   [2] cavity  - ambient openness from fixed hemisphere rays (255 = open)
//   [3] relief  - local height against the one-ring mean (128 = flat)
// Vertices that share a position share one value, so seams never tear.
// Only IEEE add, subtract, multiply, divide and square root are used, with a
// literal ray table and total-order sorting, so equal input gives equal bytes.
// See docs/static-mesh-import.md for the format and the algorithm.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <stdexcept>
#include <tuple>
#include <utility>
#include <vector>

namespace luminumbra::authoring {

// "LMS3" little endian: the LMSH layout followed by four wear bytes per vertex.
constexpr std::uint32_t kWearMeshMagic = 0x33534d4c;
constexpr std::size_t kWearBytesPerVertex = 4;
constexpr std::size_t kWearMaxTriangles = 262144;

using WearTexel = std::array<std::uint8_t, kWearBytesPerVertex>;

namespace wear_detail {

using Vec3 = std::array<double, 3>;

inline Vec3 Sub(const Vec3& a, const Vec3& b) {
    return {a[0] - b[0], a[1] - b[1], a[2] - b[2]};
}
inline Vec3 Add(const Vec3& a, const Vec3& b) {
    return {a[0] + b[0], a[1] + b[1], a[2] + b[2]};
}
inline Vec3 Scale(const Vec3& a, double s) {
    return {a[0] * s, a[1] * s, a[2] * s};
}
inline double Dot(const Vec3& a, const Vec3& b) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}
inline Vec3 Cross(const Vec3& a, const Vec3& b) {
    return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
}
inline double Length(const Vec3& a) {
    return std::sqrt(Dot(a, a));
}
inline Vec3 Normalized(const Vec3& a, const Vec3& fallback) {
    const double len = Length(a);
    return len > 1e-18 ? Scale(a, 1.0 / len) : fallback;
}
inline std::uint8_t Quantize(double v) {
    v = std::clamp(v, 0.0, 1.0);
    return static_cast<std::uint8_t>(std::floor(255.0 * v + 0.5));
}

// Sixteen unit directions in the +Z hemisphere, cosine distributed and kept at
// least ten degrees above the tangent plane. Literal values keep the bake free
// of libm trigonometry.
constexpr auto kRays = std::to_array<Vec3>({
    {0.174104853, 0.000000000, 0.984727120},
    {-0.222359817, 0.203699808, 0.953447691},
    {0.034035734, -0.387819634, 0.921106671},
    {0.280270148, 0.365562777, 0.887588024},
    {-0.514330191, -0.090977769, 0.852752895},
    {0.487218457, -0.309928501, 0.816432790},
    {-0.162965039, 0.606221821, 0.778419874},
    {-0.310792003, -0.598411089, 0.738452774},
    {0.674294329, 0.246251208, 0.696195016},
    {-0.701490891, 0.289565242, 0.651200814},
    {0.338164963, -0.722638885, 0.602857778},
    {0.249895306, 0.796705614, 0.550284018},
    {-0.753187354, -0.436487467, 0.492125492},
    {0.883574503, -0.194251376, 0.426101514},
    {-0.539231765, 0.767001697, 0.347760694},
    {-0.124575024, -0.961336863, 0.245586034},
});

struct Triangle {
    Vec3 a;
    Vec3 b;
    Vec3 c;
};

// Any-hit Moller-Trumbore, two sided, open interval (0, maxT).
inline bool HitTriangle(const Triangle& t, const Vec3& origin, const Vec3& dir, double maxT) {
    const Vec3 e1 = Sub(t.b, t.a);
    const Vec3 e2 = Sub(t.c, t.a);
    const Vec3 p = Cross(dir, e2);
    const double det = Dot(e1, p);
    if (std::abs(det) < 1e-18)
        return false;
    const double inv = 1.0 / det;
    const Vec3 s = Sub(origin, t.a);
    const double u = Dot(s, p) * inv;
    if (u < 0.0 || u > 1.0)
        return false;
    const Vec3 q = Cross(s, e1);
    const double v = Dot(dir, q) * inv;
    if (v < 0.0 || u + v > 1.0)
        return false;
    const double dist = Dot(e2, q) * inv;
    return dist > 0.0 && dist < maxT;
}

// Deterministic median-split bounding volume hierarchy over triangles.
class Bvh {
public:
    explicit Bvh(std::vector<Triangle> triangles)
        : m_triangles(std::move(triangles)) {
        m_order.resize(m_triangles.size());
        for (std::size_t i = 0; i < m_order.size(); ++i)
            m_order[i] = static_cast<std::uint32_t>(i);
        if (!m_order.empty())
            Build(0, static_cast<std::uint32_t>(m_order.size()));
    }

    [[nodiscard]] bool AnyHit(const Vec3& origin, const Vec3& dir, double maxT) const {
        if (m_nodes.empty())
            return false;
        std::vector<std::uint32_t> stack{0};
        while (!stack.empty()) {
            const Node& node = m_nodes[stack.back()];
            stack.pop_back();
            if (!HitBox(node, origin, dir, maxT))
                continue;
            if (node.count > 0) {
                for (std::uint32_t i = 0; i < node.count; ++i)
                    if (HitTriangle(m_triangles[m_order[node.first + i]], origin, dir, maxT))
                        return true;
            } else {
                stack.push_back(node.left);
                stack.push_back(node.right);
            }
        }
        return false;
    }

private:
    struct Node {
        Vec3 lo{};
        Vec3 hi{};
        std::uint32_t first = 0;
        std::uint32_t count = 0;
        std::uint32_t left = 0;
        std::uint32_t right = 0;
    };

    static Vec3 Centroid(const Triangle& t) {
        return Scale(Add(Add(t.a, t.b), t.c), 1.0 / 3.0);
    }

    std::uint32_t Build(std::uint32_t first, std::uint32_t count) {
        const auto index = static_cast<std::uint32_t>(m_nodes.size());
        m_nodes.emplace_back();
        Vec3 lo{std::numeric_limits<double>::max(),
                std::numeric_limits<double>::max(),
                std::numeric_limits<double>::max()};
        Vec3 hi{std::numeric_limits<double>::lowest(),
                std::numeric_limits<double>::lowest(),
                std::numeric_limits<double>::lowest()};
        Vec3 clo = lo;
        Vec3 chi = hi;
        for (std::uint32_t i = 0; i < count; ++i) {
            const Triangle& t = m_triangles[m_order[first + i]];
            const Vec3 c = Centroid(t);
            for (int k = 0; k < 3; ++k) {
                lo[k] = std::min({lo[k], t.a[k], t.b[k], t.c[k]});
                hi[k] = std::max({hi[k], t.a[k], t.b[k], t.c[k]});
                clo[k] = std::min(clo[k], c[k]);
                chi[k] = std::max(chi[k], c[k]);
            }
        }
        m_nodes[index].lo = lo;
        m_nodes[index].hi = hi;
        if (count <= 4) {
            m_nodes[index].first = first;
            m_nodes[index].count = count;
            return index;
        }
        int axis = 0;
        for (int k = 1; k < 3; ++k)
            if (chi[k] - clo[k] > chi[axis] - clo[axis])
                axis = k;
        const auto begin = m_order.begin() + first;
        std::sort(begin, begin + count, [&](std::uint32_t l, std::uint32_t r) {
            const double cl = Centroid(m_triangles[l])[axis];
            const double cr = Centroid(m_triangles[r])[axis];
            return cl != cr ? cl < cr : l < r;
        });
        const std::uint32_t half = count / 2;
        const std::uint32_t left = Build(first, half);
        const std::uint32_t right = Build(first + half, count - half);
        m_nodes[index].left = left;
        m_nodes[index].right = right;
        return index;
    }

    static bool HitBox(const Node& node, const Vec3& origin, const Vec3& dir, double maxT) {
        double t0 = 0.0;
        double t1 = maxT;
        for (int k = 0; k < 3; ++k) {
            if (std::abs(dir[k]) < 1e-18) {
                if (origin[k] < node.lo[k] || origin[k] > node.hi[k])
                    return false;
                continue;
            }
            const double inv = 1.0 / dir[k];
            double tNear = (node.lo[k] - origin[k]) * inv;
            double tFar = (node.hi[k] - origin[k]) * inv;
            if (tNear > tFar)
                std::swap(tNear, tFar);
            t0 = std::max(t0, tNear);
            t1 = std::min(t1, tFar);
            if (t0 > t1)
                return false;
        }
        return true;
    }

    std::vector<Triangle> m_triangles;
    std::vector<std::uint32_t> m_order;
    std::vector<Node> m_nodes;
};

} // namespace wear_detail

// Bakes one texel per input vertex. Normals must be unit length or zero.
// Throws std::runtime_error on malformed input or above kWearMaxTriangles.
inline std::vector<WearTexel> BakeWear(std::span<const std::array<float, 3>> positions,
                                       std::span<const std::array<float, 3>> normals,
                                       std::span<const std::uint32_t> indices) {
    using namespace wear_detail;
    const std::size_t count = positions.size();
    if (normals.size() != count)
        throw std::runtime_error("Wear bake needs one normal per vertex");
    if (indices.size() % 3 != 0)
        throw std::runtime_error("Wear bake needs whole triangles");
    if (indices.size() / 3 > kWearMaxTriangles)
        throw std::runtime_error("Wear bake refuses meshes above the triangle cap");
    for (const auto index : indices)
        if (index >= count)
            throw std::runtime_error("Wear bake index out of range");

    std::vector<Vec3> pos(count);
    std::vector<Vec3> nrm(count);
    for (std::size_t i = 0; i < count; ++i) {
        pos[i] = {positions[i][0], positions[i][1], positions[i][2]};
        nrm[i] = {normals[i][0], normals[i][1], normals[i][2]};
    }

    // Weld by exact position: group id is the rank of the first vertex.
    std::vector<std::uint32_t> sorted(count);
    for (std::size_t i = 0; i < count; ++i)
        sorted[i] = static_cast<std::uint32_t>(i);
    std::sort(sorted.begin(), sorted.end(), [&](std::uint32_t l, std::uint32_t r) {
        return std::tie(pos[l][0], pos[l][1], pos[l][2], l) <
               std::tie(pos[r][0], pos[r][1], pos[r][2], r);
    });
    std::vector<std::uint32_t> group(count, 0);
    std::vector<std::uint32_t> groupFirst;
    for (std::size_t s = 0; s < count; ++s) {
        const std::uint32_t v = sorted[s];
        if (s == 0 || pos[v] != pos[sorted[s - 1]])
            groupFirst.push_back(v);
        group[v] = static_cast<std::uint32_t>(groupFirst.size() - 1);
    }
    const std::size_t groups = groupFirst.size();

    std::vector<Vec3> gNormal(groups, Vec3{0, 0, 0});
    for (std::size_t i = 0; i < count; ++i)
        gNormal[group[i]] = Add(gNormal[group[i]], nrm[i]);

    // Geometry: bounding box diagonal and triangle list.
    Vec3 lo = pos.empty() ? Vec3{0, 0, 0} : pos[0];
    Vec3 hi = lo;
    for (const auto& p : pos)
        for (int k = 0; k < 3; ++k) {
            lo[k] = std::min(lo[k], p[k]);
            hi[k] = std::max(hi[k], p[k]);
        }
    const double diagonal = Length(Sub(hi, lo));

    struct EdgeRecord {
        std::uint32_t lo;
        std::uint32_t hi;
        std::uint32_t tri;
        std::uint32_t opposite;
    };
    std::vector<EdgeRecord> edges;
    std::vector<Triangle> triangles;
    std::vector<Vec3> faceNormal;
    const std::size_t triangleTotal = indices.size() / 3;
    edges.reserve(triangleTotal * 3);
    for (std::size_t t = 0; t < triangleTotal; ++t) {
        const std::uint32_t v[3] = {indices[3 * t], indices[3 * t + 1], indices[3 * t + 2]};
        const std::uint32_t g[3] = {group[v[0]], group[v[1]], group[v[2]]};
        if (g[0] == g[1] || g[1] == g[2] || g[0] == g[2])
            continue;
        const Vec3 raw = Cross(Sub(pos[v[1]], pos[v[0]]), Sub(pos[v[2]], pos[v[0]]));
        if (Length(raw) <= 1e-18)
            continue;
        Vec3 n = Normalized(raw, {0, 0, 1});
        const Vec3 vertexNormal = Add(Add(nrm[v[0]], nrm[v[1]]), nrm[v[2]]);
        if (Dot(n, vertexNormal) < 0.0)
            n = Scale(n, -1.0);
        const auto tri = static_cast<std::uint32_t>(triangles.size());
        triangles.push_back({pos[v[0]], pos[v[1]], pos[v[2]]});
        faceNormal.push_back(n);
        for (int e = 0; e < 3; ++e) {
            const std::uint32_t ga = g[e];
            const std::uint32_t gb = g[(e + 1) % 3];
            const std::uint32_t go = g[(e + 2) % 3];
            edges.push_back({std::min(ga, gb), std::max(ga, gb), tri, go});
        }
    }
    std::sort(edges.begin(), edges.end(), [](const EdgeRecord& l, const EdgeRecord& r) {
        return std::tie(l.lo, l.hi, l.tri) < std::tie(r.lo, r.hi, r.tri);
    });

    std::vector<double> convex(groups, 0.0);
    std::vector<double> concave(groups, 0.0);
    std::vector<Vec3> neighbourSum(groups, Vec3{0, 0, 0});
    std::vector<double> neighbourCount(groups, 0.0);
    std::vector<double> edgeLengthSum(groups, 0.0);
    for (std::size_t i = 0; i < edges.size();) {
        std::size_t j = i;
        while (j < edges.size() && edges[j].lo == edges[i].lo && edges[j].hi == edges[i].hi)
            ++j;
        const Vec3 pLo = pos[groupFirst[edges[i].lo]];
        const Vec3 pHi = pos[groupFirst[edges[i].hi]];
        // One-ring statistics use every distinct edge once.
        neighbourSum[edges[i].lo] = Add(neighbourSum[edges[i].lo], pHi);
        neighbourSum[edges[i].hi] = Add(neighbourSum[edges[i].hi], pLo);
        neighbourCount[edges[i].lo] += 1.0;
        neighbourCount[edges[i].hi] += 1.0;
        const double edgeLength = Length(Sub(pHi, pLo));
        edgeLengthSum[edges[i].lo] += edgeLength;
        edgeLengthSum[edges[i].hi] += edgeLength;
        if (j - i == 2 && edges[i].tri != edges[i + 1].tri) {
            const EdgeRecord& ra = edges[i];
            const EdgeRecord& rb = edges[i + 1];
            const Vec3 edgeDir = Normalized(Sub(pHi, pLo), {1, 0, 0});
            const Vec3 oppA = pos[groupFirst[ra.opposite]];
            const Vec3 oppB = pos[groupFirst[rb.opposite]];
            const auto perpendicular = [&](const Vec3& opp) {
                const Vec3 d = Sub(opp, pLo);
                return Sub(d, Scale(edgeDir, Dot(d, edgeDir)));
            };
            const Vec3 pa = perpendicular(oppA);
            const Vec3 pb = perpendicular(oppB);
            if (Length(pa) > 1e-18 && Length(pb) > 1e-18) {
                const Vec3 ua = Normalized(pa, {0, 0, 0});
                const Vec3 ub = Normalized(pb, {0, 0, 0});
                // 0 when the faces are coplanar, 1 at a right angle, saturating.
                const double turn = std::clamp(1.0 + Dot(ua, ub), 0.0, 1.0);
                const bool isConvex = Dot(faceNormal[ra.tri], Sub(oppB, pLo)) < 0.0;
                for (const std::uint32_t g : {ra.lo, ra.hi}) {
                    double& slot = isConvex ? convex[g] : concave[g];
                    slot = std::max(slot, turn);
                }
            }
        }
        i = j;
    }

    const Bvh bvh(triangles);
    const double rayLength = 0.2 * diagonal;
    const double bias = 0.002 * diagonal;

    std::vector<WearTexel> groupTexel(groups);
    for (std::size_t g = 0; g < groups; ++g) {
        const Vec3 p = pos[groupFirst[g]];
        const Vec3 n = Normalized(gNormal[g], {0, 0, 1});

        std::uint8_t cavity = 255;
        if (rayLength > 0.0 && !triangles.empty()) {
            // Tangent frame from the smallest axis of n.
            int smallest = 0;
            for (int k = 1; k < 3; ++k)
                if (std::abs(n[k]) < std::abs(n[smallest]))
                    smallest = k;
            Vec3 axis{0, 0, 0};
            axis[smallest] = 1.0;
            const Vec3 t = Normalized(Cross(n, axis), {1, 0, 0});
            const Vec3 b = Cross(n, t);
            const Vec3 origin = Add(p, Scale(n, bias));
            int hits = 0;
            for (const Vec3& r : kRays) {
                const Vec3 dir = Add(Add(Scale(t, r[0]), Scale(b, r[1])), Scale(n, r[2]));
                if (bvh.AnyHit(origin, dir, rayLength))
                    ++hits;
            }
            cavity = Quantize(1.0 - static_cast<double>(hits) / 16.0);
        }

        std::uint8_t relief = 128;
        if (neighbourCount[g] > 0.0 && edgeLengthSum[g] > 0.0) {
            const Vec3 mean = Scale(neighbourSum[g], 1.0 / neighbourCount[g]);
            const double meanLength = edgeLengthSum[g] / neighbourCount[g];
            const double height = Dot(n, Sub(p, mean)) / meanLength;
            const double clamped = std::clamp(height, -1.0, 1.0);
            relief = static_cast<std::uint8_t>(std::floor(128.0 + 127.0 * clamped + 0.5));
        }
        groupTexel[g] = {Quantize(convex[g]), Quantize(concave[g]), cavity, relief};
    }

    std::vector<WearTexel> out(count);
    for (std::size_t i = 0; i < count; ++i)
        out[i] = groupTexel[group[i]];
    return out;
}

} // namespace luminumbra::authoring
