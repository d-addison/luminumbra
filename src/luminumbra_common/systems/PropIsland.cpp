#include "PropIsland.h"
#include "../core/SimulationClock.h"
#include "PhysicsSystem.h"
#include "PropSolverCodec.h"

#include <Jolt/Physics/Body/BodyCreationSettings.h>
#include <Jolt/Physics/Collision/ContactListener.h>
#include <Jolt/Physics/Collision/Shape/BoxShape.h>
#include <Jolt/Physics/Collision/Shape/CapsuleShape.h>
#include <Jolt/Physics/Collision/Shape/SphereShape.h>
#include <Jolt/Physics/Collision/Shape/StaticCompoundShape.h>
#include <Jolt/Physics/Constraints/PointConstraint.h>

#include <atomic>
#include <map>
#include <set>
#include <stdexcept>
#include <tuple>

namespace Luminumbra::Systems {
using namespace Props::Codec;
namespace {
using Id = std::uint64_t;
constexpr float dt =
    static_cast<float>(1.0 / luminumbra::core::SimulationClock::kCanonicalTickRateHz);
constexpr float max_speed = 120.0f;
constexpr std::uint32_t velocity_steps = 12, position_steps = 4;
constexpr auto stay = JPH::EActivation::DontActivate;
constexpr auto activate = JPH::EActivation::Activate;

JPH::Vec3 Vec(PropVector v) {
    return {v[0], v[1], v[2]};
}
JPH::RVec3 Point(PropVector v) {
    return {v[0], v[1], v[2]};
}
template<class V>
PropVector Array(V v) {
    return {
        static_cast<float>(v.GetX()), static_cast<float>(v.GetY()), static_cast<float>(v.GetZ())};
}
JPH::Quat Rotation(PropRotation q) {
    JPH::Quat r(q[0], q[1], q[2], q[3]);
    Require(r.IsNormalized(0.00001f));
    return r;
}
void Write(Writer& w, auto v) {
    for (float f : v)
        w.real(f);
}
PropVector Read(Reader& r) {
    return {r.real(), r.real(), r.real()};
}
bool Bounded(PropVector v, float limit) {
    return Vec(v).LengthSq() <= limit * limit;
}

struct Body {
    Id id{}, group{};
    JPH::BodyID handle;
    float radius{};
    std::vector<PropMaterial> rows;
    PropVector velocity{}, spin{};
    bool suspended{}, was_active{};
    PropWake pending{};
    std::uint8_t quiet{};
};

struct Part {
    Id group{};
    std::uint32_t grams{}, total{};
    std::size_t solids{}, bodies{};
};

JPH::Ref<JPH::ConvexShape> Primitive(const PropSolid& solid, PropMaterial row) {
    const auto [x, y, z] = solid.half_extent;
    Require(x >= 0.001f && Bounded(solid.half_extent, 32) && Bounded(solid.offset, 32));
    JPH::Ref<JPH::ConvexShape> shape;
    switch (solid.kind) {
        case PropSolid::Kind::Box:
            Require(y >= 0.001f && z >= 0.001f);
            shape = new JPH::BoxShape(Vec(solid.half_extent), 0.0f);
            break;
        case PropSolid::Kind::Sphere:
            Require(y == 0 && z == 0);
            shape = new JPH::SphereShape(x);
            break;
        case PropSolid::Kind::Capsule:
            Require(y >= 0.001f && z == 0);
            shape = new JPH::CapsuleShape(y, x);
            break;
        default:
            throw Invalid{};
    }
    const auto volume = shape->GetVolume();
    const auto effective = solid.volume_m3.value_or(volume);
    Require(effective > 0 && effective <= volume);
    shape->SetDensity(static_cast<float>(row.density_kg_m3) * (effective / volume));
    return shape;
}

std::uint32_t SolidIndex(const Body& body, JPH::SubShapeID sub) {
    return sub.GetValue() & (std::bit_ceil(static_cast<std::uint32_t>(body.rows.size())) - 1u);
}

float Friction(std::uint32_t a, std::uint32_t b) {
    const auto squared = a * b;
    auto root = static_cast<std::uint32_t>(std::sqrt(static_cast<double>(squared)));
    if (squared - root * root > root)
        ++root;
    return static_cast<float>(root) * 0.001f;
}
} // namespace

std::string PropIsland::Profile() {
    using JPH::uint64;
    Writer w{"luminumbra.prop_island.v1/linear_cast/point/sorted/quiet30"};
    w.put(static_cast<std::uint64_t>(JPH_VERSION_ID));
    w.put<std::uint8_t>(sizeof(JPH::Real));
#ifdef JPH_USE_FMADD
    w.bytes += "fma";
#endif
#ifdef JPH_USE_AVX2
    w.bytes += "avx2";
#endif
    w.put<std::uint32_t>(CHUNK_SIZE_X);
    w.put<std::uint32_t>(CHUNK_SIZE_Z);
    w.real(dt);
    w.real(max_speed);
    w.put(velocity_steps);
    w.put(position_steps);
    return Props::Digest(w.bytes);
}

struct PropIsland::Impl final : JPH::ContactListener {
    PhysicsSystem physics;
    PropScene scene;
    unsigned workers{};
    std::map<std::string, PropMaterial, std::less<>> materials;
    std::vector<Body> bodies;
    std::vector<PropSolver::Owner> owners;
    std::map<Id, std::size_t> indices;
    std::map<Id, std::vector<std::size_t>> groups;
    std::string recipe;
    Id tick{};
    std::array<PropContact, kContacts> buffer{};
    std::atomic<std::size_t> callbacks{};
    JPH::BodyInterface& api() const {
        return *physics.m_body_interface;
    }
    JPH::PhysicsSystem& system() const {
        return *physics.m_jolt_system;
    }
    ~Impl() override {
        if (physics.is_started())
            system().SetContactListener(nullptr);
    }

