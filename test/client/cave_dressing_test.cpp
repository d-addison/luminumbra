#include "../fixtures/CaveTunnel.h"
#include "../rendering/AtlasGlowFixture.h"
#include "../rendering/RouteReadability.h"
#include "../support/UniqueTempPath.h"
#include "app/CaveContent.h"
#include "app/CaveDressing.h"
#include "app/CaveLive.h"
#include "app/FrameAudioState.h"
#include "audio/AcousticEnvironmentEstimator.h"
#include "audio/PropAudio.h"
#include "persistence/WorldSaveService.h"
#include "rendering/TerrainAnchor.h"

#include <glm/gtc/type_ptr.hpp>
#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <thread>

namespace {
namespace app = Luminumbra::Client::App;
namespace audio = Luminumbra::Client::Audio;
namespace prop = Luminumbra::Client::PropAudio;
namespace render = Luminumbra::Rendering;
namespace terrain = Luminumbra::World;
using Luminumbra::Vec3;
using Json = nlohmann::json;

struct Mixer {
    std::map<std::uint64_t, std::string> live;
    std::set<std::string> hum;
    std::uint64_t starts = 0;

    std::uint64_t
    UpdateBiomeLoop(const std::string& event, std::uint64_t handle, Vec3, float gain) {
        EXPECT_GT(gain, 0);
        if (!handle) {
            handle = ++starts;
            live.emplace(handle, event);
        }
        EXPECT_EQ(live.at(handle), event);
        return handle;
    }
    void StopEvent(std::uint64_t handle) {
        EXPECT_EQ(live.erase(handle), 1u);
    }
    void PlayAmbientLoop(const std::string& event, Vec3, float) {
        EXPECT_TRUE(hum.insert(event).second);
    }
    void SetAmbientVolume(const std::string& event, float) {
        EXPECT_TRUE(hum.contains(event));
    }
    void StopAmbientLoop(const std::string& event) {
        EXPECT_EQ(hum.erase(event), 1u);
    }
};

class AtlasCaveDressing : public ::testing::Test {
protected:
    const Luminumbra::IVec3 origin{-16, -8, -16};
    CaveFixture::Surveys surveys;
    std::unique_ptr<CaveFixture::Sampler> world = CaveFixture::Tunnel(false);
    std::unique_ptr<CaveFixture::View> view = CaveFixture::Collision(*world, origin);
    std::shared_ptr<const terrain::CaveRoute> route = surveys.run(*world, *view, origin);
    Luminumbra::TestSupport::GlowFixture glow = Luminumbra::TestSupport::CaveGlow();
    app::CaveAssets assets;
    app::CavePresentation presentation;
    Mixer mixer;
    render::LandmarkHum hum;
    std::vector<render::Landmark> lights;
    Json doc, frames, ceiling;
    Vec3 anchor{};

    void SetUp() override {
        ASSERT_EQ(route->access, terrain::CaveAccess::Walkable);
        // Editing and saving also need the floating mirrors of the survey water.
        for (const auto& chunk : world->snapshot_streamed_chunks()) {
            chunk->water_level_data.assign(256, 4.5f);
            chunk->water_sim_terrain_height.assign(256, 4.5f);
            chunk->water_flow_data.assign(256, Luminumbra::Vec2(0));
            chunk->water_edge_flux.assign(512, 0);
            ASSERT_TRUE(chunk->has_complete_water_state());
        }
        const auto mounts = Json::parse(terrain::CaveMountManifest(*route));
        frames = mounts.at("mounts");
        ASSERT_EQ(mounts.at("opening_key"),
                  Json::parse(terrain::CaveSocketManifest(*route)).at("opening_key"));
        doc = {{"schema", "luminumbra.cave_dressing.v1"},
               {"kit_id", glow.kit.kitId},
               {"opening_key", mounts.at("opening_key")},
               {"clusters", Json::array()}};
        app::KitSocket socket;
        socket.name = "root";
        socket.frame.axes = {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}};
        auto& prism = glow.kit.parts.at("prism");
        prism.prop->sockets.push_back(socket);
        for (std::size_t i = 0; i < glow.levels.size(); ++i) {
            auto model = std::make_shared<render::StaticDrawSnapshot>();
            auto& draw = model->draws.emplace_back();
            auto mesh = std::make_shared<render::StaticMesh>();
            mesh->bounds = {{-.04, 0, -.04}, {.04, .12, .04}};
            draw.mesh = mesh;
            draw.material = glow.levels[i];
            assets.models.emplace(prism.lodGlbs[i], model);
        }
        auto sound = std::make_shared<prop::PartSound>();
        sound->kit_id = glow.kit.kitId;
        sound->part_id = "prism";
        sound->surface_id = "crystal";
        sound->material_id = "glass";
        sound->sound_id = "water";
        assets.soundRevision = 8;
        sound->revision = assets.soundRevision;
        for (const auto layer : {prop::Layer::Drip, prop::Layer::Impact}) {
            const std::string id = layer == prop::Layer::Drip ? "drop" : "splash";
            sound->events[id] = layer;
            sound->layers[layer] = {800, 400, .1f, .2f, .1f, 400, id, false};
            glow.bank["events"][id] = {{"is_3d", true}, {"files", {id + ".ogg"}}};
        }
        assets.sounds.emplace("prism", sound);
        for (const auto& frame : frames) {
            if (frame.at("role") == "ceiling" && frame.at("axes").at(1).at(1) < -.99999 &&
                frame.at("origin_m").at(0) > 8 && frame.at("origin_m").at(0) < 28) {
                ceiling = frame;
                break;
            }
        }
        ASSERT_FALSE(ceiling.is_null());
        anchor = Vec3(origin) + Vector(ceiling.at("origin_m"));
        doc["clusters"].push_back(Row(ceiling, "pendant"));
    }

