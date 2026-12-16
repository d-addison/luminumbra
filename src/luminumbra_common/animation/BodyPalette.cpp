#include "BodyPalette.h"

#include "../body/RigGeometry.h"
#include "RigCompanion.h"
#include "SkinnedMeshFormat.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace luminumbra::body {
namespace {

using animation::Lms2Joint;
using animation::SkinnedMeshAsset;
using animation::SkinnedVertexData;
using Mat4 = std::array<double, 16>;

Mat4 LocalMatrix(const Lms2Joint& j) {
    const double x = j.localRotation[0], y = j.localRotation[1], z = j.localRotation[2],
                 w = j.localRotation[3];
    const double sx = j.localScale[0], sy = j.localScale[1], sz = j.localScale[2];
    Mat4 m{};
    m[0] = (1 - 2 * (y * y + z * z)) * sx;
    m[1] = (2 * (x * y + z * w)) * sx;
    m[2] = (2 * (x * z - y * w)) * sx;
    m[4] = (2 * (x * y - z * w)) * sy;
    m[5] = (1 - 2 * (x * x + z * z)) * sy;
    m[6] = (2 * (y * z + x * w)) * sy;
    m[8] = (2 * (x * z + y * w)) * sz;
    m[9] = (2 * (y * z - x * w)) * sz;
    m[10] = (1 - 2 * (x * x + y * y)) * sz;
    m[12] = j.localTranslation[0];
    m[13] = j.localTranslation[1];
    m[14] = j.localTranslation[2];
    m[15] = 1;
    return m;
}

Mat4 Multiply(const Mat4& a, const Mat4& b) {
    Mat4 r{};
    for (int c = 0; c < 4; ++c)
        for (int row = 0; row < 4; ++row) {
            double sum = 0;
            for (int k = 0; k < 4; ++k)
                sum += a[k * 4 + row] * b[c * 4 + k];
            r[c * 4 + row] = sum;
        }
    return r;
}

double Distance(const Mat4& a, const Mat4& b) {
    const double dx = a[12] - b[12], dy = a[13] - b[13], dz = a[14] - b[14];
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

bool Fail(PaletteError& error, std::string rule, std::string message) {
    error.rule = std::move(rule);
    error.message = std::move(message);
    return false;
}

// Bound joint of the nearest non-virtual role at or above `role`.
struct RoleJoints {
    std::vector<int64_t> joint; // per role, -1 when unbound
};

RoleJoints BoundRoleJoints(const RigGeometry& g, const RigVisualBinding& v) {
    RoleJoints rj{std::vector<int64_t>(g.roles.size(), -1)};
    for (const auto& b : v.bindings)
        if (b.role < rj.joint.size())
            rj.joint[b.role] = b.joint;
    return rj;
}

uint16_t AnchorRole(const RigGeometry& g, const RoleJoints& rj, uint16_t role) {
    int64_t at = role;
    while (at > 0 && rj.joint[static_cast<size_t>(at)] < 0)
        at = g.roles[static_cast<size_t>(at)].parent;
    return static_cast<uint16_t>(std::max<int64_t>(at, 0));
}

// Anchors in role space: (id, anchor role), in a fixed order.
std::vector<std::pair<std::string, uint16_t>> AnchorRoles(const RigGeometry& g,
                                                          const RoleJoints& rj) {
    std::vector<std::pair<std::string, uint16_t>> out;
    if (!g.roles.empty())
        out.emplace_back("role:" + g.roles[0].id, 0);
    for (const auto eye : g.eyeRoles)
        if (eye < g.roles.size())
            out.emplace_back("eye:" + g.roles[eye].id, AnchorRole(g, rj, eye));
    for (const auto& s : g.sockets)
        if (s.role < g.roles.size())
            out.emplace_back("socket:" + s.id, AnchorRole(g, rj, s.role));
    for (const auto& c : g.chains)
        if (c.support && c.effector < g.roles.size())
            out.emplace_back("contact:" + c.id, AnchorRole(g, rj, c.effector));
    return out;
}

} // namespace

std::array<double, 16> JointBindGlobal(const std::vector<Lms2Joint>& joints, uint32_t joint) {
    std::vector<uint32_t> chain;
    for (int64_t at = joint; at >= 0 && static_cast<size_t>(at) < joints.size();
         at = joints[static_cast<size_t>(at)].parentIndex) {
        chain.push_back(static_cast<uint32_t>(at));
        if (chain.size() > joints.size())
            break; // malformed parent loop; LMS2 readers refuse it before this point
    }
    Mat4 m{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    for (auto it = chain.rbegin(); it != chain.rend(); ++it)
        m = Multiply(m, LocalMatrix(joints[*it]));
    return m;
}

bool ReducePalette(const SkinnedMeshAsset& mesh,
                   const std::vector<bool>& retained,
                   const std::vector<PaletteAnchor>& anchors,
                   PaletteTier tier,
                   BodyPalette& out,
                   PaletteError& error) {
    const size_t n = mesh.joints.size();
    if (n == 0 || n > kPaletteBudget[0])
        return Fail(error, "palette.joints", "a palette needs 1 to 256 skeleton joints");
    if (retained.size() != n)
        return Fail(error, "palette.retain", "the retained set must flag every skeleton joint");
    if (static_cast<size_t>(tier) >= kPaletteBudget.size())
        return Fail(error, "palette.tier", "unknown palette tier");
    const auto first = std::find(retained.begin(), retained.end(), true);
    if (first == retained.end())
        return Fail(error, "palette.retain", "a palette must retain at least one joint");
    const auto lowest = static_cast<uint32_t>(first - retained.begin());

    BodyPalette result;
    result.tier = tier;
    result.anchors = anchors;
    result.jointRemap.resize(n);
    for (size_t i = 0; i < n; ++i) {
        int64_t at = static_cast<int64_t>(i);
        while (at >= 0 && !retained[static_cast<size_t>(at)])
            at = mesh.joints[static_cast<size_t>(at)].parentIndex;
        result.jointRemap[i] = at >= 0 ? static_cast<uint32_t>(at) : lowest;
    }
    for (size_t i = 0; i < n; ++i)
        if (retained[i])
            result.slots.push_back(static_cast<uint32_t>(i));
    result.retainedCount = static_cast<uint32_t>(result.slots.size());

    // A protected frame may never collapse: its exact bind transform is the attachment.
    for (const auto& a : anchors) {
        if (a.joint >= n)
            return Fail(error, "palette.protected", "anchor " + a.id + " names no joint");
        if (result.jointRemap[a.joint] != a.joint) {
            const double moved = Distance(JointBindGlobal(mesh.joints, a.joint),
                                          JointBindGlobal(mesh.joints, result.jointRemap[a.joint]));
            return Fail(error,
                        "palette.protected",
                        "anchor " + a.id + " would collapse to joint " +
                            std::to_string(result.jointRemap[a.joint]) + " and move " +
                            std::to_string(std::llround(moved * 1000.0)) + " mm");
        }
    }

    std::copy(std::begin(mesh.header.boundingSphere),
              std::end(mesh.header.boundingSphere),
              std::begin(result.boundingSphere));
    if (result.retainedCount > kPaletteBudget[static_cast<size_t>(tier)]) {
        result.proxy = true;
        result.slots.clear();
        out = std::move(result);
        return true;
    }

    result.jointSlot.resize(n);
    for (size_t i = 0; i < n; ++i) {
        const auto slot =
            std::lower_bound(result.slots.begin(), result.slots.end(), result.jointRemap[i]);
        result.jointSlot[i] = static_cast<uint8_t>(slot - result.slots.begin());
    }

    // Remap influences: merge per slot, order by weight then slot, renormalize to 255 with the
    // largest remainder (ties to the lower slot). Track the longest collapsed chain that skins
    // any vertex for the conservative bounds.
    std::vector<bool> collapsedUsed(n, false);
    result.vertices.reserve(mesh.vertices.size());
    for (size_t vi = 0; vi < mesh.vertices.size(); ++vi) {
        const auto& v = mesh.vertices[vi];
        std::vector<std::pair<uint32_t, uint32_t>> merged; // slot, weight
        uint32_t total = 0;
        for (int k = 0; k < 4; ++k) {
            if (v.weights[k] == 0)
                continue;
            if (v.joints[k] >= n)
                return Fail(error,
                            "palette.weights",
                            "vertex " + std::to_string(vi) + " names joint " +
                                std::to_string(v.joints[k]) + " outside the skeleton");
            if (result.jointRemap[v.joints[k]] != v.joints[k])
                collapsedUsed[v.joints[k]] = true;
            const uint32_t slot = result.jointSlot[v.joints[k]];
            total += v.weights[k];
            auto at = std::find_if(
                merged.begin(), merged.end(), [&](const auto& m) { return m.first == slot; });
            if (at == merged.end())
                merged.emplace_back(slot, v.weights[k]);
            else
                at->second += v.weights[k];
        }
        if (total == 0)
            return Fail(
                error, "palette.weights", "vertex " + std::to_string(vi) + " has no weight");
        std::sort(merged.begin(), merged.end(), [](const auto& a, const auto& b) {
            return a.second != b.second ? a.second > b.second : a.first < b.first;
        });
        std::vector<uint32_t> scaled(merged.size()), remainder(merged.size());
        uint32_t assigned = 0;
        for (size_t k = 0; k < merged.size(); ++k) {
            scaled[k] = merged[k].second * 255 / total;
            remainder[k] = merged[k].second * 255 % total;
            assigned += scaled[k];
        }
        std::vector<size_t> order(merged.size());
        for (size_t k = 0; k < order.size(); ++k)
            order[k] = k;
        std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
            return remainder[a] != remainder[b] ? remainder[a] > remainder[b]
                                                : merged[a].first < merged[b].first;
        });
        for (size_t k = 0; assigned < 255; k = (k + 1) % order.size(), ++assigned)
            ++scaled[order[k]];
        SkinnedVertexData r = v;
        for (int k = 0; k < 4; ++k) {
            const bool used = static_cast<size_t>(k) < merged.size();
            r.joints[k] = used ? static_cast<uint8_t>(merged[static_cast<size_t>(k)].first) : 0;
            r.weights[k] = used ? static_cast<uint8_t>(scaled[static_cast<size_t>(k)]) : 0;
        }
        result.vertices.push_back(r);
    }