    void register_body(Body body, const JPH::BodyCreationSettings& settings, bool awake) {
        body.handle = api().CreateAndAddBody(settings, awake ? activate : stay);
        Require(!body.handle.IsInvalid() && body.handle.GetIndex() == bodies.size());
        physics.record_body_allocation(body.handle);
        owners.push_back({body.handle.GetIndexAndSequenceNumber(),
                          static_cast<std::uint32_t>(body.rows.size())});
        bodies.push_back(std::move(body));
    }

    // The floor and its obstacles as one static body. Without obstacles the recipe, and so
    // the snapshots, stay what they always were.
    template<class Material>
    void add_ground(Writer& w, const Material& material) {
        Body floor;
        floor.rows.push_back(material(scene.floor_material_id));
        w.real(scene.floor_y);
        const auto normal = Vec(scene.floor_normal);
        const bool level = scene.floor_normal == PropVector{0, 1, 0};
        Require(normal.IsNormalized(0.00001f) && normal.GetY() >= 0.5f);
        // A level floor keeps the recipe, and so the snapshots, it always had.
        if (!level)
            Write(w, scene.floor_normal);
        const auto tilt =
            level ? JPH::Quat::sIdentity()
                  : JPH::Quat(normal.GetZ(), 0, -normal.GetX(), 1 + normal.GetY()).Normalized();
        const JPH::Vec3 middle(
            -0.05f * normal.GetX(), scene.floor_y - 0.05f * normal.GetY(), -0.05f * normal.GetZ());
        JPH::Ref<JPH::Shape> base = new JPH::BoxShape({2048, 0.05f, 2048}, 0.0f);
        if (scene.obstacles.empty()) {
            register_body(std::move(floor),
                          JPH::BodyCreationSettings(
                              base, JPH::RVec3(middle), tilt, JPH::EMotionType::Static, 0),
                          false);
            return;
        }
        w.count(scene.obstacles.size(), kObstacles);
        JPH::StaticCompoundShapeSettings ground;
        ground.AddShape(middle, tilt, base.GetPtr());
        for (const auto& obstacle : scene.obstacles) {
            const auto& half = obstacle.half_extent;
            Require(Bounded(obstacle.center, 1024) && Bounded(half, 256) &&
                    std::ranges::min(half) >= 0.001f);
            floor.rows.push_back(material(obstacle.material_id));
            Write(w, obstacle.center);
            Write(w, half);
            Write(w, obstacle.rotation);
            ground.AddShape(Vec(obstacle.center),
                            Rotation(obstacle.rotation),
                            new JPH::BoxShape(Vec(half), 0.0f));
        }
        const auto result = ground.Create();
        Require(result.IsValid());
        register_body(std::move(floor),
                      JPH::BodyCreationSettings(result.Get(),
                                                JPH::RVec3::sZero(),
                                                JPH::Quat::sIdentity(),
                                                JPH::EMotionType::Static,
                                                0),
                      false);
    }

