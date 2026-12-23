#pragma once

// Independent generators for semantic body rig fixtures.
//
// Each generator builds a glTF node tree, a skin in shuffled order, an authored companion
// document and the expected tables (expanded tree, role frames, reach, view origin, protected
// roles, capability row) from the same compact description, using only plain arithmetic. It
// includes no importer, compiler or engine header, so a test that compares the engine output
// with these tables does not compare the engine with itself.
//
// Model space is +X to the left, +Y up, +Z forward. Every node hangs below an armature helper
// that is rotated by +90 degrees about Y, so the bind is not the identity: node-local offsets are
// the model-space offsets pushed through the inverse of that rotation.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace Luminumbra::TestRigs {

struct V3 {
    double x = 0, y = 0, z = 0;
};

// Armature rotation (+90 degrees about Y): (x, y, z) -> (z, y, -x), and its inverse.
inline V3 Rapply(V3 v) {
    return {v.z, v.y, -v.x};
}
inline V3 Rinv(V3 v) {
    return {-v.z, v.y, v.x};
}
inline double Distance(V3 a, V3 b) {
    return std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) +
                     (a.z - b.z) * (a.z - b.z));
}
inline int Micro(double v) {
    return static_cast<int>(std::llround(v * 1'000'000.0));
}

struct Options {
    bool swapSides = false;     // author left as right and right as left
    bool omitEye = false;       // drop the eye role although the view capability stays declared
    bool scaleSocket = false;   // author a non-unit scale on the first socket
    bool omitSecondArm = false; // biped without the right arm chain and its socket
    bool extraHelper = false;   // a non-joint helper shared by two limbs
};

struct ExpectedRole {
    std::string id;
    int parent = -1;
    std::array<int, 3> position{};
    std::array<int, 4> rotation{0, 0, 0, 1'000'000};
};

struct Generated {
    std::string plan;
    // glTF pieces (node JSON, skin joint list in shuffled order, scene list, inverse binds).
    std::string nodes;
    std::string skinJoints;
    std::string sceneNodes;
    std::vector<float> inverseBind;
    // The authored companion document.
    std::string authored;
    // Expected expanded tree in importer order: names, parents and full source paths.
    std::vector<std::string> expandedNames;
    std::vector<int> expandedParents;
    std::vector<std::string> expandedPaths;
    // Expected derived tables.
    std::vector<ExpectedRole> roles;
    std::vector<std::string> chainIds;
    std::vector<int> chainReach;
    std::vector<std::string> socketIds;
    std::vector<int> socketReach;
    std::array<int, 3> viewOrigin{};
    std::vector<int> eyeRoles;
    std::vector<int> protectedRoles;
    std::vector<std::string> capabilities; // names, in canonical order
    size_t jointCount = 0;                 // skin joints
    size_t helperCount = 0;                // non-joint ancestors
    std::string firstBoundPath;            // path of the root role
    std::string leftHandPath;              // path of a sided limb joint used by mutations
};

