// A body that walks into an uneven wall (#2982). The courses run the real biped
// controller through the shared step on an analytic wall, a heightfield cliff
// and a voxel wall of marching-cube facets with lumps, at several approach
// angles and gaits.
#include "luminumbra_common/animation/RigCompanion.h"
#include "luminumbra_common/body/BipedMotion.h"
#include "luminumbra_common/body/BodyCodec.h"
#include "luminumbra_common/body/CollisionView.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using namespace luminumbra::body;

constexpr BodyKey kOwner{BodyKind::Avatar, 17, 1};

// `long_prone`: the prone stance is a capsule lying along the body's heading,
// 1.9 m from end to end, so a turn swings its ends through a wide circle.
RigGeometry Rig(bool long_prone = false) {
    RigGeometry rig;
    rig.roles.resize(2);
    rig.roles[0].id = "base";
    rig.roles[1].parent = 0;
    rig.roles[1].id = "view";
    rig.viewOrigin = {0, 1'700'000, 90'000};
    rig.eyeRoles = {1};
    rig.roles[1].local.position = rig.viewOrigin;
    rig.capabilities = kCapView | kCapBipedGait;
    rig.gait.push_back({"step", 1200000, {}});
    rig.envelope = {1'800'000, 150'000, 350'000};
    for (const int height : {1800, 1200, 600}) {
        RigShape capsule;
        capsule.local.position.y = height * 500;
        capsule.dimensions = {150000, height * 500 - 150000, 0};
        if (long_prone && height == 600) {
            capsule.local.position.y = 150000;
            capsule.local.rotation = {707107, 0, 0, 707107}; // axis y -> heading (z)
            capsule.dimensions = {150000, 800000, 0};
        }
        std::vector<RigShape> shapes{capsule};
        if (long_prone && height == 600) {
            // A raised chest keeps the stance 550 mm tall, as the posture rules need.
            RigShape chest;
            chest.local.position.y = 300000;
            chest.dimensions = {150000, 100000, 0};
            shapes.push_back(chest);
        }
        rig.stances.push_back({std::to_string(height), shapes});
    }
    return rig;
}

std::shared_ptr<const BodyProfile> Profile(bool long_prone = false) {
    const auto rig = Rig(long_prone);
    const auto pin = Sha256Hex("base.view:1700,90/1800,1200,600/r150/stride1200");
    const std::string json =
        R"({"schema":"luminumbra.body_profile.v1","id":"fixture","revision":1,
        "rig":{"plan":"biped","authority":")" +
        pin + R"("},
        "physical":{"mass_g":80000,"media":["ground"],"materials":[1]},
        "features":[{"id":"motion.balanced","module":42,"api":{"major":1,"minor":0},
        "state":{"schema":1,"bytes":52},"phase":"motion","queries":8,
        "writes":["root","posture","gait","camera","cost"],"verbs":["core.stance_step"]},
        {"id":"stamina","module":2,"api":{"major":1,"minor":0},"phase":"cost"},
        {"id":"injury","module":3,"api":{"major":1,"minor":0},"phase":"constraint"}]})";
    ProfileInputs in;
    in.rig = &rig;
    in.rig_authority = pin;
    in.profile = json;
    ProfileError error;
    std::shared_ptr<const BodyProfile> result;
    if (!CompileBodyProfile(in, result, error))
        throw std::runtime_error(error.message);
    return result;
}

// ----- the walls ------------------------------------------------------------------

enum class Wall {
    Box,         // one analytic slab
    Cliff,       // a heightfield cliff, straight
    CliffRugged, // the same cliff with generated-terrain noise on its top
    Voxel,       // marching-cube facets with lumps (amplitude in mm)
};

std::uint64_t Mix(std::uint64_t v) {
    v += 0x9e3779b97f4a7c15ULL;
    v = (v ^ (v >> 30)) * 0xbf58476d1ce4e5b9ULL;
    v = (v ^ (v >> 27)) * 0x94d049bb133111ebULL;
    return v ^ (v >> 31);
}

// A deterministic value in [-amp, amp].
int Lump(std::int64_t x, std::int64_t y, std::int64_t amp) {
    if (amp == 0)
        return 0;
    const auto h = Mix(static_cast<std::uint64_t>(x + 100000) * 1315423911ULL ^
                       static_cast<std::uint64_t>(y + 100000) * 2654435761ULL);
    return static_cast<int>(static_cast<std::int64_t>(h % static_cast<std::uint64_t>(2 * amp + 1)) -
                            amp);
}

constexpr int kWallRow = 8;    // the cell row of the wall: world z in [8, 9) m
constexpr int kWallHeight = 4; // metres
constexpr int kWallBase = 500; // the wall face's mean z inside its cell, mm
constexpr int kSlabs = kWallHeight;

using Pt = std::array<std::uint16_t, 3>;

void Tri(TerrainLayers& layers, std::uint8_t& slot, std::uint16_t cell, Pt a, Pt b, Pt c) {
    TerrainFacet f;
    f.y = 0;
    f.cell = cell;
    f.face = slot++;
    f.vertices = {a, b, c};
    layers.facets.push_back(f);
}