    // The solids of the ground that a body could touch in this step.
    std::size_t ground_near(JPH::Vec3 center, float reach) const {
        std::size_t count = 0;
        if ((center - JPH::Vec3(0, scene.floor_y, 0)).Dot(Vec(scene.floor_normal)) <= reach)
            ++count;
        for (const auto& obstacle : scene.obstacles) {
            const float radius = reach + Vec(obstacle.half_extent).Length();
            if ((center - Vec(obstacle.center)).LengthSq() <= radius * radius)
                ++count;
        }
        return count;
    }

    void init(const PropScene& input, const ResolvePropMaterial& resolve, unsigned worker_count) {
        Require(worker_count >= 1 && worker_count <= 16 && resolve &&
                input.bodies.size() <= kBodies && input.links.size() <= kLinks &&
                std::abs(input.floor_y) <= 1024);
        for (const auto& b : input.bodies)
            Require(!b.solids.empty() && b.solids.size() <= 8);
        workers = worker_count;
        physics.startup_with_workers(workers);
        auto settings = system().GetPhysicsSettings();
        settings.mDeterministicSimulation = true;
        settings.mNumVelocitySteps = velocity_steps;
        settings.mNumPositionSteps = position_steps;
        settings.mAllowSleeping =
            false; // supported, whole-group rest is counted in committed ticks
        system().SetPhysicsSettings(settings);
        system().SetContactListener(this);
        scene = input;
        std::ranges::sort(scene.bodies, {}, &PropBody::id);
        std::ranges::sort(scene.links, {}, &PropLink::child);
        Writer w{Profile()};
        auto material = [&](const std::string& id) {
            w.id(id);
            if (!materials.contains(id)) {
                const auto row = resolve(id);
                Require(row && row->density_kg_m3 > 0 && row->friction_milli <= 4000 &&
                        row->restitution_milli <= 1000);
                materials.emplace(id, *row);
            }
            const auto row = materials.at(id);
            w.put(row.density_kg_m3);
            w.put(row.friction_milli);
            w.put(row.restitution_milli);
            return row;
        };
        add_ground(w, material);
        std::map<Id, Part> parts;
        std::map<Id, std::set<Id>> roots;
        std::size_t awake = 0;
        w.count(scene.bodies.size(), kBodies);
        for (const auto& b : scene.bodies) {
            Require(b.id > 0 && b.id < (Id{1} << 63) && b.part > 0 && b.part < (Id{1} << 63) &&
                    b.group > 0 && b.group < (Id{1} << 63) &&
                    indices.emplace(b.id, bodies.size()).second);
            auto& part = parts[b.part];
            if (!part.bodies) {
                part.group = b.group;
                part.total = b.part_mass_g;
            }
            Require(part.group == b.group && part.total == b.part_mass_g &&
                    part.total <= 1000000000 && b.mass_g > 0 &&
                    b.mass_g <= part.total - part.grams && ++part.bodies <= 8);
            part.grams += b.mass_g;
            part.solids += b.solids.size();
            Require(part.solids <= 8);
            roots[b.group].insert(b.part);
            Require(roots[b.group].size() <= 64);
            groups[b.group].push_back(bodies.size());
            Require(Bounded(b.position, 1024) && Bounded(b.velocity, max_speed) &&
                    (b.asleep ? (b.spin == PropVector{} && b.velocity == PropVector{})
                              : ++awake <= kAwake));
            Body body;
            body.id = b.id;
            body.group = b.group;
            w.put(b.id);
            w.put(b.group);
            w.put(b.part);
            w.put(b.mass_g);
            w.put(b.part_mass_g);
            Write(w, b.position);
            Write(w, b.rotation);
            Write(w, b.velocity);
            Write(w, b.spin);
            w.put<std::uint8_t>(b.asleep);
            w.count(b.solids.size(), 8);
            JPH::StaticCompoundShapeSettings compound;
            for (const auto& solid : b.solids) {
                const auto row = material(solid.material_id);
                body.rows.push_back(row);
                auto leaf = Primitive(solid, row);
                w.put(static_cast<std::uint8_t>(solid.kind));
                Write(w, solid.half_extent);
                Write(w, solid.offset);
                Write(w, solid.rotation);
                w.real(solid.volume_m3.value_or(0));
                compound.AddShape(Vec(solid.offset), Rotation(solid.rotation), leaf.GetPtr());
            }
            const auto result = compound.Create();
            Require(result.IsValid());
            const auto& shape = result.Get();
            auto mass = shape->GetMassProperties();
            const float kg = static_cast<float>(b.mass_g) * 0.001f;
            Require(std::abs(mass.mMass - kg) <= 0.05f * kg);
            mass.ScaleToMass(kg);
            JPH::Mat44 axes;
            JPH::Vec3 inertia;
            Require(mass.DecomposePrincipalMomentsOfInertia(axes, inertia) &&
                    inertia.ReduceMin() > 0 && std::isfinite(inertia.ReduceMax()) &&
                    2 * inertia.ReduceMax() <= inertia.GetX() + inertia.GetY() + inertia.GetZ());
            const auto bounds = shape->GetLocalBounds();
            body.radius = JPH::Vec3::sMax(bounds.mMin.Abs(), bounds.mMax.Abs()).Length();
            JPH::BodyCreationSettings cfg(
                shape, Point(b.position), Rotation(b.rotation), JPH::EMotionType::Dynamic, 1);
            cfg.mOverrideMassProperties = JPH::EOverrideMassProperties::MassAndInertiaProvided;
            cfg.mMassPropertiesOverride = mass;
            cfg.mUseManifoldReduction = false;
            cfg.mMotionQuality = JPH::EMotionQuality::LinearCast;
            cfg.mMaxLinearVelocity = max_speed;
            // Bound the full angular arc of every extremity below half the thinnest
            // solid radius. LinearCast alone only sweeps the translational path.
            cfg.mMaxAngularVelocity = 0.5f * shape->GetInnerRadius() / (dt * body.radius);
            Require(cfg.mMaxAngularVelocity > 0 && Bounded(b.spin, cfg.mMaxAngularVelocity));
            cfg.mLinearVelocity = Vec(b.velocity);
            cfg.mAngularVelocity = Vec(b.spin);
            register_body(std::move(body), cfg, !b.asleep);
        }
        for (const auto& [id, part] : parts)
            Require(part.grams == part.total);
        Require(parts.size() <= 512);
        std::map<Id, Id> parents;
        w.count(scene.links.size(), kLinks);
        for (const auto& l : scene.links) {
            Require(indices.contains(l.parent) && indices.contains(l.child) &&
                    Bounded(l.pivot, 1024) && parents.emplace(l.child, l.parent).second);
            const auto& a = bodies[indices.at(l.parent)];
            const auto& b = bodies[indices.at(l.child)];
            Require(a.group == b.group && api().IsActive(a.handle) == api().IsActive(b.handle));
            for (auto id = l.parent;; id = parents.at(id)) {
                Require(id != l.child);
                if (!parents.contains(id))
                    break;
            }
            w.put(l.parent);
            w.put(l.child);
            Write(w, l.pivot);
            JPH::PointConstraintSettings joint;
            joint.mPoint1 = joint.mPoint2 = Point(l.pivot);
            system().AddConstraint(api().CreateConstraint(&joint, a.handle, b.handle));
        }
        recipe = Props::Digest(w.bytes);
    }