namespace detail {

struct Node {
    std::string name;
    std::string parent;
    V3 world;
    bool joint = true;
};

struct Role {
    std::string id;
    std::string node;   // empty for a virtual role
    std::string parent; // role id; empty for the root
    V3 local;           // virtual roles only, in the parent role frame
    std::string side = "none";
    int ordinal = 0;
};

struct Chain {
    std::string id, kind;
    std::vector<std::string> roles;
    bool support = false;
    V3 pole{0, 0, 1};
    double extent = 0;
};

struct Socket {
    std::string id, kind, role;
    V3 local;
    std::vector<std::string> occupants;
    std::string chain;
};

struct Shape {
    std::string kind, role;
    V3 dims;
    int region = 0;
    bool sensor = false;
};

struct Spec {
    std::string plan;
    std::vector<Node> nodes; // armature and helpers first; parents before children
    std::vector<Role> roles;
    std::vector<Chain> chains;
    std::vector<Socket> sockets;
    std::vector<std::string> capabilities;
    std::vector<Shape> stanceA, stanceB, hurt;
    std::vector<std::array<std::string, 2>> filter;
    std::vector<std::vector<std::string>> gaitChains; // one group; chain ids with stance phases
};

inline std::string Num(double v) {
    std::ostringstream out;
    out << std::setprecision(9) << v;
    return out.str();
}

inline std::string Vec(V3 v) {
    return "[" + Num(v.x) + "," + Num(v.y) + "," + Num(v.z) + "]";
}

inline int NodeIndex(const Spec& s, const std::string& name) {
    for (size_t i = 0; i < s.nodes.size(); ++i)
        if (s.nodes[i].name == name)
            return static_cast<int>(i);
    return -1;
}

inline int RoleIndex(const Spec& s, const std::string& id) {
    for (size_t i = 0; i < s.roles.size(); ++i)
        if (s.roles[i].id == id)
            return static_cast<int>(i);
    return -1;
}

inline std::string PathOf(const Spec& s, const std::string& node) {
    std::vector<std::string> names;
    for (std::string at = node; !at.empty(); at = s.nodes[NodeIndex(s, at)].parent)
        names.push_back(at);
    std::string path;
    for (auto it = names.rbegin(); it != names.rend(); ++it)
        path += (path.empty() ? "" : "/") + *it;
    return path;
}

inline std::string Flip(const std::string& side, bool swap) {
    if (!swap || side == "none")
        return side;
    return side == "left" ? "right" : "left";
}

inline std::string StringArray(const std::vector<std::string>& values) {
    std::string out = "[";
    for (size_t i = 0; i < values.size(); ++i)
        out += (i ? "," : "") + std::string("\"") + values[i] + "\"";
    return out + "]";
}

inline std::string ShapeJson(const Shape& s, bool hurt) {
    std::string out =
        "{\"dims\":" + Vec(s.dims) + ",\"kind\":\"" + s.kind + "\",\"role\":\"" + s.role + "\"";
    if (hurt)
        out += ",\"region\":" + std::to_string(s.region);
    if (s.sensor)
        out += ",\"sensor\":true";
    return out + "}";
}

inline Generated Build(const Spec& s, const Options& options) {
    Generated g;
    g.plan = s.plan;
    g.capabilities = s.capabilities;

    // World position of every role.
    std::vector<V3> roleWorld(s.roles.size());
    for (size_t i = 0; i < s.roles.size(); ++i) {
        const auto& r = s.roles[i];
        if (!r.node.empty()) {
            roleWorld[i] = s.nodes[NodeIndex(s, r.node)].world;
        } else {
            const V3 base = roleWorld[RoleIndex(s, r.parent)];
            const V3 off = Rapply(r.local);
            roleWorld[i] = {base.x + off.x, base.y + off.y, base.z + off.z};
        }
    }

    // glTF: nodes in definition order, the mesh node last. Node-local translation is the
    // model-space offset from the parent pushed through the inverse armature rotation.
    std::vector<std::vector<int>> children(s.nodes.size());
    for (size_t i = 0; i < s.nodes.size(); ++i)
        if (!s.nodes[i].parent.empty())
            children[NodeIndex(s, s.nodes[i].parent)].push_back(static_cast<int>(i));
    std::ostringstream nodes;
    nodes << "[";
    for (size_t i = 0; i < s.nodes.size(); ++i) {
        const auto& n = s.nodes[i];
        nodes << (i ? "," : "") << "{\"name\":\"" << n.name << "\"";
        if (i == 0) {
            nodes << ",\"rotation\":[0,0.70710678,0,0.70710678]";
        } else {
            const V3 parent = s.nodes[NodeIndex(s, n.parent)].world;
            nodes << ",\"translation\":"
                  << Vec(Rinv({n.world.x - parent.x, n.world.y - parent.y, n.world.z - parent.z}));
        }
        if (!children[i].empty()) {
            nodes << ",\"children\":[";
            for (size_t c = 0; c < children[i].size(); ++c)
                nodes << (c ? "," : "") << children[i][c];
            nodes << "]";
        }
        nodes << "}";
    }
    nodes << ",{\"name\":\"body\",\"mesh\":0,\"skin\":0}]";
    g.nodes = nodes.str();
    g.sceneNodes = "[0," + std::to_string(s.nodes.size()) + "]";

    // Skin in a fixed shuffled order: definition order reversed, then rotated by three.
    std::vector<int> joints;
    for (size_t i = 0; i < s.nodes.size(); ++i)
        if (s.nodes[i].joint)
            joints.push_back(static_cast<int>(i));
    std::vector<int> skin(joints.rbegin(), joints.rend());
    std::rotate(skin.begin(), skin.begin() + 3 % skin.size(), skin.end());
    g.jointCount = skin.size();
    g.helperCount = s.nodes.size() - joints.size();
    g.skinJoints = "[";
    for (size_t i = 0; i < skin.size(); ++i)
        g.skinJoints += (i ? "," : "") + std::to_string(skin[i]);
    g.skinJoints += "]";
    for (const int node : skin) {
        const V3 w = s.nodes[node].world;
        const float m[16] = {0,
                             0,
                             1,
                             0,
                             0,
                             1,
                             0,
                             0,
                             -1,
                             0,
                             0,
                             0,
                             static_cast<float>(w.z),
                             static_cast<float>(-w.y),
                             static_cast<float>(-w.x),
                             1};
        g.inverseBind.insert(g.inverseBind.end(), m, m + 16);
    }

    // Expected expanded tree: for each skin joint in order, its not yet listed ancestors from the
    // root down, then the joint itself.
    std::vector<int> order;
    std::vector<int> indexOf(s.nodes.size(), -1);
    for (const int node : skin) {
        std::vector<int> chain;
        for (int at = node; at >= 0 && indexOf[at] < 0;
             at = s.nodes[at].parent.empty() ? -1 : NodeIndex(s, s.nodes[at].parent))
            chain.push_back(at);
        for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
            indexOf[*it] = static_cast<int>(order.size());
            order.push_back(*it);
        }
    }
    for (const int node : order) {
        g.expandedNames.push_back(s.nodes[node].name);
        g.expandedParents.push_back(
            s.nodes[node].parent.empty() ? -1 : indexOf[NodeIndex(s, s.nodes[node].parent)]);
        g.expandedPaths.push_back(PathOf(s, s.nodes[node].name));
    }