    static Vec3 Vector(const Json& xyz) {
        return {xyz.at(0).get<float>(), xyz.at(1).get<float>(), xyz.at(2).get<float>()};
    }

    Json Row(const Json& frame, const std::string& id) const {
        return {{"id", id},
                {"socket", frame.at("socket")},
                {"role", frame.at("role")},
                {"part", "prism"},
                {"attachment", "root"},
                {"placement", {{"origin_m", frame.at("origin_m")}, {"axes", frame.at("axes")}}},
                {"exclusion", {{"min_m", {-.05, -.01, -.05}}, {"max_m", {.05, .13, .05}}}},
                {"light", glow.profile},
                {"sound", {{"sound_id", "water"}, {"drip", "drop"}, {"impact", "splash"}}}};
    }

    void Fit() {
        presentation.fitted = app::FitCaveDressing(route, glow.kit, assets, glow.bank, doc.dump());
    }

    void Refused(const std::string& reason) {
        try {
            Fit();
            FAIL() << "accepted invalid dressing";
        } catch (const std::invalid_argument& e) {
            EXPECT_NE(std::string(e.what()).find(reason), std::string::npos) << e.what();
        }
    }

    app::CaveDraws Frame(std::size_t lod = 0) {
        auto draws = presentation.Frame(world.get(), mixer, anchor, 0, lod);
        lights.clear();
        if (draws)
            render::OfferAuthoredLights(lights, *draws, anchor);
        hum.update(mixer, lights, false);
        return draws;
    }
};

TEST_F(AtlasCaveDressing, SilentUnlitPartRequiresItsSurveyedOpening) {
    auto& row = doc.at("clusters").front();
    row.erase("sound");
    row.erase("light");
    doc["opening_key"] = "foreign";
    Refused("dressing identity");
    doc["opening_key"] = terrain::CaveOpeningKey(*route);
    Fit();
    ASSERT_TRUE(Frame());
    EXPECT_TRUE(lights.empty());
    EXPECT_TRUE(mixer.live.empty());
    EXPECT_TRUE(mixer.hum.empty());
}

TEST_F(AtlasCaveDressing, RotatedSocketRefusedAndCorrectedFrameReplaysEveryEdge) {
    auto& prop = glow.kit.parts.at("prism").prop;
    if (!prop) {
        FAIL() << "prop is missing";
    }
    auto& socket = prop->sockets.front().frame;
    const auto yaw = [&](double degrees) {
        const auto a = glm::radians(degrees);
        socket.axes = {{{std::cos(a), 0, -std::sin(a)}, {0, 1, 0}, {std::sin(a), 0, std::cos(a)}}};
    };
    yaw(5.1);
    Refused("socket angle");
    yaw(4.9);
    socket.origin[0] = .021;
    Refused("socket position");
    socket.origin[0] = .019;
    Fit();
    const auto draws = Frame();
    ASSERT_TRUE(draws);
    ASSERT_EQ(draws->draws.size(), 1u);
    const auto& draw = draws->draws.front();
    const auto m = glm::make_mat4(draw.model.data());
    const auto actual = m * glm::dvec4(.019, 0, 0, 1);
    EXPECT_LE(glm::distance(glm::dvec3(actual), glm::dvec3(anchor)), .02);
    for (int axis = 0; axis < 3; ++axis) {
        const auto i = static_cast<std::size_t>(axis);
        const auto direction = glm::dmat3(m) * glm::make_vec3(socket.axes[i].data());
        const auto target = Vector(ceiling.at("axes").at(i));
        EXPECT_GE(glm::dot(direction, glm::dvec3(target)), std::cos(glm::radians(5.)));
    }
    const auto& box = draw.world_bounds;
    const Vec3 lo(glm::make_vec3(box.minimum.data()));
    const Vec3 hi(glm::make_vec3(box.maximum.data()));
    view->solid_count = 1;
    view->solids.front().center = (lo + hi) * .5f;
    view->solids.front().half_extents = (hi - lo) * .5f;
    CaveFixture::Replay(*view, *route);
}