// The facets of one wall cell (x metres east of the column's west edge, world
// lattice X): floor, a lumpy face from the floor to `kWallHeight`, and the top.
void WallCell(TerrainLayers& layers, int cell_x, std::int64_t world_x, int amp) {
    const auto cell = static_cast<std::uint16_t>(kWallRow * 16 + cell_x);
    std::uint8_t slot = 0;
    const auto z = [&](int a, int j) {
        return static_cast<std::uint16_t>(kWallBase + Lump(world_x + a, j, amp));
    };
    const auto at = [&](int a, int j) {
        return Pt{
            static_cast<std::uint16_t>(a * 1000), static_cast<std::uint16_t>(j * 1000), z(a, j)};
    };
    // Floor, normal up.
    Tri(layers, slot, cell, {0, 0, 0}, {0, 0, z(0, 0)}, {1000, 0, z(1, 0)});
    Tri(layers, slot, cell, {0, 0, 0}, {1000, 0, z(1, 0)}, {1000, 0, 0});
    // Face, normal towards -z.
    for (int j = 0; j < kSlabs; ++j) {
        Tri(layers, slot, cell, at(0, j), at(1, j + 1), at(1, j));
        Tri(layers, slot, cell, at(0, j), at(0, j + 1), at(1, j + 1));
    }
    // Top, normal up.
    const auto top = static_cast<std::uint16_t>(kSlabs * 1000);
    const auto t0 = z(0, kSlabs);
    const auto t1 = z(1, kSlabs);
    Tri(layers, slot, cell, {0, top, t0}, {0, top, 1000}, {1000, top, 1000});
    Tri(layers, slot, cell, {0, top, t0}, {1000, top, 1000}, {1000, top, t1});
}

struct World {
    Wall wall = Wall::Box;
    int amp = 0;
    std::vector<SweepCandidate> extra; // more solids on the analytic ground
    std::unique_ptr<PreparedCollisionView> view;

    World(Wall w, int amplitude, std::vector<SweepCandidate> more = {})
        : wall(w)
        , amp(amplitude)
        , extra(std::move(more)) {
        if (wall == Wall::Box)
            return;
        view = std::make_unique<PreparedCollisionView>();
        view->valid = true;
        view->frozen = true;
        std::uint64_t id = 1;
        for (std::int32_t cz = -1; cz <= 0; ++cz) {
            for (std::int32_t cx = -4; cx <= 3; ++cx) {
                auto& column = view->columns[view->column_count++];
                column.id = id++;
                column.x = cx;
                column.z = cz;
                for (int z = 0; z < static_cast<int>(kColumnSide); ++z) {
                    for (int x = 0; x < static_cast<int>(kColumnSide); ++x) {
                        const std::int64_t wx = cx * 16 + x;
                        const std::int64_t wz = cz * 16 + z;
                        float h = 0.0f;
                        if (wz >= kWallRow + 1 && cz == 0) {
                            h = static_cast<float>(kWallHeight);
                            if (wall == Wall::CliffRugged)
                                h += static_cast<float>(Lump(wx, wz, 1200)) / 1000.0f;
                        }
                        column.heights[static_cast<std::size_t>(z) * kColumnSide +
                                       static_cast<std::size_t>(x)] = h;
                    }
                }
                if (wall == Wall::Voxel && cz == 0) {
                    auto layers = std::make_shared<TerrainLayers>();
                    for (int x = 0; x < 16; ++x) {
                        const auto cell = static_cast<std::size_t>(kWallRow * 16 + x);
                        layers->replaced[cell] = true;
                    }
                    for (std::size_t cell = 0; cell < 256; ++cell) {
                        layers->offsets[cell] = static_cast<std::uint32_t>(layers->facets.size());
                        if (layers->replaced[cell])
                            WallCell(*layers,
                                     static_cast<int>(cell % 16),
                                     cx * 16 + static_cast<std::int64_t>(cell % 16),
                                     amp);
                    }
                    layers->offsets[256] = static_cast<std::uint32_t>(layers->facets.size());
                    column.layers = layers;
                }
            }
        }
    }

    SweepFault gather(const BodyState& s, CandidateSet& set, WorkBudget& budget) const {
        if (wall == Wall::Box) {
            SweepCandidate floor;
            floor.target.kind = floor.kind = CandidateKind::Box;
            floor.target.geometry = detail::SolidId({1, 1, 0}, 0);
            floor.priority = Obstruction::Solid;
            floor.origin_mm = {0, -500, 0};
            floor.half_mm = {200000, 500, 200000};
            SweepCandidate slab = floor;
            slab.target.geometry = detail::SolidId({3, 1, 0}, 0);
            // The face matches the cliffs' mean face.
            slab.origin_mm = {0, 2000, 8000 + kWallBase + 100};
            slab.half_mm = {200000, 2000, 100};
            std::vector<SweepCandidate> all{floor, slab};
            all.insert(all.end(), extra.begin(), extra.end());
            for (const auto& box : all) {
                if (const auto f = AddCandidate(set, box, budget); f != SweepFault::None)
                    return f;
            }
            return SweepFault::None;
        }
        GatherBox box;
        box.min = {static_cast<float>(s.position_mm[0] - 1500) / 1000.0f,
                   static_cast<float>(s.position_mm[1] - 300) / 1000.0f,
                   static_cast<float>(s.position_mm[2] - 1500) / 1000.0f};
        box.max = {static_cast<float>(s.position_mm[0] + 1500) / 1000.0f,
                   static_cast<float>(s.position_mm[1] + 2300) / 1000.0f,
                   static_cast<float>(s.position_mm[2] + 1500) / 1000.0f};
        return GatherCandidates(*view, box, set, budget);
    }
};