    void record(const JPH::Body& a,
                const JPH::Body& b,
                const JPH::ContactManifold& m,
                JPH::ContactSettings& settings,
                bool added) {
        const auto& first = bodies[a.GetID().GetIndex()];
        const auto& second = bodies[b.GetID().GetIndex()];
        const auto x = SolidIndex(first, m.mSubShapeID1), y = SolidIndex(second, m.mSubShapeID2);
        const auto& r = first.rows[x];
        const auto& s = second.rows[y];
        settings.mCombinedFriction = Friction(r.friction_milli, s.friction_milli);
        settings.mCombinedRestitution =
            static_cast<float>(std::min(r.restitution_milli, s.restitution_milli)) * 0.001f;
        const auto slot = callbacks.fetch_add(1, std::memory_order_relaxed);
        if (slot >= buffer.size())
            return;
        auto& c = buffer[slot];
        const bool flip = first.id > second.id;
        c = {first.id,
             second.id,
             x,
             y,
             {},
             static_cast<std::int16_t>(
                 std::lround(m.mWorldSpaceNormal.GetY() * (flip ? -1000 : 1000))),
             added};
        if (flip) {
            std::swap(c.first, c.second);
            std::swap(c.first_solid, c.second_solid);
        }
        const auto p = flip ? m.GetWorldSpaceContactPointOn2(0) : m.GetWorldSpaceContactPointOn1(0);
        for (unsigned i = 0; i < 3; ++i)
            c.point_mm[i] = static_cast<std::int32_t>(std::lround(p[i] * 1000));
    }
    void OnContactAdded(const JPH::Body& a,
                        const JPH::Body& b,
                        const JPH::ContactManifold& m,
                        JPH::ContactSettings& s) override {
        record(a, b, m, s, true);
    }
    void OnContactPersisted(const JPH::Body& a,
                            const JPH::Body& b,
                            const JPH::ContactManifold& m,
                            JPH::ContactSettings& s) override {
        record(a, b, m, s, false);
    }

