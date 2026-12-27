#include "../support/AllocationScope.h"
#include "luminumbra_client/rendering/cloth/ClothPresentation.h"
#include "luminumbra_common/animation/SkinnedMeshFormat.h"
#include "luminumbra_common/core/CaptureContentPaths.h"
#include "luminumbra_common/core/JobSystem.h"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <limits>
#include <memory>
#include <new>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>
#include <vector>

namespace {
using namespace Luminumbra::Rendering::Cloth;
namespace anim = luminumbra::animation;
using Json = nlohmann::json;

std::filesystem::path PanelPath() {
    return std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "test/fixtures/cloth-panel.json";
}

TEST(ClothAsset, LoadsOpenPanelAndSelectsExclusiveRanges) {
    std::string error;
    const auto asset = Asset::Load(PanelPath(), error);
    ASSERT_TRUE(asset) << error;
    EXPECT_TRUE(error.empty());
    EXPECT_EQ(asset->data().points.size(), 4u);
    EXPECT_EQ(asset->data().capsules.front().joint_b, "tip");
    ASSERT_NE(asset->level(0), nullptr);
    ASSERT_NE(asset->level(8), nullptr);
    EXPECT_TRUE(asset->level(0)->detail);
    EXPECT_FALSE(asset->level(8)->detail);
    EXPECT_EQ(asset->level(24), nullptr);
    EXPECT_EQ(asset->level(-1), nullptr);
}

TEST(ClothAsset, RejectsMalformedCountsGeometryAndNumbersWithReasons) {
    std::string text, error;
    ASSERT_TRUE(Luminumbra::Filesystem::capture_content_paths().read_file(PanelPath(), text, 4096));
    ASSERT_TRUE(Asset::Decode(text, error)) << error;
    const auto refuse = [&](const std::string& bytes) {
        error.clear();
        EXPECT_FALSE(Asset::Decode(bytes, error));
        EXPECT_FALSE(error.empty());
    };
    refuse(text.substr(0, text.size() / 2));
    refuse(text + "[]");
    refuse(text + '\0');
    refuse(std::string(8 * 1024 * 1024 + 1, ' '));
    refuse(R"({"version":1,)" + text.substr(1));
    refuse(std::string(20000, '[') + std::string(20000, ']'));
    const auto base = Json::parse(text);
    const auto change = [&](const char* path, const Json& value) {
        SCOPED_TRACE(path);
        auto candidate = base;
        candidate[Json::json_pointer(path)] = value;
        refuse(candidate.dump());
    };
    change("/version", 2);
    change("/extra", true);
    change("/vertices", 4);
    change("/vertices", 1'000'001);
    change("/points", Json::array());
    change("/points/0", {0, 0});
    change("/points/0/3", -1);
    change("/points/0/4", 5);
    change("/points/0/0", std::numeric_limits<float>::quiet_NaN());
    change("/points/1", base.at("points").at(0));
    change("/edges/0/0", -1);
    change("/edges/0/1", 1.5);
    change("/edges/0/0", 4'294'967'296ull);
    change("/edges/0/1", 4);
    change("/shears/0/0", 4);
    change("/tethers", {{1, 1}});
    change("/bends", {{0, 1, 4}});
    change("/triangles/0", {0, 1, 0});
    change("/pins/1/0", 0);
    change("/pins/0/1", 1.1);
    change("/bindings/0/0", 3);
    change("/bindings/0/2", 9);
    change("/bindings/0/4", 0.75);
    change("/capsules/0/0", "");
    change("/capsules/0/8", 0);
    change("/limits/teleport", 0);
    change("/levels/0/1", 0);
    change("/levels/0/2", 9);
    change("/levels/1/0", 8);
    change("/material/weight", 0);
    change("/material/bend", "NaN");
    change("/material/damping", -1);
    change("/material/air_drag", 1e100);
    auto too_many = base;
    for (int i = 0; i < 32; ++i)
        too_many["capsules"].push_back(base.at("capsules").front());
    refuse(too_many.dump());
    const auto offset = text.find("0.0015");
    ASSERT_NE(offset, std::string::npos);
    refuse(std::string(text).replace(offset, 6, "NaN"));
    refuse(std::string(text).replace(offset, 6, "1e999"));

    const auto panel = Asset::Decode(text, error);
    ASSERT_TRUE(panel) << error;
    auto data = panel->data();
    data.material.wetness_factor = std::numeric_limits<float>::infinity();
    EXPECT_FALSE(Asset::Create(data, error));
    EXPECT_FALSE(error.empty());
    data = panel->data();
    data.points.front().rest.z = std::numeric_limits<float>::quiet_NaN();
    EXPECT_FALSE(Asset::Create(data, error));
    EXPECT_FALSE(error.empty());
}

anim::SkinnedMeshAsset PanelMesh(const Pattern& data) {
    anim::SkinnedMeshAsset mesh;
    mesh.vertices.resize(data.vertices);
    mesh.joints.resize(2);
    mesh.joints[0].nameHash = anim::HashJointName("mount");
    mesh.joints[1].nameHash = anim::HashJointName("tip");
    mesh.joints[1].parentIndex = 0;
    // Recover a non-identity bind translation before applying the skin palette.
    mesh.joints[0].inverseBind[14] = -0.05f;
    mesh.joints[1].inverseBind[12] = -1;
    mesh.joints[1].inverseBind[14] = -0.05f;
    for (const auto& v : data.points) {
        auto& vertex = mesh.vertices[v.vertex];
        vertex.pos[0] = v.rest.x;
        vertex.pos[1] = v.rest.y;
        vertex.pos[2] = v.rest.z;
        vertex.weights[0] = 255;
        vertex.norm[2] = 1;
    }
    mesh.vertices.back().weights[0] = 255;
    mesh.vertices.back().norm[2] = 1;
    mesh.morphTargets.resize(1);
    mesh.morphTargets.front().name[0] = 'z';
    mesh.morphDeltas.resize(data.vertices);
    mesh.morphDeltas[3].position[2] = -0.25f;
    return mesh;
}

TEST(ClothAsset, BindingRejectsMissingAndAmbiguousJointsOrInvalidVertexStreams) {
    std::string error;
    const auto panel = Asset::Load(PanelPath(), error);
    ASSERT_TRUE(panel) << error;
    auto mesh = PanelMesh(panel->data());
    ASSERT_TRUE(BindSkin(panel, mesh, error)) << error;
    // Duplicate "mount" while retaining "tip" so only duplicate detection rejects it.
    auto duplicate_mount = mesh;
    duplicate_mount.joints.push_back(duplicate_mount.joints[0]);
    error.clear();
    EXPECT_FALSE(BindSkin(panel, duplicate_mount, error));
    EXPECT_FALSE(error.empty());
    // Duplicate "tip" while retaining "mount".
    auto duplicate_tip = mesh;
    duplicate_tip.joints.push_back(duplicate_tip.joints[1]);
    error.clear();
    EXPECT_FALSE(BindSkin(panel, duplicate_tip, error));
    EXPECT_FALSE(error.empty());
    // Missing required joint "tip".
    mesh.joints[1].nameHash = anim::HashJointName("other");
    error.clear();
    EXPECT_FALSE(BindSkin(panel, mesh, error));
    EXPECT_FALSE(error.empty());
    mesh = PanelMesh(panel->data());
    mesh.vertices[1].joints[0] = 2;
    EXPECT_FALSE(BindSkin(panel, mesh, error));
    mesh.vertices[1].joints[0] = 0;
    mesh.morphDeltas.pop_back();
    EXPECT_FALSE(BindSkin(panel, mesh, error));
    mesh.vertices.clear();
    EXPECT_FALSE(BindSkin(panel, mesh, error));
}

TEST(ClothPresentation, SharedViewOutputUsesMorphPaletteAndNamedContacts) {
    std::string error;
    const auto panel = Asset::Load(PanelPath(), error);
    ASSERT_TRUE(panel) << error;
    const auto skin = BindSkin(panel, PanelMesh(panel->data()), error);
    ASSERT_TRUE(skin) << error;
    Presentation cloth;
    const auto slot = cloth.add(skin);
    std::array<SkinFrame, 1> frames{};
    ASSERT_TRUE(cloth.advance({}, frames));
    EXPECT_EQ(cloth.output(slot).result, Result::Skinned);
    EXPECT_TRUE(cloth.output(slot).deltas.empty());
    constexpr Settings enabled{true};
    EXPECT_FALSE(cloth.advance(enabled, frames));
    EXPECT_EQ(cloth.output(slot).result, Result::Invalid);

    std::array<float, 32> palette{};
    palette[0] = palette[5] = palette[10] = palette[15] = 1;
    palette[16] = palette[21] = palette[26] = palette[31] = 1;
    palette[12] = palette[28] = 2;
    frames[0].palette = palette;
    frames[0].model[3].y = 3;
    frames[0].frame.gravity = {};
    frames[0].morph.x = 1;
    std::size_t calls = 0;
    bool advanced = false;
    {
        const Luminumbra::TestSupport::AllocationScope scope;
        advanced = cloth.advance(enabled, frames);
        calls = scope.calls();
    }
    ASSERT_TRUE(advanced);
    EXPECT_EQ(calls, 0u);
    const auto output = cloth.output(slot);
    ASSERT_EQ(output.result, Result::Simulated);
    EXPECT_TRUE(output.refitted);
    ASSERT_EQ(output.deltas.size(), 3u);
    // The left sample lies inside the capsule and moves away. The morph takes the right
    // sample clear. Omitting the bind translation puts the capsule on the sample instead.
    EXPECT_LT(output.deltas[0].z, -0.045f);
    EXPECT_GT(output.deltas[1].z, -0.01f);
    EXPECT_NEAR(output.deltas[2].z, 0.5f * (output.deltas[0].z + output.deltas[1].z), 1e-6f);
    std::array<glm::vec3, 5> local{}, observer{};
    local[4].z = observer[4].z = 0.02f;
    ASSERT_TRUE(output.apply(local));
    ASSERT_TRUE(output.apply(observer));
    EXPECT_EQ(local, observer);
    EXPECT_EQ(local[0], glm::vec3(0));
    EXPECT_FLOAT_EQ(local[4].z, 0.02f + output.deltas[2].z);
    EXPECT_FALSE(output.apply(std::span(local).first(4)));

    // Turn the mesh around the vertical axis. Both sample and collider must follow.
    frames[0].model[0].x = -1;
    frames[0].model[2].z = -1;
    frames[0].frame.teleport = true;
    ASSERT_TRUE(cloth.advance(enabled, frames));
    ASSERT_EQ(cloth.output(slot).result, Result::Simulated);
    EXPECT_GT(cloth.output(slot).deltas[0].z, 0.045f);

    frames[0].palette = {};
    frames[0].frame.visible = false;
    ASSERT_TRUE(cloth.advance(enabled, frames));
    EXPECT_EQ(cloth.output(slot).result, Result::Frozen);
    frames[0].frame.visible = true;
    frames[0].frame.distance = 24;
    ASSERT_TRUE(cloth.advance(enabled, frames));
    EXPECT_EQ(cloth.output(slot).result, Result::Skinned);
    EXPECT_FALSE(cloth.output(slot).apply(local));
    EXPECT_EQ(local, observer);
}

TEST(ClothPresentation, PaletteTransformsMoveSamplesAndCapsulesIndependently) {
    std::string error;
    const auto panel = Asset::Load(PanelPath(), error);
    ASSERT_TRUE(panel) << error;

    // 1. Differential collider palette transform (morph = 0): move joint 1 ("tip") +0.25 m in Z
    // while joint 0 ("mount") stays at Z = 0. Only sample 2 contacts the capsule; ignoring
    // palette transforms on colliders keeps "tip" at Z = +0.05 and pushes sample 3 too.
    {
        const auto skin = BindSkin(panel, PanelMesh(panel->data()), error);
        ASSERT_TRUE(skin) << error;
        Presentation cloth;
        const auto slot = cloth.add(skin);
        std::array<float, 32> palette{};
        palette[0] = palette[5] = palette[10] = palette[15] = 1;
        palette[16] = palette[21] = palette[26] = palette[31] = 1;
        palette[12] = 2.0f;
        palette[28] = 2.0f;
        palette[30] = 0.25f; // Move "tip" away from sample 3 in +Z.
        std::array<SkinFrame, 1> frames{};
        frames[0].palette = palette;
        frames[0].frame.gravity = {};
        ASSERT_TRUE(cloth.advance({true}, frames));
        const auto output = cloth.output(slot);
        ASSERT_EQ(output.result, Result::Simulated);
        ASSERT_EQ(output.deltas.size(), 3u);
        EXPECT_LT(output.deltas[0].z, -0.045f);
        EXPECT_GT(output.deltas[1].z, -0.01f);
    }

    // 2. Differential sample palette transform against world-space floor: assign the right
    // column (vertices 1 and 3) to joint 1 and translate joint 0 up (+0.04 m) while translating
    // joint 1 down (-0.06 m) below floor y = 0. Ignoring sample palette transforms leaves sample 3
    // at y = 0 with zero vertical lift.
    {
        auto mesh = PanelMesh(panel->data());
        mesh.vertices[1].joints[0] = 1;
        mesh.vertices[3].joints[0] = 1;
        const auto skin = BindSkin(panel, mesh, error);
        ASSERT_TRUE(skin) << error;
        Presentation cloth;
        const auto slot = cloth.add(skin);
        std::array<float, 32> palette{};
        palette[0] = palette[5] = palette[10] = palette[15] = 1;
        palette[16] = palette[21] = palette[26] = palette[31] = 1;
        palette[13] = 0.04f;  // Joint 0 ("mount") above floor.
        palette[29] = -0.06f; // Joint 1 ("tip") 60 mm below floor.
        std::array<SkinFrame, 1> frames{};
        frames[0].palette = palette;
        frames[0].frame.gravity = {};
        frames[0].frame.floor = 0.0f;
        ASSERT_TRUE(cloth.advance({true}, frames));
        const auto output = cloth.output(slot);
        ASSERT_EQ(output.result, Result::Simulated);
        ASSERT_EQ(output.deltas.size(), 3u);
        EXPECT_LT(std::abs(output.deltas[0].y), 0.01f);
        EXPECT_GT(output.deltas[1].y, 0.055f);
    }
}

template<typename Predicate>
bool WaitForCondition(Predicate ready) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!ready()) {
        if (std::chrono::steady_clock::now() >= deadline)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

TEST(ClothPresentation, ProcessAllocationScopeObservesWorkerAllocations) {
    struct WorkerProbe {
        std::atomic<void*> sink{nullptr};
        std::atomic<bool> done{false};
    };
    auto probe = std::make_shared<WorkerProbe>();
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    ASSERT_TRUE(WaitForCondition([&] {
        const auto stats = jobs.get_runtime_stats();
        return stats.sleeping_workers == 1u && stats.busy_workers == 0u;
    }));
    std::size_t caller_calls = 0;
    std::size_t process_calls = 0;
    {
        const Luminumbra::TestSupport::ProcessAllocationScope process_scope;
        const Luminumbra::TestSupport::AllocationScope caller_scope;
        ASSERT_TRUE(jobs.try_dispatch_available(
            +[](void* data) {
                auto& state = *static_cast<WorkerProbe*>(data);
                void* block = ::operator new(64);
                state.sink.store(block, std::memory_order_relaxed);
                ::operator delete(block);
                state.done.store(true, std::memory_order_release);
                state.done.notify_one();
            },
            probe));
        if (!probe->done.load(std::memory_order_acquire))
            probe->done.wait(false, std::memory_order_acquire);
        caller_calls = caller_scope.calls();
        process_calls = process_scope.calls();
    }
    jobs.shutdown();
    EXPECT_EQ(caller_calls, 0u);
    EXPECT_GE(process_calls, 1u);
}

TEST(ClothPresentation, IndependentLayersAgreeAcrossJobAndCallerExecution) {
    std::string error;
    const auto panel = Asset::Load(PanelPath(), error);
    ASSERT_TRUE(panel) << error;
    const auto skin = BindSkin(panel, PanelMesh(panel->data()), error);
    ASSERT_TRUE(skin) << error;
    Presentation serial, parallel;
    std::array<SkinFrame, 4> frames{};
    std::array<float, 32> palette{};
    palette[0] = palette[5] = palette[10] = palette[15] = 1;
    palette[16] = palette[21] = palette[26] = palette[31] = 1;
    for (std::size_t i = 0; i < frames.size(); ++i) {
        serial.add(skin);
        parallel.add(skin);
        frames[i].palette = palette;
        frames[i].frame.wind.x = static_cast<float>(i);
        frames[i].frame.distance = i % 2 ? 12.0f : 0.0f;
    }
    Luminumbra::JobSystem jobs;
    jobs.startup(3);
    ASSERT_TRUE(WaitForCondition([&] {
        const auto stats = jobs.get_runtime_stats();
        return stats.sleeping_workers == 3u && stats.busy_workers == 0u;
    }));
    for (int f = 0; f < 60; ++f) {
        ASSERT_TRUE(WaitForCondition([&] {
            const auto stats = jobs.get_runtime_stats();
            return stats.sleeping_workers == 3u && stats.busy_workers == 0u &&
                   stats.queue_depth == 0u;
        }));
        palette[12] = 0.1f * std::sin(f * 0.1f);
        ASSERT_TRUE(serial.advance({true}, frames));
        bool advanced = false;
        std::size_t calls = 0;
        std::size_t all_thread_calls = 0;
        {
            const Luminumbra::TestSupport::ProcessAllocationScope process_scope;
            const Luminumbra::TestSupport::AllocationScope scope;
            advanced = parallel.advance({true}, frames, &jobs);
            calls = scope.calls();
            all_thread_calls = process_scope.calls();
        }
        ASSERT_TRUE(advanced);
        EXPECT_EQ(calls, 0u);
        EXPECT_EQ(all_thread_calls, 0u);
        EXPECT_EQ(parallel.jobs_submitted(), frames.size() - 1);
        for (std::size_t i = 0; i < frames.size(); ++i) {
            const auto a = serial.output(i).deltas;
            const auto b = parallel.output(i).deltas;
            ASSERT_FALSE(a.empty());
            ASSERT_EQ(a.size(), b.size());
            ASSERT_EQ(std::memcmp(a.data(), b.data(), a.size_bytes()), 0);
        }
    }
    EXPECT_NE(parallel.output(0).deltas.front(), parallel.output(3).deltas.front());
    jobs.shutdown();
    EXPECT_TRUE(parallel.advance({true}, frames, &jobs));
    EXPECT_EQ(parallel.jobs_submitted(), 0u);
}

TEST(ClothPresentation, SaturatedPoolAndHiddenTailRunLocallyWithoutStalling) {
    std::string error;
    const auto panel = Asset::Load(PanelPath(), error);
    ASSERT_TRUE(panel) << error;
    const auto skin = BindSkin(panel, PanelMesh(panel->data()), error);
    ASSERT_TRUE(skin) << error;

    std::array<float, 32> palette{};
    palette[0] = palette[5] = palette[10] = palette[15] = 1;
    palette[16] = palette[21] = palette[26] = palette[31] = 1;

    // 1. Single visible garment with a hidden or out-of-range tail must not dispatch a job.
    {
        Presentation cloth;
        cloth.add(skin);
        cloth.add(skin);
        std::array<SkinFrame, 2> frames{};
        frames[0].palette = palette;
        frames[1].palette = palette;
        frames[1].frame.visible = false;

        Luminumbra::JobSystem jobs;
        jobs.startup(2);
        ASSERT_TRUE(WaitForCondition([&] {
            const auto stats = jobs.get_runtime_stats();
            return stats.sleeping_workers == 2u && stats.busy_workers == 0u;
        }));
        ASSERT_TRUE(cloth.advance({true}, frames, &jobs));
        EXPECT_EQ(cloth.jobs_submitted(), 0u);
        EXPECT_EQ(cloth.output(0).result, Result::Simulated);
        EXPECT_EQ(cloth.output(1).result, Result::Frozen);

        frames[1].frame.visible = true;
        frames[1].frame.distance = 24.0f;
        ASSERT_TRUE(cloth.advance({true}, frames, &jobs));
        EXPECT_EQ(cloth.jobs_submitted(), 0u);
        EXPECT_EQ(cloth.output(0).result, Result::Simulated);
        EXPECT_EQ(cloth.output(1).result, Result::Skinned);
        jobs.shutdown();
    }

    // 2. Saturated pool with unrelated blocked jobs and queued backlog must never stall advance().
    {
        std::atomic<int> blockers_entered{0};
        std::atomic<bool> release_blockers{false};
        struct ReleaseGuard {
            std::atomic<bool>& flag;
            ~ReleaseGuard() {
                flag.store(true, std::memory_order_release);
            }
        };

        Luminumbra::JobSystem jobs;
        const ReleaseGuard guard{release_blockers};
        jobs.startup(2);
        ASSERT_TRUE(WaitForCondition([&] {
            const auto stats = jobs.get_runtime_stats();
            return stats.sleeping_workers == 2u && stats.busy_workers == 0u;
        }));
        for (int i = 0; i < 2; ++i) {
            jobs.dispatch([&] {
                blockers_entered.fetch_add(1, std::memory_order_release);
                while (!release_blockers.load(std::memory_order_acquire))
                    std::this_thread::yield();
            });
        }
        ASSERT_TRUE(WaitForCondition([&] {
            const auto stats = jobs.get_runtime_stats();
            return blockers_entered.load(std::memory_order_acquire) == 2 &&
                   stats.busy_workers == 2u;
        }));
        // Queue additional unrelated normal-priority backlog behind the blocked workers.
        for (int i = 0; i < 8; ++i)
            jobs.dispatch([] {});

        Presentation serial, saturated;
        std::array<SkinFrame, 4> frames{};
        for (std::size_t i = 0; i < frames.size(); ++i) {
            serial.add(skin);
            saturated.add(skin);
            frames[i].palette = palette;
            frames[i].frame.wind.x = static_cast<float>(i + 1);
        }
        ASSERT_TRUE(serial.advance({true}, frames));
        ASSERT_TRUE(saturated.advance({true}, frames, &jobs));
        EXPECT_EQ(saturated.jobs_submitted(), 0u);
        for (std::size_t i = 0; i < frames.size(); ++i) {
            const auto a = serial.output(i).deltas;
            const auto b = saturated.output(i).deltas;
            ASSERT_EQ(a.size(), b.size());
            EXPECT_EQ(std::memcmp(a.data(), b.data(), a.size_bytes()), 0);
        }
        release_blockers.store(true, std::memory_order_release);
        jobs.shutdown();
    }

    // 3. Partially occupied pool (1 blocked, 1 idle) must complete without waiting on the blocked
    // worker while still using the 1 available worker.
    {
        std::atomic<bool> blocker_entered{false};
        std::atomic<bool> release_blocker{false};
        struct ReleaseGuard {
            std::atomic<bool>& flag;
            ~ReleaseGuard() {
                flag.store(true, std::memory_order_release);
            }
        };

        Luminumbra::JobSystem jobs;
        const ReleaseGuard guard{release_blocker};
        jobs.startup(2);
        ASSERT_TRUE(WaitForCondition([&] {
            const auto stats = jobs.get_runtime_stats();
            return stats.sleeping_workers == 2u && stats.busy_workers == 0u;
        }));
        jobs.dispatch([&] {
            blocker_entered.store(true, std::memory_order_release);
            while (!release_blocker.load(std::memory_order_acquire))
                std::this_thread::yield();
        });
        ASSERT_TRUE(WaitForCondition([&] {
            const auto stats = jobs.get_runtime_stats();
            return blocker_entered.load(std::memory_order_acquire) && stats.busy_workers == 1u &&
                   stats.sleeping_workers == 1u;
        }));

        Presentation serial, partial;
        std::array<SkinFrame, 4> frames{};
        for (std::size_t i = 0; i < frames.size(); ++i) {
            serial.add(skin);
            partial.add(skin);
            frames[i].palette = palette;
            frames[i].frame.wind.x = static_cast<float>(i + 1);
        }
        ASSERT_TRUE(serial.advance({true}, frames));
        ASSERT_TRUE(partial.advance({true}, frames, &jobs));
        EXPECT_GE(partial.jobs_submitted(), 1u);
        for (std::size_t i = 0; i < frames.size(); ++i) {
            const auto a = serial.output(i).deltas;
            const auto b = partial.output(i).deltas;
            ASSERT_EQ(a.size(), b.size());
            EXPECT_EQ(std::memcmp(a.data(), b.data(), a.size_bytes()), 0);
        }
        release_blocker.store(true, std::memory_order_release);
        jobs.shutdown();
    }
}

TEST(ClothPresentation, GarmentsRetireIndividuallyWithoutLeakingSlotsOrStorage) {
    std::string error;
    const auto panel = Asset::Load(PanelPath(), error);
    ASSERT_TRUE(panel) << error;
    const auto mesh = PanelMesh(panel->data());

    std::array<float, 32> palette{};
    palette[0] = palette[5] = palette[10] = palette[15] = 1;
    palette[16] = palette[21] = palette[26] = palette[31] = 1;

    Presentation live, live_b, live_c;
    std::weak_ptr<const Skin> weak_a, weak_b, weak_c;
    {
        auto skin_a = BindSkin(panel, mesh, error);
        auto skin_b = BindSkin(panel, mesh, error);
        auto skin_c = BindSkin(panel, mesh, error);
        ASSERT_TRUE(skin_a && skin_b && skin_c) << error;
        weak_a = skin_a;
        weak_b = skin_b;
        weak_c = skin_c;
        EXPECT_EQ(live.add(std::move(skin_a)), 0u);
        EXPECT_EQ(live.add(skin_b), 1u);
        EXPECT_EQ(live.add(skin_c), 2u);
        live_b.add(std::move(skin_b));
        live_c.add(std::move(skin_c));
    }
    EXPECT_EQ(live.size(), 3u);
    EXPECT_FALSE(weak_a.expired());
    EXPECT_FALSE(weak_b.expired());
    EXPECT_FALSE(weak_c.expired());

    auto make_frame = [&](float wind_x) {
        SkinFrame f;
        f.palette = palette;
        f.frame.wind.x = wind_x;
        return f;
    };

    for (int tick = 0; tick < 10; ++tick) {
        const std::array<SkinFrame, 3> all{make_frame(1.0f), make_frame(2.0f), make_frame(3.0f)};
        const std::array<SkinFrame, 1> fb{all[1]};
        const std::array<SkinFrame, 1> fc{all[2]};
        ASSERT_TRUE(live.advance({true}, all));
        ASSERT_TRUE(live_b.advance({true}, fb));
        ASSERT_TRUE(live_c.advance({true}, fc));
    }

    // Retire slot 0: slot 2 moves into slot 0 and slot 0's storage is released immediately.
    std::size_t moved_from = 0;
    ASSERT_TRUE(live.remove(0, &moved_from));
    EXPECT_EQ(moved_from, 2u);
    EXPECT_EQ(live.size(), 2u);
    EXPECT_TRUE(weak_a.expired());
    EXPECT_FALSE(weak_b.expired());
    EXPECT_FALSE(weak_c.expired());
    EXPECT_EQ(live.output(2).result, Result::Invalid);

    // Surviving slots require only live frame count (2) and preserve momentum bit-for-bit.
    for (int tick = 0; tick < 10; ++tick) {
        // Slot 0 now holds garment C, slot 1 still holds garment B.
        const std::array<SkinFrame, 2> active{make_frame(3.0f), make_frame(2.0f)};
        const std::array<SkinFrame, 1> fb{active[1]};
        const std::array<SkinFrame, 1> fc{active[0]};
        ASSERT_TRUE(live.advance({true}, active));
        ASSERT_TRUE(live_b.advance({true}, fb));
        ASSERT_TRUE(live_c.advance({true}, fc));
        EXPECT_FALSE(live.output(0).refitted);
        EXPECT_FALSE(live.output(1).refitted);
        const auto c_live = live.output(0).deltas;
        const auto c_ref = live_c.output(0).deltas;
        const auto b_live = live.output(1).deltas;
        const auto b_ref = live_b.output(0).deltas;
        ASSERT_EQ(c_live.size(), c_ref.size());
        ASSERT_EQ(b_live.size(), b_ref.size());
        EXPECT_EQ(std::memcmp(c_live.data(), c_ref.data(), c_live.size_bytes()), 0);
        EXPECT_EQ(std::memcmp(b_live.data(), b_ref.data(), b_live.size_bytes()), 0);
    }

    // Passing stale historical frame count (3) after retirement is rejected.
    const std::array<SkinFrame, 3> stale{make_frame(1.0f), make_frame(2.0f), make_frame(3.0f)};
    EXPECT_FALSE(live.advance({true}, stale));

    // Retire remaining slots one by one; empty advance succeeds and out-of-range remove returns
    // false.
    EXPECT_TRUE(live.remove(1, &moved_from));
    EXPECT_EQ(moved_from, 1u);
    EXPECT_EQ(live.size(), 1u);
    EXPECT_TRUE(live.remove(0, &moved_from));
    EXPECT_EQ(moved_from, 0u);
    EXPECT_EQ(live.size(), 0u);
    EXPECT_FALSE(live.remove(0));
    EXPECT_TRUE(live.advance({true}, {}));
    EXPECT_EQ(live.jobs_submitted(), 0u);

    // Long-lived churn: 64 add/retire cycles never leak slots or retired storage.
    Presentation churn;
    const auto anchor = BindSkin(panel, mesh, error);
    ASSERT_TRUE(anchor) << error;
    EXPECT_EQ(churn.add(anchor), 0u);
    for (int cycle = 0; cycle < 64; ++cycle) {
        std::weak_ptr<const Skin> transient_weak;
        {
            auto transient = BindSkin(panel, mesh, error);
            ASSERT_TRUE(transient) << error;
            transient_weak = transient;
            EXPECT_EQ(churn.add(std::move(transient)), 1u);
        }
        EXPECT_EQ(churn.size(), 2u);
        const std::array<SkinFrame, 2> pair{make_frame(1.0f), make_frame(2.0f)};
        std::size_t calls = 0;
        bool ok = false;
        {
            const Luminumbra::TestSupport::AllocationScope scope;
            ok = churn.advance({true}, pair);
            calls = scope.calls();
        }
        ASSERT_TRUE(ok);
        EXPECT_EQ(calls, 0u);
        ASSERT_TRUE(churn.remove(1));
        EXPECT_EQ(churn.size(), 1u);
        EXPECT_TRUE(transient_weak.expired());
    }
}
} // namespace
