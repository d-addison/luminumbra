#include "ActionSet.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <map>
#include <set>
#include <stdexcept>
#include <tuple>
#include <utility>

namespace luminumbra::animation {
namespace {

using Json = nlohmann::json;

void Require(bool condition, const char* message) {
    if (!condition) {
        throw std::invalid_argument(message);
    }
}

Json Parse(std::string_view text) {
    std::vector<std::set<std::string>> keys;
    return Json::parse(
        text.begin(), text.end(), [&](int depth, Json::parse_event_t event, const Json& value) {
            Require(depth <= 16, "excessive action nesting");
            if (event == Json::parse_event_t::object_start) {
                keys.emplace_back();
            } else if (event == Json::parse_event_t::key) {
                Require(keys.back().insert(value.get<std::string>()).second,
                        "duplicate action field");
            } else if (event == Json::parse_event_t::object_end) {
                keys.pop_back();
            }
            return true;
        });
}

void Fields(const Json& value, std::initializer_list<const char*> fields) {
    Require(value.is_object() && value.size() == fields.size() &&
                std::ranges::all_of(fields, [&](const char* key) { return value.contains(key); }),
            "unexpected or missing action fields");
}

std::string Id(const Json& value) {
    auto id = value.get<std::string>();
    Require(!id.empty() && id.size() <= kMaxActionIdBytes &&
                std::ranges::all_of(id,
                                    [](char c) {
                                        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                                               c == '_';
                                    }),
            "invalid action id");
    return id;
}

uint32_t Number(const Json& value, uint32_t limit) {
    Require(value.is_number_unsigned() && value.get<uint64_t>() <= limit,
            "invalid action rate or frame");
    return value.get<uint32_t>();
}

template<size_t N>
std::array<float, N> Vector(const Json& value) {
    Require(value.is_array() && value.size() == N, "wrong action vector length");
    std::array<float, N> result{};
    for (size_t i = 0; i < N; ++i) {
        Require(value.at(i).is_number(), "expected action number");
        result[i] = value.at(i).get<float>();
        Require(std::isfinite(result[i]), "non-finite action value");
    }
    return result;
}

template<size_t N>
std::vector<std::array<float, N>> Curve(const Json& keys, const ActionClip& row) {
    Require(keys.is_array() && keys.size() <= 4096, "invalid action curve");
    std::vector<std::array<float, N>> result;
    for (const auto& key : keys) {
        const auto point = Vector<N>(key);
        Require(Number(key.at(0), row.last) >= row.first &&
                    (result.empty() || point[0] > result.back()[0]),
                "unordered or out-of-range curve");
        result.push_back(point);
    }
    return result;
}

ActionSocket
Socket(const Json& value, const body::RigGeometry& rig, const BodyRoleMap& roles, bool grip) {
    const auto id = value.get<std::string>();
    const auto it = std::ranges::find(rig.sockets, id, &body::RigSocket::id);
    Require(it != rig.sockets.end() && roles.roleJoint.at(it->role) >= 0 &&
                (!grip || it->kind == body::SocketKind::Grip),
            "missing or unbound action socket");
    const auto& p = it->local.position;
    const auto& q = it->local.rotation;
    const auto convert = [](int32_t v) {
        return static_cast<float>(v) / static_cast<float>(body::kRigUnit);
    };
    return {id,
            static_cast<size_t>(roles.roleJoint.at(it->role)),
            {convert(p.x), convert(p.y), convert(p.z)},
            BodyQuatNormalize({convert(q.x), convert(q.y), convert(q.z), convert(q.w)})};
}

std::vector<uint8_t> ProtectedRoles(const body::RigGeometry& rig, const BodyRoleMap& roles) {
    std::vector<uint8_t> protectedRole(roles.roleIds.size(), 0);
    protectedRole.front() = 1;
    for (const auto& chain : rig.chains) {
        if (chain.support) {
            for (int j = chain.effector; j >= 0; j = rig.roles[static_cast<size_t>(j)].parent) {
                protectedRole[static_cast<size_t>(j)] = 1;
            }
            protectedRole.at(chain.effector) = 2;
        }
    }
    // Toes and other mapped children below a support chain belong to the gait too.
    for (size_t i = 1; i < rig.roles.size(); ++i) {
        const auto parent = rig.roles[i].parent;
        if (parent >= 0 && protectedRole[static_cast<size_t>(parent)] == 2) {
            protectedRole[i] = 2;
        }
    }
    return protectedRole;
}

BodyMask Mask(const Json& spec,
              const ActionClip& row,
              const std::vector<uint8_t>& protectedRole,
              const BodyRoleMap& roles,
              const Skeleton& skeleton) {
    const size_t count = skeleton.joints.size();
    if (row.full) {
        Require(spec == "full", "expected full action mask");
        BodyMask result;
        result.weights.assign(count, 1.0f);
        // Leave the model and any helpers above the semantic root with locomotion.
        for (auto j = skeleton.joints[row.root].parentIndex; j >= 0;
             j = skeleton.joints[static_cast<size_t>(j)].parentIndex) {
            result.weights[static_cast<size_t>(j)] = 0;
        }
        return result;
    }
    Require(spec.is_object() && !spec.empty(), "expected weighted upper action mask");
    body::RigMask selected;
    std::vector<float> weights(count, -1.0f);
    for (const auto& [name, value] : spec.items()) {
        const auto found = std::ranges::find(roles.roleIds, name);
        const auto role = static_cast<size_t>(found - roles.roleIds.begin());
        Require(found != roles.roleIds.end() && roles.roleJoint[role] >= 0 &&
                    !protectedRole[role] && value.is_number(),
                "upper mask contains unknown, virtual or supporting role");
        const float weight = value.get<float>();
        Require(weight > 0 && weight <= 1, "invalid upper mask weight");
        selected.roles.push_back(static_cast<uint16_t>(role));
        weights[static_cast<size_t>(roles.roleJoint[role])] = weight;
    }
    BodyMask result;
    Require(BuildBodyMask(selected, roles, skeleton, result), "invalid action mask");
    for (size_t j = 0; j < count; ++j) {
        if (result.weights[j] > 0) {
            const auto parent = skeleton.joints[j].parentIndex;
            result.weights[j] =
                weights[j] > 0 ? weights[j] : result.weights.at(static_cast<size_t>(parent));
        }
    }
    Require(result.weights[row.grip.joint] == 1, "upper mask must cover the grip");
    return result;
}

void ReadCurves(const Json& value, ActionClip& row, bool extended) {
    row.camera = Curve<4>(value.at("camera"), row);
    for (const auto& key : row.camera) {
        Require(std::abs(key[1]) <= 2 && std::abs(key[2]) <= 2 && std::abs(key[3]) <= 1.5f,
                "camera curve exceeds kick or roll limit");
    }
    const auto response = Vector<3>(value.at("response"));
    Require(response[0] >= 0 && response[1] >= 0 && response[2] >= 0, "invalid action response");
    row.stiffness = response[0];
    row.damping = response[1];
    row.limitMetres = response[2];
    const auto& pivots = value.at("pivots");
    Require(pivots.is_array() && pivots.size() <= (extended ? kMaxActionPivots : 3),
            "invalid pivot count");
    for (const auto& entry : pivots) {
        ActionPivot pivot;
        if (extended && entry.contains("motion")) {
            Fields(entry, {"id", "parent", "point_m", "axis", "keys", "motion"});
            const auto motion = Id(entry.at("motion"));
            Require(motion == "rotate" || motion == "translate", "invalid pivot motion");
            pivot.translate = motion == "translate";
        } else {
            Fields(entry, {"id", "parent", "point_m", "axis", "keys"});
        }
        pivot.id = Id(entry.at("id"));
        Require(std::ranges::find(row.pivots, pivot.id, &ActionPivot::id) == row.pivots.end(),
                "duplicate pivot id");
        if (!entry.at("parent").is_null()) {
            const auto parent =
                std::ranges::find(row.pivots, Id(entry.at("parent")), &ActionPivot::id);
            Require(parent != row.pivots.end(), "pivot parent must precede child");
            pivot.parent = static_cast<int>(parent - row.pivots.begin());
        }
        pivot.point = Vector<3>(entry.at("point_m"));
        pivot.axis = Vector<3>(entry.at("axis"));
        const auto& axis = pivot.axis;
        Require(std::abs(axis[0] * axis[0] + axis[1] * axis[1] + axis[2] * axis[2] - 1) < 1e-4f,
                "pivot needs unit axis");
        pivot.keys = Curve<2>(entry.at("keys"), row);
        if (!pivot.keys.empty()) {
            pivot.minValue = pivot.keys.front()[1];
            pivot.maxValue = pivot.keys.front()[1];
            for (const auto& key : pivot.keys) {
                pivot.minValue = std::min(pivot.minValue, key[1]);
                pivot.maxValue = std::max(pivot.maxValue, key[1]);
            }
        }
        row.pivots.push_back(std::move(pivot));
    }
    if (extended) {
        const auto& tip = value.at("tip");
        Fields(tip, {"point_m", "pivot"});
        row.tip.emplace();
        row.tip->point = Vector<3>(tip.at("point_m"));
        if (!tip.at("pivot").is_null()) {
            const auto pivot = std::ranges::find(row.pivots, Id(tip.at("pivot")), &ActionPivot::id);
            Require(pivot != row.pivots.end(), "missing tip pivot");
            row.tip->pivot = static_cast<int>(pivot - row.pivots.begin());
        }
    }
}

void ReadMarkers(const Json& markers, ActionClip& row, bool extended) {
    Require(markers.is_array() && markers.size() <= kMaxActionMarkers, "invalid marker count");
    constexpr auto names = std::to_array<std::string_view>({"hit", "link", "sound", "flame"});
    for (const auto& value : markers) {
        std::string name;
        if (extended && value.contains("name")) {
            Fields(value, {"frame", "kind", "name"});
            name = Id(value.at("name"));
        } else {
            Fields(value, {"frame", "kind"});
        }
        const auto frame = Number(value.at("frame"), row.last);
        const auto kind = Id(value.at("kind"));
        const auto it = std::ranges::find(names, std::string_view(kind));
        Require(it != names.end() && frame >= row.first &&
                    (row.markers.empty() || frame >= row.markers.back().frame),
                "unknown, unordered or out-of-range action marker");
        const ActionMarker marker{frame, static_cast<ActionEvent>(it - names.begin()), name};
        Require(std::ranges::find(row.markers, marker) == row.markers.end(), "duplicate marker");
        row.markers.push_back(marker);
    }
}

auto Key(const ActionClip& row) {
    return std::tuple{
        std::string_view(row.item), std::string_view(row.action), row.style, row.full};
}

Pose ContactPose(const ActionClip& row, const Skeleton& skeleton, uint32_t frame) {
    const auto base = MakeBindPose(skeleton);
    auto target =
        SamplePose(skeleton, *row.clip, static_cast<float>(frame) / static_cast<float>(row.rate));
    Pose result;
    Require(ApplyActionLayer(row, base, target, result), "invalid action contact pose");
    return result;
}

void CheckContacts(const ActionClip& first, const ActionClip& other, const Skeleton& skeleton) {
    for (const auto& marker : first.markers) {
        if (marker.kind != ActionEvent::Hit) {
            continue;
        }
        const auto a = ContactPose(first, skeleton, marker.frame);
        const auto b = ContactPose(other, skeleton, marker.frame);
        for (const auto joint : {first.grip.joint, first.contact.joint}) {
            std::array<float, 16> left{};
            std::array<float, 16> right{};
            Require(ComputeJointMatrix(skeleton, a, joint, left.data()) &&
                        ComputeJointMatrix(skeleton, b, joint, right.data()),
                    "missing contact joint");
            for (size_t i = 0; i < left.size(); ++i) {
                Require(std::abs(left[i] - right[i]) <= 1e-5f, "styles disagree at contact");
            }
        }
    }
}

void CheckVariants(const ActionSet& set, const Skeleton& skeleton) {
    for (const auto& row : set.clips) {
        const auto* upper = set.Find(row.item, row.action, ActionStyle::Realistic, false);
        const auto* twin = set.Find(row.item, row.action, ActionStyle::Realistic, row.full);
        Require(upper && twin && set.Find(row.item, row.action, ActionStyle::Animated, row.full) &&
                    set.Find(row.item, row.action, row.style, !row.full),
                "missing action variant");
        Require(upper->first == row.first && upper->last == row.last && upper->rate == row.rate &&
                    upper->markers == row.markers && upper->grip == row.grip &&
                    upper->contact == row.contact && upper->tip == row.tip &&
                    upper->pivots == row.pivots && twin->mask.weights == row.mask.weights,
                "action timing, masks or contact geometry disagree");
        if (row.style == ActionStyle::Animated) {
            CheckContacts(*twin, row, skeleton);
        }
    }
}

} // namespace

float ActionPivot::Sample(float frame) const {
    if (keys.empty()) {
        return 0;
    }
    const auto next = std::ranges::lower_bound(keys, frame, {}, [](const auto& k) { return k[0]; });
    if (next == keys.begin()) {
        return keys.front()[1];
    }
    if (next == keys.end()) {
        return keys.back()[1];
    }
    const auto& a = *(next - 1);
    const auto& b = *next;
    return std::lerp(a[1], b[1], (frame - a[0]) / (b[0] - a[0]));
}

bool ApplyActionLayer(
    const ActionClip& row, const Pose& base, Pose& sample, Pose& out, Pose* scratch) {
    if (row.root >= base.joints.size() || base.joints.size() != sample.joints.size()) {
        return false;
    }
    if (row.full) {
        std::copy_n(base.joints[row.root].translation, 3, sample.joints[row.root].translation);
    }
    const auto layers = std::to_array<BodyPoseLayer>(
        {{BodyLayerKind::Override, &sample, nullptr, &row.mask, 1.0f}});
    return EvaluateBodyLayers(base, layers, out, nullptr, nullptr, scratch);
}

const ActionClip* ActionSet::Find(std::string_view item,
                                  std::string_view action,
                                  ActionStyle style,
                                  bool full) const {
    const auto key = std::tuple{item, action, style, full};
    const auto it = std::ranges::lower_bound(clips, key, {}, Key);
    return it != clips.end() && Key(*it) == key ? &*it : nullptr;
}

ActionSet ReadActionSet(std::string_view text,
                        std::string_view manifestSha256,
                        const body::RigCompanion& rig,
                        const Skeleton& skeleton,
                        std::span<const NamedActionSource> sources) {
    const auto doc = Parse(text);
    if (manifestSha256.empty()) {
        Fields(doc, {"schema", "entries"});
    } else {
        Fields(doc, {"schema", "entries", "manifest_sha256"});
        Require(doc.at("manifest_sha256").get<std::string>() == manifestSha256,
                "stale action generation");
    }
    const bool extended = doc.at("schema") == "luminumbra.actions.v2";
    Require(extended || doc.at("schema") == "luminumbra.actions.v1", "unknown action schema");
    const auto& entries = doc.at("entries");
    Require(entries.is_array() && !entries.empty() && entries.size() <= 256,
            "invalid action entry count");
    BodyRoleMap roles;
    Require(rig.geometry && rig.visual &&
                BuildBodyRoleMap(*rig.geometry, *rig.visual, skeleton.joints.size(), roles) &&
                !roles.roleJoint.empty() && roles.roleJoint.front() >= 0,
            "missing action role bindings");
    ActionSet result;
    result.manifestSha256 = manifestSha256;
    const auto protectedRole = ProtectedRoles(*rig.geometry, roles);
    body::RigMask nonSupport;
    for (size_t role = 0; role < roles.roleJoint.size(); ++role) {
        if (roles.roleJoint[role] >= 0 && !protectedRole[role]) {
            nonSupport.roles.push_back(static_cast<uint16_t>(role));
        }
    }
    if (!nonSupport.roles.empty()) {
        Require(BuildBodyMask(nonSupport, roles, skeleton, result.upperBody),
                "invalid action upper body mask");
    } else {
        result.upperBody.weights.assign(skeleton.joints.size(), 0.0f);
    }
    std::map<std::string, std::shared_ptr<AnimationClip>> loaded;
    for (const auto& value : entries) {
        constexpr auto fields = std::to_array<std::string_view>({"item",
                                                                 "action",
                                                                 "style",
                                                                 "variant",
                                                                 "clip",
                                                                 "rate",
                                                                 "first",
                                                                 "last",
                                                                 "mask",
                                                                 "grip",
                                                                 "contact",
                                                                 "pivots",
                                                                 "camera",
                                                                 "response",
                                                                 "markers"});
        Require(value.is_object() && value.size() == fields.size() + (extended ? 1u : 0u) &&
                    (!extended || value.contains("tip")) &&
                    std::ranges::all_of(fields, [&](auto field) { return value.contains(field); }),
                "unexpected or missing action fields");
        ActionClip row;
        row.item = Id(value.at("item"));
        row.action = Id(value.at("action"));
        const auto style = Id(value.at("style"));
        Require(style == "realistic" || style == "animated", "unknown action style");
        row.style = style == "realistic" ? ActionStyle::Realistic : ActionStyle::Animated;
        const auto variant = Id(value.at("variant"));
        Require(variant == "upper" || variant == "full", "unknown action variant");
        row.full = variant == "full";
        row.name = value.at("clip").get<std::string>();
        auto& clip = loaded[row.name];
        if (!clip) {
            const auto source = std::ranges::find(sources, row.name, &NamedActionSource::name);
            Require(source != sources.end() && source->asset && !source->asset->tracks.empty(),
                    "missing action clip");
            clip = std::make_shared<AnimationClip>(BuildClip(*source->asset));
            BindClip(skeleton, *clip);
            for (const auto& track : clip->tracks) {
                Require(track.targetType == AnimTargetType::Weights ||
                            (track.jointIndex >= 0 &&
                             track.interpolation != AnimInterpolation::LegacyLinear),
                        "unbound or legacy action track");
            }
        }
        row.clip = clip;
        row.rate = Number(value.at("rate"), 480);
        row.last = Number(value.at("last"), 28800);
        row.first = Number(value.at("first"), row.last);
        Require(row.rate > 0 && row.first < row.last && row.last - row.first <= 60 * row.rate &&
                    static_cast<float>(row.last) <=
                        clip->duration * static_cast<float>(row.rate) + 0.001f,
                "action frame range outside clip");
        row.root = static_cast<size_t>(roles.roleJoint.front());
        row.grip = Socket(value.at("grip"), *rig.geometry, roles, true);
        row.contact = Socket(value.at("contact"), *rig.geometry, roles, false);
        row.mask = Mask(value.at("mask"), row, protectedRole, roles, skeleton);
        ReadMarkers(value.at("markers"), row, extended);
        ReadCurves(value, row, extended);
        result.clips.push_back(std::move(row));
    }
    std::ranges::sort(result.clips, {}, Key);
    Require(std::ranges::adjacent_find(result.clips, {}, Key) == result.clips.end(),
            "duplicate action variant");
    CheckVariants(result, skeleton);
    return result;
}

} // namespace luminumbra::animation