    // A collapsed vertex rides its retained ancestor rigidly. Its distance from the fully
    // skinned position is bounded by twice the collapsed chain length, so grow the sphere by
    // that much; the source sphere is never shrunk.
    double grow = 0.0;
    for (size_t j = 0; j < n; ++j) {
        if (!collapsedUsed[j])
            continue;
        double length = 0.0;
        for (int64_t at = static_cast<int64_t>(j);
             at >= 0 && static_cast<uint32_t>(at) != result.jointRemap[j];
             at = mesh.joints[static_cast<size_t>(at)].parentIndex) {
            const auto parent = mesh.joints[static_cast<size_t>(at)].parentIndex;
            const auto to = parent >= 0 ? static_cast<uint32_t>(parent) : result.jointRemap[j];
            length += Distance(JointBindGlobal(mesh.joints, static_cast<uint32_t>(at)),
                               JointBindGlobal(mesh.joints, to));
            if (parent < 0)
                break;
        }
        grow = std::max(grow, 2.0 * length);
    }
    if (grow > 0.0)
        result.boundingSphere[3] =
            std::nextafter(static_cast<float>(static_cast<double>(result.boundingSphere[3]) + grow),
                           std::numeric_limits<float>::infinity());
    out = std::move(result);
    return true;
}

std::vector<PaletteAnchor> ProtectedPaletteAnchors(const RigCompanion& companion) {
    std::vector<PaletteAnchor> out;
    if (!companion.geometry || !companion.visual)
        return out;
    const RoleJoints rj = BoundRoleJoints(*companion.geometry, *companion.visual);
    for (const auto& [id, role] : AnchorRoles(*companion.geometry, rj))
        if (rj.joint[role] >= 0)
            out.push_back({id, static_cast<uint32_t>(rj.joint[role])});
    return out;
}