    PropMotion motion(const Body& b) const {
        const auto q = api().GetRotation(b.handle);
        return {Array(api().GetPosition(b.handle)),
                b.suspended ? b.velocity : Array(api().GetLinearVelocity(b.handle)),
                b.suspended ? b.spin : Array(api().GetAngularVelocity(b.handle)),
                {q.GetX(), q.GetY(), q.GetZ(), q.GetW()},
                api().IsActive(b.handle),
                b.suspended,
                b.pending};
    }

    std::string capture() const {
        Writer w{"LPI1"};
        w.put(kCodecVersion);
        w.digest(Profile());
        w.digest(recipe);
        w.put(tick);
        w.count(scene.links.size(), kLinks);
        w.count(bodies.size() - 1, kBodies);
        for (std::size_t i = 1; i < bodies.size(); ++i) {
            const auto& b = bodies[i];
            w.put(b.id);
            w.put(b.group);
            w.put(scene.bodies[i - 1].part);
            w.put(scene.bodies[i - 1].mass_g);
            w.count(b.rows.size(), 8);
            w.put(b.quiet);
            w.put<std::uint8_t>(b.suspended);
            w.put<std::uint8_t>(b.was_active);
            w.put(static_cast<std::uint8_t>(b.pending));
            Write(w, b.velocity);
            Write(w, b.spin);
        }
        JPH::BodyIDVector active;
        system().GetActiveBodies(JPH::EBodyType::RigidBody, active);
        w.count(active.size(), kAwake);
        for (auto handle : active)
            w.put(bodies[handle.GetIndex()].id);
        PropSolver::Save(system(), owners, scene.links.size(), w);
        Require(w.bytes.size() <= kMaxBytes - 64);
        w.digest(Props::Digest(w.bytes));
        return std::move(w.bytes);
    }

    void load(std::string_view bytes) {
        Require(bytes.size() >= 64 && bytes.size() <= kMaxBytes);
        const auto data = bytes.substr(0, bytes.size() - 64);
        Require(Props::Digest(data) == bytes.substr(data.size()));
        Reader r{data};
        Require(r.take(4) == "LPI1" && r.get<std::uint32_t>() == kCodecVersion &&
                r.digest() == Profile() && r.digest() == recipe);
        tick = r.get<Id>();
        Require(r.count(kLinks) == scene.links.size());
        Require(r.count(kBodies) == bodies.size() - 1);
        for (std::size_t i = 1; i < bodies.size(); ++i) {
            auto& b = bodies[i];
            Require(r.get<Id>() == b.id && r.get<Id>() == b.group &&
                    r.get<Id>() == scene.bodies[i - 1].part &&
                    r.get<std::uint32_t>() == scene.bodies[i - 1].mass_g &&
                    r.count(8) == b.rows.size());
            b.quiet = r.get<std::uint8_t>();
            b.suspended = r.get<std::uint8_t>() != 0;
            b.was_active = r.get<std::uint8_t>() != 0;
            b.pending = static_cast<PropWake>(r.get<std::uint8_t>());
            b.velocity = Read(r);
            b.spin = Read(r);
            Require(b.quiet <= 30 && b.pending <= PropWake::Drive &&
                    Bounded(b.velocity, max_speed + 0.001f) && Bounded(b.spin, 100));
            Require(b.suspended || (!b.was_active && b.pending == PropWake::None &&
                                    b.velocity == PropVector{} && b.spin == PropVector{}));
            api().DeactivateBody(b.handle);
            if (b.suspended)
                api().SetMotionType(b.handle, JPH::EMotionType::Kinematic, stay);
        }
        for (const auto& [group, members] : groups)
            for (auto i : members)
                Require(bodies[i].suspended == bodies[members.front()].suspended);
        const auto n = r.count(kAwake);
        for (std::uint32_t i = 0; i < n; ++i) {
            const auto id = r.get<Id>();
            Require(indices.contains(id));
            const auto& b = bodies[indices.at(id)];
            Require(!b.suspended && !api().IsActive(b.handle));
            api().ActivateBody(b.handle);
        }
        PropSolver::Load(system(), owners, scene.links.size(), r);
        Require(capture() == bytes);
    }