    // Expected role frames and derived tables.
    for (size_t i = 0; i < s.roles.size(); ++i) {
        const auto& r = s.roles[i];
        ExpectedRole e;
        e.id = r.id;
        e.parent = i == 0 ? -1 : RoleIndex(s, r.parent);
        if (i == 0) {
            e.position = {Micro(roleWorld[i].x), Micro(roleWorld[i].y), Micro(roleWorld[i].z)};
            e.rotation = {0, 707107, 0, 707107};
        } else if (r.node.empty()) {
            e.position = {Micro(r.local.x), Micro(r.local.y), Micro(r.local.z)};
        } else {
            const V3 p = roleWorld[e.parent];
            const V3 d = Rinv({roleWorld[i].x - p.x, roleWorld[i].y - p.y, roleWorld[i].z - p.z});
            e.position = {Micro(d.x), Micro(d.y), Micro(d.z)};
        }
        g.roles.push_back(e);
    }
    for (const auto& c : s.chains) {
        double reach = c.extent;
        for (size_t k = 1; k < c.roles.size(); ++k)
            reach += Distance(roleWorld[RoleIndex(s, c.roles[k])],
                              roleWorld[RoleIndex(s, c.roles[k - 1])]);
        g.chainIds.push_back(c.id);
        g.chainReach.push_back(Micro(reach - c.extent) + Micro(c.extent));
    }
    for (const auto& k : s.sockets) {
        const V3 at = roleWorld[RoleIndex(s, k.role)];
        const V3 off = Rapply(k.local);
        const V3 world{at.x + off.x, at.y + off.y, at.z + off.z};
        double reach = 0;
        for (const auto& c : s.chains)
            if (c.id == k.chain)
                reach = Distance(world, roleWorld[RoleIndex(s, c.roles.front())]);
        g.socketIds.push_back(k.id);
        g.socketReach.push_back(k.chain.empty() ? 0 : Micro(reach));
    }
    {
        const int eye = RoleIndex(s, "eye");
        const int l = RoleIndex(s, "eye.l"), r = RoleIndex(s, "eye.r");
        if (eye >= 0) {
            g.eyeRoles = {eye};
            g.viewOrigin = {
                Micro(roleWorld[eye].x), Micro(roleWorld[eye].y), Micro(roleWorld[eye].z)};
        } else if (l >= 0 && r >= 0) {
            g.eyeRoles = {l, r};
            g.viewOrigin = {Micro((roleWorld[l].x + roleWorld[r].x) / 2),
                            Micro((roleWorld[l].y + roleWorld[r].y) / 2),
                            Micro((roleWorld[l].z + roleWorld[r].z) / 2)};
        }
    }
    {
        std::vector<bool> keep(s.roles.size(), false);
        const auto climb = [&](int role) {
            for (; role >= 0; role = role == 0 ? -1 : RoleIndex(s, s.roles[role].parent))
                keep[role] = true;
        };
        keep[0] = true;
        for (const auto& c : s.chains)
            for (const auto& r : c.roles)
                climb(RoleIndex(s, r));
        for (const int e : g.eyeRoles)
            climb(e);
        for (const auto& k : s.sockets)
            climb(RoleIndex(s, k.role));
        for (size_t i = 0; i < keep.size(); ++i)
            if (keep[i])
                g.protectedRoles.push_back(static_cast<int>(i));
    }
    g.firstBoundPath = PathOf(s, s.roles[0].node);
    for (const auto& r : s.roles)
        if (!r.node.empty() && r.side == "left") {
            g.leftHandPath = PathOf(s, r.node);
            break;
        }