bool CompileBodyPalette(const SkinnedMeshAsset& mesh,
                        const RigCompanion& companion,
                        PaletteTier tier,
                        BodyPalette& out,
                        PaletteError& error) {
    if (!companion.geometry || !companion.visual)
        return Fail(error, "palette.companion", "the companion has no geometry or binding");
    RigError rigError;
    if (!VerifyRigProjection(companion, mesh, rigError))
        return Fail(error, "palette.companion", rigError.rule + ": " + rigError.message);
    const auto& g = *companion.geometry;
    const auto& v = *companion.visual;
    const RoleJoints rj = BoundRoleJoints(g, v);
    const auto anchors = ProtectedPaletteAnchors(companion);
    std::vector<bool> retained(mesh.joints.size(), tier == PaletteTier::Near);
    if (tier != PaletteTier::Near) {
        std::set<uint16_t> roles;
        if (v.lods.empty()) {
            roles.insert(g.protectedRoles.begin(), g.protectedRoles.end());
        } else {
            const auto& lod = tier == PaletteTier::Mid ? v.lods.front() : v.lods.back();
            roles.insert(lod.retainRoles.begin(), lod.retainRoles.end());
        }
        // Protect every anchor role and its role ancestors, whatever the level retained.
        for (const auto& [id, role] : AnchorRoles(g, rj))
            roles.insert(role);
        std::vector<uint16_t> pending(roles.begin(), roles.end());
        while (!pending.empty()) {
            const auto role = pending.back();
            pending.pop_back();
            const auto parent = g.roles[role].parent;
            if (parent >= 0 && roles.insert(static_cast<uint16_t>(parent)).second)
                pending.push_back(static_cast<uint16_t>(parent));
        }
        for (const auto role : roles)
            if (rj.joint[role] >= 0)
                retained[static_cast<size_t>(rj.joint[role])] = true;
    }
    return ReducePalette(mesh, retained, anchors, tier, out, error);
}

} // namespace luminumbra::body