TEST_F(AtlasCaveDressing, ReturnBlockedOnlyBetweenNodesAndFarGeometryCannotEscape) {
    // The flat ceiling faces down with X towards the exit. A narrow tip
    // reaches 3 cm into the crown at the midpoint and clears both end caps.
    auto& row = doc.at("clusters").front();
    const double tip = anchor.y - route->nodes.front().feet_y - 2.67;
    row["exclusion"] = {{"min_m", {.245, 0, -3}}, {"max_m", {.255, tip, 3}}};
    const auto setTip = [&](const std::string& name, double length) {
        auto& model = assets.models.at(name);
        auto changed = std::make_shared<render::StaticDrawSnapshot>(*model);
        auto mesh = std::make_shared<render::StaticMesh>();
        mesh->bounds = {{.246, 0, -3}, {.254, length, 3}};
        changed->draws.front().mesh = mesh;
        model = changed;
    };
    setTip("near.glb", tip);
    setTip("far.glb", tip);
    Refused("return path blocked");
    row["exclusion"]["max_m"][1] = tip - .15;
    setTip("near.glb", tip - .16);
    Refused("geometry outside bounds");
    setTip("far.glb", tip - .16);
    Fit();
    EXPECT_TRUE(Frame(1));
}

TEST_F(AtlasCaveDressing, RoofEditRetiresBothBedsHumAndLightAndRejectsStaleCompletion) {
    Fit();
    const auto pending = presentation.fitted;
    ASSERT_TRUE(Frame());
    ASSERT_EQ(presentation.motes.size(), 1u);
    const auto mote = presentation.motes.front();
    EXPECT_EQ(mote.source, render::EffectSource::CaveDressing);
    EXPECT_NEAR(glm::distance(mote.position, anchor), 0, .001);
    ASSERT_TRUE(Frame(1));
    ASSERT_EQ(presentation.motes.size(), 1u);
    EXPECT_TRUE(mote.same_place(presentation.motes.front()));
    ASSERT_EQ(lights.size(), 1u);
    EXPECT_NEAR(glm::distance(lights.front().light.position, anchor), 0, .001);
    EXPECT_EQ(mixer.live.size(), 2u);
    EXPECT_TRUE(mixer.hum.contains("quiet"));
    ASSERT_TRUE(Frame(1));
    EXPECT_EQ(mixer.starts, 2u);
    ASSERT_FALSE(render::TerrainRemovesAnchor(*world, anchor));
    ASSERT_GT(world->EditTerrainVoxel(anchor, 2.f, false, nullptr), 0);
    ASSERT_TRUE(render::TerrainRemovesAnchor(*world, anchor));
    EXPECT_FALSE(Frame());
    EXPECT_TRUE(presentation.motes.empty());
    EXPECT_TRUE(lights.empty());
    EXPECT_TRUE(mixer.live.empty());
    EXPECT_TRUE(mixer.hum.empty());
    EXPECT_FALSE(presentation.fitted);
    presentation.fitted = pending;
    EXPECT_FALSE(Frame());
    EXPECT_EQ(mixer.starts, 2u);
}

TEST_F(AtlasCaveDressing, WorldResetAndRefusedDrawsDropTheOpening) {
    Fit();
    Luminumbra::Client::App::FrameAudioState state;
    state.caves.fitted = presentation.fitted;
    state.Reset();
    EXPECT_FALSE(state.caves.fitted);

    ASSERT_TRUE(Frame());
    presentation.Retire(mixer);
    EXPECT_FALSE(presentation.fitted);
    EXPECT_TRUE(mixer.live.empty());
    EXPECT_FALSE(Frame());
    EXPECT_EQ(mixer.starts, 2u);
}