    // Authored document.
    const int bound = static_cast<int>(std::count_if(
        s.roles.begin(), s.roles.end(), [](const Role& r) { return !r.node.empty(); }));
    std::ostringstream a;
    a << "{\"schema\":\"luminumbra.body_rig.v1\",\"plan\":\"" << s.plan
      << "\",\"capabilities\":" << StringArray(s.capabilities) << ",\"roles\":[";
    for (size_t i = 0; i < s.roles.size(); ++i) {
        const auto& r = s.roles[i];
        const int mass = i == 0 ? 1'000'000 - 50'000 * (bound - 1) : (r.node.empty() ? 0 : 50'000);
        a << (i ? "," : "") << "{\"id\":\"" << r.id << "\"";
        if (!r.node.empty())
            a << ",\"path\":\"" << PathOf(s, r.node) << "\"";
        else
            a << ",\"virtual\":true,\"local\":{\"q\":[0,0,0,1],\"t\":" << Vec(r.local) << "}";
        if (i)
            a << ",\"parent\":\"" << r.parent << "\"";
        a << ",\"side\":\"" << Flip(r.side, options.swapSides) << "\",\"ordinal\":" << r.ordinal
          << ",\"mass_ppm\":" << mass
          << ",\"swing_deg\":45,\"twist_deg\":30,\"importance\":" << (i < 5 ? 3 : 1) << "}";
    }
    a << "],\"chains\":[";
    for (size_t i = 0; i < s.chains.size(); ++i) {
        const auto& c = s.chains[i];
        a << (i ? "," : "") << "{\"id\":\"" << c.id << "\",\"kind\":\"" << c.kind
          << "\",\"roles\":" << StringArray(c.roles);
        if (c.kind == "limb")
            a << ",\"pole\":" << Vec(c.pole) << ",\"plane\":{\"normal\":[0,1,0],\"offset\":0}";
        a << ",\"extent\":" << Num(c.extent);
        if (c.support)
            a << ",\"support\":true";
        a << "}";
    }
    a << "],\"sockets\":[";
    for (size_t i = 0; i < s.sockets.size(); ++i) {
        const auto& k = s.sockets[i];
        a << (i ? "," : "") << "{\"id\":\"" << k.id << "\",\"kind\":\"" << k.kind
          << "\",\"role\":\"" << k.role << "\",\"local\":{\"q\":[0,0,0,1],\"t\":" << Vec(k.local);
        if (options.scaleSocket && i == 0)
            a << ",\"scale\":[1.2,1,1]";
        a << "},\"occupants\":" << StringArray(k.occupants);
        if (!k.chain.empty())
            a << ",\"chain\":\"" << k.chain << "\"";
        a << "}";
    }
    a << "],\"stances\":[{\"id\":\"stand\",\"shapes\":[";
    for (size_t i = 0; i < s.stanceA.size(); ++i)
        a << (i ? "," : "") << ShapeJson(s.stanceA[i], false);
    a << "]},{\"id\":\"low\",\"shapes\":[";
    for (size_t i = 0; i < s.stanceB.size(); ++i)
        a << (i ? "," : "") << ShapeJson(s.stanceB[i], false);
    a << "]}],\"hurt\":[";
    for (size_t i = 0; i < s.hurt.size(); ++i)
        a << (i ? "," : "") << ShapeJson(s.hurt[i], true);
    a << "],\"filter\":[";
    for (size_t i = 0; i < s.filter.size(); ++i)
        a << (i ? "," : "") << "[\"" << s.filter[i][0] << "\",\"" << s.filter[i][1] << "\"]";
    a << "]";
    if (!s.gaitChains.empty() && !s.gaitChains[0].empty()) {
        a << ",\"gait\":[{\"id\":\"walk\",\"stride\":1.4,\"supports\":[";
        for (size_t i = 0; i < s.gaitChains[0].size(); ++i)
            a << (i ? "," : "") << "{\"chain\":\"" << s.gaitChains[0][i]
              << "\",\"phase_ppm\":" << (i % 2) * 500'000 << ",\"stance_ppm\":600000}";
        a << "]}]";
    }
    a << ",\"action_paths\":[1,2],\"envelope\":{\"height\":1.8,\"radius\":0.3,\"step\":0.35},"
         "\"visual\":{\"masks\":[{\"id\":\"upper\",\"roles\":[\""
      << s.roles[0].id << "\"]}],\"lods\":[{\"level\":1,\"retain\":[";
    for (size_t i = 0; i < g.protectedRoles.size(); ++i)
        a << (i ? "," : "") << "\"" << s.roles[g.protectedRoles[i]].id << "\"";
    a << "]}]}}";
    g.authored = a.str();
    return g;
}