// ----- the walker -----------------------------------------------------------------

enum class Gait {
    Walk,
    Jog,
    Run
};

struct Walker {
    std::shared_ptr<const BodyProfile> profile;
    BipedStances rig;
    std::unique_ptr<BipedModules> modules_;
    BodyRegistry registry;
    StepHooks hooks;
    World world;
    Gait gait;
    std::int16_t strafe = 0;   // the stick sideways
    bool forward = true;       // hold the stick forward
    bool backward = false;     // hold the stick back (wins over forward)
    std::int16_t look_yaw = 0; // yaw units asked each tick
    bool without_wish = false; // the controller reports no wish (the old behaviour)
    bool rewrite = false;      // a later module rewrites the velocity

    Walker(Wall wall,
           int amp,
           Gait g,
           std::int64_t yaw_units,
           std::vector<SweepCandidate> extra = {},
           int posture = 0,
           bool long_prone = false)
        : profile(Profile(long_prone))
        , world(wall, amp, std::move(extra))
        , gait(g) {
        if (CompileStances(Rig(long_prone), rig) != SweepFault::None)
            throw std::runtime_error("stance fixture");
        modules_ = std::make_unique<BipedModules>(*profile, rig);
        BodyState state;
        state.posture = static_cast<std::uint8_t>(posture);
        state.key = kOwner;
        state.position_mm = {0, 20, 4000};
        state.yaw = static_cast<std::int32_t>(yaw_units);
        state.stamina = 10000;
        state.support.kind = SupportKind::Rigid;
        registry.Add(BodyEntry(state, rig.sets.at(static_cast<std::size_t>(posture))));
        hooks.decide_modules = [this](const DecideInput& in, BodyState& s, Decision& d) {
            const auto fault = modules().Decide(in, s, d);
            if (without_wish)
                d.has_wish = false;
            if (rewrite)
                d.velocity_mm_s[0] += 1;
            return fault;
        };
        hooks.posture = [this](const DecideInput& in,
                               BodyState& s,
                               SweepShapeSet& shapes,
                               const CandidateSet& set,
                               WorkBudget& budget) {
            return modules().Posture(in, s, shapes, set, budget);
        };
        hooks.candidates =
            [this](const BodyKey&, const BodyState& s, CandidateSet& set, WorkBudget& budget) {
                return world.gather(s, set, budget);
            };
    }

    BipedModules& modules() {
        return *modules_;
    }

    const BodyState& state() const {
        return registry.Find(kOwner)->ledger.state();
    }

    BodyStepResult step() {
        BodyIntentV1 command;
        command.axes[0] = strafe;
        command.axes[1] = backward ? -32767 : (forward ? 32767 : 0);
        command.look_yaw = look_yaw;
        command.pace = gait == Gait::Jog ? 52428 : 65535;
        if (gait != Gait::Walk)
            command.held = kHeldSprint;
        command.tick = state().tick + 1;
        command.command_sequence = static_cast<std::uint32_t>(command.tick);
        command.key = kOwner;
        std::vector<std::uint8_t> bytes;
        if (!EncodeIntent(command, bytes).ok())
            throw std::runtime_error("encode");
        BodyIntentV1 decoded;
        if (!DecodeIntent(bytes, decoded).ok())
            throw std::runtime_error("decode");
        registry.Find(kOwner)->ledger.Admit(decoded);
        return StepBodies(registry, state().tick + 1, hooks);
    }
};

struct Slide {
    int contact_tick = -1;     // the first tick with a contact
    std::int64_t distance = 0; // along the wall, from the first contact to the end
    std::int64_t speed = 0;    // mm/s along the wall, ticks 30..90 after contact
    std::int64_t into = 0;     // deepest penetration past the wall's mean face, mm
    std::int64_t final_speed = 0;
    int faults = 0;       // isolated per-body faults (#2977), counted but not a failure here
    bool refused = false; // the step was refused
    int stuck = 0; // ticks after contact whose travel was under 10 mm while a slide was wanted
};

constexpr double kTop[] = {3600.0, 4800.0, 6000.0}; // mm/s for walk, jog (pace 0.8), run

std::int64_t YawForAngle(double degrees, int sign) {
    const double units = degrees * 256.0 * sign;
    auto y = static_cast<std::int64_t>(std::llround(units));
    y %= kYawUnitsPerTurn;
    return y < 0 ? y + kYawUnitsPerTurn : y;
}