TEST_F(AtlasCaveDressing, EngineSetDressesTheRouteRepeatablyWithDistanceLevels) {
    const auto set = app::MakeEngineCaveSet();
    const auto draw = [&](Vec3 eye) {
        app::CavePresentation other;
        other.fitted = app::PlanCaveDressing(route, *set);
        Mixer quiet;
        return other.Frame(world.get(), quiet, eye, 0);
    };
    const auto first = draw(anchor);
    const auto second = draw(anchor);
    // Static props change to the third mesh at 320 m and to the fourth at 620 m.
    const auto far = draw(anchor + Vec3(400, 0, 0));
    ASSERT_TRUE(first && second && far);
    ASSERT_EQ(first->draws.size(), second->draws.size());
    ASSERT_EQ(first->draws.size(), far->draws.size());
    bool fine = false;
    for (std::size_t i = 0; i < first->draws.size(); ++i) {
        EXPECT_EQ(first->draws[i].key, second->draws[i].key);
        EXPECT_EQ(first->draws[i].model, second->draws[i].model);
        EXPECT_EQ(first->draws[i].mesh, second->draws[i].mesh);
        fine = fine || first->draws[i].mesh->identity.ends_with("_lod0");
        EXPECT_TRUE(far->draws[i].mesh->identity.ends_with("_lod2"));
    }
    EXPECT_TRUE(fine);
}