inline Spec LegsAndTorso(const Options& o, double hipHeight) {
    Spec s;
    s.nodes = {{"armature", "", {0, 0, 0}, false},
               {"pelvis_helper", "armature", {0, 0, 0}, false},
               {"hips", "pelvis_helper", {0, hipHeight, 0}},
               {"spine", "hips", {0, hipHeight + 0.2, 0}},
               {"chest", "spine", {0, hipHeight + 0.4, 0}},
               {"neck", "chest", {0, hipHeight + 0.6, 0}},
               {"head", "neck", {0, hipHeight + 0.7, 0}}};
    s.roles = {{"hips", "hips", "", {}},
               {"spine", "spine", "hips", {}},
               {"chest", "chest", "spine", {}},
               {"neck", "neck", "chest", {}},
               {"head", "head", "neck", {}}};
    s.filter = {{"hips", "spine"}, {"spine", "chest"}, {"chest", "neck"}, {"neck", "head"}};
    (void)o;
    return s;
}

inline void AddLimb(Spec& s,
                    const std::string& chainId,
                    const std::string& stem,
                    const std::string& side,
                    double sign,
                    const std::string& attach,
                    const std::string& nodeParent,
                    const std::array<V3, 3>& joints,
                    const std::array<std::string, 3>& names,
                    const std::string& kind,
                    bool support,
                    double extent) {
    std::string parentNode = nodeParent.empty() ? attach : nodeParent, parentRole = attach;
    std::vector<std::string> ids;
    for (size_t i = 0; i < 3; ++i) {
        const std::string id = names[i] + "_" + stem;
        s.nodes.push_back({id, parentNode, {sign * joints[i].x, joints[i].y, joints[i].z}});
        s.roles.push_back({id, id, parentRole, {}, side, 0});
        ids.push_back(id);
        parentNode = parentRole = id;
    }
    s.chains.push_back({chainId, kind, ids, support, {0, 0, 1}, extent});
}

} // namespace detail