Slide Walk(Wall wall, int amp, Gait gait, int approach_degrees, int sign, int ticks = 240) {
    // The approach angle is measured from the wall's tangent: 90 is head on.
    const auto yaw = YawForAngle(90.0 - approach_degrees, sign);
    Walker walker(wall, amp, gait, yaw);
    Slide out;
    std::vector<std::array<std::int64_t, 3>> track;
    std::int64_t x_contact = 0;
    for (int t = 1; t <= ticks; ++t) {
        const auto result = walker.step();
        if (result.status != StepStatus::Published) {
            out.refused = true;
            std::fprintf(stderr,
                         "tick %d status %d reason %d fault %s\n",
                         t,
                         static_cast<int>(result.status),
                         static_cast<int>(result.reason),
                         std::string(SweepFaultName(result.fault)).c_str());
            break;
        }
        const auto& s = walker.state();
        out.faults += static_cast<int>(result.isolated);
        track.push_back({s.position_mm[0], s.position_mm[2], 0});
        if (out.contact_tick < 0) {
            for (const auto& hit : result.published.front().contacts) {
                if (std::abs(hit.normal[2]) > 16000 || std::abs(hit.normal[0]) > 16000) {
                    out.contact_tick = t;
                    x_contact = s.position_mm[0];
                    break;
                }
            }
        }
        if (std::abs(s.position_mm[0]) > 60000)
            break;
    }
    if (out.contact_tick < 0)
        return out;
    const auto& last = track.back();
    out.distance = std::abs(last[0] - x_contact);
    const auto at = [&](int t) {
        return track[static_cast<std::size_t>(std::min<int>(t, static_cast<int>(track.size())) -
                                              1)];
    };
    out.speed = std::abs(at(out.contact_tick + 90)[0] - at(out.contact_tick + 30)[0]) * 30 / 60;
    for (const auto& p : track)
        out.into = std::max<std::int64_t>(out.into, p[1] + 150 - (8000 + kWallBase));
    const auto& end = track.size() >= 2 ? track[track.size() - 2] : track.back();
    out.final_speed = std::abs(last[0] - end[0]) * 30;
    for (std::size_t i = static_cast<std::size_t>(out.contact_tick); i + 1 < track.size(); ++i) {
        if (std::abs(track[i + 1][0] - track[i][0]) < 10)
            ++out.stuck;
    }
    return out;
}

struct Scene {
    Wall wall;
    int amp;
    const char* name;
};
constexpr Scene kFlat[] = {{Wall::Box, 0, "flat box"},
                           {Wall::Cliff, 0, "heightfield cliff"},
                           {Wall::CliffRugged, 0, "rugged cliff"}};
constexpr Scene kLumpy[] = {{Wall::Voxel, 0, "voxel wall"}, {Wall::Voxel, 100, "lumpy voxel wall"}};
constexpr Gait kGaits[] = {Gait::Walk, Gait::Jog, Gait::Run};

double Ideal(Gait gait, int approach_degrees) {
    return kTop[static_cast<int>(gait)] * std::cos(approach_degrees * 3.14159265358979 / 180.0);
}

// Walking steeply into a wall slides no faster than the walker's own wish
// gives along it. Before #2982 the controller turned the clipped velocity by
// at most its turn cap and rescaled it to full speed every tick, so every
// approach steeper than the cap slid at about cos(cap) of the top speed.
TEST(BodyWallSlide, SteepApproachSlidesAtTheWishProjection) {
    for (const auto* group : {kFlat, kLumpy}) {
        const std::size_t count = group == kFlat ? std::size(kFlat) : std::size(kLumpy);
        for (std::size_t i = 0; i < count; ++i) {
            const auto& scene = group[i];
            for (const Gait gait : kGaits) {
                for (const int sign : {1, -1}) {
                    for (const int angle : {60, 75}) {
                        const auto r = Walk(scene.wall, scene.amp, gait, angle, sign);
                        EXPECT_GE(r.contact_tick, 0) << scene.name;
                        EXPECT_FALSE(r.refused) << scene.name << " approach " << angle;
                        // Lumps may add a little; the old rule gave 2 to 4 times this.
                        EXPECT_LE(static_cast<double>(r.speed), 1.45 * Ideal(gait, angle) + 50.0)
                            << scene.name << " gait " << static_cast<int>(gait) << " sign " << sign
                            << " approach " << angle;
                    }
                }
            }
        }
    }
}

// A shallow approach still slides at its projection and does not stick.
TEST(BodyWallSlide, ShallowApproachStillSlidesSmoothly) {
    for (const auto* group : {kFlat, kLumpy}) {
        const std::size_t count = group == kFlat ? std::size(kFlat) : std::size(kLumpy);
        for (std::size_t i = 0; i < count; ++i) {
            const auto& scene = group[i];
            for (const Gait gait : kGaits) {
                for (const int sign : {1, -1}) {
                    for (const int angle : {15, 30}) {
                        const auto r = Walk(scene.wall, scene.amp, gait, angle, sign);
                        EXPECT_GE(static_cast<double>(r.speed), 0.8 * Ideal(gait, angle))
                            << scene.name << " gait " << static_cast<int>(gait) << " sign " << sign
                            << " approach " << angle;
                        EXPECT_LE(r.stuck, 5) << scene.name << " approach " << angle;
                        EXPECT_LE(r.into, scene.amp + 10) << scene.name << " approach " << angle;
                    }
                }
            }
        }
    }
}

