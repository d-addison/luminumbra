#include "RigCompanion.h"

#include "../authoring/PrefabDigest.h"
#include "../core/BoundedFile.h"
#include "../core/FilesystemPath.h"
#include "RigRootPaths.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <map>
#include <set>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace luminumbra::body {
namespace {

using Json = nlohmann::json;

constexpr size_t kMaxJsonBytes = 1u << 20;
constexpr size_t kMaxFileBytes = 256u << 20;
constexpr size_t kMaxRoles = kMaxRigFrames;
constexpr size_t kMaxMasks = 8;
constexpr size_t kMaxLods = 3;
constexpr double kQuatTolerance = 1e-4;     // authored quaternions
constexpr double kReadQuatTolerance = 1e-5; // quantized quaternions
constexpr double kSideTolerance = 0.01;     // metres a sided role may sit across the midline

struct Refusal {
    std::string rule;
    std::string message;
};

[[noreturn]] void Refuse(const char* rule, std::string message) {
    throw Refusal{rule, std::move(message)};
}

void Require(bool ok, const char* rule, const std::string& message) {
    if (!ok)
        Refuse(rule, message);
}

// ---------------------------------------------------------------------------
// Strict JSON
// ---------------------------------------------------------------------------

Json ParseStrict(std::string_view text, const char* rule) {
    Require(!text.empty() && text.size() <= kMaxJsonBytes, rule, "document size is out of range");
    std::vector<std::set<std::string>> keys;
    try {
        return Json::parse(
            text.begin(), text.end(), [&](int depth, Json::parse_event_t event, Json& value) {
                Require(depth <= 16, rule, "nesting exceeds the limit");
                if (event == Json::parse_event_t::object_start)
                    keys.emplace_back();
                if (event == Json::parse_event_t::key)
                    Require(keys.back().insert(value.get<std::string>()).second,
                            rule,
                            "duplicate key " + value.get<std::string>());
                if (event == Json::parse_event_t::object_end)
                    keys.pop_back();
                return true;
            });
    } catch (const Json::exception& e) {
        Refuse(rule, std::string("malformed JSON: ") + e.what());
    }
}

void Keys(const Json& object,
          std::initializer_list<std::string_view> allowed,
          std::initializer_list<std::string_view> required,
          const char* context) {
    Require(object.is_object(), "rig.field", std::string(context) + " must be an object");
    for (const auto& [key, value] : object.items()) {
        (void)value;
        Require(std::find(allowed.begin(), allowed.end(), std::string_view(key)) != allowed.end(),
                "rig.field",
                std::string(context) + " has an unknown field " + key);
    }
    for (const auto key : required)
        Require(object.contains(std::string(key)),
                "rig.field",
                std::string(context) + " is missing " + std::string(key));
}

const Json& Get(const Json& object, const char* key) {
    const auto it = object.find(key);
    Require(it != object.end(), "rig.field", std::string("missing ") + key);
    return *it;
}

double Num(const Json& value, const char* what) {
    Require(value.is_number() && std::isfinite(value.get<double>()),
            "rig.number",
            std::string(what) + " must be a finite number");
    return value.get<double>();
}

int64_t Int(const Json& value, const char* what, int64_t lo, int64_t hi) {
    Require(value.is_number_integer(), "rig.number", std::string(what) + " must be an integer");
    const int64_t v = value.get<int64_t>();
    Require(v >= lo && v <= hi, "rig.number", std::string(what) + " is out of range");
    return v;
}

const std::string& Str(const Json& value, const char* what) {
    Require(value.is_string(), "rig.field", std::string(what) + " must be a string");
    return value.get_ref<const std::string&>();
}

bool Bool(const Json& value, const char* what) {
    Require(value.is_boolean(), "rig.field", std::string(what) + " must be a boolean");
    return value.get<bool>();
}

const Json::array_t& Arr(const Json& value, const char* what, size_t maxSize) {
    Require(value.is_array(), "rig.field", std::string(what) + " must be an array");
    const auto& array = value.get_ref<const Json::array_t&>();
    Require(array.size() <= maxSize, "rig.limit", std::string(what) + " exceeds its count limit");
    return array;
}

bool IsToken(const std::string& id) {
    if (id.empty() || id.size() > kMaxRigIdLength || !(id[0] >= 'a' && id[0] <= 'z'))
        return false;
    return std::all_of(id.begin(), id.end(), [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.';
    });
}

const std::string& Token(const Json& value, const char* what) {
    const auto& id = Str(value, what);
    Require(IsToken(id), "rig.id", std::string(what) + " is not a valid identifier: " + id);
    return id;
}

// ---------------------------------------------------------------------------
// Enumerations
// ---------------------------------------------------------------------------

template<typename E>
struct Name {
    std::string_view text;
    E value;
};

constexpr std::array<Name<RigPlan>, 4> kPlans = {{{"biped", RigPlan::Biped},
                                                  {"quadruped", RigPlan::Quadruped},
                                                  {"fish", RigPlan::Fish},
                                                  {"bird", RigPlan::Bird}}};
constexpr std::array<Name<RigSide>, 3> kSides = {
    {{"none", RigSide::None}, {"left", RigSide::Left}, {"right", RigSide::Right}}};
constexpr std::array<Name<ChainKind>, 5> kChainKinds = {{{"limb", ChainKind::Limb},
                                                         {"wing", ChainKind::Wing},
                                                         {"fin", ChainKind::Fin},
                                                         {"tail", ChainKind::Tail},
                                                         {"spine", ChainKind::Spine}}};
constexpr std::array<Name<SocketKind>, 9> kSocketKinds = {
    {{"grip", SocketKind::Grip},
     {"support_hand", SocketKind::SupportHand},
     {"sight", SocketKind::Sight},
     {"item_origin", SocketKind::ItemOrigin},
     {"shield", SocketKind::Shield},
     {"carry", SocketKind::Carry},
     {"seat", SocketKind::Seat},
     {"stirrup", SocketKind::Stirrup},
     {"attachment", SocketKind::Attachment}}};
constexpr std::array<Name<ShapeKind>, 3> kShapeKinds = {
    {{"capsule", ShapeKind::Capsule}, {"sphere", ShapeKind::Sphere}, {"box", ShapeKind::Box}}};
constexpr std::array<Name<uint32_t>, 6> kCapabilities = {{{"view", kCapView},
                                                          {"item_use", kCapItemUse},
                                                          {"gait.biped", kCapBipedGait},
                                                          {"gait.quadruped", kCapQuadrupedGait},
                                                          {"lift", kCapLift},
                                                          {"swim", kCapSwim}}};
constexpr std::array<Name<uint32_t>, 4> kOccupants = {{{"item", kOccupantItem},
                                                       {"hand", kOccupantHand},
                                                       {"rider", kOccupantRider},
                                                       {"attachment", kOccupantAttachment}}};

template<typename E, size_t N>
E Parse(const std::array<Name<E>, N>& table, const Json& value, const char* what) {
    const auto& text = Str(value, what);
    for (const auto& entry : table)
        if (entry.text == text)
            return entry.value;
    Refuse("rig.enum", std::string("unknown ") + what + " " + text);
}

template<typename E, size_t N>
std::string_view Text(const std::array<Name<E>, N>& table, E value) {
    for (const auto& entry : table)
        if (entry.value == value)
            return entry.text;
    return "invalid";
}

uint32_t AllowedCapabilities(RigPlan plan) {
    switch (plan) {
        case RigPlan::Biped:
            return kCapView | kCapItemUse | kCapBipedGait;
        case RigPlan::Quadruped:
            return kCapView | kCapQuadrupedGait;
        case RigPlan::Fish:
            return kCapView | kCapSwim;
        case RigPlan::Bird:
            return kCapView | kCapLift | kCapBipedGait;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Rest-frame math (double precision; every input is integers or finite floats)
// ---------------------------------------------------------------------------

struct Vec {
    double x = 0, y = 0, z = 0;
};
struct Quat {
    double x = 0, y = 0, z = 0, w = 1;
};
struct Frame {
    Vec p;
    Quat q;
};

Vec Add(Vec a, Vec b) {
    return {a.x + b.x, a.y + b.y, a.z + b.z};
}
Vec Sub(Vec a, Vec b) {
    return {a.x - b.x, a.y - b.y, a.z - b.z};
}
double Dot(Vec a, Vec b) {
    return a.x * b.x + a.y * b.y + a.z * b.z;
}
Vec Cross(Vec a, Vec b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
double Length(Vec a) {
    return std::sqrt(Dot(a, a));
}

Quat Normalize(Quat q) {
    const double n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    return {q.x / n, q.y / n, q.z / n, q.w / n};
}

Quat Multiply(Quat a, Quat b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
            a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
            a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}

Vec Rotate(Quat q, Vec v) {
    const Vec u{q.x, q.y, q.z};
    const Vec t = Cross(u, v);
    const Vec t2{2 * t.x, 2 * t.y, 2 * t.z};
    const Vec c = Cross(u, t2);
    return {v.x + q.w * t2.x + c.x, v.y + q.w * t2.y + c.y, v.z + q.w * t2.z + c.z};
}

Frame Compose(const Frame& a, const Frame& b) {
    return {Add(a.p, Rotate(a.q, b.p)), Normalize(Multiply(a.q, b.q))};
}

Frame ToFrame(const QFrame& f) {
    const double u = kRigUnit;
    return {{f.position.x / u, f.position.y / u, f.position.z / u},
            Normalize({f.rotation.x / u, f.rotation.y / u, f.rotation.z / u, f.rotation.w / u})};
}

int32_t QuantizeLength(double metres, const char* what) {
    Require(std::isfinite(metres) && std::fabs(metres) <= 2000.0,
            "rig.range",
            std::string(what) + " is out of range");
    return static_cast<int32_t>(std::llround(metres * kRigUnit));
}

QVec3 QuantizeVec(Vec v, const char* what) {
    return {QuantizeLength(v.x, what), QuantizeLength(v.y, what), QuantizeLength(v.z, what)};
}

// Sign-normalized (w >= 0, or the first nonzero vector part positive when w == 0) unit quaternion.
QQuat QuantizeQuat(Quat q) {
    q = Normalize(q);
    const bool flip =
        q.w < 0 || (q.w == 0 && (q.x < 0 || (q.x == 0 && (q.y < 0 || (q.y == 0 && q.z < 0)))));
    if (flip)
        q = {-q.x, -q.y, -q.z, -q.w};
    const auto quantize = [](double v) {
        const auto rounded = std::llround(v * kRigUnit);
        return static_cast<int32_t>(rounded == 0 ? 0 : rounded);
    };
    return {quantize(q.x), quantize(q.y), quantize(q.z), quantize(q.w)};
}

QFrame QuantizeFrame(const Frame& f, const char* what) {
    return {QuantizeVec(f.p, what), QuantizeQuat(f.q)};
}

// Column-major 4x4 affine matrix.
struct Mat {
    std::array<double, 16> m{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
};

Mat FromTrs(const float t[3], const float q[4], const float s[3]) {
    const double x = q[0], y = q[1], z = q[2], w = q[3];
    const double n = std::sqrt(x * x + y * y + z * z + w * w);
    const double qx = x / n, qy = y / n, qz = z / n, qw = w / n;
    Mat r;
    r.m = {(1 - 2 * (qy * qy + qz * qz)) * s[0],
           (2 * (qx * qy + qz * qw)) * s[0],
           (2 * (qx * qz - qy * qw)) * s[0],
           0,
           (2 * (qx * qy - qz * qw)) * s[1],
           (1 - 2 * (qx * qx + qz * qz)) * s[1],
           (2 * (qy * qz + qx * qw)) * s[1],
           0,
           (2 * (qx * qz + qy * qw)) * s[2],
           (2 * (qy * qz - qx * qw)) * s[2],
           (1 - 2 * (qx * qx + qy * qy)) * s[2],
           0,
           t[0],
           t[1],
           t[2],
           1};
    return r;
}

Mat Multiply(const Mat& a, const Mat& b) {
    Mat r;
    for (size_t col = 0; col < 4; ++col)
        for (size_t row = 0; row < 4; ++row) {
            double sum = 0;
            for (size_t k = 0; k < 4; ++k)
                sum += a.m[k * 4 + row] * b.m[col * 4 + k];
            r.m[col * 4 + row] = sum;
        }
    return r;
}

// Rigid frame from an affine matrix, with the translation scaled to metres. Refuses a singular,
// mirrored, scaled or sheared linear part.
Frame DecomposeRigid(const Mat& a, double metresPerUnit, const std::string& what) {
    const auto& m = a.m;
    const Vec c0{m[0], m[1], m[2]}, c1{m[4], m[5], m[6]}, c2{m[8], m[9], m[10]};
    const double l0 = Length(c0), l1 = Length(c1), l2 = Length(c2);
    const double det = Dot(c0, Cross(c1, c2));
    Require(std::isfinite(det) && l0 > 1e-9 && l1 > 1e-9 && l2 > 1e-9 && std::fabs(det) > 1e-9,
            "basis.singular",
            what + " has a singular rest transform");
    Require(det > 0, "basis.mirrored", what + " has an unexplained mirrored rest transform");
    Require(std::fabs(l0 - 1) <= 1e-4 && std::fabs(l1 - 1) <= 1e-4 && std::fabs(l2 - 1) <= 1e-4 &&
                std::fabs(Dot(c0, c1)) <= 1e-4 && std::fabs(Dot(c0, c2)) <= 1e-4 &&
                std::fabs(Dot(c1, c2)) <= 1e-4,
            "basis.scaled",
            what + " has a scaled or sheared rest transform");
    // Rotation matrix elements r[row][col] = m[col * 4 + row].
    const double r00 = m[0], r10 = m[1], r20 = m[2], r01 = m[4], r11 = m[5], r21 = m[6], r02 = m[8],
                 r12 = m[9], r22 = m[10];
    Quat q;
    const double trace = r00 + r11 + r22;
    if (trace > 0) {
        const double s = std::sqrt(trace + 1.0) * 2;
        q = {(r21 - r12) / s, (r02 - r20) / s, (r10 - r01) / s, 0.25 * s};
    } else if (r00 > r11 && r00 > r22) {
        const double s = std::sqrt(1.0 + r00 - r11 - r22) * 2;
        q = {0.25 * s, (r01 + r10) / s, (r02 + r20) / s, (r21 - r12) / s};
    } else if (r11 > r22) {
        const double s = std::sqrt(1.0 + r11 - r00 - r22) * 2;
        q = {(r01 + r10) / s, 0.25 * s, (r12 + r21) / s, (r02 - r20) / s};
    } else {
        const double s = std::sqrt(1.0 + r22 - r00 - r11) * 2;
        q = {(r02 + r20) / s, (r12 + r21) / s, 0.25 * s, (r10 - r01) / s};
    }
    return {{m[12] * metresPerUnit, m[13] * metresPerUnit, m[14] * metresPerUnit}, Normalize(q)};
}

// ---------------------------------------------------------------------------
// Digests
// ---------------------------------------------------------------------------

std::string HexSha(std::span<const uint8_t> bytes) {
    return Luminumbra::Authoring::Detail::Sha256(bytes);
}

std::string HexSha(std::string_view text) {
    return HexSha(
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(text.data()), text.size()));
}

// ---------------------------------------------------------------------------
// Authority: canonical encoding
// ---------------------------------------------------------------------------

Json Ints(std::initializer_list<int64_t> values) {
    Json array = Json::array();
    for (const auto v : values)
        array.push_back(v);
    return array;
}

Json EncodeVec(const QVec3& v) {
    return Ints({v.x, v.y, v.z});
}

Json EncodeFrame(const QFrame& f) {
    return Ints({f.position.x,
                 f.position.y,
                 f.position.z,
                 f.rotation.x,
                 f.rotation.y,
                 f.rotation.z,
                 f.rotation.w});
}

Json EncodeShape(const RigShape& s) {
    return Json{{"dims", EncodeVec(s.dimensions)},
                {"kind", std::string(Text(kShapeKinds, s.kind))},
                {"local", EncodeFrame(s.local)},
                {"region", s.region},
                {"role", s.role},
                {"sensor", s.sensor}};
}

Json NamesOf(uint32_t mask, const auto& table) {
    Json names = Json::array();
    for (const auto& entry : table)
        if (mask & static_cast<uint32_t>(entry.value))
            names.push_back(std::string(entry.text));
    return names;
}

Json EncodeAuthority(const RigGeometry& g) {
    Json roles = Json::array();
    for (const auto& r : g.roles)
        roles.push_back(Json{{"id", r.id},
                             {"importance", r.importance},
                             {"local", EncodeFrame(r.local)},
                             {"mass", r.massPpm},
                             {"motor", r.motorLimit},
                             {"ordinal", r.ordinal},
                             {"parent", r.parent},
                             {"side", std::string(Text(kSides, r.side))},
                             {"swing", r.swingMilliDeg},
                             {"twist", r.twistMilliDeg},
                             {"virtual", r.isVirtual}});
    Json chains = Json::array();
    for (const auto& c : g.chains)
        chains.push_back(Json{
            {"extent", c.effectorExtent},
            {"id", c.id},
            {"kind", std::string(Text(kChainKinds, c.kind))},
            {"plane", Ints({c.planeNormal.x, c.planeNormal.y, c.planeNormal.z, c.planeOffset})},
            {"pole", EncodeVec(c.pole)},
            {"reach", c.reach},
            {"roles", Json(c.roles)},
            {"support", c.support}});
    Json sockets = Json::array();
    for (const auto& s : g.sockets)
        sockets.push_back(Json{{"chain", s.chain},
                               {"id", s.id},
                               {"kind", std::string(Text(kSocketKinds, s.kind))},
                               {"local", EncodeFrame(s.local)},
                               {"occupants", s.occupants},
                               {"reach", s.requiredReach},
                               {"role", s.role}});
    Json stances = Json::array();
    for (const auto& st : g.stances) {
        Json shapes = Json::array();
        for (const auto& shape : st.shapes)
            shapes.push_back(EncodeShape(shape));
        stances.push_back(Json{{"id", st.id}, {"shapes", shapes}});
    }
    Json held = Json::array();
    for (const auto& h : g.heldShapes)
        held.push_back(Json{{"shape", EncodeShape(h.shape)}, {"socket", h.socket}});
    Json hurt = Json::array();
    for (const auto& shape : g.hurtShapes)
        hurt.push_back(EncodeShape(shape));
    Json filter = Json::array();
    for (const auto& pair : g.selfFilter)
        filter.push_back(Json::array({pair[0], pair[1]}));
    Json gait = Json::array();
    for (const auto& group : g.gait) {
        Json supports = Json::array();
        for (const auto& s : group.supports)
            supports.push_back(Ints({s.chain, s.phasePpm, s.stancePpm}));
        gait.push_back(Json{{"id", group.id}, {"stride", group.stride}, {"supports", supports}});
    }
    return Json{{"action_paths", Json(g.actionPaths)},
                {"capabilities", NamesOf(g.capabilities, kCapabilities)},
                {"chains", chains},
                {"envelope", Ints({g.envelope.height, g.envelope.radius, g.envelope.stepHeight})},
                {"eye_roles", Json(g.eyeRoles)},
                {"filter", filter},
                {"gait", gait},
                {"held", held},
                {"hurt", hurt},
                {"plan", std::string(Text(kPlans, g.plan))},
                {"protected", Json(g.protectedRoles)},
                {"roles", roles},
                {"sockets", sockets},
                {"stances", stances},
                {"view_origin", EncodeVec(g.viewOrigin)}};
}

// ---------------------------------------------------------------------------
// Authority: strict decoding of canonical data
// ---------------------------------------------------------------------------

int32_t I32(const Json& v, const char* what) {
    return static_cast<int32_t>(
        Int(v, what, std::numeric_limits<int32_t>::min(), std::numeric_limits<int32_t>::max()));
}

QVec3 DecodeVec(const Json& v) {
    const auto& a = Arr(v, "vector", 3);
    Require(a.size() == 3, "rig.field", "vector must have three components");
    return {I32(a[0], "x"), I32(a[1], "y"), I32(a[2], "z")};
}

QFrame DecodeFrame(const Json& v) {
    const auto& a = Arr(v, "frame", 7);
    Require(a.size() == 7, "rig.field", "frame must have seven components");
    return {{I32(a[0], "px"), I32(a[1], "py"), I32(a[2], "pz")},
            {I32(a[3], "qx"), I32(a[4], "qy"), I32(a[5], "qz"), I32(a[6], "qw")}};
}

uint16_t U16(const Json& v, const char* what) {
    return static_cast<uint16_t>(Int(v, what, 0, 65535));
}

std::vector<uint16_t> U16List(const Json& v, const char* what, size_t maxSize) {
    std::vector<uint16_t> out;
    for (const auto& item : Arr(v, what, maxSize))
        out.push_back(U16(item, what));
    return out;
}

RigShape DecodeShape(const Json& v) {
    Keys(v,
         {"dims", "kind", "local", "region", "role", "sensor"},
         {"dims", "kind", "local", "region", "role", "sensor"},
         "shape");
    RigShape s;
    s.kind = Parse(kShapeKinds, Get(v, "kind"), "shape kind");
    s.role = U16(Get(v, "role"), "shape role");
    s.local = DecodeFrame(Get(v, "local"));
    s.dimensions = DecodeVec(Get(v, "dims"));
    s.sensor = Bool(Get(v, "sensor"), "sensor");
    s.region = U16(Get(v, "region"), "region");
    return s;
}

uint32_t DecodeMask(const Json& v, const auto& table, const char* what) {
    uint32_t mask = 0;
    std::set<std::string> seen;
    for (const auto& item : Arr(v, what, table.size())) {
        Require(seen.insert(Str(item, what)).second, "rig.enum", std::string("repeated ") + what);
        mask |= static_cast<uint32_t>(Parse(table, item, what));
    }
    // Canonical order is the table order.
    Require(NamesOf(mask, table) == v, "rig.field", std::string(what) + " is not canonical");
    return mask;
}

RigGeometry DecodeAuthority(const Json& a) {
    Keys(a,
         {"action_paths",
          "capabilities",
          "chains",
          "envelope",
          "eye_roles",
          "filter",
          "gait",
          "held",
          "hurt",
          "plan",
          "protected",
          "roles",
          "sockets",
          "stances",
          "view_origin"},
         {"action_paths",
          "capabilities",
          "chains",
          "envelope",
          "eye_roles",
          "filter",
          "gait",
          "held",
          "hurt",
          "plan",
          "protected",
          "roles",
          "sockets",
          "stances",
          "view_origin"},
         "authority");
    RigGeometry g;
    g.plan = Parse(kPlans, Get(a, "plan"), "plan");
    g.capabilities = DecodeMask(Get(a, "capabilities"), kCapabilities, "capability");
    for (const auto& r : Arr(Get(a, "roles"), "roles", kMaxRoles)) {
        Keys(r,
             {"id",
              "importance",
              "local",
              "mass",
              "motor",
              "ordinal",
              "parent",
              "side",
              "swing",
              "twist",
              "virtual"},
             {"id",
              "importance",
              "local",
              "mass",
              "motor",
              "ordinal",
              "parent",
              "side",
              "swing",
              "twist",
              "virtual"},
             "role");
        RigRole role;
        role.id = Token(Get(r, "id"), "role id");
        role.side = Parse(kSides, Get(r, "side"), "side");
        role.ordinal = static_cast<uint8_t>(Int(Get(r, "ordinal"), "ordinal", 0, 255));
        role.parent = static_cast<int16_t>(Int(Get(r, "parent"), "parent", -1, 32767));
        role.isVirtual = Bool(Get(r, "virtual"), "virtual");
        role.local = DecodeFrame(Get(r, "local"));
        role.swingMilliDeg = I32(Get(r, "swing"), "swing");
        role.twistMilliDeg = I32(Get(r, "twist"), "twist");
        role.importance = static_cast<uint8_t>(Int(Get(r, "importance"), "importance", 0, 255));
        role.massPpm = I32(Get(r, "mass"), "mass");
        role.motorLimit = I32(Get(r, "motor"), "motor");
        g.roles.push_back(std::move(role));
    }
    for (const auto& c : Arr(Get(a, "chains"), "chains", kMaxRigChains)) {
        Keys(c,
             {"extent", "id", "kind", "plane", "pole", "reach", "roles", "support"},
             {"extent", "id", "kind", "plane", "pole", "reach", "roles", "support"},
             "chain");
        RigChain chain;
        chain.id = Token(Get(c, "id"), "chain id");
        chain.kind = Parse(kChainKinds, Get(c, "kind"), "chain kind");
        chain.roles = U16List(Get(c, "roles"), "chain roles", kMaxRoles);
        Require(!chain.roles.empty(), "chain.empty", "chain " + chain.id + " has no roles");
        chain.effector = chain.roles.back();
        chain.support = Bool(Get(c, "support"), "support");
        chain.pole = DecodeVec(Get(c, "pole"));
        const auto& plane = Arr(Get(c, "plane"), "plane", 4);
        Require(plane.size() == 4, "rig.field", "plane must have four components");
        chain.planeNormal = {I32(plane[0], "nx"), I32(plane[1], "ny"), I32(plane[2], "nz")};
        chain.planeOffset = I32(plane[3], "offset");
        chain.effectorExtent = I32(Get(c, "extent"), "extent");
        chain.reach = I32(Get(c, "reach"), "reach");
        g.chains.push_back(std::move(chain));
    }
    for (const auto& s : Arr(Get(a, "sockets"), "sockets", kMaxRigFrames)) {
        Keys(s,
             {"chain", "id", "kind", "local", "occupants", "reach", "role"},
             {"chain", "id", "kind", "local", "occupants", "reach", "role"},
             "socket");
        RigSocket socket;
        socket.id = Token(Get(s, "id"), "socket id");
        socket.kind = Parse(kSocketKinds, Get(s, "kind"), "socket kind");
        socket.role = U16(Get(s, "role"), "socket role");
        socket.local = DecodeFrame(Get(s, "local"));
        socket.occupants = static_cast<uint8_t>(Int(Get(s, "occupants"), "occupants", 0, 255));
        socket.chain = static_cast<int16_t>(Int(Get(s, "chain"), "socket chain", -1, 32767));
        socket.requiredReach = I32(Get(s, "reach"), "reach");
        g.sockets.push_back(std::move(socket));
    }
    for (const auto& st : Arr(Get(a, "stances"), "stances", kMaxRigStances)) {
        Keys(st, {"id", "shapes"}, {"id", "shapes"}, "stance");
        RigStance stance;
        stance.id = Token(Get(st, "id"), "stance id");
        for (const auto& shape : Arr(Get(st, "shapes"), "stance shapes", kMaxRigStructuralShapes))
            stance.shapes.push_back(DecodeShape(shape));
        g.stances.push_back(std::move(stance));
    }
    for (const auto& h : Arr(Get(a, "held"), "held shapes", kMaxRigHeldShapes)) {
        Keys(h, {"shape", "socket"}, {"shape", "socket"}, "held shape");
        g.heldShapes.push_back(
            {U16(Get(h, "socket"), "held socket"), DecodeShape(Get(h, "shape"))});
    }
    for (const auto& shape : Arr(Get(a, "hurt"), "hurt shapes", kMaxRigHurtShapes))
        g.hurtShapes.push_back(DecodeShape(shape));
    for (const auto& pair : Arr(Get(a, "filter"), "self filter", kMaxRigFilterPairs)) {
        const auto& p = Arr(pair, "filter pair", 2);
        Require(p.size() == 2, "rig.field", "filter pair must have two roles");
        g.selfFilter.push_back({U16(p[0], "filter role"), U16(p[1], "filter role")});
    }
    for (const auto& group : Arr(Get(a, "gait"), "gait groups", kMaxRigGaitGroups)) {
        Keys(group, {"id", "stride", "supports"}, {"id", "stride", "supports"}, "gait group");
        RigGaitGroup out;
        out.id = Token(Get(group, "id"), "gait id");
        out.stride = I32(Get(group, "stride"), "stride");
        for (const auto& s : Arr(Get(group, "supports"), "gait supports", kMaxRigChains)) {
            const auto& t = Arr(s, "gait support", 3);
            Require(t.size() == 3, "rig.field", "gait support must have three values");
            out.supports.push_back(
                {U16(t[0], "gait chain"), I32(t[1], "phase"), I32(t[2], "stance")});
        }
        g.gait.push_back(std::move(out));
    }
    g.actionPaths = U16List(Get(a, "action_paths"), "action paths", kMaxRigActionPaths);
    const auto& envelope = Arr(Get(a, "envelope"), "envelope", 3);
    Require(envelope.size() == 3, "rig.field", "envelope must have three values");
    g.envelope = {I32(envelope[0], "height"), I32(envelope[1], "radius"), I32(envelope[2], "step")};
    g.viewOrigin = DecodeVec(Get(a, "view_origin"));
    g.eyeRoles = U16List(Get(a, "eye_roles"), "eye roles", 2);
    g.protectedRoles = U16List(Get(a, "protected"), "protected roles", kMaxRoles);
    return g;
}

// ---------------------------------------------------------------------------
// Authority: structure, derivation and rules (shared by compile and read)
// ---------------------------------------------------------------------------

void CheckShape(const RigShape& s, size_t roleCount, bool hurt) {
    Require(s.role < roleCount, "shape.role", "a shape names an unknown role");
    const auto positive = [](int32_t v) {
        return v > 0;
    };
    switch (s.kind) {
        case ShapeKind::Capsule:
            Require(positive(s.dimensions.x) && positive(s.dimensions.y) && s.dimensions.z == 0,
                    "shape.dimensions",
                    "a capsule needs a positive radius and half height");
            break;
        case ShapeKind::Sphere:
            Require(positive(s.dimensions.x) && s.dimensions.y == 0 && s.dimensions.z == 0,
                    "shape.dimensions",
                    "a sphere needs a positive radius");
            break;
        case ShapeKind::Box:
            Require(positive(s.dimensions.x) && positive(s.dimensions.y) &&
                        positive(s.dimensions.z),
                    "shape.dimensions",
                    "a box needs positive half extents");
            break;
    }
    Require(hurt ? s.region >= 1 : s.region == 0,
            "shape.region",
            hurt ? "a hurt shape needs a region identifier" : "only hurt shapes carry a region");
    const double norm = std::sqrt(double(s.local.rotation.x) * s.local.rotation.x +
                                  double(s.local.rotation.y) * s.local.rotation.y +
                                  double(s.local.rotation.z) * s.local.rotation.z +
                                  double(s.local.rotation.w) * s.local.rotation.w) /
                        kRigUnit;
    Require(std::fabs(norm - 1.0) <= kReadQuatTolerance && s.local.rotation.w >= 0,
            "frame.non_unit",
            "a shape frame is not a sign-normalized unit rotation");
}

// Index and ordering invariants that make derivation safe on untrusted data.
void CheckStructure(const RigGeometry& g) {
    Require(!g.roles.empty() && g.roles.size() <= kMaxRoles,
            "role.count",
            "role count is out of range");
    Require(g.roles.size() + g.sockets.size() <= kMaxRigFrames,
            "frames.limit",
            "roles plus sockets exceed the 48 gameplay frame cap");
    std::set<std::string> ids;
    for (size_t i = 0; i < g.roles.size(); ++i) {
        const auto& r = g.roles[i];
        Require(IsToken(r.id) && ids.insert(r.id).second,
                "role.id",
                "role id " + r.id + " is invalid or repeated");
        if (i == 0)
            Require(r.parent == -1 && !r.isVirtual,
                    "role.root",
                    "the first role must be the single bound root");
        else
            Require(r.parent >= 0 && static_cast<size_t>(r.parent) < i &&
                        !g.roles[static_cast<size_t>(r.parent)].isVirtual,
                    "role.parent",
                    "role " + r.id + " needs an earlier bound parent");
    }
    Require(g.chains.size() <= kMaxRigChains, "chain.limit", "too many chains");
    std::set<std::string> chainIds;
    for (const auto& c : g.chains) {
        Require(IsToken(c.id) && chainIds.insert(c.id).second,
                "chain.id",
                "chain id " + c.id + " is invalid or repeated");
        Require(!c.roles.empty(), "chain.empty", "chain " + c.id + " has no roles");
        for (size_t k = 0; k < c.roles.size(); ++k) {
            Require(c.roles[k] < g.roles.size(),
                    "chain.role",
                    "chain " + c.id + " names an unknown role");
            if (k > 0)
                Require(g.roles[c.roles[k]].parent == static_cast<int16_t>(c.roles[k - 1]),
                        "chain.order",
                        "chain " + c.id + " is not contiguous from root to tip");
        }
        Require(c.effector == c.roles.back(),
                "chain.effector",
                "chain " + c.id + " must end at its effector");
    }
    for (const auto& s : g.sockets) {
        Require(
            s.role < g.roles.size(), "socket.role", "socket " + s.id + " names an unknown role");
        Require(s.chain >= -1 && s.chain < static_cast<int>(g.chains.size()),
                "socket.chain",
                "socket " + s.id + " names an unknown chain");
    }
    Require(g.stances.size() <= kMaxRigStances && g.heldShapes.size() <= kMaxRigHeldShapes &&
                g.hurtShapes.size() <= kMaxRigHurtShapes && g.gait.size() <= kMaxRigGaitGroups &&
                g.selfFilter.size() <= kMaxRigFilterPairs &&
                g.actionPaths.size() <= kMaxRigActionPaths,
            "rig.limit",
            "a work limit is exceeded");
    for (const auto& st : g.stances)
        Require(st.shapes.size() <= kMaxRigStructuralShapes,
                "structural.limit",
                "stance " + st.id + " exceeds eight structural shapes");
    for (const auto& st : g.stances)
        for (const auto& shape : st.shapes)
            CheckShape(shape, g.roles.size(), false);
    for (const auto& h : g.heldShapes) {
        Require(h.socket < g.sockets.size(), "held.socket", "a held shape names an unknown socket");
        CheckShape(h.shape, g.roles.size(), false);
    }
    for (const auto& shape : g.hurtShapes)
        CheckShape(shape, g.roles.size(), true);
    for (const auto& pair : g.selfFilter)
        Require(pair[0] < g.roles.size() && pair[1] < g.roles.size(),
                "filter.pair",
                "a self filter pair names an unknown role");
    for (const auto& group : g.gait)
        for (const auto& s : group.supports)
            Require(
                s.chain < g.chains.size(), "gait.chain", "a gait support names an unknown chain");
    Require(g.eyeRoles.size() <= 2 && std::all_of(g.eyeRoles.begin(),
                                                  g.eyeRoles.end(),
                                                  [&](uint16_t r) { return r < g.roles.size(); }),
            "view.eye",
            "eye roles are out of range");
    Require(std::all_of(g.protectedRoles.begin(),
                        g.protectedRoles.end(),
                        [&](uint16_t r) { return r < g.roles.size(); }),
            "protected.role",
            "a protected role is out of range");
}

std::vector<Frame> RestWorld(const RigGeometry& g) {
    std::vector<Frame> world(g.roles.size());
    for (size_t i = 0; i < g.roles.size(); ++i)
        world[i] = i == 0 ? ToFrame(g.roles[i].local)
                          : Compose(world[static_cast<size_t>(g.roles[i].parent)],
                                    ToFrame(g.roles[i].local));
    return world;
}

void AddAncestors(const RigGeometry& g, size_t role, std::set<uint16_t>& out) {
    for (int current = static_cast<int>(role); current >= 0;
         current = g.roles[static_cast<size_t>(current)].parent)
        out.insert(static_cast<uint16_t>(current));
}

// Fill every derived field from the rest frames alone. Deterministic: identical inputs give
// identical bits on every host.
void Derive(RigGeometry& g) {
    const auto world = RestWorld(g);
    for (auto& c : g.chains) {
        double reach = 0;
        for (size_t k = 1; k < c.roles.size(); ++k)
            reach += Length(Sub(world[c.roles[k]].p, world[c.roles[k - 1]].p));
        c.reach = QuantizeLength(reach, "chain reach") + c.effectorExtent;
    }
    for (auto& s : g.sockets) {
        const Frame at = Compose(world[s.role], ToFrame(s.local));
        s.requiredReach =
            s.chain < 0
                ? 0
                : QuantizeLength(
                      Length(
                          Sub(at.p, world[g.chains[static_cast<size_t>(s.chain)].roles.front()].p)),
                      "socket reach");
    }
    g.eyeRoles.clear();
    std::unordered_map<std::string, size_t> byId;
    for (size_t i = 0; i < g.roles.size(); ++i)
        byId.emplace(g.roles[i].id, i);
    if (const auto eye = byId.find("eye"); eye != byId.end()) {
        g.eyeRoles = {static_cast<uint16_t>(eye->second)};
        g.viewOrigin = QuantizeVec(world[eye->second].p, "view origin");
    } else if (const auto l = byId.find("eye.l"), r = byId.find("eye.r");
               l != byId.end() && r != byId.end()) {
        g.eyeRoles = {static_cast<uint16_t>(l->second), static_cast<uint16_t>(r->second)};
        const Vec mid{(world[l->second].p.x + world[r->second].p.x) / 2,
                      (world[l->second].p.y + world[r->second].p.y) / 2,
                      (world[l->second].p.z + world[r->second].p.z) / 2};
        g.viewOrigin = QuantizeVec(mid, "view origin");
    } else {
        g.viewOrigin = {};
    }
    std::set<uint16_t> keep;
    keep.insert(0);
    for (const auto& c : g.chains)
        for (const auto role : c.roles)
            AddAncestors(g, role, keep);
    for (const auto role : g.eyeRoles)
        AddAncestors(g, role, keep);
    for (const auto& s : g.sockets)
        AddAncestors(g, s.role, keep);
    g.protectedRoles.assign(keep.begin(), keep.end());
}

bool UnitInt(const QVec3& v, double tolerance) {
    const double n =
        std::sqrt(double(v.x) * v.x + double(v.y) * v.y + double(v.z) * v.z) / kRigUnit;
    return std::fabs(n - 1.0) <= tolerance;
}

bool ZeroVec(const QVec3& v) {
    return v.x == 0 && v.y == 0 && v.z == 0;
}

RigSide ChainSide(const RigGeometry& g, const RigChain& c) {
    return g.roles[c.roles.front()].side;
}

std::vector<const RigChain*> SupportChains(const RigGeometry& g) {
    std::vector<const RigChain*> out;
    for (const auto& c : g.chains)
        if (c.support)
            out.push_back(&c);
    return out;
}

size_t CountSide(const RigGeometry& g, const std::vector<const RigChain*>& chains, RigSide side) {
    return static_cast<size_t>(std::count_if(
        chains.begin(), chains.end(), [&](const RigChain* c) { return ChainSide(g, *c) == side; }));
}

void CheckCapabilities(const RigGeometry& g) {
    Require((g.capabilities & ~AllowedCapabilities(g.plan)) == 0,
            "capability.plan",
            "a capability is not available to this plan");
    const auto supports = SupportChains(g);
    const auto gaitSupports = [&](size_t needed) {
        return std::any_of(g.gait.begin(), g.gait.end(), [&](const RigGaitGroup& group) {
            return group.supports.size() >= needed;
        });
    };
    if (g.capabilities & kCapView) {
        const bool pair = g.eyeRoles.size() == 2 && g.roles[g.eyeRoles[0]].side == RigSide::Left &&
                          g.roles[g.eyeRoles[1]].side == RigSide::Right;
        Require(g.eyeRoles.size() == 1 || pair,
                "capability.view",
                "a playable rig requires an eye frame or a left and right eye pair");
    }
    if (g.capabilities & kCapItemUse)
        Require(std::any_of(g.sockets.begin(),
                            g.sockets.end(),
                            [](const RigSocket& s) { return s.kind == SocketKind::Grip; }),
                "capability.item_use",
                "item use requires a grip socket");
    if (g.capabilities & kCapBipedGait)
        Require(supports.size() == 2 && CountSide(g, supports, RigSide::Left) == 1 &&
                    CountSide(g, supports, RigSide::Right) == 1 && gaitSupports(2),
                "capability.gait",
                "a biped gait requires one left and one right support and a gait group");
    if (g.capabilities & kCapQuadrupedGait)
        Require(supports.size() == 4 && CountSide(g, supports, RigSide::Left) == 2 &&
                    CountSide(g, supports, RigSide::Right) == 2 && gaitSupports(4),
                "capability.gait",
                "a quadruped gait requires four supports, two per side, and a gait group");
    if (g.capabilities & kCapLift) {
        size_t left = 0, right = 0;
        for (const auto& c : g.chains)
            if (c.kind == ChainKind::Wing && c.roles.size() >= 2) {
                left += ChainSide(g, c) == RigSide::Left;
                right += ChainSide(g, c) == RigSide::Right;
            }
        Require(left == 1 && right == 1,
                "capability.lift",
                "lift requires one functional wing on each side");
    }
    if (g.capabilities & kCapSwim)
        Require(std::any_of(g.chains.begin(),
                            g.chains.end(),
                            [](const RigChain& c) {
                                return c.kind == ChainKind::Spine && c.roles.size() >= 3;
                            }),
                "capability.swim",
                "swimming requires a spine chain of at least three roles");
}

void CheckRules(const RigGeometry& g) {
    int64_t mass = 0;
    for (const auto& r : g.roles) {
        const double norm = std::sqrt(double(r.local.rotation.x) * r.local.rotation.x +
                                      double(r.local.rotation.y) * r.local.rotation.y +
                                      double(r.local.rotation.z) * r.local.rotation.z +
                                      double(r.local.rotation.w) * r.local.rotation.w) /
                            kRigUnit;
        Require(std::fabs(norm - 1.0) <= kReadQuatTolerance && r.local.rotation.w >= 0,
                "frame.non_unit",
                "role " + r.id + " is not a sign-normalized unit rotation");
        Require(r.swingMilliDeg >= 0 && r.swingMilliDeg <= 180000 && r.twistMilliDeg >= 0 &&
                    r.twistMilliDeg <= 180000,
                "role.limits",
                "role " + r.id + " has an illegal swing or twist range");
        Require(r.massPpm >= 0 && r.massPpm <= kRigUnit && r.motorLimit >= 0,
                "role.mass",
                "role " + r.id + " has an illegal mass or motor limit");
        Require(r.side != RigSide::None || r.ordinal == 0,
                "role.side",
                "role " + r.id + " has an ordinal without a side");
        mass += r.massPpm;
    }
    Require(mass == kRigUnit, "mass.sum", "role mass fractions must sum to exactly one");
    const auto sideWorld = RestWorld(g);
    for (size_t i = 0; i < g.roles.size(); ++i) {
        const auto& r = g.roles[i];
        const double x = sideWorld[i].p.x;
        Require(r.side == RigSide::None ||
                    (r.side == RigSide::Left ? x >= -kSideTolerance : x <= kSideTolerance),
                "binding.side",
                "role " + r.id + " is on the wrong side of the model midline (left is +X)");
    }
    for (const auto& c : g.chains) {
        if (c.kind == ChainKind::Limb) {
            Require(
                c.roles.size() >= 2, "chain.length", "limb " + c.id + " needs at least two roles");
            Require(UnitInt(c.pole, 1e-5) && UnitInt(c.planeNormal, 1e-5),
                    "chain.pole",
                    "limb " + c.id + " needs a unit bend pole and contact plane");
        } else {
            Require(!c.support, "chain.support", "only a limb can carry weight: " + c.id);
            Require(ZeroVec(c.pole) && ZeroVec(c.planeNormal) && c.planeOffset == 0,
                    "chain.pole",
                    "chain " + c.id + " has a pole or plane it cannot use");
        }
        if (c.kind == ChainKind::Wing || c.kind == ChainKind::Fin)
            Require(c.roles.size() >= 1, "chain.length", "chain " + c.id + " is empty");
        Require(c.effectorExtent >= 0, "chain.extent", "chain " + c.id + " has a negative extent");
        Require(
            c.reach > 0 || c.roles.size() == 1, "chain.reach", "chain " + c.id + " has no reach");
    }
    for (const auto& s : g.sockets) {
        const double norm = std::sqrt(double(s.local.rotation.x) * s.local.rotation.x +
                                      double(s.local.rotation.y) * s.local.rotation.y +
                                      double(s.local.rotation.z) * s.local.rotation.z +
                                      double(s.local.rotation.w) * s.local.rotation.w) /
                            kRigUnit;
        Require(std::fabs(norm - 1.0) <= kReadQuatTolerance && s.local.rotation.w >= 0,
                "socket.non_orthonormal",
                "socket " + s.id + " is not a right-handed unscaled frame");
        Require(s.occupants != 0 && s.occupants <= 15,
                "socket.occupants",
                "socket " + s.id + " has no valid occupant");
        if (s.chain >= 0)
            Require(s.requiredReach <= g.chains[static_cast<size_t>(s.chain)].reach,
                    "socket.reach",
                    "socket " + s.id + " is beyond the reach of its chain");
    }
    std::set<std::string> ids;
    for (const auto& s : g.sockets)
        Require(ids.insert(s.id).second, "socket.id", "socket id " + s.id + " is repeated");
    ids.clear();
    Require(!g.stances.empty(), "stance.empty", "a rig needs at least one stance");
    for (const auto& st : g.stances) {
        Require(IsToken(st.id) && ids.insert(st.id).second,
                "stance.id",
                "stance id " + st.id + " is invalid or repeated");
        Require(std::any_of(st.shapes.begin(),
                            st.shapes.end(),
                            [](const RigShape& s) { return !s.sensor; }),
                "stance.empty",
                "stance " + st.id + " needs a structural shape");
    }
    Require(!g.hurtShapes.empty(), "hurt.empty", "a rig needs hurt regions");
    for (const auto& pair : g.selfFilter) {
        Require(pair[0] < pair[1], "filter.pair", "self filter pairs must be ordered and distinct");
        const auto& a = g.roles[pair[0]];
        const auto& b = g.roles[pair[1]];
        Require(b.parent == static_cast<int16_t>(pair[0]) || a.parent == b.parent,
                "filter.pair",
                "self filter pair " + a.id + " and " + b.id + " is not adjacent");
    }
    Require(std::adjacent_find(g.selfFilter.begin(),
                               g.selfFilter.end(),
                               [](const auto& x, const auto& y) { return x >= y; }) ==
                g.selfFilter.end(),
            "filter.pair",
            "self filter pairs must be strictly ascending");
    ids.clear();
    for (const auto& group : g.gait) {
        Require(IsToken(group.id) && ids.insert(group.id).second,
                "gait.id",
                "gait id " + group.id + " is invalid or repeated");
        Require(group.stride > 0 && !group.supports.empty(),
                "gait.stride",
                "gait " + group.id + " needs a stride and supports");
        std::set<uint16_t> used;
        for (const auto& s : group.supports) {
            Require(g.chains[s.chain].support && used.insert(s.chain).second,
                    "gait.support",
                    "gait " + group.id + " names a chain that cannot be a distinct support");
            Require(s.phasePpm >= 0 && s.phasePpm < kRigUnit && s.stancePpm > 0 &&
                        s.stancePpm < kRigUnit,
                    "gait.interval",
                    "gait " + group.id + " has an illegal stance interval");
        }
    }
    Require(std::adjacent_find(g.actionPaths.begin(),
                               g.actionPaths.end(),
                               [](uint16_t x, uint16_t y) { return x >= y; }) ==
                    g.actionPaths.end() &&
                (g.actionPaths.empty() || g.actionPaths.front() > 0),
            "action.paths",
            "action path identifiers must be positive and strictly ascending");
    Require(g.envelope.height > 0 && g.envelope.radius > 0 && g.envelope.stepHeight >= 0 &&
                g.envelope.stepHeight < g.envelope.height,
            "envelope.range",
            "the motion envelope is out of range");
    CheckCapabilities(g);
}

void Finalize(RigGeometry& g) {
    CheckStructure(g);
    Derive(g);
    CheckRules(g);
}

void CheckStoredDerived(const RigGeometry& stored) {
    CheckStructure(stored);
    RigGeometry fresh = stored;
    Derive(fresh);
    Require(fresh == stored,
            "rig.derived",
            "derived reach, view origin or protected roles do not match the rest frames");
    CheckRules(stored);
}

// ---------------------------------------------------------------------------
// Skeleton and visual binding
// ---------------------------------------------------------------------------

using animation::Lms2Joint;

Frame Inverse(const Frame& f) {
    const Quat conj{-f.q.x, -f.q.y, -f.q.z, f.q.w};
    return {Rotate(conj, {-f.p.x, -f.p.y, -f.p.z}), conj};
}

void CheckSkeleton(const std::vector<std::string>& paths, const std::vector<Lms2Joint>& joints) {
    Require(!joints.empty() && joints.size() <= animation::kMaxJointsPerSkeleton &&
                paths.size() == joints.size(),
            "skeleton.count",
            "the skeleton and its source paths must list the same 1 to 256 joints");
    std::unordered_set<uint32_t> hashes;
    std::unordered_set<std::string> names;
    for (size_t i = 0; i < joints.size(); ++i) {
        const auto& j = joints[i];
        Require(hashes.insert(j.nameHash).second,
                "skeleton.hash_alias",
                "joint " + paths[i] + " shares a name hash with another joint");
        Require(!paths[i].empty() && paths[i].size() <= 512 && names.insert(paths[i]).second,
                "skeleton.path_alias",
                "source path " + paths[i] + " is empty, too long or repeated");
        Require(j.parentIndex == -1 ||
                    (j.parentIndex >= 0 && static_cast<size_t>(j.parentIndex) < i),
                "skeleton.parent",
                "joint " + paths[i] + " must list its parent first");
        for (const float v : j.localTranslation)
            Require(
                std::isfinite(v), "skeleton.pose", "joint " + paths[i] + " has a non-finite pose");
        for (const float v : j.localRotation)
            Require(
                std::isfinite(v), "skeleton.pose", "joint " + paths[i] + " has a non-finite pose");
        for (const float v : j.localScale)
            Require(
                std::isfinite(v), "skeleton.pose", "joint " + paths[i] + " has a non-finite pose");
    }
}

std::vector<Mat> WorldMatrices(const std::vector<Lms2Joint>& joints) {
    std::vector<Mat> world(joints.size());
    for (size_t i = 0; i < joints.size(); ++i) {
        const auto& j = joints[i];
        const Mat local = FromTrs(j.localTranslation, j.localRotation, j.localScale);
        world[i] =
            j.parentIndex < 0 ? local : Multiply(world[static_cast<size_t>(j.parentIndex)], local);
        for (const double v : world[i].m)
            Require(std::isfinite(v), "skeleton.pose", "the skeleton pose overflows");
    }
    return world;
}

bool IsAncestorJoint(const std::vector<Lms2Joint>& joints, uint32_t ancestor, uint32_t joint) {
    for (int32_t at = joints[joint].parentIndex; at >= 0;
         at = joints[static_cast<size_t>(at)].parentIndex)
        if (static_cast<uint32_t>(at) == ancestor)
            return true;
    return false;
}

// Rest frames of every bound role, relative to the parent role (to the model for the root).
std::vector<QFrame> BoundRoleFrames(const std::vector<Mat>& world,
                                    const std::vector<RigRole>& roles,
                                    const std::vector<RigBinding>& bindings) {
    std::vector<int64_t> jointOf(roles.size(), -1);
    for (const auto& b : bindings)
        jointOf[b.role] = b.joint;
    std::vector<Frame> frames(roles.size());
    std::vector<QFrame> out(roles.size());
    for (size_t i = 0; i < roles.size(); ++i) {
        if (jointOf[i] < 0)
            continue;
        frames[i] = DecomposeRigid(world[static_cast<size_t>(jointOf[i])], 1.0, roles[i].id);
        const Frame local =
            i == 0 ? frames[i]
                   : Compose(Inverse(frames[static_cast<size_t>(roles[i].parent)]), frames[i]);
        out[i] = QuantizeFrame(local, "role frame");
    }
    return out;
}

std::vector<uint32_t> ComputeRemap(const std::vector<Lms2Joint>& joints,
                                   const std::vector<RigBinding>& bindings,
                                   const std::vector<uint16_t>& retain) {
    std::vector<bool> retained(joints.size(), false);
    uint32_t rootJoint = 0;
    for (const auto& b : bindings) {
        if (b.role == 0)
            rootJoint = b.joint;
        if (std::binary_search(retain.begin(), retain.end(), b.role))
            retained[b.joint] = true;
    }
    std::vector<uint32_t> remap(joints.size());
    for (size_t i = 0; i < joints.size(); ++i) {
        int64_t at = static_cast<int64_t>(i);
        while (at >= 0 && !retained[static_cast<size_t>(at)])
            at = joints[static_cast<size_t>(at)].parentIndex;
        remap[i] = at >= 0 ? static_cast<uint32_t>(at) : rootJoint;
    }
    return remap;
}

bool RoleClosed(const RigGeometry& g, const std::vector<uint16_t>& retain) {
    for (const auto role : retain) {
        const int parent = g.roles[role].parent;
        if (parent >= 0 &&
            !std::binary_search(retain.begin(), retain.end(), static_cast<uint16_t>(parent)))
            return false;
    }
    return std::all_of(g.protectedRoles.begin(), g.protectedRoles.end(), [&](uint16_t role) {
        return std::binary_search(retain.begin(), retain.end(), role);
    });
}

bool StrictlyAscending(const std::vector<uint16_t>& values, size_t limit) {
    return std::adjacent_find(values.begin(),
                              values.end(),
                              [](uint16_t a, uint16_t b) { return a >= b; }) == values.end() &&
           std::all_of(values.begin(), values.end(), [&](uint16_t v) { return v < limit; });
}

void CheckVisual(const RigGeometry& g, const RigVisualBinding& v, uint32_t jointCount) {
    Require(v.maskVersion == 1 && v.pathVersion == 1,
            "visual.version",
            "unsupported mask or path version");
    size_t bound = 0;
    for (const auto& r : g.roles)
        bound += r.isVirtual ? 0 : 1;
    Require(
        v.bindings.size() == bound, "binding.count", "every bound role needs exactly one binding");
    std::set<uint32_t> joints;
    int64_t last = -1;
    for (const auto& b : v.bindings) {
        Require(b.role < g.roles.size() && !g.roles[b.role].isVirtual && b.role > last,
                "binding.role",
                "bindings must name bound roles in ascending order");
        last = b.role;
        Require(b.joint < jointCount && joints.insert(b.joint).second,
                "binding.joint",
                "bindings must name distinct joints inside the skeleton");
        Require(!b.path.empty() && b.path.size() <= 512,
                "binding.path",
                "binding path is empty or too long");
    }
    Require(v.masks.size() <= kMaxMasks, "mask.limit", "too many masks");
    std::set<std::string> ids;
    for (const auto& m : v.masks) {
        Require(IsToken(m.id) && ids.insert(m.id).second,
                "mask.id",
                "mask id " + m.id + " is invalid or repeated");
        Require(StrictlyAscending(m.roles, g.roles.size()),
                "mask.roles",
                "mask " + m.id + " roles must be ascending and valid");
    }
    Require(v.lods.size() <= kMaxLods, "lod.limit", "too many detail levels");
    int64_t level = 0;
    for (const auto& lod : v.lods) {
        Require(lod.level > level && lod.level <= static_cast<int64_t>(kMaxLods),
                "lod.level",
                "detail levels must ascend from 1");
        level = lod.level;
        Require(StrictlyAscending(lod.retainRoles, g.roles.size()),
                "lod.roles",
                "retained roles must be ascending and valid");
        Require(RoleClosed(g, lod.retainRoles),
                "lod.closure",
                "a detail level must keep every ancestor and every protected role");
        Require(lod.jointRemap.size() == jointCount &&
                    std::all_of(lod.jointRemap.begin(),
                                lod.jointRemap.end(),
                                [&](uint32_t j) { return j < jointCount; }),
                "lod.remap",
                "a detail level remap must cover every joint");
    }
}

Json EncodeVisual(const RigVisualBinding& v) {
    Json bindings = Json::array();
    for (const auto& b : v.bindings)
        bindings.push_back(
            Json{{"hash", b.nameHash}, {"joint", b.joint}, {"path", b.path}, {"role", b.role}});
    Json masks = Json::array();
    for (const auto& m : v.masks)
        masks.push_back(Json{{"id", m.id}, {"roles", Json(m.roles)}});
    Json lods = Json::array();
    for (const auto& l : v.lods)
        lods.push_back(Json{
            {"level", l.level}, {"remap", Json(l.jointRemap)}, {"retain", Json(l.retainRoles)}});
    return Json{{"bindings", bindings},
                {"lods", lods},
                {"mask_version", v.maskVersion},
                {"masks", masks},
                {"path_version", v.pathVersion}};
}

RigVisualBinding DecodeVisual(const Json& j) {
    Keys(j,
         {"bindings", "lods", "mask_version", "masks", "path_version"},
         {"bindings", "lods", "mask_version", "masks", "path_version"},
         "visual");
    RigVisualBinding v;
    v.maskVersion = static_cast<uint32_t>(Int(Get(j, "mask_version"), "mask version", 0, 1000));
    v.pathVersion = static_cast<uint32_t>(Int(Get(j, "path_version"), "path version", 0, 1000));
    for (const auto& b : Arr(Get(j, "bindings"), "bindings", kMaxRoles)) {
        Keys(b, {"hash", "joint", "path", "role"}, {"hash", "joint", "path", "role"}, "binding");
        RigBinding binding;
        binding.role = U16(Get(b, "role"), "binding role");
        binding.joint = static_cast<uint32_t>(Int(Get(b, "joint"), "binding joint", 0, 255));
        binding.nameHash = static_cast<uint32_t>(Int(Get(b, "hash"), "name hash", 0, 4294967295LL));
        binding.path = Str(Get(b, "path"), "binding path");
        v.bindings.push_back(std::move(binding));
    }
    for (const auto& m : Arr(Get(j, "masks"), "masks", kMaxMasks)) {
        Keys(m, {"id", "roles"}, {"id", "roles"}, "mask");
        v.masks.push_back(
            {Token(Get(m, "id"), "mask id"), U16List(Get(m, "roles"), "mask roles", kMaxRoles)});
    }
    for (const auto& l : Arr(Get(j, "lods"), "lods", kMaxLods)) {
        Keys(l, {"level", "remap", "retain"}, {"level", "remap", "retain"}, "lod");
        RigLod lod;
        lod.level = static_cast<uint8_t>(Int(Get(l, "level"), "level", 0, 255));
        lod.retainRoles = U16List(Get(l, "retain"), "retained roles", kMaxRoles);
        for (const auto& r : Arr(Get(l, "remap"), "remap", animation::kMaxJointsPerSkeleton))
            lod.jointRemap.push_back(static_cast<uint32_t>(Int(r, "remap joint", 0, 255)));
        v.lods.push_back(std::move(lod));
    }
    return v;
}

Json EncodePins(const RigPins& p) {
    return Json{{"basis_scale_ppm", p.basisScalePpm},
                {"joint_count", p.jointCount},
                {"names_sha256", p.namesSha256},
                {"projection_sha256", p.projectionSha256}};
}

bool IsHexDigest(const std::string& s) {
    return s.size() == 64 && std::all_of(s.begin(), s.end(), [](unsigned char c) {
               return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
           });
}

RigPins DecodePins(const Json& j) {
    Keys(j,
         {"basis_scale_ppm", "joint_count", "names_sha256", "projection_sha256"},
         {"basis_scale_ppm", "joint_count", "names_sha256", "projection_sha256"},
         "pins");
    RigPins p;
    p.basisScalePpm =
        static_cast<uint32_t>(Int(Get(j, "basis_scale_ppm"), "basis scale", 1, 1'000'000'000));
    p.jointCount = static_cast<uint32_t>(Int(Get(j, "joint_count"), "joint count", 1, 256));
    p.namesSha256 = Str(Get(j, "names_sha256"), "names digest");
    p.projectionSha256 = Str(Get(j, "projection_sha256"), "projection digest");
    Require(IsHexDigest(p.namesSha256) && IsHexDigest(p.projectionSha256),
            "pins.format",
            "pins must be lowercase sha256 digests");
    return p;
}

struct Assembled {
    std::string bytes;
    std::string authoritySha256;
    std::string visualSha256;
};

Assembled Assemble(const RigGeometry& g, const RigVisualBinding& v, const RigPins& pins) {
    const Json authority = EncodeAuthority(g);
    const Json visual = Json{{"pins", EncodePins(pins)}, {"visual", EncodeVisual(v)}};
    Assembled out;
    out.authoritySha256 = HexSha(authority.dump());
    out.visualSha256 = HexSha(visual.dump());
    const Json doc = Json{{"authority", authority},
                          {"authority_sha256", out.authoritySha256},
                          {"pins", visual["pins"]},
                          {"schema", std::string(kRigSchema)},
                          {"version", kRigVersion},
                          {"visual", visual["visual"]},
                          {"visual_sha256", out.visualSha256}};
    out.bytes = doc.dump();
    return out;
}

// ---------------------------------------------------------------------------
// Authored companion
// ---------------------------------------------------------------------------

Frame AuthoredFrame(const Json& j, const char* what, const char* nonUnitRule, bool allowScale) {
    Keys(j, {"q", "scale", "t"}, {"q", "t"}, what);
    const auto& t = Arr(Get(j, "t"), "translation", 3);
    const auto& q = Arr(Get(j, "q"), "rotation", 4);
    Require(
        t.size() == 3 && q.size() == 4, "rig.field", std::string(what) + " needs t[3] and q[4]");
    if (j.contains("scale")) {
        const auto& s = Arr(j["scale"], "scale", 3);
        Require(s.size() == 3, "rig.field", std::string(what) + " scale needs three values");
        for (const auto& v : s)
            Require(std::fabs(Num(v, "scale") - 1.0) <= 1e-6,
                    allowScale ? "frame.scaled" : "socket.scaled",
                    std::string(what) + " must not be scaled");
    }
    Frame f;
    f.p = {Num(t[0], "t"), Num(t[1], "t"), Num(t[2], "t")};
    f.q = {Num(q[0], "q"), Num(q[1], "q"), Num(q[2], "q"), Num(q[3], "q")};
    const double n = std::sqrt(f.q.x * f.q.x + f.q.y * f.q.y + f.q.z * f.q.z + f.q.w * f.q.w);
    Require(std::fabs(n - 1.0) <= kQuatTolerance,
            nonUnitRule,
            std::string(what) + " rotation is not a unit quaternion");
    return f;
}

Vec AuthoredUnit(const Json& j, const char* what) {
    const auto& a = Arr(j, what, 3);
    Require(a.size() == 3, "rig.field", std::string(what) + " needs three values");
    Vec v{Num(a[0], what), Num(a[1], what), Num(a[2], what)};
    const double n = Length(v);
    Require(
        std::fabs(n - 1.0) <= 1e-3, "chain.pole", std::string(what) + " must be a unit direction");
    return {v.x / n, v.y / n, v.z / n};
}

struct Lookup {
    std::unordered_map<std::string, size_t> roles, chains, sockets;
    size_t Role(const Json& v, const char* what) const {
        const auto it = roles.find(Str(v, what));
        Require(it != roles.end(),
                "rig.reference",
                std::string(what) + " names an unknown role " + v.get<std::string>());
        return it->second;
    }
};

RigShape AuthoredShape(const Json& j, const Lookup& lookup, bool hurt) {
    Keys(j,
         {"dims", "kind", "local", "region", "role", "sensor"},
         {"dims", "kind", "role", "dims"},
         "shape");
    RigShape s;
    s.kind = Parse(kShapeKinds, Get(j, "kind"), "shape kind");
    s.role = static_cast<uint16_t>(lookup.Role(Get(j, "role"), "shape role"));
    const auto& d = Arr(Get(j, "dims"), "dims", 3);
    Require(d.size() == 3, "shape.dimensions", "dims needs three values");
    s.dimensions =
        QuantizeVec({Num(d[0], "dims"), Num(d[1], "dims"), Num(d[2], "dims")}, "shape dimensions");
    s.local = j.contains("local")
                  ? QuantizeFrame(AuthoredFrame(j["local"], "shape frame", "frame.non_unit", true),
                                  "shape frame")
                  : QuantizeFrame(Frame{}, "shape frame");
    s.sensor = j.contains("sensor") && Bool(j["sensor"], "sensor");
    if (hurt)
        s.region = static_cast<uint16_t>(Int(Get(j, "region"), "region", 1, 65535));
    else
        Require(!j.contains("region"), "shape.region", "only hurt shapes carry a region");
    return s;
}

std::vector<RootPathSourceEntry> RootDefinitions(const Json& paths, const RigGeometry& rig) {
    std::vector<RootPathSourceEntry> entries;
    RootPathError error;
    if (!DecodeRootPaths(paths, rig.actionPaths, entries, error))
        Refuse(error.rule.c_str(), error.message);
    return entries;
}

RigCompanion CompileImpl(std::string_view authoredJson,
                         const std::vector<std::string>& jointPaths,
                         const std::vector<Lms2Joint>& joints,
                         std::vector<RootPathSourceEntry>& roots) {
    const Json doc = ParseStrict(authoredJson, "rig.json");
    Keys(doc,
         {"action_paths",
          "capabilities",
          "chains",
          "envelope",
          "filter",
          "gait",
          "held",
          "hurt",
          "plan",
          "roles",
          "root_paths",
          "schema",
          "sockets",
          "stances",
          "visual"},
         {"capabilities",
          "chains",
          "envelope",
          "hurt",
          "plan",
          "roles",
          "schema",
          "sockets",
          "stances"},
         "companion");
    Require(Str(Get(doc, "schema"), "schema") == kRigSchema,
            "rig.schema",
            "unsupported companion schema");
    CheckSkeleton(jointPaths, joints);
    const auto world = WorldMatrices(joints);
    std::unordered_map<std::string, uint32_t> byPath;
    for (size_t i = 0; i < jointPaths.size(); ++i)
        byPath.emplace(jointPaths[i], static_cast<uint32_t>(i));

    RigGeometry g;
    g.plan = Parse(kPlans, Get(doc, "plan"), "plan");
    uint32_t caps = 0;
    for (const auto& c : Arr(Get(doc, "capabilities"), "capabilities", kCapabilities.size()))
        caps |= Parse(kCapabilities, c, "capability");
    g.capabilities = caps;

    // Roles.
    Lookup lookup;
    RigVisualBinding visual;
    const auto& roleList = Arr(Get(doc, "roles"), "roles", kMaxRoles);
    std::set<uint32_t> boundJoints;
    for (size_t i = 0; i < roleList.size(); ++i) {
        const auto& r = roleList[i];
        Keys(r,
             {"id",
              "importance",
              "local",
              "mass_ppm",
              "motor",
              "ordinal",
              "parent",
              "path",
              "side",
              "swing_deg",
              "twist_deg",
              "virtual"},
             {"id", "mass_ppm"},
             "role");
        RigRole role;
        role.id = Token(Get(r, "id"), "role id");
        Require(lookup.roles.emplace(role.id, i).second,
                "role.id",
                "role id " + role.id + " is repeated");
        role.side = r.contains("side") ? Parse(kSides, r["side"], "side") : RigSide::None;
        role.ordinal =
            r.contains("ordinal") ? static_cast<uint8_t>(Int(r["ordinal"], "ordinal", 0, 255)) : 0;
        role.isVirtual = r.contains("virtual") && Bool(r["virtual"], "virtual");
        role.swingMilliDeg = static_cast<int32_t>(
            std::llround(Num(r.value("swing_deg", Json(0)), "swing") * 1000.0));
        role.twistMilliDeg = static_cast<int32_t>(
            std::llround(Num(r.value("twist_deg", Json(0)), "twist") * 1000.0));
        role.importance =
            static_cast<uint8_t>(Int(r.value("importance", Json(0)), "importance", 0, 255));
        role.massPpm = I32(Get(r, "mass_ppm"), "mass");
        role.motorLimit = I32(r.value("motor", Json(0)), "motor");
        if (i == 0) {
            Require(
                !r.contains("parent"), "role.root", "the first role is the root and has no parent");
            role.parent = -1;
        } else {
            Require(r.contains("parent"), "role.parent", "role " + role.id + " needs a parent");
            const auto parent = lookup.roles.find(Str(r["parent"], "parent"));
            Require(parent != lookup.roles.end() && parent->second < i,
                    "role.parent",
                    "role " + role.id + " needs an earlier parent role");
            role.parent = static_cast<int16_t>(parent->second);
        }
        if (role.isVirtual) {
            Require(i != 0 && !r.contains("path") && r.contains("local"),
                    "role.virtual",
                    "a virtual role needs a parent and a local frame and no path");
            role.local = QuantizeFrame(
                AuthoredFrame(r["local"], "role frame", "frame.non_unit", true), "role frame");
        } else {
            Require(r.contains("path") && !r.contains("local"),
                    "role.path",
                    "a bound role needs a path and no local frame");
            const auto& path = Str(r["path"], "path");
            const auto joint = byPath.find(path);
            Require(joint != byPath.end(),
                    "binding.missing",
                    "role " + role.id + " binds " + path + ", which is not in the skeleton");
            Require(boundJoints.insert(joint->second).second,
                    "binding.duplicate",
                    "joint " + path + " is bound twice");
            if (i != 0) {
                const auto& parentRole = g.roles[static_cast<size_t>(role.parent)];
                Require(!parentRole.isVirtual,
                        "role.parent",
                        "role " + role.id + " cannot hang from a virtual role");
                uint32_t parentJoint = 0;
                for (const auto& b : visual.bindings)
                    if (b.role == static_cast<uint16_t>(role.parent))
                        parentJoint = b.joint;
                Require(IsAncestorJoint(joints, parentJoint, joint->second),
                        "binding.hierarchy",
                        "role " + role.id + " is not below its parent role in the skeleton");
            }
            visual.bindings.push_back(
                {static_cast<uint16_t>(i), joint->second, joints[joint->second].nameHash, path});
        }
        g.roles.push_back(std::move(role));
    }
    Require(!g.roles.empty(), "role.count", "a rig needs roles");
    {
        const auto frames = BoundRoleFrames(world, g.roles, visual.bindings);
        for (const auto& b : visual.bindings)
            g.roles[b.role].local = frames[b.role];
    }

    // Chains.
    for (const auto& c : Arr(Get(doc, "chains"), "chains", kMaxRigChains)) {
        Keys(c,
             {"extent", "id", "kind", "plane", "pole", "roles", "support"},
             {"id", "kind", "roles"},
             "chain");
        RigChain chain;
        chain.id = Token(Get(c, "id"), "chain id");
        Require(lookup.chains.emplace(chain.id, g.chains.size()).second,
                "chain.id",
                "chain id " + chain.id + " is repeated");
        chain.kind = Parse(kChainKinds, Get(c, "kind"), "chain kind");
        for (const auto& r : Arr(Get(c, "roles"), "chain roles", kMaxRoles))
            chain.roles.push_back(static_cast<uint16_t>(lookup.Role(r, "chain role")));
        Require(!chain.roles.empty(), "chain.empty", "chain " + chain.id + " has no roles");
        chain.effector = chain.roles.back();
        chain.support = c.contains("support") && Bool(c["support"], "support");
        if (c.contains("pole"))
            chain.pole = QuantizeVec(AuthoredUnit(c["pole"], "pole"), "pole");
        if (c.contains("plane")) {
            const auto& plane = c["plane"];
            Keys(plane, {"normal", "offset"}, {"normal", "offset"}, "plane");
            chain.planeNormal = QuantizeVec(AuthoredUnit(plane["normal"], "plane normal"), "plane");
            chain.planeOffset =
                QuantizeLength(Num(plane["offset"], "plane offset"), "plane offset");
        }
        chain.effectorExtent =
            QuantizeLength(Num(c.value("extent", Json(0.0)), "extent"), "extent");
        g.chains.push_back(std::move(chain));
    }

    // Sockets.
    for (const auto& s : Arr(Get(doc, "sockets"), "sockets", kMaxRigFrames)) {
        Keys(s,
             {"chain", "id", "kind", "local", "occupants", "role"},
             {"id", "kind", "local", "occupants", "role"},
             "socket");
        RigSocket socket;
        socket.id = Token(Get(s, "id"), "socket id");
        Require(lookup.sockets.emplace(socket.id, g.sockets.size()).second,
                "socket.id",
                "socket id " + socket.id + " is repeated");
        socket.kind = Parse(kSocketKinds, Get(s, "kind"), "socket kind");
        socket.role = static_cast<uint16_t>(lookup.Role(Get(s, "role"), "socket role"));
        socket.local = QuantizeFrame(
            AuthoredFrame(Get(s, "local"), "socket frame", "socket.non_orthonormal", false),
            "socket frame");
        uint32_t occupants = 0;
        for (const auto& o : Arr(Get(s, "occupants"), "occupants", kOccupants.size()))
            occupants |= Parse(kOccupants, o, "occupant");
        socket.occupants = static_cast<uint8_t>(occupants);
        if (s.contains("chain") && !s["chain"].is_null()) {
            const auto chain = lookup.chains.find(Str(s["chain"], "socket chain"));
            Require(chain != lookup.chains.end(),
                    "rig.reference",
                    "socket " + socket.id + " names an unknown chain");
            socket.chain = static_cast<int16_t>(chain->second);
        }
        g.sockets.push_back(std::move(socket));
    }

    // Stances, held shapes, hurt shapes, filter, gait, action paths, envelope.
    for (const auto& st : Arr(Get(doc, "stances"), "stances", kMaxRigStances)) {
        Keys(st, {"id", "shapes"}, {"id", "shapes"}, "stance");
        RigStance stance;
        stance.id = Token(Get(st, "id"), "stance id");
        for (const auto& shape : Arr(Get(st, "shapes"), "stance shapes", kMaxRigStructuralShapes))
            stance.shapes.push_back(AuthoredShape(shape, lookup, false));
        g.stances.push_back(std::move(stance));
    }
    if (doc.contains("held"))
        for (const auto& h : Arr(doc["held"], "held shapes", kMaxRigHeldShapes)) {
            Keys(h, {"shape", "socket"}, {"shape", "socket"}, "held shape");
            const auto socket = lookup.sockets.find(Str(Get(h, "socket"), "held socket"));
            Require(socket != lookup.sockets.end(),
                    "rig.reference",
                    "a held shape names an unknown socket");
            g.heldShapes.push_back({static_cast<uint16_t>(socket->second),
                                    AuthoredShape(Get(h, "shape"), lookup, false)});
        }
    for (const auto& shape : Arr(Get(doc, "hurt"), "hurt shapes", kMaxRigHurtShapes))
        g.hurtShapes.push_back(AuthoredShape(shape, lookup, true));
    if (doc.contains("filter")) {
        for (const auto& pair : Arr(doc["filter"], "self filter", kMaxRigFilterPairs)) {
            const auto& p = Arr(pair, "filter pair", 2);
            Require(p.size() == 2, "filter.pair", "a filter pair names two roles");
            auto a = static_cast<uint16_t>(lookup.Role(p[0], "filter role"));
            auto b = static_cast<uint16_t>(lookup.Role(p[1], "filter role"));
            if (a > b)
                std::swap(a, b);
            g.selfFilter.push_back({a, b});
        }
        std::sort(g.selfFilter.begin(), g.selfFilter.end());
    }
    if (doc.contains("gait"))
        for (const auto& group : Arr(doc["gait"], "gait groups", kMaxRigGaitGroups)) {
            Keys(group, {"id", "stride", "supports"}, {"id", "stride", "supports"}, "gait group");
            RigGaitGroup out;
            out.id = Token(Get(group, "id"), "gait id");
            out.stride = QuantizeLength(Num(Get(group, "stride"), "stride"), "stride");
            for (const auto& s : Arr(Get(group, "supports"), "gait supports", kMaxRigChains)) {
                Keys(s,
                     {"chain", "phase_ppm", "stance_ppm"},
                     {"chain", "phase_ppm", "stance_ppm"},
                     "gait support");
                const auto chain = lookup.chains.find(Str(Get(s, "chain"), "gait chain"));
                Require(chain != lookup.chains.end(),
                        "rig.reference",
                        "a gait support names an unknown chain");
                out.supports.push_back({static_cast<uint16_t>(chain->second),
                                        I32(Get(s, "phase_ppm"), "phase"),
                                        I32(Get(s, "stance_ppm"), "stance")});
            }
            g.gait.push_back(std::move(out));
        }
    if (doc.contains("action_paths"))
        g.actionPaths = U16List(doc["action_paths"], "action paths", kMaxRigActionPaths);
    {
        const auto& e = Get(doc, "envelope");
        Keys(e, {"height", "radius", "step"}, {"height", "radius", "step"}, "envelope");
        g.envelope = {QuantizeLength(Num(Get(e, "height"), "height"), "height"),
                      QuantizeLength(Num(Get(e, "radius"), "radius"), "radius"),
                      QuantizeLength(Num(Get(e, "step"), "step"), "step")};
    }

    Finalize(g);
    if (doc.contains("root_paths"))
        roots = RootDefinitions(doc["root_paths"], g);

    // Visual: masks and detail levels.
    if (doc.contains("visual")) {
        const auto& v = doc["visual"];
        Keys(v, {"lods", "masks"}, {}, "visual");
        if (v.contains("masks"))
            for (const auto& m : Arr(v["masks"], "masks", kMaxMasks)) {
                Keys(m, {"id", "roles"}, {"id", "roles"}, "mask");
                RigMask mask;
                mask.id = Token(Get(m, "id"), "mask id");
                for (const auto& r : Arr(Get(m, "roles"), "mask roles", kMaxRoles))
                    mask.roles.push_back(static_cast<uint16_t>(lookup.Role(r, "mask role")));
                std::sort(mask.roles.begin(), mask.roles.end());
                visual.masks.push_back(std::move(mask));
            }
        if (v.contains("lods"))
            for (const auto& l : Arr(v["lods"], "lods", kMaxLods)) {
                Keys(l, {"level", "retain"}, {"level", "retain"}, "lod");
                RigLod lod;
                lod.level = static_cast<uint8_t>(
                    Int(Get(l, "level"), "level", 1, static_cast<int64_t>(kMaxLods)));
                for (const auto& r : Arr(Get(l, "retain"), "retained roles", kMaxRoles))
                    lod.retainRoles.push_back(
                        static_cast<uint16_t>(lookup.Role(r, "retained role")));
                std::sort(lod.retainRoles.begin(), lod.retainRoles.end());
                lod.retainRoles.erase(std::unique(lod.retainRoles.begin(), lod.retainRoles.end()),
                                      lod.retainRoles.end());
                Require(RoleClosed(g, lod.retainRoles),
                        "lod.closure",
                        "a detail level must keep every ancestor and every protected role");
                lod.jointRemap = ComputeRemap(joints, visual.bindings, lod.retainRoles);
                visual.lods.push_back(std::move(lod));
            }
    }
    CheckVisual(g, visual, static_cast<uint32_t>(joints.size()));

    RigCompanion out;
    out.pins.jointCount = static_cast<uint32_t>(joints.size());
    out.pins.basisScalePpm = kRigUnit;
    out.pins.namesSha256 = NamesSha256(jointPaths, joints);
    out.pins.projectionSha256 = ProjectionSha256(joints);
    const auto assembled = Assemble(g, visual, out.pins);
    out.bytes = assembled.bytes;
    out.authoritySha256 = assembled.authoritySha256;
    out.visualSha256 = assembled.visualSha256;
    out.geometry = std::make_shared<const RigGeometry>(std::move(g));
    out.visual = std::make_shared<const RigVisualBinding>(std::move(visual));
    return out;
}

RigCompanion ReadImpl(std::string_view bytes) {
    const Json doc = ParseStrict(bytes, "rig.json");
    Keys(doc,
         {"authority", "authority_sha256", "pins", "schema", "version", "visual", "visual_sha256"},
         {"authority", "authority_sha256", "pins", "schema", "version", "visual", "visual_sha256"},
         "companion");
    Require(Str(Get(doc, "schema"), "schema") == kRigSchema,
            "rig.schema",
            "unsupported companion schema");
    Require(Int(Get(doc, "version"), "version", 0, 1000) == kRigVersion,
            "rig.version",
            "unsupported companion version");
    RigGeometry g = DecodeAuthority(Get(doc, "authority"));
    CheckStoredDerived(g);
    RigCompanion out;
    out.pins = DecodePins(Get(doc, "pins"));
    RigVisualBinding visual = DecodeVisual(Get(doc, "visual"));
    CheckVisual(g, visual, out.pins.jointCount);
    const auto assembled = Assemble(g, visual, out.pins);
    Require(Str(Get(doc, "authority_sha256"), "authority digest") == assembled.authoritySha256,
            "digest.authority",
            "the authority digest does not match the authority geometry");
    Require(Str(Get(doc, "visual_sha256"), "visual digest") == assembled.visualSha256,
            "digest.visual",
            "the visual digest does not match the visual binding and pins");
    Require(assembled.bytes == bytes, "rig.canonical", "the companion is not in canonical form");
    out.bytes = assembled.bytes;
    out.authoritySha256 = assembled.authoritySha256;
    out.visualSha256 = assembled.visualSha256;
    out.geometry = std::make_shared<const RigGeometry>(std::move(g));
    out.visual = std::make_shared<const RigVisualBinding>(std::move(visual));
    return out;
}

void VerifyImpl(const RigCompanion& c, const animation::SkinnedMeshAsset& mesh) {
    Require(c.geometry && c.visual, "rig.empty", "the companion is empty");
    const auto& joints = mesh.joints;
    Require(joints.size() == c.pins.jointCount,
            "pins.mismatch",
            "the mesh joint count differs from the pinned skeleton");
    Require(ProjectionSha256(joints) == c.pins.projectionSha256,
            "pins.mismatch",
            "the mesh skeleton differs from the one the companion was compiled against");
    std::unordered_set<uint32_t> hashes;
    for (const auto& j : joints)
        Require(hashes.insert(j.nameHash).second,
                "skeleton.hash_alias",
                "two joints share a name hash");
    for (size_t i = 0; i < joints.size(); ++i)
        Require(joints[i].parentIndex == -1 ||
                    (joints[i].parentIndex >= 0 && static_cast<size_t>(joints[i].parentIndex) < i),
                "skeleton.parent",
                "the mesh skeleton is not listed parent first");
    const auto& g = *c.geometry;
    const auto& v = *c.visual;
    CheckVisual(g, v, c.pins.jointCount);
    for (const auto& b : v.bindings) {
        for (const auto& lod : mesh.lods) {
            Require(std::ranges::binary_search(lod.slots, b.joint),
                    "lod.binding",
                    "a skin palette lost a bound gameplay frame");
        }
        Require(joints[b.joint].nameHash == b.nameHash,
                "binding.hash",
                "a bound joint name hash differs from the mesh");
        if (b.role != 0)
            Require(IsAncestorJoint(
                        joints,
                        [&] {
                            for (const auto& p : v.bindings)
                                if (p.role == static_cast<uint16_t>(g.roles[b.role].parent))
                                    return p.joint;
                            return b.joint;
                        }(),
                        b.joint),
                    "binding.hierarchy",
                    "a bound role is not below its parent role in the mesh skeleton");
    }
    const auto frames = BoundRoleFrames(WorldMatrices(joints), g.roles, v.bindings);
    const auto close = [](int32_t a, int32_t b) {
        return std::abs(int64_t(a) - b) <= 2;
    };
    for (const auto& b : v.bindings) {
        const auto& have = frames[b.role];
        const auto& want = g.roles[b.role].local;
        Require(
            close(have.position.x, want.position.x) && close(have.position.y, want.position.y) &&
                close(have.position.z, want.position.z) &&
                close(have.rotation.x, want.rotation.x) &&
                close(have.rotation.y, want.rotation.y) &&
                close(have.rotation.z, want.rotation.z) && close(have.rotation.w, want.rotation.w),
            "binding.frame",
            "role " + g.roles[b.role].id + " rest frame differs from the mesh skeleton");
    }
    for (const auto& lod : v.lods)
        Require(ComputeRemap(joints, v.bindings, lod.retainRoles) == lod.jointRemap,
                "lod.remap",
                "a detail level remap differs from the mesh skeleton");
}

} // namespace

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

std::string Sha256Hex(std::string_view bytes) {
    return HexSha(bytes);
}

std::string NamesSha256(const std::vector<std::string>& jointPaths,
                        const std::vector<Lms2Joint>& joints) {
    std::string text;
    for (size_t i = 0; i < joints.size() && i < jointPaths.size(); ++i)
        text += std::to_string(i) + '\t' + std::to_string(joints[i].parentIndex) + '\t' +
                jointPaths[i] + '\n';
    return HexSha(text);
}

std::string ProjectionSha256(const std::vector<Lms2Joint>& joints) {
    static_assert(sizeof(Lms2Joint) == 112);
    return HexSha(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(joints.data()),
                                           joints.size() * sizeof(Lms2Joint)));
}

bool CompileRigCompanion(std::string_view authoredJson,
                         const std::vector<std::string>& jointPaths,
                         const std::vector<Lms2Joint>& joints,
                         RigCompanion& out,
                         RigError& error,
                         std::vector<RootPathSourceEntry>* rootPaths) {
    try {
        std::vector<RootPathSourceEntry> roots;
        out = CompileImpl(authoredJson, jointPaths, joints, roots);
        if (rootPaths)
            *rootPaths = std::move(roots);
        return true;
    } catch (const Refusal& r) {
        error = {r.rule, r.message};
        return false;
    }
}

bool ReadRigCompanion(std::string_view bytes, RigCompanion& out, RigError& error) {
    try {
        out = ReadImpl(bytes);
        return true;
    } catch (const Refusal& r) {
        error = {r.rule, r.message};
        return false;
    }
}

bool VerifyRigProjection(const RigCompanion& companion,
                         const animation::SkinnedMeshAsset& mesh,
                         RigError& error) {
    try {
        VerifyImpl(companion, mesh);
        return true;
    } catch (const Refusal& r) {
        error = {r.rule, r.message};
        return false;
    }
}

namespace {

bool SafeFileName(const std::string& name) {
    return !name.empty() && name.size() <= 128 && name[0] != '.' &&
           std::all_of(name.begin(), name.end(), [](unsigned char c) {
               return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                      c == '_' || c == '-' || c == '.' || c == ' ';
           });
}

Json EncodeFile(const RigGenerationFile& f) {
    return Json{{"bytes", f.bytes}, {"file", f.file}, {"sha256", f.sha256}};
}

RigGenerationFile DecodeFile(const Json& j, bool companion) {
    if (companion)
        Keys(j,
             {"authority_sha256", "bytes", "file", "sha256", "visual_sha256"},
             {"authority_sha256", "bytes", "file", "sha256", "visual_sha256"},
             "manifest file");
    else
        Keys(j, {"bytes", "file", "sha256"}, {"bytes", "file", "sha256"}, "manifest file");
    RigGenerationFile f;
    f.file = Str(Get(j, "file"), "file");
    Require(SafeFileName(f.file), "manifest.path", "manifest file name is not a plain file name");
    f.bytes = static_cast<uint64_t>(
        Int(Get(j, "bytes"), "bytes", 0, static_cast<int64_t>(kMaxFileBytes)));
    f.sha256 = Str(Get(j, "sha256"), "sha256");
    Require(IsHexDigest(f.sha256), "manifest.digest", "manifest digest is not a lowercase sha256");
    return f;
}

std::string ReadFileChecked(const std::filesystem::path& dir, const RigGenerationFile& f) {
    const auto path = dir / Luminumbra::Filesystem::PathFromUtf8(f.file);
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    Require(!ec, "generation.missing", "generation file " + f.file + " is missing");
    Require(size == f.bytes && size <= kMaxFileBytes,
            "generation.digest",
            "generation file " + f.file + " has the wrong size");
    std::ifstream in(path, std::ios::binary);
    std::string data;
    Require(Luminumbra::Filesystem::ReadExactImage(in, size, data),
            "generation.missing",
            "generation file " + f.file + " is unreadable");
    Require(HexSha(data) == f.sha256,
            "generation.digest",
            "generation file " + f.file + " does not match its digest");
    return data;
}

} // namespace

std::string BuildRigManifest(const RigGenerationFile& mesh,
                             const std::vector<RigGenerationFile>& clips,
                             const RigGenerationFile& companionFile,
                             const RigCompanion& companion,
                             std::string_view sourceSha256,
                             std::string_view rigSourceSha256,
                             const std::vector<RigRootFile>& rootPaths) {
    auto sorted = clips;
    std::sort(
        sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.file < b.file; });
    Json clipList = Json::array();
    for (const auto& c : sorted)
        clipList.push_back(EncodeFile(c));
    Json roots = Json::array();
    for (const auto& [source, file] : rootPaths) {
        Json knots = Json::array();
        for (const auto& [tick, at] : source.knots)
            knots.push_back({tick, at.x, at.y, at.z, at.yaw});
        Json definition{
            {"action_path", source.actionPath}, {"loop", source.loop}, {"knots", knots}};
        if (!source.clip.empty())
            definition["clip"] = source.clip;
        Json entry = EncodeFile(file);
        entry["definition"] = std::move(definition);
        roots.push_back(std::move(entry));
    }
    Json companionJson = EncodeFile(companionFile);
    companionJson["authority_sha256"] = companion.authoritySha256;
    companionJson["visual_sha256"] = companion.visualSha256;
    return Json{{"clips", clipList},
                {"companion", companionJson},
                {"mesh", EncodeFile(mesh)},
                {"rig_source_sha256", std::string(rigSourceSha256)},
                {"root_paths", roots},
                {"schema", kRigManifestSchema},
                {"source_sha256", std::string(sourceSha256)},
                {"version", kRigManifestVersion}}
        .dump();
}

bool VerifyRigGeneration(const std::filesystem::path& manifestPath,
                         RigGeneration& out,
                         RigError& error,
                         animation::AnimDecodeBudget clipBudget) {
    try {
        std::error_code ec;
        const auto size = std::filesystem::file_size(manifestPath, ec);
        Require(!ec && size <= kMaxJsonBytes,
                "manifest.missing",
                "the generation manifest is missing or too large");
        std::ifstream in(manifestPath, std::ios::binary);
        std::string text;
        Require(Luminumbra::Filesystem::ReadExactImage(in, size, text),
                "manifest.missing",
                "manifest changed during read");
        const Json doc = ParseStrict(text, "manifest.json");
        Require(Str(Get(doc, "schema"), "schema") == kRigManifestSchema &&
                    Int(Get(doc, "version"), "version", 0, 1000) == kRigManifestVersion,
                "manifest.schema",
                "unsupported manifest schema");
        Keys(doc,
             {"clips",
              "companion",
              "mesh",
              "rig_source_sha256",
              "root_paths",
              "schema",
              "source_sha256",
              "version"},
             {"clips",
              "companion",
              "mesh",
              "rig_source_sha256",
              "root_paths",
              "schema",
              "source_sha256",
              "version"},
             "manifest");
        Require(IsHexDigest(Str(Get(doc, "source_sha256"), "source digest")) &&
                    IsHexDigest(Str(Get(doc, "rig_source_sha256"), "rig source digest")),
                "manifest.digest",
                "manifest source digests are malformed");
        const auto dir = manifestPath.parent_path();
        const auto meshFile = DecodeFile(Get(doc, "mesh"), false);
        const auto companionFile = DecodeFile(Get(doc, "companion"), true);
        Require(companionFile.bytes <= kMaxJsonBytes,
                "generation.digest",
                "the companion exceeds the document limit");
        std::vector<RigGenerationFile> clips;
        std::set<std::string> names{meshFile.file, companionFile.file};
        uint64_t clipBytes = 0;
        for (const auto& c : Arr(Get(doc, "clips"), "clips", 256)) {
            clips.push_back(DecodeFile(c, false));
            clipBytes += clips.back().bytes;
            Require(clipBytes <= clipBudget.remaining,
                    "generation.clip",
                    "aggregate clip size exceeds budget");
            Require(names.insert(clips.back().file).second,
                    "manifest.path",
                    "a manifest file is listed twice");
        }
        Require(
            names.size() == clips.size() + 2, "manifest.path", "a manifest file is listed twice");
        Json definitions = Json::array();
        std::vector<RigGenerationFile> roots;
        for (auto entry : Arr(Get(doc, "root_paths"), "root paths", kMaxRootPaths)) {
            definitions.push_back(Get(entry, "definition"));
            entry.erase("definition");
            roots.push_back(DecodeFile(entry, false));
            Require(roots.back().bytes <= kMaxJsonBytes,
                    "generation.digest",
                    "a root path file exceeds the document limit");
            Require(names.insert(roots.back().file).second,
                    "manifest.path",
                    "a root path file is listed twice");
        }
        RigGeneration generation;
        // Everything above is a parse step. Everything below checks the files a complete
        // generation must hold, so a late failure never looks like a parse failure.
        ReadFileChecked(dir, meshFile);
        for (const auto& c : clips)
            ReadFileChecked(dir, c);
        const auto companionBytes = ReadFileChecked(dir, companionFile);
        Require(animation::LoadSkinnedMeshAsset(
                    dir / Luminumbra::Filesystem::PathFromUtf8(meshFile.file), generation.mesh),
                "generation.mesh",
                "the generation mesh does not load");
        for (const auto& c : clips) {
            animation::AnimClipAsset clip;
            Require(animation::LoadAnimClipAsset(dir / Luminumbra::Filesystem::PathFromUtf8(c.file),
                                                 clip,
                                                 generation.mesh.joints.size(),
                                                 &clipBudget),
                    "generation.clip",
                    "generation clip " + c.file + " does not load");
        }
        generation.clipCount = clips.size();
        generation.companion = ReadImpl(companionBytes);
        Require(Str(doc["companion"]["authority_sha256"], "authority digest") ==
                        generation.companion.authoritySha256 &&
                    Str(doc["companion"]["visual_sha256"], "visual digest") ==
                        generation.companion.visualSha256,
                "generation.digest",
                "the manifest digests differ from the companion");
        VerifyImpl(generation.companion, generation.mesh);
        const auto sources = RootDefinitions(definitions, *generation.companion.geometry);
        const auto stem = Luminumbra::Filesystem::GenericUtf8PathString(
            Luminumbra::Filesystem::PathFromUtf8(meshFile.file).stem());
        for (size_t i = 0; i < sources.size(); ++i) {
            const auto& source = sources[i];
            const auto& file = roots[i];
            Require(file.file == stem + ".root_path_" + std::to_string(source.actionPath) + ".json",
                    "manifest.path",
                    "root path file does not match its action");
            RootPathError pathError;
            BakedRootPath baked;
            RootPath expected;
            if (!ReadBakedRootPath(ReadFileChecked(dir, file), baked, pathError) ||
                !RootPathFromKnots(
                    source.actionPath, source.loop, source.knots, expected, pathError))
                Refuse(pathError.rule.c_str(), pathError.message);
            Require(baked.path == expected && baked.clip == source.clip &&
                        baked.authoritySha256 == generation.companion.authoritySha256,
                    "root.baked",
                    "baked root path differs from the rig manifest");
            if (!source.clip.empty()) {
                const auto name = stem + "." + source.clip + ".lanim";
                Require(std::any_of(clips.begin(),
                                    clips.end(),
                                    [&](const auto& clip) {
                                        return clip.file == name && clip.sha256 == baked.clipSha256;
                                    }),
                        "root.baked",
                        "root path does not bind its stripped clip");
            }
            generation.rootPaths.push_back(std::move(baked));
        }
        out = std::move(generation);
        return true;
    } catch (const Refusal& r) {
        error = {r.rule, r.message};
        return false;
    }
}

} // namespace luminumbra::body