// Biped: head with a virtual eye, two arms with grip sockets, two supporting legs.
inline Generated GenerateBiped(const Options& o = {}) {
    auto s = detail::LegsAndTorso(o, 0.95);
    s.plan = "biped";
    std::string armParent;
    if (o.extraHelper) {
        s.nodes.push_back({"shoulder_helper", "chest", {0, 1.4, 0}, false});
        armParent = "shoulder_helper";
    }
    const std::array<V3, 3> arm{{{0.2, 1.4, 0}, {0.2, 1.1, 0}, {0.2, 0.85, 0}}};
    const std::array<V3, 3> leg{{{0.1, 0.9, 0}, {0.1, 0.5, 0}, {0.1, 0.1, 0}}};
    const std::array<std::string, 3> armNames{"upper_arm", "forearm", "hand"};
    const std::array<std::string, 3> legNames{"thigh", "shin", "foot"};
    detail::AddLimb(
        s, "arm_l", "l", "left", 1, "chest", armParent, arm, armNames, "limb", false, 0.08);
    if (!o.omitSecondArm)
        detail::AddLimb(
            s, "arm_r", "r", "right", -1, "chest", armParent, arm, armNames, "limb", false, 0.08);
    detail::AddLimb(s, "leg_l", "l", "left", 1, "hips", "", leg, legNames, "limb", true, 0.1);
    detail::AddLimb(s, "leg_r", "r", "right", -1, "hips", "", leg, legNames, "limb", true, 0.1);
    if (!o.omitEye)
        s.roles.push_back({"eye", "", "head", {-0.08, 0.07, 0}});
    s.sockets.push_back({"grip_l", "grip", "hand_l", {0, 0, 0.05}, {"item", "hand"}, "arm_l"});
    if (!o.omitSecondArm)
        s.sockets.push_back({"grip_r", "grip", "hand_r", {0, 0, 0.05}, {"item", "hand"}, "arm_r"});
    s.capabilities = {"view", "item_use", "gait.biped"};
    s.stanceA = {{"capsule", "hips", {0.3, 0.5, 0}}};
    s.stanceB = {{"capsule", "hips", {0.3, 0.3, 0}}};
    s.hurt = {{"sphere", "head", {0.15, 0, 0}, 1},
              {"capsule", "chest", {0.2, 0.2, 0}, 2},
              {"box", "hips", {0.2, 0.15, 0.1}, 3}};
    s.gaitChains = {{"leg_l", "leg_r"}};
    return detail::Build(s, o);
}