// Straight into an uneven wall: each lump deflects the body, and the old rule
// carried it along the wall for 20 m at walking speed.
TEST(BodyWallSlide, HeadOnIntoAnUnevenWallDoesNotCarryTheBodyAlong) {
    for (const Gait gait : kGaits) {
        for (const int sign : {1, -1}) {
            const auto r = Walk(Wall::Voxel, 100, gait, 90, sign);
            EXPECT_GE(r.contact_tick, 0);
            EXPECT_LT(r.distance, 3000) << "gait " << static_cast<int>(gait) << " sign " << sign;
        }
    }
}

// The open field is untouched: with no contact the wish changes nothing.
TEST(BodyWallSlide, OpenFieldMotionIsIdenticalWithAndWithoutTheWish) {
    for (const Gait gait : kGaits) {
        Walker with(Wall::Box, 0, gait, 180 * 256); // walking away from the wall
        Walker without(Wall::Box, 0, gait, 180 * 256);
        without.without_wish = true;
        for (int t = 1; t <= 150; ++t) {
            ASSERT_EQ(with.step().status, StepStatus::Published);
            ASSERT_EQ(without.step().status, StepStatus::Published);
            ASSERT_EQ(with.state(), without.state()) << "tick " << t;
        }
        // And the body really walked at the gait's top speed.
        EXPECT_NEAR(std::abs(with.state().velocity_mm_s[2]), kTop[static_cast<int>(gait)], 30.0);
    }
}

// A module that rewrites the velocity after the controller (an action, a fall
// recovery, buoyancy) owns it: the controller's wish no longer describes it.
TEST(BodyWallSlide, AVelocityRewrittenByAnotherModuleIsNotLimited) {
    Walker free(Wall::Box, 0, Gait::Walk, YawForAngle(90.0 - 60, 1));
    free.rewrite = true;
    Walker limited(Wall::Box, 0, Gait::Walk, YawForAngle(90.0 - 60, 1));
    std::int64_t free_x = 0, limited_x = 0;
    for (int t = 1; t <= 200; ++t) {
        ASSERT_EQ(free.step().status, StepStatus::Published);
        ASSERT_EQ(limited.step().status, StepStatus::Published);
    }
    free_x = std::abs(free.state().velocity_mm_s[0]);
    limited_x = std::abs(limited.state().velocity_mm_s[0]);
    EXPECT_GT(free_x, 3000);    // the old slide, at about full walking speed
    EXPECT_LT(limited_x, 2000); // 3600 * cos(60 degrees) = 1800
}

// Two hosts that run the same ticks agree on every tick, wall or not.
TEST(BodyWallSlide, TwoRunsOfTheSameWallWalkAgreeOnEveryTick) {
    for (const Scene& scene : {kFlat[0], kLumpy[1]}) {
        Walker a(scene.wall, scene.amp, Gait::Run, YawForAngle(90.0 - 60, 1));
        Walker b(scene.wall, scene.amp, Gait::Run, YawForAngle(90.0 - 60, 1));
        for (int t = 1; t <= 200; ++t) {
            const auto ra = a.step();
            const auto rb = b.step();
            ASSERT_EQ(ra.status, rb.status) << scene.name;
            ASSERT_EQ(a.state(), b.state()) << scene.name << " tick " << t;
        }
    }
}

// A player pressed into a wall walks out again: take the stick back and the
// body leaves within a few ticks, from a slide and from a head-on stop.
TEST(BodyWallSlide, WalksFreeAfterPressingIntoTheWall) {
    for (const Scene& scene : {kFlat[0], kLumpy[1]}) {
        for (const int angle : {45, 90}) {
            for (const int sign : {1, -1}) {
                Walker walker(scene.wall, scene.amp, Gait::Walk, YawForAngle(90.0 - angle, sign));
                for (int t = 1; t <= 120; ++t)
                    ASSERT_EQ(walker.step().status, StepStatus::Published);
                const auto wall_z = walker.state().position_mm[2];
                walker.backward = true;
                for (int t = 1; t <= 60; ++t)
                    ASSERT_EQ(walker.step().status, StepStatus::Published);
                EXPECT_LT(walker.state().position_mm[2], wall_z - 1500)
                    << scene.name << " approach " << angle << " sign " << sign;
            }
        }
    }
}

SweepCandidate
Solid(std::uint32_t id, std::array<std::int64_t, 3> origin, std::array<std::int64_t, 3> half) {
    SweepCandidate box;
    box.target.kind = box.kind = CandidateKind::Box;
    box.target.geometry = detail::SolidId({id, 1, 0}, 0);
    box.priority = Obstruction::Solid;
    box.origin_mm = origin;
    box.half_mm = {half[0], half[1], half[2]};
    return box;
}

