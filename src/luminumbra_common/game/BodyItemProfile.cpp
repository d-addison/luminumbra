#include "body/BodyAim.h"

#include "animation/RigCompanion.h"

#include <algorithm>
#include <cstdlib>

namespace luminumbra::body {
namespace {

bool Valid(const AimTuning& t) {
    return t.raise_ticks && t.lower_ticks && t.turn_ppm > 0 && t.turn_ppm <= kRigUnit &&
           t.correction_ppm > 0 && t.correction_ppm <= kRigUnit && t.retention_ppm >= 0 &&
           t.retention_ppm < kRigUnit && t.reference_mass_g > 0 && t.lag_limit >= 0 &&
           t.lag_limit <= 3 * 256 && t.lowered_sway >= 0 && t.lowered_sway <= 3 * 256 &&
           t.raised_sway >= 0 && t.raised_sway <= t.lowered_sway && t.period_ticks >= 4 &&
           t.kick_pitch >= 0 && t.kick_pitch <= kLookDeltaMax && t.kick_yaw >= 0 &&
           t.kick_yaw <= kLookDeltaMax && t.decay_ppm >= 0 && t.decay_ppm < kRigUnit;
}

std::string Digest(const AimItem& item, std::uint16_t sight) {
    std::string bytes = "luminumbra.body_item.v1";
    bytes += item.profile_digest;
    const auto append = [&](std::uint64_t value) {
        for (unsigned i = 0; i < 8; ++i)
            bytes.push_back(static_cast<char>((value >> (8 * i)) & 255));
    };
    append(item.type);
    append(item.grip.primary);
    append(item.grip.support.value_or(UINT16_MAX));
    append(item.grip.mass_g);
    append(item.grip.moment_g_mm2);
    append(sight);
    const auto& t = item.tuning;
    for (int value : {int(t.raise_ticks),
                      int(t.lower_ticks),
                      t.turn_ppm,
                      t.correction_ppm,
                      t.retention_ppm,
                      t.reference_mass_g,
                      t.lag_limit,
                      t.lowered_sway,
                      t.raised_sway,
                      int(t.period_ticks),
                      t.kick_pitch,
                      t.kick_yaw,
                      t.decay_ppm})
        append(static_cast<std::uint64_t>(value));
    return Sha256Hex(bytes);
}

bool SocketAllowed(const ResolvedFeature& feature, std::uint16_t slot) {
    return std::binary_search(feature.sockets.begin(), feature.sockets.end(), slot);
}

} // namespace

std::shared_ptr<const AimItem> CompileAimItem(const BodyProfile& profile,
                                              const RigGeometry& rig,
                                              std::uint32_t type,
                                              const GripSpec& grip,
                                              std::uint16_t sight,
                                              const AimTuning& tuning) {
    const auto* hands = BodyHands::Select(profile);
    const auto* ads = AimFeature(profile);
    if (!type || !Valid(tuning) || !ads || !hands || !MotionPreset(profile) ||
        !(profile.capabilities & kCapView) || profile.authority_sha256.size() != 64 ||
        !CanCarry(profile, {}, grip.mass_g) || sight >= rig.sockets.size() ||
        !SocketAllowed(*ads, sight) || !SocketAllowed(*hands, grip.primary) ||
        (grip.support && !SocketAllowed(*hands, *grip.support)))
        return {};
    GripBinding binding;
    WorkCounter solids;
    if (CompileGrip(rig, grip, binding, solids) != SweepFault::None ||
        rig.sockets[grip.primary].kind != SocketKind::Grip)
        return {};
    const auto& socket = rig.sockets[sight];
    if (socket.kind != SocketKind::Sight || socket.role >= rig.roles.size() ||
        !(socket.occupants & kOccupantItem))
        return {};

    // Transform the sight point and a one-metre +Z marker through the same
    // integer parent chain that CompileGrip uses, including virtual roles.
    RigGeometry frames;
    frames.roles = rig.roles;
    auto& pivot = frames.roles.emplace_back();
    pivot.parent = static_cast<std::int16_t>(socket.role);
    pivot.local = socket.local;
    RigShape marker;
    marker.role = static_cast<std::uint16_t>(rig.roles.size());
    marker.kind = ShapeKind::Sphere;
    marker.dimensions.x = 1000;
    auto& points = frames.stances.emplace_back().shapes;
    points.push_back(marker);
    marker.local.position.z = kRigUnit;
    points.push_back(marker);
    SweepShapeSet markers;
    if (CompileShapeSet(frames, 0, markers) != SweepFault::None)
        return {};
    const auto at = markers.shapes[0].a;
    const auto forward = markers.shapes[1].a - at;
    if (std::max({std::abs(at.x), std::abs(at.y), std::abs(at.z)}) > kSweepLocalRangeMm / 4 ||
        Length(forward) < 998 || Length(forward) > 1002)
        return {};
    auto result = std::shared_ptr<AimItem>(new AimItem());
    result->type = type;
    result->grip = grip;
    result->contact_mm = binding.primary.contact_mm;
    result->sight_mm = at;
    result->sight_axis = AimBearing(forward);
    result->tuning = tuning;
    result->profile_digest = profile.authority_sha256;
    result->digest = Digest(*result, sight);
    return result;
}

} // namespace luminumbra::body
