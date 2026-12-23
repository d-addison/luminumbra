// Physical material wiring into Jolt body creation. Real Jolt bodies, no renderer.
#include <Jolt/Jolt.h>

#include <Jolt/Core/Factory.h>
#include <Jolt/Core/JobSystemSingleThreaded.h>
#include <Jolt/Core/TempAllocator.h>
#include <Jolt/Physics/Body/BodyCreationSettings.h>
#include <Jolt/Physics/Body/BodyLock.h>
#include <Jolt/Physics/Collision/Shape/BoxShape.h>
#include <Jolt/Physics/Collision/Shape/SphereShape.h>
#include <Jolt/Physics/PhysicsSystem.h>
#include <Jolt/RegisterTypes.h>

#include <gtest/gtest.h>

#include "luminumbra_common/materials/PhysicalMaterial.h"
#include "luminumbra_common/systems/PhysicalMaterialBody.h"

#include <algorithm>
#include <cmath>
#include <memory>

namespace {

using Luminumbra::Materials::PhysicalMaterialRegistry;
using Luminumbra::Systems::ApplyMassGrams;
using Luminumbra::Systems::ApplyMassKg;
using Luminumbra::Systems::ApplyPhysicalMaterial;

class Layers final : public JPH::BroadPhaseLayerInterface {
public:
    JPH::uint GetNumBroadPhaseLayers() const override {
        return 2;
    }
    JPH::BroadPhaseLayer GetBroadPhaseLayer(JPH::ObjectLayer layer) const override {
        return JPH::BroadPhaseLayer(static_cast<JPH::BroadPhaseLayer::Type>(layer));
    }
#if defined(JPH_EXTERNAL_PROFILE) || defined(JPH_PROFILE_ENABLED)
    const char* GetBroadPhaseLayerName(JPH::BroadPhaseLayer) const override {
        return "Layer";
    }
#endif
};
class ObjectVsBroadPhase final : public JPH::ObjectVsBroadPhaseLayerFilter {
public:
    bool ShouldCollide(JPH::ObjectLayer, JPH::BroadPhaseLayer) const override {
        return true;
    }
};
class ObjectPairs final : public JPH::ObjectLayerPairFilter {
public:
    bool ShouldCollide(JPH::ObjectLayer, JPH::ObjectLayer) const override {
        return true;
    }
};

class PhysicalMaterialBodyTest : public testing::Test {
protected:
    static void SetUpTestSuite() {
        JPH::RegisterDefaultAllocator();
        factory_ = std::make_unique<JPH::Factory>();
        JPH::Factory::sInstance = factory_.get();
        JPH::RegisterTypes();
    }
    static void TearDownTestSuite() {
        JPH::UnregisterTypes();
        JPH::Factory::sInstance = nullptr;
        factory_.reset();
    }

    void SetUp() override {
        world_.Init(1024, 0, 1024, 1024, layers_, broad_, pairs_);
        world_.SetGravity(JPH::Vec3(0, -9.81f, 0));
    }

    const Luminumbra::Materials::PhysicalMaterial& Material(const char* id) {
        const auto* material = registry_.Find(id);
        EXPECT_NE(material, nullptr) << id;
        return *material;
    }

    JPH::BodyID Floor(const JPH::BodyCreationSettings& base) {
        auto settings = base;
        return world_.GetBodyInterface().CreateAndAddBody(settings, JPH::EActivation::DontActivate);
    }

    JPH::BodyCreationSettings FloorSettings() {
        return JPH::BodyCreationSettings(new JPH::BoxShape(JPH::Vec3(50.0f, 0.5f, 50.0f)),
                                         JPH::RVec3(0, -0.5f, 0),
                                         JPH::Quat::sIdentity(),
                                         JPH::EMotionType::Static,
                                         0);
    }

    void Step(int frames) {
        for (int i = 0; i < frames; ++i)
            world_.Update(1.0f / 60.0f, 1, &temp_, &jobs_);
    }

    float Friction(JPH::BodyID id) {
        const JPH::BodyLockRead lock(world_.GetBodyLockInterface(), id);
        return lock.GetBody().GetFriction();
    }
    float Restitution(JPH::BodyID id) {
        const JPH::BodyLockRead lock(world_.GetBodyLockInterface(), id);
        return lock.GetBody().GetRestitution();
    }
    JPH::Vec3 Velocity(JPH::BodyID id) {
        return world_.GetBodyInterface().GetLinearVelocity(id);
    }

    // Peak upward speed after the first bounce of a unit sphere dropped from `height` metres.
    float BounceRatio(const Luminumbra::Materials::PhysicalMaterial* material, float height) {
        Floor(FloorSettings());
        JPH::BodyCreationSettings sphere(new JPH::SphereShape(0.25f),
                                         JPH::RVec3(0, 0.25f + height, 0),
                                         JPH::Quat::sIdentity(),
                                         JPH::EMotionType::Dynamic,
                                         1);
        if (material)
            ApplyPhysicalMaterial(sphere, *material);
        const auto id =
            world_.GetBodyInterface().CreateAndAddBody(sphere, JPH::EActivation::Activate);
        float impact = 0, peak = 0;
        for (int i = 0; i < 120; ++i) {
            Step(1);
            const auto vy = Velocity(id).GetY();
            impact = std::min(impact, vy);
            peak = std::max(peak, vy);
        }
        return impact < 0 ? peak / -impact : 0;
    }

