#include "destruction/DebrisWorld.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <tuple>
#include <vector>

#include <Jolt/Jolt.h>

#include <Jolt/Core/JobSystemSingleThreaded.h>
#include <Jolt/Core/TempAllocator.h>
#include <Jolt/Physics/Body/Body.h>
#include <Jolt/Physics/Body/BodyCreationSettings.h>
#include <Jolt/Physics/Body/BodyInterface.h>
#include <Jolt/Physics/Collision/BroadPhase/BroadPhaseLayer.h>
#include <Jolt/Physics/Collision/ContactListener.h>
#include <Jolt/Physics/Collision/EstimateCollisionResponse.h>
#include <Jolt/Physics/Collision/Shape/BoxShape.h>
#include <Jolt/Physics/Collision/Shape/CapsuleShape.h>
#include <Jolt/Physics/Collision/Shape/HeightFieldShape.h>
#include <Jolt/Physics/Collision/Shape/RotatedTranslatedShape.h>
#include <Jolt/Physics/PhysicsSettings.h>
#include <Jolt/Physics/PhysicsSystem.h>

#include "systems/PhysicsSystem.h"

namespace Luminumbra::Destruction {

namespace {

namespace Layers {
constexpr JPH::ObjectLayer NonMoving = 0;
constexpr JPH::ObjectLayer Moving = 1;
constexpr JPH::uint Count = 2;
} // namespace Layers

class BroadPhaseLayers final : public JPH::BroadPhaseLayerInterface {
public:
    JPH::uint GetNumBroadPhaseLayers() const override {
        return Layers::Count;
    }
    JPH::BroadPhaseLayer GetBroadPhaseLayer(JPH::ObjectLayer layer) const override {
        return JPH::BroadPhaseLayer(static_cast<JPH::uint8>(layer));
    }
#if defined(JPH_EXTERNAL_PROFILE) || defined(JPH_PROFILE_ENABLED)
    const char* GetBroadPhaseLayerName(JPH::BroadPhaseLayer layer) const override {
        return static_cast<JPH::BroadPhaseLayer::Type>(layer) == 0 ? "NON_MOVING" : "MOVING";
    }
#endif
};

class ObjectVsBroadPhase final : public JPH::ObjectVsBroadPhaseLayerFilter {
public:
    bool ShouldCollide(JPH::ObjectLayer layer, JPH::BroadPhaseLayer broad) const override {
        return layer == Layers::Moving ||
               static_cast<JPH::BroadPhaseLayer::Type>(broad) == Layers::Moving;
    }
};

class ObjectPair final : public JPH::ObjectLayerPairFilter {
public:
    bool ShouldCollide(JPH::ObjectLayer a, JPH::ObjectLayer b) const override {
        return a == Layers::Moving || b == Layers::Moving;
    }
};

JPH::BodyID to_id(std::uint32_t handle) {
    return JPH::BodyID(handle - 1u);
}
std::uint32_t to_handle(JPH::BodyID id) {
    return id.GetIndexAndSequenceNumber() + 1u;
}

JPH::RefConst<JPH::Shape> make_box_shape(const float center[3], const float half[3]) {
    const float min_half = std::min({half[0], half[1], half[2]});
    const float convex_radius = std::min(0.02f, 0.5f * min_half);
    JPH::BoxShapeSettings box(JPH::Vec3(half[0], half[1], half[2]), convex_radius);
    box.SetEmbedded();
    JPH::RotatedTranslatedShapeSettings offset(
        JPH::Vec3(center[0], center[1], center[2]), JPH::Quat::sIdentity(), &box);
    offset.SetEmbedded();
    auto result = offset.Create();
    return result.IsValid() ? result.Get() : JPH::RefConst<JPH::Shape>();
}

JPH::RVec3 avatar_position(const AvatarProxy& proxy) {
    return JPH::RVec3(static_cast<float>(proxy.center_mm[0]) * 0.001f,
                      static_cast<float>(proxy.center_mm[1]) * 0.001f,
                      static_cast<float>(proxy.center_mm[2]) * 0.001f);
}

std::int32_t milli(double value) {
    return static_cast<std::int32_t>(
        std::lround(std::clamp(value * 1000.0, -2147483648.0, 2147483647.0)));
}

std::array<std::int32_t, 3> quantise(const auto& v) {
    return {milli(v.GetX()), milli(v.GetY()), milli(v.GetZ())};
}

// Only the single-threaded Jolt job system writes this buffer. No world locks,
// ECS access, game callbacks or damage delivery inside the contact callbacks.
class ImpactListener final : public JPH::ContactListener {
public:
    std::array<ContactIdentity, kDebrisMaxBodies> owners{};
    std::vector<DebrisImpact> contacts;