TEST_F(AtlasCaveDressing, LiveSurveyPublishesDropsAndRefitsDressing) {
    app::CaveLive live([&](const auto&, Vec3) { return std::vector<Luminumbra::IVec3>{origin}; });
    app::CavePresentation shown;
    Mixer quiet;
    const auto published = [&] {
        for (int i = 0; i < 5000 && !shown.fitted; ++i) {
            live.Tick(surveys.jobs, *world, anchor, shown, nullptr);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return shown.fitted != nullptr;
    };
    ASSERT_TRUE(published());
    ASSERT_TRUE(shown.Frame(world.get(), quiet, anchor, 0));

    live.Tick(surveys.jobs, *world, anchor + Vec3(500, 0, 0), shown, nullptr);
    EXPECT_FALSE(shown.fitted);
    ASSERT_TRUE(published());

    // The client's order: the next frame ticks before it sees the stale opening.
    ASSERT_GT(world->EditTerrainVoxel(anchor, 2.f, false, nullptr), 0);
    live.Tick(surveys.jobs, *world, anchor, shown, nullptr);
    EXPECT_FALSE(shown.Frame(world.get(), quiet, anchor, 0));
    ASSERT_FALSE(shown.fitted);
    EXPECT_TRUE(published()) << "no new fit after digging";

    live.Reset();
    shown.fitted.reset();
    EXPECT_TRUE(published());
}

TEST_F(AtlasCaveDressing, CapStableAcrossManifestOrderAndFloodRetiresEverything) {
    auto& rows = doc.at("clusters");
    rows.clear();
    std::set<std::string> roles;
    for (const auto& frame : frames) {
        roles.insert(frame.at("role").get<std::string>());
        rows.push_back(Row(frame, "crystal_" + std::to_string(rows.size())));
    }
    ASSERT_EQ(roles.size(), 3u);
    ASSERT_GT(rows.size(), 32u);
    Fit();
    const auto first = Frame();
    ASSERT_TRUE(first);
    ASSERT_EQ(first->draws.size(), 32u);
    EXPECT_EQ(lights.size(), 8u);
    std::reverse(rows.begin(), rows.end());
    Fit();
    const auto second = Frame();
    ASSERT_TRUE(second);
    ASSERT_EQ(first->draws.size(), second->draws.size());
    for (std::size_t i = 0; i < first->draws.size(); ++i)
        EXPECT_EQ(first->draws[i].key, second->draws[i].key);
    const auto slab = world->find_streamed_chunk({-1, 0, -1});
    ASSERT_NE(slab, nullptr);
    slab->water_depth_mm.front() = 2000;
    EXPECT_FALSE(Frame());
    EXPECT_TRUE(lights.empty());
    EXPECT_TRUE(mixer.live.empty());
    EXPECT_TRUE(mixer.hum.empty());
}

TEST_F(AtlasCaveDressing, WorldSaveBytesIdenticalWhileLitAndAudible) {
    namespace fs = std::filesystem;
    Luminumbra::WorldStreamingState state;
    for (const auto& chunk : world->snapshot_streamed_chunks()) {
        ASSERT_TRUE(state.insert_chunk(chunk));
    }
    ASSERT_EQ(state.size(), 4u);
    const auto save = [&] {
        Luminumbra::TestSupport::ScopedTempFile root("cave_save_", "");
        Luminumbra::Persistence::WorldSaveService service;
        std::vector<std::string> errors;
        if (!service.save_world(state, root.Path(), &errors))
            throw std::runtime_error(errors.empty() ? "cave save refused" : errors.front());
        std::map<fs::path, std::string> files;
        for (const auto& file : fs::recursive_directory_iterator(root.Path())) {
            if (!file.is_regular_file())
                continue;
            std::ifstream input(file.path(), std::ios::binary);
            if (!input)
                throw std::runtime_error("unreadable cave save");
            files.emplace(file.path().lexically_relative(root.Path()),
                          std::string(std::istreambuf_iterator<char>(input), {}));
        }
        return files;
    };
    EXPECT_FALSE(Frame());
    const auto off = save();
    ASSERT_FALSE(off.empty());
    ASSERT_FALSE(off.begin()->second.empty());
    Fit();
    ASSERT_TRUE(Frame());
    ASSERT_FALSE(lights.empty());
    ASSERT_FALSE(mixer.live.empty());
    EXPECT_EQ(save(), off);
    presentation.fitted.reset();
    EXPECT_FALSE(Frame());
    EXPECT_TRUE(mixer.live.empty());
    EXPECT_TRUE(mixer.hum.empty());
}

TEST_F(AtlasCaveDressing, RoofedDripHasStrongerRoomResponseThanOpenGround) {
    Fit();
    ASSERT_TRUE(Frame());
    ASSERT_EQ(mixer.live.size(), 2u);
    // Probe the same stone planes with and without the surveyed roof. Limit
    // the horizontal extent to the tunnel so near-horizontal rays can escape.
    const auto floor = route->sockets.at(ceiling.at("socket").get<std::size_t>()).floor;
    const auto ear = (floor + presentation.playing.point) * .5f;
    const auto response = [&](bool roofed) {
        audio::EstimatorConfig config;
        config.rays_per_frame = config.probe_count;
        audio::AcousticEnvironmentEstimator estimator(config);
        const auto result = estimator.Update(ear, 1.f / 60, [&](Vec3 p, Vec3 d, float range) {
            audio::AcousticProbeHit hit;
            const auto plane = [&](float delta, float axis) {
                if (std::abs(axis) < .0001f)
                    return;
                const auto t = delta / axis;
                if (t > 0 && t < range && (!hit.hit || t < hit.distance)) {
                    hit.hit = true;
                    hit.distance = t;
                }
            };
            plane(floor.y - p.y, d.y);
            if (roofed) {
                plane(anchor.y - p.y, d.y);
                plane(2.1f - p.z, d.z);
                plane(-2.1f - p.z, d.z);
            }
            return hit;
        });
        EXPECT_EQ(estimator.RawEstimate().valid_samples, config.probe_count);
        EXPECT_GT(estimator.RawEstimate().hit_samples, 0u);
        return result;
    };
    const auto outdoors = response(false);
    const auto room = response(true);
    EXPECT_GT(room.wet, outdoors.wet);
    EXPECT_GT(room.decay, outdoors.decay);
}

TEST_F(AtlasCaveDressing, BindingsFailClosedAndNightReadabilityUsesSharedGate) {
    auto& row = doc.at("clusters").front();
    row["sound"]["drip"] = "splash";
    Refused("sound layer");
    row["sound"]["drip"] = "drop";
    row["light"]["intensity"] = 9;
    Refused("emission intensity");
    row["light"] = glow.profile;
    Fit();
    ASSERT_TRUE(Frame());
    ASSERT_EQ(lights.size(), 1u);
    EXPECT_FLOAT_EQ(lights.front().light.intensity, 5.f);
    // Synthetic tone-mapped controls exercise the exact percentage boundaries.
    // The software GL fixture supplies independent shader readback.
    using namespace Luminumbra::TestSupport;
    const StepPair good{{105, 105, 105, 255}, {60, 60, 60, 255}};
    std::vector<StepPair> pairs(100, good);
    for (std::size_t i = 0; i < 5; ++i)
        pairs[i].step = pairs[i].ground;
    EXPECT_TRUE(Readable(pairs));
    pairs[5].step = pairs[5].ground;
    EXPECT_FALSE(Readable(pairs));
    pairs[5] = good;
    pairs[6].step = {255, 255, 255, 255};
    EXPECT_TRUE(Readable(pairs));
    pairs[7].step = pairs[6].step;
    EXPECT_FALSE(Readable(pairs));
}
} // namespace