// A pillar in front of the wall is a bump on the path: a body that slides
// along the wall at a shallow angle gets past it.
TEST(BodyWallSlide, ShallowSlideGetsPastABumpInTheWall) {
    for (const int sign : {1, -1}) {
        // A pillar 400 wide and 400 deep in front of the wall face (z = 8500),
        // 3 m to either side of the start.
        std::vector<SweepCandidate> pillars;
        pillars.push_back(Solid(10, {3000, 1000, 8300}, {200, 1000, 200}));
        pillars.push_back(Solid(11, {-3000, 1000, 8300}, {200, 1000, 200}));
        Walker walker(Wall::Box, 0, Gait::Walk, YawForAngle(90.0 - 20, sign), pillars);
        for (int t = 1; t <= 300; ++t)
            ASSERT_EQ(walker.step().status, StepStatus::Published);
        EXPECT_GT(std::abs(walker.state().position_mm[0]), 8000) << "sign " << sign;
    }
}

// A ledge lower than the step height is climbed on the way into the wall, at
// any angle: the step is taken before any contact limits the slide.
TEST(BodyWallSlide, ALowLedgeIsStillClimbedOnTheWayToTheWall) {
    for (const int angle : {90, 60, 30}) {
        std::vector<SweepCandidate> ledge;
        ledge.push_back(Solid(12, {0, 100, 6500}, {200000, 100, 100}));
        Walker walker(Wall::Box, 0, Gait::Walk, YawForAngle(90.0 - angle, 1), ledge);
        std::int64_t top = 0;
        for (int t = 1; t <= 200; ++t) {
            ASSERT_EQ(walker.step().status, StepStatus::Published);
            top = std::max(top, walker.state().position_mm[1]);
        }
        EXPECT_GE(top, 190) << "approach " << angle;
    }
}

// An inside corner stops the body without a fault or a penetration, and the
// body walks out of it.
TEST(BodyWallSlide, AnInsideCornerStopsTheBodyAndLetsItWalkOut) {
    std::vector<SweepCandidate> side;
    side.push_back(Solid(13, {-3000 - 100, 2000, 5000}, {100, 2000, 6000}));
    Walker walker(Wall::Box, 0, Gait::Run, YawForAngle(90.0 - 45, -1), side);
    for (int t = 1; t <= 200; ++t)
        ASSERT_EQ(walker.step().status, StepStatus::Published);
    EXPECT_GE(walker.state().position_mm[0], -3000 + 150 - 10);
    EXPECT_LE(walker.state().position_mm[2], 8500 - 150 + 10);
    walker.backward = true;
    for (int t = 1; t <= 90; ++t)
        ASSERT_EQ(walker.step().status, StepStatus::Published);
    EXPECT_LT(walker.state().position_mm[2], 8500 - 1500);
}

// ----- turning in contact (#3003) -------------------------------------------------
//
// A turn used to be dropped at the first contact of the tick, so a body pressed
// against a wall could not turn at all. The courses press a body into the wall
// (and into a corner), then turn it on the spot.

constexpr std::int64_t kCornerFace = -250; // the side wall's face, mm (the body is 150 wide)
constexpr double kPi = 3.14159265358979;

std::int64_t SignedYaw(std::int64_t delta) {
    delta %= kYawUnitsPerTurn;
    if (delta > kYawUnitsPerTurn / 2)
        delta -= kYawUnitsPerTurn;
    if (delta < -kYawUnitsPerTurn / 2)
        delta += kYawUnitsPerTurn;
    return delta;
}

struct TurnSetup {
    int posture = 0;           // 0 standing, 1 crouched, 2 crawling
    bool long_prone = false;   // the crawling body is 1.9 m long
    bool corner = false;       // a second wall on the walker's side
    bool hold_forward = false; // keep the stick into the wall while turning
    int sign = 1;              // turn direction
    int turn_ticks = 15;
    int look = 12 * 256; // yaw units asked per tick
};

struct TurnRun {
    std::int64_t turned = 0;          // yaw gained over the turning ticks
    std::int64_t into_z = -1'000'000; // deepest past the wall's face, mm
    std::int64_t into_x = -1'000'000; // deepest past the side wall's face, mm
    std::int64_t pushed = 0;          // how far the turn moved the body into the wall, mm
    std::int64_t gain_when_free = 0;  // the same turn with nothing near
    bool refused = false;
    std::vector<std::array<std::int64_t, 4>> track; // x, z, yaw per turning tick, status
};

void Extent(const BodyState& s, const TurnSetup& setup, TurnRun& run) {
    const double half = setup.long_prone && setup.posture == 2 ? 800.0 : 0.0;
    const double phi =
        static_cast<double>(s.yaw) * 2.0 * kPi / static_cast<double>(kYawUnitsPerTurn);
    const auto ext_z =
        static_cast<std::int64_t>(std::llround(std::abs(std::cos(phi)) * half)) + 150;
    const auto ext_x =
        static_cast<std::int64_t>(std::llround(std::abs(std::sin(phi)) * half)) + 150;
    run.into_z = std::max<std::int64_t>(run.into_z, s.position_mm[2] + ext_z - 8500);
    if (setup.corner)
        run.into_x = std::max<std::int64_t>(run.into_x, ext_x - s.position_mm[0] + kCornerFace);
}