    void OnContactAdded(const JPH::Body& a,
                        const JPH::Body& b,
                        const JPH::ContactManifold& manifold,
                        JPH::ContactSettings& settings) override {
        record(a, b, manifold, settings);
    }

    void OnContactPersisted(const JPH::Body& a,
                            const JPH::Body& b,
                            const JPH::ContactManifold& manifold,
                            JPH::ContactSettings& settings) override {
        // A speculative contact may first close on a later sub-step.
        record(a, b, manifold, settings);
    }

private:
    void record(const JPH::Body& a,
                const JPH::Body& b,
                const JPH::ContactManifold& manifold,
                const JPH::ContactSettings& settings) {
        const auto& first = owners[a.GetID().GetIndex()];
        const auto& second = owners[b.GetID().GetIndex()];
        const bool flip = !a.IsDynamic() || (b.IsDynamic() && second < first);
        const auto normal = manifold.mWorldSpaceNormal;
        float closing = 0.0f;
        for (JPH::uint i = 0; i < manifold.mRelativeContactPointsOn1.size(); ++i) {
            const auto va = a.GetPointVelocity(manifold.GetWorldSpaceContactPointOn1(i));
            const auto vb = b.GetPointVelocity(manifold.GetWorldSpaceContactPointOn2(i));
            closing = std::max(closing, (va - vb).Dot(normal));
        }
        // Gravity adds about 0.16 m/s per sub-step, even on very heavy resting boxes.
        if (closing < 1.0f || -manifold.mPenetrationDepth > closing * kDebrisStepSeconds * 0.5f) {
            return;
        }

        JPH::CollisionEstimationResult response;
        JPH::EstimateCollisionResponse(
            a, b, manifold, response, settings.mCombinedFriction, settings.mCombinedRestitution);
        float impulse = 0.0f;
        auto point = JPH::Vec3::sZero();
        for (JPH::uint i = 0; i < response.mImpulses.size(); ++i) {
            const auto weight = response.mImpulses[i].mContactImpulse;
            const auto offset = flip ? manifold.mRelativeContactPointsOn1[i]
                                     : manifold.mRelativeContactPointsOn2[i];
            point += offset * weight;
            impulse += weight;
        }
        const auto strength = milli(impulse);
        if (strength < kMinImpactMilliNs) {
            return;
        }
        DebrisImpact impact;
        impact.source = flip ? second : first;
        impact.target = flip ? first : second;
        impact.position_mm = quantise(manifold.mBaseOffset + point / impulse);
        impact.normal_milli = quantise(flip ? -normal : normal);
        impact.impulse_milli_ns = strength;
        contacts.push_back(impact);
    }
};

} // namespace

struct DebrisWorld::Impl {
    // Declaration order is destruction order in reverse: the lease outlives everything.
    Systems::JoltRuntimeLeaseHandle lease;
    BroadPhaseLayers broad_phase;
    ObjectVsBroadPhase object_vs_broad_phase;
    ObjectPair object_pair;
    JPH::TempAllocatorImpl temp{32u * 1024u * 1024u};
    JPH::JobSystemSingleThreaded jobs{JPH::cMaxPhysicsJobs};
    ImpactListener listener;
    JPH::PhysicsSystem physics;
    std::uint32_t bodies = 0;
    std::uint32_t dynamic_bodies = 0;

