#include "destruction/DebrisWorld.h"

#include <algorithm>

#include <Jolt/Jolt.h>

#include <Jolt/Core/JobSystemSingleThreaded.h>
#include <Jolt/Core/TempAllocator.h>
#include <Jolt/Physics/Body/BodyCreationSettings.h>
#include <Jolt/Physics/Body/BodyInterface.h>
#include <Jolt/Physics/Collision/BroadPhase/BroadPhaseLayer.h>
#include <Jolt/Physics/Collision/Shape/BoxShape.h>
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

} // namespace

struct DebrisWorld::Impl {
    // Declaration order is destruction order in reverse: the lease outlives everything.
    Systems::JoltRuntimeLeaseHandle lease;
    BroadPhaseLayers broad_phase;
    ObjectVsBroadPhase object_vs_broad_phase;
    ObjectPair object_pair;
    JPH::TempAllocatorImpl temp{32u * 1024u * 1024u};
    JPH::JobSystemSingleThreaded jobs{JPH::cMaxPhysicsJobs};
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
        physics.SetGravity(JPH::Vec3(0.0f, -9.81f, 0.0f));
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
    if (m_impl->bodies >= kDebrisMaxBodies) {
        return 0;
    }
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
    const JPH::BodyID id = m_impl->bodies_if().CreateAndAddBody(
        settings, dynamic ? JPH::EActivation::Activate : JPH::EActivation::DontActivate);
    if (id.IsInvalid()) {
        return 0;
    }
    ++m_impl->bodies;
    if (dynamic) {
        ++m_impl->dynamic_bodies;
    }
    return to_handle(id);
}

std::uint32_t DebrisWorld::add_ground(float y, float x, float z, float half_extent) {
    if (m_impl->bodies >= kDebrisMaxBodies) {
        return 0;
    }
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
    const JPH::BodyID id =
        m_impl->bodies_if().CreateAndAddBody(settings, JPH::EActivation::DontActivate);
    if (id.IsInvalid()) {
        return 0;
    }
    ++m_impl->bodies;
    return to_handle(id);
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

void DebrisWorld::step() {
    if (m_impl->dynamic_bodies == 0) {
        return;
    }
    m_impl->physics.Update(kDebrisStepSeconds, 2, &m_impl->temp, &m_impl->jobs);
}

std::uint32_t DebrisWorld::body_count() const {
    return m_impl->bodies;
}

std::uint32_t DebrisWorld::awake_dynamic_count() const {
    return m_impl->physics.GetNumActiveBodies(JPH::EBodyType::RigidBody);
}

} // namespace Luminumbra::Destruction