// Quadruped: four supporting legs, a virtual eye pair.
inline Generated GenerateQuadruped(const Options& o = {}) {
    detail::Spec s;
    s.plan = "quadruped";
    s.nodes = {{"armature", "", {0, 0, 0}, false},
               {"pelvis_helper", "armature", {0, 0, 0}, false},
               {"hips", "pelvis_helper", {0, 0.8, -0.4}},
               {"spine", "hips", {0, 0.85, 0}},
               {"chest", "spine", {0, 0.9, 0.4}},
               {"neck", "chest", {0, 1.0, 0.6}},
               {"head", "neck", {0, 1.1, 0.75}}};
    s.roles = {{"hips", "hips", "", {}},
               {"spine", "spine", "hips", {}},
               {"chest", "chest", "spine", {}},
               {"neck", "neck", "chest", {}},
               {"head", "head", "neck", {}}};
    const std::array<std::string, 3> names{"upper", "lower", "paw"};
    const std::array<V3, 3> front{{{0.15, 0.7, 0.4}, {0.15, 0.4, 0.42}, {0.15, 0.05, 0.45}}};
    const std::array<V3, 3> rear{{{0.15, 0.7, -0.4}, {0.15, 0.4, -0.45}, {0.15, 0.05, -0.4}}};
    detail::AddLimb(s, "leg_fl", "fl", "left", 1, "chest", "", front, names, "limb", true, 0.06);
    detail::AddLimb(s, "leg_fr", "fr", "right", -1, "chest", "", front, names, "limb", true, 0.06);
    detail::AddLimb(s, "leg_rl", "rl", "left", 1, "hips", "", rear, names, "limb", true, 0.06);
    detail::AddLimb(s, "leg_rr", "rr", "right", -1, "hips", "", rear, names, "limb", true, 0.06);
    if (!o.omitEye) {
        s.roles.push_back({"eye.l", "", "head", {-0.09, 0.05, 0.02}, "left", 0});
        s.roles.push_back({"eye.r", "", "head", {-0.09, 0.05, -0.02}, "right", 0});
    }
    s.capabilities = {"view", "gait.quadruped"};
    s.sockets.push_back({"seat", "seat", "spine", {0, 0.1, 0}, {"rider"}, ""});
    s.stanceA = {{"capsule", "spine", {0.3, 0.6, 0}}};
    s.stanceB = {{"capsule", "spine", {0.3, 0.4, 0}}};
    s.hurt = {{"sphere", "head", {0.2, 0, 0}, 1}, {"capsule", "chest", {0.3, 0.3, 0}, 2}};
    s.filter = {{"hips", "spine"}, {"spine", "chest"}};
    s.gaitChains = {{"leg_fl", "leg_rr", "leg_fr", "leg_rl"}};
    return detail::Build(s, o);
}

// Fish: a spine chain that can carry a body wave, paired fins, an eye on each side.
inline Generated GenerateFish(const Options& o = {}) {
    detail::Spec s;
    s.plan = "fish";
    s.nodes = {{"armature", "", {0, 0, 0}, false},
               {"pelvis_helper", "armature", {0, 0, 0}, false},
               {"trunk", "pelvis_helper", {0, 0.3, 0}},
               {"mid", "trunk", {0, 0.3, -0.3}},
               {"rear", "mid", {0, 0.3, -0.6}},
               {"tail", "rear", {0, 0.3, -0.85}},
               {"head", "trunk", {0, 0.3, 0.3}},
               {"fin_l", "trunk", {0.1, 0.25, 0.05}},
               {"fin_r", "trunk", {-0.1, 0.25, 0.05}},
               {"eye_l", "head", {0.06, 0.34, 0.4}},
               {"eye_r", "head", {-0.06, 0.34, 0.4}}};
    s.roles = {{"trunk", "trunk", "", {}},
               {"mid", "mid", "trunk", {}},
               {"rear", "rear", "mid", {}},
               {"tail", "tail", "rear", {}},
               {"head", "head", "trunk", {}},
               {"fin_l", "fin_l", "trunk", {}, "left", 0},
               {"fin_r", "fin_r", "trunk", {}, "right", 0}};
    if (!o.omitEye) {
        s.roles.push_back({"eye.l", "eye_l", "head", {}, "left", 0});
        s.roles.push_back({"eye.r", "eye_r", "head", {}, "right", 0});
    }
    s.chains = {{"spine", "spine", {"trunk", "mid", "rear"}, false, {0, 0, 1}, 0},
                {"tail", "tail", {"tail"}, false, {0, 0, 1}, 0.1},
                {"fin_l", "fin", {"fin_l"}, false, {0, 0, 1}, 0.15},
                {"fin_r", "fin", {"fin_r"}, false, {0, 0, 1}, 0.15}};
    s.capabilities = {"view", "swim"};
    s.stanceA = {{"capsule", "trunk", {0.2, 0.4, 0}}};
    s.stanceB = {{"sphere", "trunk", {0.2, 0, 0}}};
    s.hurt = {{"sphere", "head", {0.15, 0, 0}, 1}, {"capsule", "mid", {0.2, 0.2, 0}, 2}};
    s.filter = {{"trunk", "mid"}, {"mid", "rear"}};
    return detail::Build(s, o);
}