    Impl()
        : lease(Systems::acquire_jolt_runtime_lease()) {
        physics.Init(kDebrisMaxBodies,
                     0,
                     2u * kDebrisMaxBodies,
                     3u * kDebrisMaxBodies,
                     broad_phase,
                     object_vs_broad_phase,
                     object_pair);
        physics.SetContactListener(&listener);
        physics.SetGravity(JPH::Vec3(0.0f, -9.81f, 0.0f));
    }

    std::uint32_t add(const JPH::BodyCreationSettings& settings, ContactIdentity owner) {
        if (bodies >= kDebrisMaxBodies) {
            return 0;
        }
        const bool dynamic = settings.mMotionType == JPH::EMotionType::Dynamic;
        const auto id = bodies_if().CreateAndAddBody(
            settings, dynamic ? JPH::EActivation::Activate : JPH::EActivation::DontActivate);
        if (id.IsInvalid()) {
            return 0;
        }
        listener.owners[id.GetIndex()] = owner;
        ++bodies;
        if (dynamic) {
            ++dynamic_bodies;
        }
        return to_handle(id);
    }

    JPH::BodyInterface& bodies_if() {
        return physics.GetBodyInterface();
    }
};

DebrisWorld::DebrisWorld()
    : m_impl(std::make_unique<Impl>()) {}

DebrisWorld::~DebrisWorld() {
    // Remove every body before the physics system and lease are torn down.
    if (m_impl) {
        JPH::BodyIDVector ids;
        m_impl->physics.GetBodies(ids);
        auto& bi = m_impl->bodies_if();
        if (!ids.empty()) {
            bi.RemoveBodies(ids.data(), static_cast<int>(ids.size()));
            bi.DestroyBodies(ids.data(), static_cast<int>(ids.size()));
        }
    }
}

std::uint32_t DebrisWorld::add_box(const DebrisBox& box, bool dynamic) {
    const auto shape = make_box_shape(box.center, box.half_extents);
    if (shape == nullptr) {
        return 0;
    }
    JPH::BodyCreationSettings settings(
        shape,
        JPH::RVec3(box.position[0], box.position[1], box.position[2]),
        JPH::Quat(box.rotation[0], box.rotation[1], box.rotation[2], box.rotation[3]),
        dynamic ? JPH::EMotionType::Dynamic : JPH::EMotionType::Static,
        dynamic ? Layers::Moving : Layers::NonMoving);
    settings.mAllowDynamicOrKinematic = true;
    settings.mOverrideMassProperties = JPH::EOverrideMassProperties::CalculateInertia;
    settings.mMassPropertiesOverride.mMass = std::max(box.mass_kg, 0.001f);
    settings.mFriction = 0.6f;
    settings.mRestitution = 0.0f;
    settings.mLinearDamping = 0.05f;
    settings.mAngularDamping = 0.1f;
    settings.mMotionQuality = JPH::EMotionQuality::LinearCast;
    return m_impl->add(settings, box.owner);
}

std::uint32_t DebrisWorld::add_ground(float y, float x, float z, float half_extent) {
    const float half[3] = {half_extent, 1.0f, half_extent};
    const float centre[3] = {0.0f, 0.0f, 0.0f};
    const auto shape = make_box_shape(centre, half);
    if (shape == nullptr) {
        return 0;
    }
    JPH::BodyCreationSettings settings(shape,
                                       JPH::RVec3(x, y - 1.0f, z),
                                       JPH::Quat::sIdentity(),
                                       JPH::EMotionType::Static,
                                       Layers::NonMoving);
    settings.mFriction = 0.8f;
    settings.mRestitution = 0.0f;
    return m_impl->add(settings, {});
}

std::uint32_t DebrisWorld::add_terrain(std::int32_t x_mm,
                                       std::int32_t z_mm,
                                       const TerrainHeightSampler& sampler) {
    constexpr std::int32_t spacing = 500;
    constexpr std::int32_t side = kTerrainTileMm / spacing + 1;
    std::array<float, side * side> samples{};
    auto sample = samples.begin();
    for (std::int32_t z = 0; z < side; ++z) {
        for (std::int32_t x = 0; x < side; ++x) {
            const auto height = sampler(x_mm + x * spacing, z_mm + z * spacing);
            *sample++ = static_cast<float>(height) * 0.001f;
        }
    }
    JPH::HeightFieldShapeSettings field(
        samples.data(), JPH::Vec3::sZero(), JPH::Vec3(0.5f, 1.0f, 0.5f), side);
    field.mBlockSize = 2;
    auto shape = field.Create();
    if (!shape.IsValid()) {
        return 0;
    }
    JPH::BodyCreationSettings settings(
        shape.Get(),
        JPH::RVec3(static_cast<float>(x_mm) * 0.001f, 0.0f, static_cast<float>(z_mm) * 0.001f),
        JPH::Quat::sIdentity(),
        JPH::EMotionType::Static,
        Layers::NonMoving);
    settings.mFriction = 0.8f;
    return m_impl->add(settings, {});
}

std::uint32_t DebrisWorld::add_avatar(const AvatarProxy& proxy) {
    JPH::CapsuleShapeSettings capsule(static_cast<float>(proxy.half_height_mm) * 0.001f,
                                      static_cast<float>(proxy.radius_mm) * 0.001f);
    auto shape = capsule.Create();
    if (!shape.IsValid()) {
        return 0;
    }
    JPH::BodyCreationSettings settings(shape.Get(),
                                       avatar_position(proxy),
                                       JPH::Quat::sIdentity(),
                                       JPH::EMotionType::Kinematic,
                                       Layers::NonMoving);
    settings.mRestitution = 0.4f;
    return m_impl->add(settings, {ContactKind::Avatar, proxy.stable_id});
}

void DebrisWorld::move_avatar(std::uint32_t handle, const AvatarProxy& proxy) {
    m_impl->bodies_if().MoveKinematic(
        to_id(handle), avatar_position(proxy), JPH::Quat::sIdentity(), kDebrisStepSeconds);
}

std::array<std::int32_t, 3> DebrisWorld::center_mm(std::uint32_t handle) const {
    return quantise(m_impl->bodies_if().GetCenterOfMassPosition(to_id(handle)));
}

void DebrisWorld::remove(std::uint32_t handle) {
    if (handle == 0) {
        return;
    }
    auto& bi = m_impl->bodies_if();
    const JPH::BodyID id = to_id(handle);
    if (!bi.IsAdded(id)) {
        return;
    }
    if (bi.GetMotionType(id) == JPH::EMotionType::Dynamic && m_impl->dynamic_bodies > 0) {
        --m_impl->dynamic_bodies;
    }
    bi.RemoveBody(id);
    bi.DestroyBody(id);
    --m_impl->bodies;
}

void DebrisWorld::release(std::uint32_t handle, const float linear[3], const float angular[3]) {
    if (handle == 0) {
        return;
    }
    auto& bi = m_impl->bodies_if();
    const JPH::BodyID id = to_id(handle);
    if (!bi.IsAdded(id) || bi.GetMotionType(id) == JPH::EMotionType::Dynamic) {
        return;
    }
    bi.SetObjectLayer(id, Layers::Moving);
    bi.SetMotionType(id, JPH::EMotionType::Dynamic, JPH::EActivation::Activate);
    bi.SetLinearAndAngularVelocity(id,
                                   JPH::Vec3(linear[0], linear[1], linear[2]),
                                   JPH::Vec3(angular[0], angular[1], angular[2]));
    ++m_impl->dynamic_bodies;
}

void DebrisWorld::freeze(std::uint32_t handle) {
    if (handle == 0) {
        return;
    }
    auto& bi = m_impl->bodies_if();
    const JPH::BodyID id = to_id(handle);
    if (!bi.IsAdded(id) || bi.GetMotionType(id) != JPH::EMotionType::Dynamic) {
        return;
    }
    bi.SetLinearAndAngularVelocity(id, JPH::Vec3::sZero(), JPH::Vec3::sZero());
    bi.SetMotionType(id, JPH::EMotionType::Static, JPH::EActivation::DontActivate);
    bi.SetObjectLayer(id, Layers::NonMoving);
    if (m_impl->dynamic_bodies > 0) {
        --m_impl->dynamic_bodies;
    }
}

bool DebrisWorld::read(std::uint32_t handle, DebrisBodyState& out) const {
    if (handle == 0) {
        return false;
    }
    const auto& bi = const_cast<Impl&>(*m_impl).bodies_if();
    const JPH::BodyID id = to_id(handle);
    if (!bi.IsAdded(id)) {
        return false;
    }
    const JPH::RVec3 p = bi.GetPosition(id);
    const JPH::Quat q = bi.GetRotation(id);
    const JPH::Vec3 lv = bi.GetLinearVelocity(id);
    const JPH::Vec3 av = bi.GetAngularVelocity(id);
    out.position[0] = static_cast<float>(p.GetX());
    out.position[1] = static_cast<float>(p.GetY());
    out.position[2] = static_cast<float>(p.GetZ());
    out.rotation[0] = q.GetX();
    out.rotation[1] = q.GetY();
    out.rotation[2] = q.GetZ();
    out.rotation[3] = q.GetW();
    out.linear_velocity[0] = lv.GetX();
    out.linear_velocity[1] = lv.GetY();
    out.linear_velocity[2] = lv.GetZ();
    out.angular_velocity[0] = av.GetX();
    out.angular_velocity[1] = av.GetY();
    out.angular_velocity[2] = av.GetZ();
    out.dynamic = bi.GetMotionType(id) == JPH::EMotionType::Dynamic;
    out.asleep = out.dynamic && !bi.IsActive(id);
    return true;
}

std::span<const DebrisImpact> DebrisWorld::step() {
    auto& contacts = m_impl->listener.contacts;
    contacts.clear();
    if (m_impl->dynamic_bodies == 0) {
        return {};
    }
    m_impl->physics.Update(kDebrisStepSeconds, 2, &m_impl->temp, &m_impl->jobs);
    // Coalesce sub-steps and terrain seams without relying on callback order.
    const auto key = [](const DebrisImpact& hit) {
        return std::tuple{
            hit.source, hit.target, -hit.impulse_milli_ns, hit.position_mm, hit.normal_milli};
    };
    std::sort(contacts.begin(), contacts.end(), [&](const auto& a, const auto& b) {
        return key(a) < key(b);
    });
    const auto end =
        std::unique(contacts.begin(), contacts.end(), [](const auto& a, const auto& b) {
            return a.source == b.source && a.target == b.target;
        });
    contacts.erase(end, contacts.end());
    return contacts;
}

std::uint32_t DebrisWorld::body_count() const {
    return m_impl->bodies;
}

std::uint32_t DebrisWorld::awake_dynamic_count() const {
    JPH::BodyIDVector active;
    m_impl->physics.GetActiveBodies(JPH::EBodyType::RigidBody, active);
    return static_cast<std::uint32_t>(std::count_if(active.begin(), active.end(), [&](auto id) {
        return m_impl->listener.owners[id.GetIndex()].kind == ContactKind::Destructible;
    }));
}

} // namespace Luminumbra::Destruction