    // Horizontal speed lost by a box sliding on a floor of the same material for half a second.
    float SpeedLost(const Luminumbra::Materials::PhysicalMaterial& material) {
        auto floor = FloorSettings();
        ApplyPhysicalMaterial(floor, material);
        Floor(floor);
        JPH::BodyCreationSettings box(new JPH::BoxShape(JPH::Vec3(0.25f, 0.25f, 0.25f)),
                                      JPH::RVec3(0, 0.25f, 0),
                                      JPH::Quat::sIdentity(),
                                      JPH::EMotionType::Dynamic,
                                      1);
        ApplyPhysicalMaterial(box, material);
        const auto id = world_.GetBodyInterface().CreateAndAddBody(box, JPH::EActivation::Activate);
        Step(2); // Settle contact before measuring.
        world_.GetBodyInterface().SetLinearVelocity(id, JPH::Vec3(6.0f, 0, 0));
        Step(30);
        return 6.0f - Velocity(id).GetX();
    }

    PhysicalMaterialRegistry registry_ = PhysicalMaterialRegistry::LoadFile(
        std::string(LUMINUMBRA_SOURCE_ROOT) + "/data/common/physical_materials.json");
    Layers layers_;
    ObjectVsBroadPhase broad_;
    ObjectPairs pairs_;
    JPH::TempAllocatorImpl temp_{4 * 1024 * 1024};
    JPH::JobSystemSingleThreaded jobs_{JPH::cMaxPhysicsJobs};
    JPH::PhysicsSystem world_;
    static inline std::unique_ptr<JPH::Factory> factory_;
};

TEST_F(PhysicalMaterialBodyTest, ApplySetsFrictionAndRestitutionForEveryMaterial) {
    for (const auto& material : registry_.Materials()) {
        SCOPED_TRACE(material.id);
        JPH::BodyCreationSettings settings;
        ApplyPhysicalMaterial(settings, material);
        EXPECT_FLOAT_EQ(settings.mFriction, material.friction);
        EXPECT_FLOAT_EQ(settings.mRestitution, material.restitution);
    }
}

TEST_F(PhysicalMaterialBodyTest, BodiesWithoutAMaterialKeepJoltDefaults) {
    const JPH::BodyCreationSettings untouched;
    EXPECT_FLOAT_EQ(untouched.mFriction, 0.2f);
    EXPECT_FLOAT_EQ(untouched.mRestitution, 0.0f);
    const auto id = Floor(FloorSettings());
    EXPECT_FLOAT_EQ(Friction(id), 0.2f);
    EXPECT_FLOAT_EQ(Restitution(id), 0.0f);
}

TEST_F(PhysicalMaterialBodyTest, CreatedBodiesCarryTheMaterialValues) {
    for (const char* name : {"steel", "wood_dry", "soil", "glass"}) {
        SCOPED_TRACE(name);
        const auto& material = Material(name);
        auto settings = FloorSettings();
        ApplyPhysicalMaterial(settings, material);
        const auto id = Floor(settings);
        EXPECT_FLOAT_EQ(Friction(id), material.friction);
        EXPECT_FLOAT_EQ(Restitution(id), material.restitution);
    }
}

TEST_F(PhysicalMaterialBodyTest, MassOverridesKeepInertiaDerivedFromTheShape) {
    JPH::BodyCreationSettings settings(new JPH::BoxShape(JPH::Vec3(0.1f, 0.1f, 0.1f)),
                                       JPH::RVec3::sZero(),
                                       JPH::Quat::sIdentity(),
                                       JPH::EMotionType::Dynamic,
                                       1);
    ApplyMassGrams(settings, 90);
    const auto id =
        world_.GetBodyInterface().CreateAndAddBody(settings, JPH::EActivation::DontActivate);
    const JPH::BodyLockRead lock(world_.GetBodyLockInterface(), id);
    EXPECT_NEAR(1.0f / lock.GetBody().GetMotionProperties()->GetInverseMass(), 0.09f, 1e-5f);
    JPH::BodyCreationSettings kilo = settings;
    ApplyMassKg(kilo, 2.5f);
    EXPECT_FLOAT_EQ(kilo.mMassPropertiesOverride.mMass, 2.5f);
    EXPECT_EQ(kilo.mOverrideMassProperties, JPH::EOverrideMassProperties::CalculateInertia);
}

TEST_F(PhysicalMaterialBodyTest, UnmarkedBodiesDoNotBounce) {
    const float plain = BounceRatio(nullptr, 2.0f);
    EXPECT_LT(plain, 0.05f) << "an unmarked body does not bounce";
}

TEST_F(PhysicalMaterialBodyTest, SteelBouncesAndSoilBarelyDoes) {
    const auto& steel = Material("steel");
    const float bounce = BounceRatio(&steel, 2.0f);
    EXPECT_NEAR(bounce, steel.restitution, 0.1f);
    EXPECT_GT(bounce, 0.2f);
}

TEST_F(PhysicalMaterialBodyTest, SoilDoesNotBounce) {
    const auto& soil = Material("soil");
    EXPECT_LT(BounceRatio(&soil, 2.0f), 0.1f);
}

TEST_F(PhysicalMaterialBodyTest, FrictionSetsTheSlideDeceleration) {
    constexpr float gravity = 9.81f, seconds = 0.5f;
    const auto& wax = Material("wax");
    const float waxLoss = SpeedLost(wax);
    EXPECT_NEAR(waxLoss, wax.friction * gravity * seconds, 0.35f);
}

TEST_F(PhysicalMaterialBodyTest, RougherMaterialsSlowASlidingBodyMore) {
    constexpr float gravity = 9.81f, seconds = 0.5f;
    const auto& wood = Material("wood_dry");
    const float woodLoss = SpeedLost(wood);
    EXPECT_NEAR(woodLoss, wood.friction * gravity * seconds, 0.5f);
    EXPECT_GT(woodLoss, 1.5f) << "wood_dry is rougher than wax, which loses about 1.2 m/s";
}
} // namespace