// Bird: two supporting legs, a pair of wings that can lift, a virtual eye.
inline Generated GenerateBird(const Options& o = {}) {
    detail::Spec s;
    s.plan = "bird";
    s.nodes = {{"armature", "", {0, 0, 0}, false},
               {"pelvis_helper", "armature", {0, 0, 0}, false},
               {"hips", "pelvis_helper", {0, 0.4, 0}},
               {"chest", "hips", {0, 0.5, 0.1}},
               {"neck", "chest", {0, 0.6, 0.15}},
               {"head", "neck", {0, 0.7, 0.2}}};
    s.roles = {{"hips", "hips", "", {}},
               {"chest", "chest", "hips", {}},
               {"neck", "neck", "chest", {}},
               {"head", "head", "neck", {}}};
    s.nodes.push_back({"shoulder_l", "chest", {0.1, 0.55, 0.1}});
    s.nodes.push_back({"wing_l", "shoulder_l", {0.4, 0.55, 0.05}});
    s.nodes.push_back({"shoulder_r", "chest", {-0.1, 0.55, 0.1}});
    s.nodes.push_back({"wing_r", "shoulder_r", {-0.4, 0.55, 0.05}});
    s.roles.push_back({"shoulder_l", "shoulder_l", "chest", {}, "left", 0});
    s.roles.push_back({"wing_l", "wing_l", "shoulder_l", {}, "left", 0});
    s.roles.push_back({"shoulder_r", "shoulder_r", "chest", {}, "right", 0});
    s.roles.push_back({"wing_r", "wing_r", "shoulder_r", {}, "right", 0});
    const std::array<std::string, 3> legNames{"thigh", "shin", "foot"};
    const std::array<V3, 3> leg{{{0.06, 0.3, 0}, {0.06, 0.15, 0}, {0.06, 0.02, 0}}};
    detail::AddLimb(s, "leg_l", "l", "left", 1, "hips", "", leg, legNames, "limb", true, 0.04);
    detail::AddLimb(s, "leg_r", "r", "right", -1, "hips", "", leg, legNames, "limb", true, 0.04);
    s.chains.push_back({"wing_l", "wing", {"shoulder_l", "wing_l"}, false, {0, 0, 1}, 0.2});
    s.chains.push_back({"wing_r", "wing", {"shoulder_r", "wing_r"}, false, {0, 0, 1}, 0.2});
    if (!o.omitEye)
        s.roles.push_back({"eye", "", "head", {-0.05, 0.03, 0.04}});
    s.capabilities = {"view", "gait.biped", "lift"};
    s.stanceA = {{"capsule", "hips", {0.15, 0.15, 0}}};
    s.stanceB = {{"capsule", "hips", {0.15, 0.05, 0}}};
    s.hurt = {{"sphere", "head", {0.08, 0, 0}, 1}, {"capsule", "chest", {0.12, 0.1, 0}, 2}};
    s.filter = {{"hips", "chest"}};
    s.gaitChains = {{"leg_l", "leg_r"}};
    return detail::Build(s, o);
}

} // namespace Luminumbra::TestRigs