    struct Plan {
        std::set<Id> paused, wake;
        std::vector<PropInput> inputs;
        PropStep result;
    };
    Plan prepare(Id next, std::span<const PropInput> inputs, const PropHorizon& h) const {
        Require(tick < UINT64_MAX && next == tick + 1 && inputs.size() <= 256 &&
                h.characters <= PhysicsSystem::kSimulationOwnerBudget &&
                h.reserved.size() <= PhysicsSystem::kSimulationColliderBudget &&
                h.non_prop_bodies <= PhysicsSystem::kPhysicsCapacity -
                                         PhysicsSystem::kTerrainBodyHeadroom - kBodies &&
                h.pairs <= kPairs && h.contacts <= kContacts);
        Plan p;
        p.result.tick = next;
        p.inputs.assign(inputs.begin(), inputs.end());
        for (const auto& in : p.inputs) {
            Require(indices.contains(in.body) && in.cause > PropWake::None &&
                    in.cause <= PropWake::Drive && Bounded(in.impulse, 1e6f) &&
                    Bounded(in.lever, 128));
            p.wake.insert(bodies[indices.at(in.body)].group);
        }
        const auto key = [&](const PropInput& in) {
            return std::tuple{bodies[indices.at(in.body)].group, in.actor, in.sequence};
        };
        std::ranges::sort(p.inputs, {}, key);
        for (std::size_t i = 1; i < p.inputs.size(); ++i)
            Require(key(p.inputs[i - 1]) != key(p.inputs[i]));
        std::set<PropHorizon::Column> columns(h.reserved.begin(), h.reserved.end());
        std::vector<JPH::Vec3> centers(bodies.size());
        for (std::size_t i = 1; i < bodies.size(); ++i) {
            const auto& b = bodies[i];
            centers[i] = JPH::Vec3(api().GetCenterOfMassPosition(b.handle));
            Require(Bounded(Array(centers[i]), 1900));
            if (b.pending != PropWake::None)
                p.wake.insert(b.group);
        }
        std::vector<bool> reserved(bodies.size()), visited(bodies.size());
        std::vector<std::size_t> queue;
        auto reserve_group = [&](Id group) {
            const auto& members = groups.at(group);
            auto proposed = columns;
            bool covered = true;
            for (auto i : members) {
                const float reach = bodies[i].radius + dt * max_speed;
                auto cell = [](float v, int width) {
                    return static_cast<std::int32_t>(std::floor(static_cast<double>(v) / width));
                };
                const auto x = centers[i].GetX(), z = centers[i].GetZ();
                for (auto a = cell(x - reach, CHUNK_SIZE_X) - 1;
                     a <= cell(x + reach, CHUNK_SIZE_X) + 1 && covered;
                     ++a)
                    for (auto b = cell(z - reach, CHUNK_SIZE_Z) - 1;
                         b <= cell(z + reach, CHUNK_SIZE_Z) + 1 && covered;
                         ++b) {
                        const PropHorizon::Column c{a, b};
                        if (proposed.insert(c).second)
                            covered = proposed.size() <= PhysicsSystem::kSimulationColliderBudget &&
                                      (!h.available || h.available(c));
                    }
            }
            if (!covered) {
                p.paused.insert(group);
                p.result.suspended += members.size();
                return;
            }
            columns.swap(proposed);
            Require(members.size() <= kAwake - queue.size());
            for (auto i : members) {
                reserved[i] = true;
                queue.push_back(i);
            }
        };
        for (const auto& [group, members] : groups) {
            bool active = p.wake.contains(group);
            for (auto i : members)
                active |= api().IsActive(bodies[i].handle) || bodies[i].was_active;
            if (active)
                reserve_group(group);
        }
        for (const auto& in : p.inputs)
            Require(!p.paused.contains(bodies[indices.at(in.body)].group) ||
                    in.impulse == PropVector{});
        std::size_t contacts = h.contacts;
        auto charge = [&](std::size_t count) {
            Require(++p.result.pairs <= kPairs - h.pairs);
            contacts += count;
            Require(contacts <= kContacts);
        };
        // A contact can wake another group in this step. Close over possible
        // wake-ups before Jolt mutates anything, including distant linked ends.
        // Each group enters the queue once. Each pair is charged once.
        for (std::size_t cursor = 0; cursor < queue.size(); ++cursor) {
            const auto i = queue[cursor];
            visited[i] = true;
            const float reach = bodies[i].radius + dt * max_speed + 0.05f;
            if (const auto count = ground_near(centers[i], reach))
                charge(bodies[i].rows.size() * count);
            for (std::size_t j = 1; j < bodies.size(); ++j) {
                if (visited[j])
                    continue;
                const float radius = reach + bodies[j].radius + (reserved[j] ? dt * max_speed : 0);
                if ((centers[i] - centers[j]).LengthSq() > radius * radius)
                    continue;
                charge(bodies[i].rows.size() * bodies[j].rows.size());
                if (!reserved[j] && !p.paused.contains(bodies[j].group))
                    reserve_group(bodies[j].group);
            }
        }
        p.result.columns = columns.size();
        return p;
    }