std::vector<SweepCandidate> SideWall(const TurnSetup& setup) {
    std::vector<SweepCandidate> out;
    if (setup.corner)
        out.push_back(Solid(21, {kCornerFace - 100, 2000, 5000}, {100, 2000, 6000}));
    return out;
}

TurnRun TurnOnTheSpot(const TurnSetup& setup, bool free_field = false) {
    TurnRun run;
    Walker walker(Wall::Box,
                  0,
                  Gait::Walk,
                  0,
                  free_field ? std::vector<SweepCandidate>{} : SideWall(setup),
                  setup.posture,
                  setup.long_prone);
    if (!free_field) {
        // Press into the wall (and the corner).
        walker.forward = true;
        if (setup.corner)
            walker.strafe = -32767;
        for (int t = 0; t < 700; ++t) {
            if (walker.step().status != StepStatus::Published) {
                run.refused = true;
                return run;
            }
        }
    }
    walker.forward = setup.hold_forward && !free_field;
    walker.strafe = setup.hold_forward && setup.corner && !free_field ? -32767 : 0;
    walker.look_yaw = static_cast<std::int16_t>(setup.look * setup.sign);
    const auto start = walker.state();
    for (int t = 0; t < setup.turn_ticks; ++t) {
        const auto result = walker.step();
        if (result.status != StepStatus::Published) {
            run.refused = true;
            return run;
        }
        const auto& s = walker.state();
        Extent(s, setup, run);
        run.track.push_back({s.position_mm[0], s.position_mm[2], s.yaw, 0});
    }
    run.turned = SignedYaw(walker.state().yaw - start.yaw);
    run.pushed = walker.state().position_mm[2] - start.position_mm[2];
    return run;
}

// The yaw a free turn gains in the same number of ticks.
std::int64_t FreeTurn(const TurnSetup& setup) {
    return TurnOnTheSpot(setup, true).turned;
}

// The turn is as good as in the open (the yaw rate is the controller's, not the
// wall's), the body stays out of the walls, and the turn does not push it in.
void ExpectTurnsFree(const TurnSetup& setup, const std::string& what) {
    const auto free = FreeTurn(setup);
    ASSERT_NE(free, 0) << what;
    const auto run = TurnOnTheSpot(setup);
    ASSERT_FALSE(run.refused) << what;
    EXPECT_EQ(run.turned, free) << what << ": the turn is not shortened by the wall";
    EXPECT_LE(run.into_z, 6) << what << ": into the wall";
    if (setup.corner) {
        EXPECT_LE(run.into_x, 6) << what << ": into the corner wall";
    }
    EXPECT_LE(run.pushed, 2) << what << ": the turn pushes the body into the wall";
}

TEST(BodyTurnInContact, AStandingBodyTurnsOnTheSpotAgainstAWall) {
    for (const int sign : {1, -1}) {
        TurnSetup setup;
        setup.sign = sign;
        ExpectTurnsFree(setup, "standing, no stick, sign " + std::to_string(sign));
    }
}

TEST(BodyTurnInContact, AStandingBodyTurnsWhileThePushIntoTheWallContinues) {
    for (const int sign : {1, -1}) {
        TurnSetup setup;
        setup.sign = sign;
        setup.hold_forward = true;
        const auto free = FreeTurn(setup);
        const auto run = TurnOnTheSpot(setup);
        ASSERT_FALSE(run.refused);
        EXPECT_EQ(run.turned, free) << "sign " << sign;
        EXPECT_LE(run.into_z, 6) << "sign " << sign;
    }
}

TEST(BodyTurnInContact, ABodyTurnsOnTheSpotInACorner) {
    for (const int sign : {1, -1}) {
        for (const bool push : {false, true}) {
            TurnSetup setup;
            setup.corner = true;
            setup.sign = sign;
            setup.hold_forward = push;
            ExpectTurnsFree(setup,
                            std::string("corner, ") + (push ? "pushing" : "no stick") + ", sign " +
                                std::to_string(sign));
        }
    }
}

TEST(BodyTurnInContact, ACrouchedBodyTurnsAgainstAWallAndInACorner) {
    for (const bool corner : {false, true}) {
        for (const bool push : {false, true}) {
            for (const int sign : {1, -1}) {
                TurnSetup setup;
                setup.posture = 1;
                setup.corner = corner;
                setup.hold_forward = push;
                setup.sign = sign;
                ExpectTurnsFree(setup,
                                std::string("crouched, ") + (corner ? "corner" : "wall") +
                                    (push ? ", pushing" : ", no stick") + ", sign " +
                                    std::to_string(sign));
            }
        }
    }
}