    void run(Plan& p, const PropHorizon& horizon) {
        auto& result = p.result;
        std::set<Id> sleeping;
        for (const auto& [group, members] : groups) {
            const bool pause = p.paused.contains(group);
            const bool suspended = bodies[members.front()].suspended;
            if (pause != suspended)
                (pause ? result.paused : result.resumed).push_back(group);
            bool inactive = true;
            for (auto i : members) {
                auto& b = bodies[i];
                if (pause && !suspended) {
                    b.was_active = api().IsActive(b.handle);
                    b.velocity = Array(api().GetLinearVelocity(b.handle));
                    b.spin = Array(api().GetAngularVelocity(b.handle));
                    api().SetMotionType(b.handle, JPH::EMotionType::Kinematic, stay);
                    api().DeactivateBody(b.handle);
                    b.suspended = true;
                } else if (!pause && suspended) {
                    api().SetMotionType(b.handle, JPH::EMotionType::Dynamic, stay);
                    if (b.was_active) {
                        api().ActivateBody(b.handle);
                        api().SetLinearAndAngularVelocity(b.handle, Vec(b.velocity), Vec(b.spin));
                    }
                    b.velocity = {};
                    b.spin = {};
                    b.pending = PropWake::None;
                    b.suspended = false;
                    b.was_active = false;
                }
                inactive &= !api().IsActive(b.handle);
            }
            if (!pause && inactive)
                sleeping.insert(group);
            if (!pause && p.wake.contains(group))
                for (auto i : members) {
                    api().ActivateBody(bodies[i].handle);
                    bodies[i].quiet = 0;
                }
        }
        for (const auto& in : p.inputs) {
            auto& b = bodies[indices.at(in.body)];
            if (b.suspended) {
                b.pending = in.cause;
                continue;
            }
            api().AddImpulse(
                b.handle, Vec(in.impulse), api().GetCenterOfMassPosition(b.handle) + Vec(in.lever));
        }
        callbacks = 0;
        Require(physics.step_solver(dt));
        const auto n = callbacks.load();
        Require(n <= kContacts - horizon.contacts);
        result.contacts.assign(buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(n));
        std::ranges::sort(result.contacts);
        std::set<Id> supported;
        for (const auto& c : result.contacts) {
            if (c.normal_y_milli > 500)
                supported.insert(c.second);
            if (c.normal_y_milli < -500)
                supported.insert(c.first);
        }
        for (const auto& [group, members] : groups) {
            if (p.paused.contains(group))
                continue;
            bool quiet = true, active = false;
            for (auto i : members) {
                auto& b = bodies[i];
                if (!api().IsActive(b.handle))
                    continue;
                active = true;
                if (supported.contains(b.id) && !p.wake.contains(group) &&
                    api().GetLinearVelocity(b.handle).LengthSq() < 0.0001f &&
                    api().GetAngularVelocity(b.handle).LengthSq() < 0.0001f) {
                    if (b.quiet < 30)
                        ++b.quiet;
                } else
                    b.quiet = 0;
                quiet &= b.quiet == 30;
            }
            if (active && sleeping.contains(group))
                result.woke.push_back(group);
            if (active && quiet) {
                for (auto i : members)
                    api().DeactivateBody(bodies[i].handle);
                result.settled.push_back(group);
            }
        }
        result.awake = system().GetNumActiveBodies(JPH::EBodyType::RigidBody);
        Require(result.awake <= kAwake);
        tick = result.tick;
    }
};

std::optional<PropIsland::Attachment> PropIsland::Inspect(std::string_view bytes) {
    return Inspect(bytes, 0);
}

std::optional<PropIsland::Attachment> PropIsland::Inspect(std::string_view bytes,
                                                          std::size_t obstacles) {
    try {
        Require(obstacles <= kObstacles);
        Require(bytes.size() > 64 && bytes.size() <= kMaxBytes);
        Reader r{bytes.substr(0, bytes.size() - 64)};
        Require(Props::Digest(r.bytes) == bytes.substr(r.bytes.size()));
        Require(r.take(4) == "LPI1" && r.get<std::uint32_t>() == kCodecVersion &&
                r.digest() == Profile());
        static_cast<void>(r.digest());
        Attachment attachment;
        attachment.tick = r.get<Id>();
        attachment.links = r.count(kLinks);
        const auto count = r.count(kBodies);
        std::set<Id> ids;
        std::vector<PropSolver::Owner> owners{{0, static_cast<std::uint32_t>(1 + obstacles)}};
        for (std::size_t i = 0; i < count; ++i) {
            const auto id = r.get<Id>(), group = r.get<Id>(), part = r.get<Id>();
            const auto grams = r.get<std::uint32_t>();
            Require(id && id < (Id{1} << 63) && (ids.empty() || id > *ids.rbegin()) && part &&
                    part < (Id{1} << 63) && group && group < (Id{1} << 63) && grams &&
                    grams <= 1000000000);
            ids.insert(id);
            attachment.bodies.push_back({group, part, grams});
            const auto solids = r.count(8);
            Require(solids);
            owners.push_back({static_cast<std::uint32_t>(i + 1), solids});
            Require(r.get<std::uint8_t>() <= 30 && r.get<std::uint8_t>() <= 1 &&
                    r.get<std::uint8_t>() <= 1 &&
                    r.get<std::uint8_t>() <= static_cast<std::uint8_t>(PropWake::Drive));
            Require(Bounded(Read(r), max_speed + 0.001f) && Bounded(Read(r), 100));
        }
        const auto active = r.count(kAwake);
        for (std::uint32_t i = 0; i < active; ++i)
            Require(ids.erase(r.get<Id>()) == 1);
        PropSolver::Validate(owners, attachment.links, r);
        return attachment;
    } catch (const Invalid&) {
        return {};
    }
}

PropIsland::PropIsland() = default;
PropIsland::~PropIsland() = default;

bool PropIsland::Open(const PropScene& scene,
                      const ResolvePropMaterial& resolve,
                      unsigned workers) {
    try {
        auto next = std::make_unique<Impl>();
        next->init(scene, resolve, workers);
        m_impl.swap(next);
        return true;
    } catch (const Invalid&) {
        return false;
    }
}
bool PropIsland::Restore(const PropScene& scene,
                         const ResolvePropMaterial& resolve,
                         std::string_view bytes,
                         unsigned workers) {
    try {
        auto next = std::make_unique<Impl>();
        next->init(scene, resolve, workers);
        next->load(bytes);
        m_impl.swap(next);
        return true;
    } catch (const Invalid&) {
        return false;
    }
}
std::string PropIsland::Capture() const {
    try {
        if (m_impl)
            return m_impl->capture();
    } catch (const Invalid&) {}
    return {};
}
std::optional<PropMotion> PropIsland::Motion(Id id) const {
    if (!m_impl || !m_impl->indices.contains(id))
        return {};
    return m_impl->motion(m_impl->bodies[m_impl->indices.at(id)]);
}
bool PropIsland::Step(Id tick,
                      std::span<const PropInput> inputs,
                      const PropHorizon& horizon,
                      PropStep& out) {
    if (!m_impl)
        return false;
    try {
        auto plan = m_impl->prepare(tick, inputs, horizon);
        const auto before = m_impl->capture();
        try {
            m_impl->run(plan, horizon);
        } catch (...) {
            const auto resolve = [&](std::string_view key) {
                return m_impl->materials.find(key)->second;
            };
            if (!Restore(m_impl->scene, resolve, before, m_impl->workers))
                throw std::logic_error("Prop solver rollback failed");
            throw;
        }
        out = std::move(plan.result);
        return true;
    } catch (const Invalid&) {
        return false;
    }
}
} // namespace Luminumbra::Systems