TEST(BodyTurnInContact, ACrawlingBodyTurnsAgainstAWallAndInACorner) {
    for (const bool corner : {false, true}) {
        for (const bool push : {false, true}) {
            for (const int sign : {1, -1}) {
                TurnSetup setup;
                setup.posture = 2;
                setup.corner = corner;
                setup.hold_forward = push;
                setup.sign = sign;
                ExpectTurnsFree(setup,
                                std::string("crawling, ") + (corner ? "corner" : "wall") +
                                    (push ? ", pushing" : ", no stick") + ", sign " +
                                    std::to_string(sign));
            }
        }
    }
}

// A crawling body that is long swings its ends through a circle. Head on to the
// wall the ends swing away from it, so the whole turn is granted; the body is
// not held at the wall by its own length.
TEST(BodyTurnInContact, ALongCrawlingBodyHeadOnTurnsFullyWithoutEnteringTheWall) {
    for (const int sign : {1, -1}) {
        TurnSetup setup;
        setup.posture = 2;
        setup.long_prone = true;
        setup.sign = sign;
        ExpectTurnsFree(setup, "long crawl, no stick, sign " + std::to_string(sign));
    }
    // With the stick held into the wall the body may creep forward as its far
    // end swings away, so only the wall and the turn itself are judged: it turns
    // well past a quarter turn and never enters the wall.
    for (const int sign : {1, -1}) {
        TurnSetup setup;
        setup.posture = 2;
        setup.long_prone = true;
        setup.hold_forward = true;
        setup.sign = sign;
        const auto run = TurnOnTheSpot(setup);
        ASSERT_FALSE(run.refused);
        EXPECT_LE(run.into_z, 6) << "long crawl, pushing, sign " << sign;
        EXPECT_GT(std::abs(run.turned), kYawUnitsPerTurn / 4)
            << "long crawl, pushing, sign " << sign;
    }
}

// In a corner, a turn would swing one end into a wall whichever way it goes.
// The turn is granted only as far as the pose it ends in is free: the body
// never enters the wall.
TEST(BodyTurnInContact, ALongCrawlingBodyAlongTheWallDoesNotSwingAnEndIntoIt) {
    for (const int sign : {1, -1}) {
        TurnSetup setup;
        setup.posture = 2;
        setup.long_prone = true;
        setup.corner = true;
        setup.sign = sign;
        setup.turn_ticks = 30;
        const auto run = TurnOnTheSpot(setup);
        ASSERT_FALSE(run.refused);
        std::string path;
        for (const auto& row : run.track)
            path += " (" + std::to_string(row[0]) + "," + std::to_string(row[1]) + "," +
                    std::to_string(row[2]) + ")";
        EXPECT_LE(run.into_x, 6) << "sign " << sign << path;
        EXPECT_LE(run.into_z, 6) << "sign " << sign << path;
        // Both ends are a few millimetres from a wall, so no turn fits: the body
        // holds its heading. (It turns again once it has walked away, see
        // ABodyThatTurnedAgainstAWallWalksAwayFromIt.)
        EXPECT_EQ(run.turned, 0) << "sign " << sign << path;
    }
}

// After the turn the body walks out of the wall: it faces away and goes.
TEST(BodyTurnInContact, ABodyThatTurnedAgainstAWallWalksAwayFromIt) {
    for (const int posture : {0, 1, 2}) {
        Walker walker(Wall::Box, 0, Gait::Walk, 0, {}, posture, posture == 2);
        walker.forward = true;
        for (int t = 0; t < 700; ++t)
            ASSERT_EQ(walker.step().status, StepStatus::Published);
        const auto pressed = walker.state().position_mm[2];
        walker.forward = false;
        walker.look_yaw = 12 * 256;
        for (int t = 0; t < 15; ++t)
            ASSERT_EQ(walker.step().status, StepStatus::Published);
        walker.look_yaw = 0;
        // About-face at the controller's own rate: it is half a turn or more.
        const auto turned = std::abs(SignedYaw(walker.state().yaw));
        EXPECT_GE(turned, kYawUnitsPerTurn * 40 / 100) << "posture " << posture;
        walker.forward = true;
        for (int t = 0; t < 400; ++t)
            ASSERT_EQ(walker.step().status, StepStatus::Published);
        EXPECT_LT(walker.state().position_mm[2], pressed - 800) << "posture " << posture;
    }
}

// The open field is unchanged: the same course away from any wall is identical
// run to run.
TEST(BodyTurnInContact, TwoRunsOfTheSameTurnAgreeOnEveryTick) {
    TurnSetup setup;
    setup.corner = true;
    setup.hold_forward = true;
    const auto a = TurnOnTheSpot(setup);
    const auto b = TurnOnTheSpot(setup);
    ASSERT_FALSE(a.refused);
    EXPECT_EQ(a.track, b.track);
    TurnSetup crawl;
    crawl.posture = 2;
    crawl.long_prone = true;
    crawl.corner = true;
    EXPECT_EQ(TurnOnTheSpot(crawl).track, TurnOnTheSpot(crawl).track);
}
} // namespace
