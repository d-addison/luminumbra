#include "../fixtures/TerrainFixtureParams.h"
#include "foliage_rebuild_fixture.h"
#include "luminumbra_client/rendering/FoliageSurface.h"
#include "pass_resource_probe.h"
#include "rhi_program_probe.h"

#include "../support/DeterministicWorkBudget.h"
#include "../support/UniqueTempPath.h"
#include "luminumbra/core/Types.h"
#include "luminumbra_client/app/FrameAttribution.h"
#include "luminumbra_client/rendering/Camera.h"
#include "luminumbra_client/rendering/FoliageGroundMesh.h"
#include "luminumbra_client/rendering/FoliageSurfaceSlots.h"
#include "luminumbra_client/rendering/RenderContext.h"
#include "luminumbra_client/rendering/RenderPipeline.h"
#include "luminumbra_client/rendering/RenderResourceHandles.h"
#include "luminumbra_client/rendering/Shader.h"
#include "luminumbra_client/rendering/passes/FoliagePass.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/BiomeTable.h"
#include "luminumbra_common/world/Chunk.h"
#include "luminumbra_common/world/MarchingCubes.h"

#include <GLFW/glfw3.h>
#include <glad/glad.h>
#include <glm/ext/vector_float3.hpp>
#include <glm/ext/vector_float4.hpp>
#include <glm/trigonometric.hpp>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <span>
#include <vector>

namespace FoliageTest {

TEST_F(FoliageRebuildTest, AdjacentColumnsShareDensityInTheBorderStrips) {
    // Sample the same biome transition on flat, wet ground, without fade or
    // pool saturation. Compare the nearest metre with the remote sparse edge.
    std::size_t cpu_count = 0;
    for (bool gpu : {false, true}) {
        SCOPED_TRACE(gpu);
        ScopedPass scoped;
        auto& pass = scoped.pass();
        ASSERT_NO_FATAL_FAILURE(Initialize(pass, gpu));
        pass.set_density_scale(1);
        auto chunks = SupportedChunks(2);
        const auto place = [&](float low) {
            for (auto& chunk : chunks) {
                chunk.sample_density(
                    [low](float x, float) { return x < kColumnExtent ? low : .6f; });
            }
            pass.rebuild_instances(
                chunks,
                +[](void*, float, float) { return FoliagePass::SurfaceSample{10, 0, 1, true}; },
                nullptr,
                kCamera,
                FoliagePass::Preparation::Complete);
            return Records(pass, gpu);
        };
        const auto blades = place(.05f);
        ASSERT_EQ(pass.gpu_scatter_active(), gpu);
        if (gpu) {
            EXPECT_EQ(blades.size(), cpu_count);
        } else {
            cpu_count = blades.size();
        }
        int sparse = 0, left = 0, right = 0;
        for (const auto& blade : blades) {
            const float x = blade.pos[0];
            sparse += x < 1;
            left += x >= kColumnExtent - 1 && x < kColumnExtent;
            right += x >= kColumnExtent && x < kColumnExtent + 1;
        }
        ASSERT_GT(right, 200);
        EXPECT_NEAR(left, right, .25 * right);
        EXPECT_LT(sparse, .1 * right);
        RecordProperty(gpu ? "gpu_left" : "cpu_left", left);
        RecordProperty(gpu ? "gpu_right" : "cpu_right", right);
        // Only the low corners change. The maximum is unchanged, but neither
        // the record cache nor the surface slots can reuse the old field.
        const auto denser = place(.45f);
        EXPECT_GT(denser.size(), blades.size());
        EXPECT_GT(std::count_if(denser.begin(),
                                denser.end(),
                                [](const auto& blade) { return blade.pos[0] < 1; }),
                  150);
    }
}

TEST_F(FoliageRebuildTest, BankLevelMasksCachedRootsAndKeepsHigherTriangleHits) {
    for (const bool gpu : {false, true}) {
        SCOPED_TRACE(gpu);
        ScopedPass scoped;
        auto& pass = scoped.pass();
        ASSERT_NO_FATAL_FAILURE(Initialize(pass, gpu));
        pass.use_rendered_ground();
        using namespace Luminumbra;
        auto params = Luminumbra::Test::SyntheticTerrainParams();
        params.caves_enabled = params.rivers_enabled = params.lakes_enabled = false;
        params.base_amplitude = params.peaks_amplitude = 0;
        params.continental_spline = {{-1, 0}, {1, 0}};
        params.height_offset = 8;
        Systems::SHIELD_WorldSystem world(nullptr, nullptr, params, 777);
        auto make = [&](int x) {
            auto chunk = std::make_shared<Chunk>(IVec3(x, 0, 0));
            chunk->set_state(ChunkState::Ready);
            chunk->current_water_resolution.store(16);
            chunk->water_level_data.assign(256, 8.f);
            chunk->water_depth_mm.assign(256, 0);
            chunk->has_water_sim.store(true);
            EXPECT_TRUE(world.adopt_streamed_chunk(chunk));
            return chunk;
        };
        const auto bank = make(0);
        const auto other = make(1);
        std::array<Chunk*, 2> owners{bank.get(), other.get()};
        Rendering::FoliageColumnCache cache;
        const auto& chunks = cache.update(world, owners);
        ASSERT_EQ(chunks.size(), 2u);
        const auto flood = [&](int depth) {
            bank->water_depth_mm.assign(256, depth);
            bank->water_level_data.assign(256, 8.f + static_cast<float>(depth) / 1000.f);
            bank->mark_water_state_dirty();
            cache.update(world, owners);
        };
        UploadGround(pass, 1, {0, 0, 0}, 8.0f);
        UploadGround(pass, 2, {1, 0, 0}, 8.0f);
        RebuildAttributed(pass, chunks, 1);
        const auto dry = Records(pass, gpu);
        ASSERT_FALSE(dry.empty());

        flood(100);
        ASSERT_TRUE(chunks.front().water);
        EXPECT_FALSE(chunks.back().water);
        const auto update = RebuildAttributed(pass, chunks, 2);
        EXPECT_NE(update.reasons & Attribution::ScatterChunks, 0u);
        auto expected = dry;
        EXPECT_EQ(update.surface_misses, 0u);
        EXPECT_EQ(update.surface_samples, 0u);
        EXPECT_EQ(update.dirty_columns, gpu ? 1u : 0u);
        std::erase_if(expected, [](const auto& r) {
            return r.pos[0] < kColumnExtent && r.pos[1] <= 8.1f + 0.18f;
        });
        ASSERT_FALSE(expected.empty());
        ASSERT_LT(expected.size(), dry.size());
        ExpectSame(expected, Records(pass, gpu));
        ExpectReused(RebuildAttributed(pass, chunks, 3), gpu);

        flood(0);
        EXPECT_FALSE(chunks.front().water);
        Rebuild(pass, chunks, 4);
        ExpectSame(dry, Records(pass, gpu));
    }
}

TEST_F(FoliageRebuildTest, CpuCountersDescribeInitialReusedAndCameraRebuilds) {
    using namespace Luminumbra::TestSupport;
    ScopedPass scoped;
    auto& pass = scoped.pass();
    ASSERT_NO_FATAL_FAILURE(Initialize(pass, false));
    pass.set_density_scale(1.0f);
    const auto chunks = Chunks(2);
    const auto rebuild = [&](const glm::vec3& camera) {
        pass.rebuild_instances(
            chunks,
            +[](void*, float, float) {
                return FoliagePass::SurfaceSample{10.0f, 0.0f, 1.0f, true};
            },
            nullptr,
            camera);
    };
    // Each column emits all 4096 candidates: flat, wet ground saturates acceptance.
    constexpr std::uint64_t expected_instances = 2 * 4096;
    constexpr std::uint64_t expected_bytes =
        expected_instances * sizeof(FoliagePass::InstanceRecord);
    {
        const Attribution::FoliageFrameScope frame(true);
        rebuild(kCamera);
        const auto& work = pass.rebuild_attribution();
        EXPECT_EQ(work.rebuild_calls, 1u);
        EXPECT_EQ(work.reasons, Attribution::Initial);
        EXPECT_EQ(work.admitted_columns, 2u);
        EXPECT_EQ(work.surface_misses, 2u);
        EXPECT_EQ(work.surface_samples, expected_instances);
        EXPECT_EQ(work.uploaded_bytes, expected_bytes);
        EXPECT_EQ(work.uploads, 1u);
        EXPECT_EQ(work.deferred_columns, 0u);
        EXPECT_FALSE(work.backlog);
        EXPECT_EQ(work.path, Attribution::FoliagePath::Cpu);
        EXPECT_EQ(work.fallback, Attribution::FallbackReason::GpuDisabled);
        EXPECT_EQ(pass.frame_instance_count(), expected_instances);
        EXPECT_EQ(frame.snapshot().rebuild.uploaded_bytes, expected_bytes);
        EXPECT_TRUE(CheckWork({{"surface_misses", work.surface_misses},
                               {"surface_samples", work.surface_samples},
                               {"uploaded_bytes", work.uploaded_bytes},
                               {"uploads", work.uploads},
                               {"copied_bytes", work.copied_bytes},
                               {"hashed_bytes", work.hashed_bytes},
                               {"deferred_columns", work.deferred_columns},
                               {"backlog_growth", work.deferred_columns},
                               {"drain_steps", 1}},
                              "foliage"));
    }
    {
        const Attribution::FoliageFrameScope frame(true);
        rebuild(kCamera);
        const auto& work = pass.rebuild_attribution();
        ExpectReused(work, false);
        EXPECT_EQ(work.admitted_columns, 0u);
        EXPECT_EQ(work.uploads, 0u);
        EXPECT_EQ(frame.snapshot().rebuild.rebuild_calls, 1u);
    }
    {
        const Attribution::FoliageFrameScope frame(true);
        rebuild({kCamera.x + 16, kCamera.y, kCamera.z});
        const auto& work = pass.rebuild_attribution();
        EXPECT_EQ(work.reasons, Attribution::CameraCell);
        EXPECT_EQ(work.admitted_columns, 2u);
        EXPECT_EQ(work.surface_misses, 0u);
        EXPECT_EQ(work.uploaded_bytes, expected_bytes);
        EXPECT_EQ(work.uploads, 1u);
        EXPECT_FALSE(work.backlog);
        EXPECT_EQ(work.path, Attribution::FoliagePath::Cpu);
        EXPECT_EQ(frame.snapshot().rebuild.reasons, Attribution::CameraCell);
    }
}

// Count the public GL entry points, forwarding every call to the real context.
class RebuildGlCalls {
public:
    RebuildGlCalls() {
        current = this;
        glad_glBufferData = BufferData;
        glad_glBufferSubData = BufferSubData;
        glad_glGetUniformLocation = UniformLocation;
        glad_glFenceSync = FenceSync;
    }
    ~RebuildGlCalls() {
        glad_glBufferData = original_buffer_data;
        glad_glBufferSubData = original_buffer_sub_data;
        glad_glGetUniformLocation = original_uniform_location;
        glad_glFenceSync = original_fence_sync;
        current = nullptr;
    }
    RebuildGlCalls(const RebuildGlCalls&) = delete;
    RebuildGlCalls& operator=(const RebuildGlCalls&) = delete;
    void reset_scratch_allocations() {
        m_scratch_allocations = 0;
    }
    std::size_t scratch_allocations() const {
        return m_scratch_allocations;
    }
    std::size_t uniform_queries() const {
        return m_uniform_queries;
    }
    std::size_t fences() const {
        return m_fences;
    }
    mutable std::size_t uploaded_bytes = 0;
    mutable std::size_t uploads = 0;
    mutable std::size_t surface_upload_bytes = 0;
    mutable std::size_t surface_uploads = 0;

private:
    static void GLAPIENTRY BufferData(GLenum target,
                                      GLsizeiptr size,
                                      const void* data,
                                      GLenum usage) {
        if (target == GL_SHADER_STORAGE_BUFFER && data == nullptr) {
            ++current->m_scratch_allocations;
        }
        if (data != nullptr && size > 0) {
            current->uploaded_bytes += static_cast<std::size_t>(size);
            ++current->uploads;
        }
        current->original_buffer_data(target, size, data, usage);
    }
    static void GLAPIENTRY BufferSubData(GLenum target,
                                         GLintptr offset,
                                         GLsizeiptr size,
                                         const void* data) {
        current->uploaded_bytes += static_cast<std::size_t>(size);
        if (size > 0)
            ++current->uploads;
        if (size ==
            static_cast<GLsizeiptr>(FoliagePass::kMaxCandidatesPerChunk * sizeof(glm::vec4))) {
            current->surface_upload_bytes += static_cast<std::size_t>(size);
            ++current->surface_uploads;
        }
        current->original_buffer_sub_data(target, offset, size, data);
    }
    static GLint GLAPIENTRY UniformLocation(GLuint program, const GLchar* name) {
        ++current->m_uniform_queries;
        return current->original_uniform_location(program, name);
    }
    static GLsync GLAPIENTRY FenceSync(GLenum condition, GLbitfield flags) {
        ++current->m_fences;
        return current->original_fence_sync(condition, flags);
    }
    inline static RebuildGlCalls* current = nullptr;
    mutable std::size_t m_scratch_allocations = 0;
    mutable std::size_t m_uniform_queries = 0;
    mutable std::size_t m_fences = 0;
    PFNGLBUFFERDATAPROC original_buffer_data = glad_glBufferData;
    PFNGLBUFFERSUBDATAPROC original_buffer_sub_data = glad_glBufferSubData;
    PFNGLGETUNIFORMLOCATIONPROC original_uniform_location = glad_glGetUniformLocation;
    PFNGLFENCESYNCPROC original_fence_sync = glad_glFenceSync;
};

// Inject readiness failures at the public GL boundary without changing the
// ring's zero-timeout polling or relying on device speed. Storage stays real.
class ScopedReadbackNotReady {
public:
    explicit ScopedReadbackNotReady(GLenum result)
        : m_result(result) {
        current = this;
        glad_glClientWaitSync = Wait;
    }
    ~ScopedReadbackNotReady() {
        glad_glClientWaitSync = m_original_wait;
        current = nullptr;
    }
    ScopedReadbackNotReady(const ScopedReadbackNotReady&) = delete;
    ScopedReadbackNotReady& operator=(const ScopedReadbackNotReady&) = delete;
    std::size_t polls() const {
        return m_polls;
    }

private:
    static GLenum GLAPIENTRY Wait(GLsync, GLbitfield, GLuint64 timeout) {
        EXPECT_EQ(timeout, 0u);
        ++current->m_polls;
        return current->m_result;
    }
    inline static ScopedReadbackNotReady* current = nullptr;
    mutable std::size_t m_polls = 0;
    PFNGLCLIENTWAITSYNCPROC m_original_wait = glad_glClientWaitSync;
    GLenum m_result;
};

TEST_F(FoliageRebuildTest, CompletedCountIsUnknownAcrossOrdinaryAndFrozenGenerationRollover) {
    for (const bool frozen : {false, true}) {
        SCOPED_TRACE(frozen);
        ScopedPass scoped;
        auto& pass = scoped.pass();
        ASSERT_NO_FATAL_FAILURE(Initialize(pass));
        pass.set_readback_enabled(true);
        pass.set_evidence_enabled(true);
        const auto chunks = Chunks(1);
        Rebuild(pass, chunks, 1);
        glFinish();
        Rebuild(pass, chunks, 2);
        ASSERT_TRUE(pass.frame_instance_count_known());
        ASSERT_GT(pass.frame_instance_count(), 0u);
        const auto first_generation = pass.build_generation();
        const auto first_count = pass.frame_instance_count();
        {
            const Attribution::FoliageFrameScope frame(true);
            if (frozen) {
                pass.set_evidence_frame(3, 1);
                ASSERT_TRUE(pass.begin_qualification());
            } else {
                pass.set_wind({1, 0});
                Rebuild(pass, chunks, 3);
            }
            EXPECT_EQ(pass.build_generation(), first_generation + 1);
            EXPECT_FALSE(pass.frame_instance_count_known());
            EXPECT_EQ(pass.frame_instance_count(), 0u);
            EXPECT_FALSE(frame.snapshot().count_known);
            EXPECT_EQ(frame.snapshot().generated_count, 0u);
            EXPECT_EQ(frame.snapshot().rebuild.rebuild_calls, 1u);
        }
        // The old blade snapshot is still identifiable for qualification, but
        // cannot stand in for the current command's as-yet-unknown count.
        EXPECT_EQ(pass.instance_generation(), first_generation);
        EXPECT_EQ(pass.instances().size(), first_count);
        glFinish();
        std::uint64_t frame_id = 4;
        for (const auto readiness : {GLenum{GL_TIMEOUT_EXPIRED}, GLenum{GL_WAIT_FAILED}}) {
            const ScopedReadbackNotReady unavailable(readiness);
            const Attribution::FoliageFrameScope frame(true);
            Rebuild(pass, chunks, frame_id++);
            EXPECT_GT(unavailable.polls(), 0u);
            EXPECT_EQ(pass.build_generation(), first_generation + 1);
            EXPECT_FALSE(pass.frame_instance_count_known());
            EXPECT_EQ(pass.frame_instance_count(), 0u);
            EXPECT_FALSE(frame.snapshot().count_known);
            EXPECT_EQ(frame.snapshot().rebuild.copied_bytes, 0u);
        }
        {
            const Attribution::FoliageFrameScope frame(true);
            Rebuild(pass, chunks, frame_id++);
            EXPECT_TRUE(pass.frame_instance_count_known());
            EXPECT_EQ(pass.frame_instance_count(), first_count);
            EXPECT_EQ(pass.frame_instance_count_generation(), pass.build_generation());
            EXPECT_TRUE(frame.snapshot().count_known);
            EXPECT_EQ(frame.snapshot().generated_count, first_count);
            EXPECT_EQ(frame.snapshot().count_generation, pass.build_generation());
        }
        if (frozen) {
            // The other frozen caller rebuilds on wind changes after the
            // independent qualification rebuild has already completed.
            ASSERT_TRUE(pass.qualification_rebuild_complete());
            pass.set_wind({1, 0});
            const ScopedReadbackNotReady unavailable(GL_TIMEOUT_EXPIRED);
            const Attribution::FoliageFrameScope frame(true);
            Rebuild(pass, chunks, frame_id);
            EXPECT_GT(unavailable.polls(), 0u);
            EXPECT_EQ(pass.build_generation(), first_generation + 2);
            EXPECT_FALSE(pass.frame_instance_count_known());
            EXPECT_FALSE(frame.snapshot().count_known);
        }
    }
}

TEST_F(FoliageRebuildTest, EmptyAndInactiveGenerationsCannotReadBackThePreviousCommand) {
    for (const int empty_kind : {0, 1, 2, 3}) {
        SCOPED_TRACE(empty_kind);
        ScopedPass scoped;
        auto& pass = scoped.pass();
        ASSERT_NO_FATAL_FAILURE(Initialize(pass));
        pass.set_readback_enabled(true);
        auto chunks = Chunks(1);
        Rebuild(pass, chunks, 1);
        glFinish();
        Rebuild(pass, chunks, 2);
        ASSERT_TRUE(pass.frame_instance_count_known());
        ASSERT_GT(pass.frame_instance_count(), 0u);
        const auto old_generation = pass.build_generation();
        if (empty_kind == 0)
            chunks.clear();
        else if (empty_kind == 1)
            chunks.front().density = 0;
        else if (empty_kind == 2)
            pass.set_enabled(false);
        else
            pass.set_wind({1, 0}); // Force the null-query build through admission.
        for (std::uint64_t frame_id = 3; frame_id <= 5; ++frame_id) {
            const Attribution::FoliageFrameScope frame(true);
            if (empty_kind == 3) {
                pass.set_evidence_frame(frame_id, 1);
                pass.rebuild_instances(chunks, nullptr, nullptr, kCamera);
            } else {
                Rebuild(pass, chunks, frame_id);
            }
            EXPECT_EQ(pass.build_generation(), old_generation + 1);
            EXPECT_TRUE(pass.frame_instance_count_known());
            EXPECT_EQ(pass.frame_instance_count(), 0u);
            EXPECT_EQ(pass.frame_instance_count_generation(), pass.build_generation());
            EXPECT_TRUE(frame.snapshot().count_known);
            EXPECT_EQ(frame.snapshot().generated_count, 0u);
            EXPECT_TRUE(pass.instances().empty());
            glFinish();
        }
        chunks = Chunks(1);
        pass.set_enabled(true);
        pass.set_wind({2, 0});
        Rebuild(pass, chunks, 6);
        EXPECT_FALSE(pass.frame_instance_count_known());
        glFinish();
        Rebuild(pass, chunks, 7);
        EXPECT_TRUE(pass.frame_instance_count_known());
        EXPECT_GT(pass.frame_instance_count(), 0u);
        EXPECT_EQ(pass.frame_instance_count_generation(), pass.build_generation());
    }
}

TEST_F(FoliageRebuildTest, RecreationAndWorldClearRetireCountAndRebuildUnchangedInputs) {
    for (const int reset_kind : {0, 1, 2}) {
        SCOPED_TRACE(reset_kind);
        ScopedPass scoped;
        auto& pass = scoped.pass();
        ASSERT_NO_FATAL_FAILURE(Initialize(pass));
        pass.set_readback_enabled(true);
        const auto chunks = Chunks(1);
        Rebuild(pass, chunks, 1);
        glFinish();
        Rebuild(pass, chunks, 2);
        ASSERT_TRUE(pass.frame_instance_count_known());
        ASSERT_GT(pass.frame_instance_count(), 0u);
        const auto generation = pass.build_generation();
        if (reset_kind == 2) {
            pass.clear_ground_meshes();
        } else {
            pass.destroy_compute();
            if (reset_kind == 1) {
                pass.destroy_buffers();
                pass.init_buffers();
            }
            pass.init_compute(LUMINUMBRA_SOURCE_ROOT);
            ASSERT_TRUE(pass.gpu_scatter_active());
        }
        EXPECT_TRUE(pass.frame_instance_count_known());
        EXPECT_EQ(pass.frame_instance_count(), 0u);
        EXPECT_TRUE(pass.instances().empty());
        // Same phase, wind, camera and chunks: resource retirement itself must
        // invalidate the scatter cache rather than requiring a settings change.
        Rebuild(pass, chunks, 3);
        EXPECT_EQ(pass.build_generation(), generation + 1);
        EXPECT_FALSE(pass.frame_instance_count_known());
        glFinish();
        Rebuild(pass, chunks, 4);
        EXPECT_TRUE(pass.frame_instance_count_known());
        EXPECT_GT(pass.frame_instance_count(), 0u);
        EXPECT_EQ(pass.frame_instance_count_generation(), pass.build_generation());
    }
}

TEST_F(FoliageRebuildTest, ReenabledReadbackRetriesOrdinaryAndFrozenSnapshots) {
    for (const int mode : {0, 1, 2}) {
        SCOPED_TRACE(mode);
        ScopedPass scoped;
        auto& pass = scoped.pass();
        ASSERT_NO_FATAL_FAILURE(Initialize(pass));
        pass.set_readback_enabled(true);
        pass.set_evidence_enabled(true);
        const auto chunks = Chunks(1);
        Rebuild(pass, chunks, 1);
        glFinish();
        Rebuild(pass, chunks, 2);
        ASSERT_TRUE(pass.frame_instance_count_known());
        ASSERT_GT(pass.frame_instance_count(), 0u);
        if (mode != 0) {
            ASSERT_TRUE(pass.begin_qualification());
            glFinish();
            Rebuild(pass, chunks, 3);
            ASSERT_TRUE(pass.frame_instance_count_known());
        }
        auto generation = pass.build_generation();
        pass.set_readback_enabled(false);
        EXPECT_FALSE(pass.frame_instance_count_known());
        if (mode == 2) {
            // Frozen wind rebuilds and subsequent retries must obey the
            // disabled readback policy as well as ordinary GPU builds do.
            const RebuildGlCalls calls;
            pass.set_wind({1, 0});
            Rebuild(pass, chunks, 4);
            Rebuild(pass, chunks, 5);
            EXPECT_EQ(calls.fences(), 0u);
            EXPECT_EQ(pass.build_generation(), generation + 1);
            ++generation;
        }
        pass.set_readback_enabled(true);
        {
            const ScopedReadbackNotReady unavailable(GL_TIMEOUT_EXPIRED);
            const RebuildGlCalls calls;
            Rebuild(pass, chunks, 6);
            EXPECT_EQ(calls.fences(), 1u);
            EXPECT_GT(unavailable.polls(), 0u);
            EXPECT_FALSE(pass.frame_instance_count_known());
            EXPECT_EQ(pass.build_generation(), generation);
        }
        glFinish();
        Rebuild(pass, chunks, 7);
        EXPECT_TRUE(pass.frame_instance_count_known());
        EXPECT_GT(pass.frame_instance_count(), 0u);
        EXPECT_EQ(pass.frame_instance_count_generation(), generation);
    }
}

TEST_F(FoliageRebuildTest, EvidenceIsExplicitAndPreservesLegacyHashAndGpuInstanceBytes) {
    ScopedPass scoped;
    auto& pass = scoped.pass();
    ASSERT_NO_FATAL_FAILURE(Initialize(pass));
    const auto chunks = Chunks(2);
    // Default evidence is off, even while attribution is explicitly active.
    {
        const Attribution::FoliageFrameScope frame(true);
        Rebuild(pass, chunks, 1);
        EXPECT_FALSE(pass.uploaded_input_hash());
        EXPECT_EQ(frame.snapshot().rebuild.hashed_bytes, 0u);
        EXPECT_DOUBLE_EQ(frame.snapshot().rebuild.hash_ms, 0);
    }
    const auto reference = GpuRecords();
    ASSERT_FALSE(reference.empty());
    const auto expected_hash = LegacyUploadedHash(pass, chunks.size());
    const auto generation = pass.build_generation();

    // Enabling evidence on cached inputs hashes once without a new build/upload.
    pass.set_evidence_enabled(true);
    {
        const Attribution::FoliageFrameScope frame(true);
        Rebuild(pass, chunks, 2);
        const auto cached_hash = pass.uploaded_input_hash();
        ASSERT_TRUE(cached_hash);
        if (!cached_hash) {
            return;
        }
        EXPECT_EQ(*cached_hash, expected_hash);
        EXPECT_EQ(frame.snapshot().rebuild.hashed_bytes,
                  2u * (8u * sizeof(float) + 8192u * sizeof(glm::vec4)) +
                      pass.archetype_count() * 8u * sizeof(float) + 5u * sizeof(float));
        EXPECT_EQ(frame.snapshot().rebuild.uploaded_bytes, 0u);
    }
    EXPECT_EQ(pass.build_generation(), generation);
    ExpectSame(reference, GpuRecords());

    // A fresh rebuild with evidence on produces the same bytes and legacy hash.
    pass.set_evidence_frame(3, 2);
    pass.rebuild_instances(
        chunks,
        +[](void*, float x, float z) {
            return FoliagePass::SurfaceSample{10.0f + x * 0.01f + z * 0.02f, 0.1f, 0.7f, true};
        },
        nullptr,
        kCamera);
    const auto rebuilt_hash = pass.uploaded_input_hash();
    ASSERT_TRUE(rebuilt_hash);
    if (!rebuilt_hash) {
        return;
    }
    EXPECT_EQ(*rebuilt_hash, expected_hash);
    ExpectSame(reference, GpuRecords());

    // No attribution collector is required to collect evidence.
    pass.set_evidence_enabled(false);
    EXPECT_FALSE(pass.uploaded_input_hash());
    pass.set_evidence_enabled(true);
    Rebuild(pass, chunks, 4);
    EXPECT_EQ(pass.uploaded_input_hash(), expected_hash);
    // Readback alone also cannot enable the full surface hash.
    pass.set_evidence_enabled(false);
    pass.set_readback_enabled(true);
    pass.set_evidence_frame(5, 2);
    {
        const Attribution::FoliageFrameScope frame(true);
        pass.rebuild_instances(
            chunks,
            +[](void*, float, float) { return FoliagePass::SurfaceSample{10, 0.1f, 0.7f, true}; },
            nullptr,
            kCamera);
        EXPECT_FALSE(pass.uploaded_input_hash());
        EXPECT_EQ(frame.snapshot().rebuild.hashed_bytes, 0u);
        EXPECT_DOUBLE_EQ(frame.snapshot().rebuild.hash_ms, 0);
    }
}

TEST_F(FoliageRebuildTest, ReusedScratchMatchesFreshBuildsAcrossGrowthShrinkAndEmpty) {
    ScopedPass reused;
    ASSERT_NO_FATAL_FAILURE(Initialize(reused.pass()));
    reused.pass().set_evidence_enabled(true);
    std::size_t high_water_columns = 0;
    std::size_t surface_capacity = 0;
    GLuint reused_count_buffer = 0;
    std::uint64_t frame_id = 1;
    for (const std::size_t columns : {1u, 3u, 2u, 0u, 1u, 3u}) {
        SCOPED_TRACE(columns);
        const auto chunks = Chunks(columns);
        {
            const RebuildGlCalls calls;
            const Attribution::FoliageFrameScope frame(true);
            Rebuild(reused.pass(), chunks, frame_id++);
            const bool grows = columns > high_water_columns;
            const bool surface_grows = columns > surface_capacity;
            if (surface_grows) {
                surface_capacity = 1;
                while (surface_capacity < columns)
                    surface_capacity *= 2;
            }
            EXPECT_EQ(calls.scratch_allocations(), (grows ? 2u : 0u) + (surface_grows ? 1u : 0u));
            EXPECT_EQ(calls.uniform_queries(), 0u);
            EXPECT_EQ(frame.snapshot().rebuild.scratch_bytes,
                      (grows ? 2u * columns * 128u * sizeof(GLuint) : 0u) +
                          (surface_grows ? surface_capacity * 8192u * sizeof(glm::vec4) : 0u));
        }
        high_water_columns = std::max(high_water_columns, columns);
        if (columns == 0) {
            EXPECT_EQ(reused.pass().frame_instance_count(), 0u);
            EXPECT_FALSE(reused.pass().uploaded_input_hash());
            std::array<GLuint, 5> command{};
            glGetNamedBufferSubData(reused_count_buffer, 0, sizeof(command), command.data());
            EXPECT_EQ(command, (std::array<GLuint, 5>{0, 12, 0, 0, 0}));
            continue;
        }
        reused_count_buffer = Binding(3);
        const auto reused_records = GpuRecords();
        const auto reused_hash = reused.pass().uploaded_input_hash();
        EXPECT_EQ(reused_hash, LegacyUploadedHash(reused.pass(), chunks.size()));
        GLint64 storage_size = 0;
        glGetNamedBufferParameteri64v(Binding(5), GL_BUFFER_SIZE, &storage_size);
        EXPECT_EQ(storage_size, static_cast<GLint64>(high_water_columns * 128u * sizeof(GLuint)));
        ScopedPass fresh;
        ASSERT_NO_FATAL_FAILURE(Initialize(fresh.pass()));
        fresh.pass().set_evidence_enabled(true);
        Rebuild(fresh.pass(), chunks, frame_id);
        EXPECT_EQ(reused_hash, fresh.pass().uploaded_input_hash());
        ExpectSame(reused_records, GpuRecords());
    }
}

TEST_F(FoliageRebuildTest, SurfaceScratchStopsAllocatingAcrossRepeatedTerrainRebuilds) {
    for (const bool evidence : {false, true}) {
        SCOPED_TRACE(evidence);
        ScopedPass scoped;
        auto& pass = scoped.pass();
        ASSERT_NO_FATAL_FAILURE(Initialize(pass));
        pass.use_rendered_ground();
        pass.set_evidence_enabled(evidence);
        const auto chunks = SupportedChunks(2);
        std::uint64_t warmed_allocations = 0;
        // Two builds warm both cache entries and the one extra scratch buffer.
        // Later builds include absent support, restoration, and empty output.
        for (std::uint64_t frame_id = 1; frame_id <= 7; ++frame_id) {
            SCOPED_TRACE(frame_id);
            UploadGround(pass, 1, {0, 0, 0}, 8);
            UploadGround(pass, 2, {1, 0, 0}, 6);
            if (frame_id == 4 || frame_id == 6) {
                pass.remove_ground_mesh(1);
            }
            if (frame_id == 6) {
                pass.remove_ground_mesh(2);
            }
            const auto work = RebuildAttributed(pass, chunks, frame_id);
            EXPECT_EQ(work.surface_misses, 2u);
            EXPECT_EQ(work.hashed_bytes == 0, !evidence);
            if (frame_id == 2) {
                warmed_allocations = pass.surface_scratch_allocations();
                EXPECT_EQ(warmed_allocations, 3u);
            } else if (frame_id > 2) {
                EXPECT_EQ(pass.surface_scratch_allocations(), warmed_allocations);
            }
            const auto records = GpuRecords();
            if (evidence) {
                EXPECT_EQ(pass.uploaded_input_hash(), LegacyUploadedHash(pass, chunks.size()));
            } else {
                EXPECT_FALSE(pass.uploaded_input_hash());
            }
            ScopedPass fresh;
            ASSERT_NO_FATAL_FAILURE(Initialize(fresh.pass()));
            fresh.pass().use_rendered_ground();
            fresh.pass().set_evidence_enabled(true);
            if (frame_id != 4 && frame_id != 6) {
                UploadGround(fresh.pass(), 1, {0, 0, 0}, 8);
            }
            if (frame_id != 6) {
                UploadGround(fresh.pass(), 2, {1, 0, 0}, 6);
            }
            Rebuild(fresh.pass(), chunks, frame_id);
            ExpectSame(records, GpuRecords());
            if (evidence) {
                EXPECT_EQ(pass.uploaded_input_hash(), fresh.pass().uploaded_input_hash());
            }
        }
    }
}

TEST_F(FoliageRebuildTest, ComputeRecreationRefreshesUniformsAndScratchStorage) {
    ScopedPass scoped;
    auto& pass = scoped.pass();
    ASSERT_NO_FATAL_FAILURE(Initialize(pass));
    pass.set_evidence_enabled(true);
    const auto chunks = Chunks(2);
    Rebuild(pass, chunks, 1);
    const auto reference = GpuRecords();
    ASSERT_FALSE(reference.empty());
    const auto hash = pass.uploaded_input_hash();
    ASSERT_TRUE(hash.has_value());
    pass.destroy_compute();
    EXPECT_FALSE(pass.uploaded_input_hash());
    {
        RebuildGlCalls calls;
        pass.init_compute(LUMINUMBRA_SOURCE_ROOT);
        ASSERT_TRUE(pass.gpu_scatter_active());
        // Eleven scatter constants, the trace sampler and three prefix constants.
        EXPECT_EQ(calls.uniform_queries(), 15u);
        calls.reset_scratch_allocations();
        calls.uploaded_bytes = 0;
        Attribution::FoliageFrameScope frame(true);
        pass.set_evidence_frame(2, 1);
        pass.rebuild_instances(
            chunks,
            +[](void*, float, float) { return FoliagePass::SurfaceSample{0, 0, 0, false}; },
            nullptr,
            kCamera); // Cached exact surface inputs must be reused.
        EXPECT_EQ(calls.scratch_allocations(), 3u);
        EXPECT_EQ(calls.uniform_queries(), 15u);
        EXPECT_EQ(calls.surface_uploads, 2u);
        EXPECT_EQ(frame.snapshot().rebuild.surface_misses, 0u);
        EXPECT_EQ(frame.snapshot().rebuild.dirty_columns, 2u);
        EXPECT_EQ(frame.snapshot().rebuild.uploaded_bytes, calls.uploaded_bytes);
    }
    EXPECT_EQ(pass.uploaded_input_hash(), hash);
    ExpectSame(reference, GpuRecords());
}

TEST_F(FoliageRebuildTest, FullResourceRecreationRestoresSupportAndMatchesFreshBuild) {
    ScopedPass scoped;
    auto& pass = scoped.pass();
    ASSERT_NO_FATAL_FAILURE(Initialize(pass));
    pass.use_rendered_ground();
    pass.set_evidence_enabled(true);
    const auto chunks = SupportedChunks(2);
    UploadGround(pass, 1, {0, 0, 0});
    UploadGround(pass, 2, {1, 0, 0}, 6);
    Rebuild(pass, chunks, 1);
    const auto original = GpuRecords();
    ASSERT_FALSE(original.empty());
    const auto original_hash = pass.uploaded_input_hash();
    ASSERT_TRUE(original_hash.has_value());

    pass.destroy_compute();
    pass.destroy_buffers();
    EXPECT_FALSE(pass.uploaded_input_hash());
    pass.init_buffers();
    pass.init_compute(LUMINUMBRA_SOURCE_ROOT);
    ASSERT_TRUE(pass.gpu_scatter_active());
    // Full teardown clears ground support and cached surfaces. Restore CPU
    // authority before rebuilding with the valid sampler supplied by Rebuild.
    UploadGround(pass, 1, {0, 0, 0});
    UploadGround(pass, 2, {1, 0, 0}, 6);
    {
        RebuildGlCalls calls;
        const auto rebuilt = RebuildAttributed(pass, chunks, 2);
        EXPECT_EQ(rebuilt.path, Attribution::FoliagePath::Gpu);
        EXPECT_EQ(rebuilt.admitted_columns, 2u);
        EXPECT_EQ(rebuilt.surface_misses, 2u);
        EXPECT_EQ(rebuilt.dirty_columns, 2u);
        EXPECT_EQ(calls.surface_uploads, 2u);
        EXPECT_EQ(calls.surface_upload_bytes, sizeof(glm::vec4) * 2u * 8192u);
        EXPECT_EQ(calls.scratch_allocations(), 3u);
        EXPECT_EQ(calls.uploaded_bytes,
                  sizeof(glm::vec4) * 2u * 8192u +
                      512u * (8u * sizeof(float) + sizeof(std::uint32_t)) +
                      pass.archetype_count() * 8u * sizeof(float) + 5u * sizeof(GLuint));
        EXPECT_EQ(rebuilt.uploaded_bytes, calls.uploaded_bytes);
    }
    const auto restored = GpuRecords();
    ASSERT_FALSE(restored.empty());
    const auto restored_hash = pass.uploaded_input_hash();
    ASSERT_TRUE(restored_hash.has_value());
    EXPECT_EQ(restored_hash, original_hash);
    EXPECT_EQ(restored_hash, LegacyUploadedHash(pass, chunks.size()));
    ExpectSame(original, restored);

    ScopedPass fresh;
    ASSERT_NO_FATAL_FAILURE(Initialize(fresh.pass()));
    fresh.pass().use_rendered_ground();
    fresh.pass().set_evidence_enabled(true);
    UploadGround(fresh.pass(), 1, {0, 0, 0});
    UploadGround(fresh.pass(), 2, {1, 0, 0}, 6);
    Rebuild(fresh.pass(), chunks, 2);
    const auto fresh_hash = fresh.pass().uploaded_input_hash();
    ASSERT_TRUE(fresh_hash.has_value());
    EXPECT_EQ(fresh_hash, LegacyUploadedHash(fresh.pass(), chunks.size()));
    EXPECT_EQ(restored_hash, fresh_hash);
    ExpectSame(restored, GpuRecords());
}

TEST_F(FoliageRebuildTest, CpuFallbackInstanceBytesDoNotDependOnEvidence) {
    ScopedPass scoped;
    auto& pass = scoped.pass();
    ASSERT_NO_FATAL_FAILURE(Initialize(pass, false));
    const auto chunks = Chunks(2);
    Rebuild(pass, chunks, 1);
    const auto reference = pass.instances();
    ASSERT_FALSE(reference.empty());
    pass.set_evidence_enabled(true);
    pass.set_evidence_frame(2, 2);
    pass.rebuild_instances(
        chunks,
        +[](void*, float, float) { return FoliagePass::SurfaceSample{0, 0, 0, false}; },
        nullptr,
        kCamera);
    ExpectSame(reference, pass.instances());
    EXPECT_FALSE(pass.uploaded_input_hash()); // No GPU surface inputs were uploaded.
}

TEST_F(FoliageRebuildTest, QualificationRequiresCollectedInputsAndKeepsLegacyIdentity) {
    ScopedPass scoped;
    auto& pass = scoped.pass();
    ASSERT_NO_FATAL_FAILURE(Initialize(pass));
    pass.set_readback_enabled(true);
    const auto chunks = Chunks(1);
    for (std::uint64_t frame_id = 1; frame_id <= 4; ++frame_id) {
        Rebuild(pass, chunks, frame_id);
        glFinish(); // Test only: retire the real asynchronous readback.
    }
    ASSERT_FALSE(pass.instances().empty());
    EXPECT_STREQ(pass.qualification_blocker(), "input_evidence_not_collected");
    EXPECT_FALSE(pass.begin_qualification());
    const auto expected_hash = LegacyUploadedHash(pass, chunks.size());
    const std::array<float, 2> wind{0, 0};
    pass.set_evidence_enabled(true);
    Rebuild(pass, chunks, 5);
    ASSERT_TRUE(pass.begin_qualification());
    EXPECT_EQ(pass.qualification_evidence().rebuild.input_hash,
              Fnv(wind.data(), sizeof(wind), expected_hash));
}

TEST_F(FoliageRebuildTest, PaletteReloadUsesOnlyCurrentArchetypeBytes) {
    // Exercise palette-only reloads as well as simultaneous column growth/shrink.
    // Two backends, two input sequences and three reloads bound this fixture.
    for (const bool change_columns : {false, true}) {
        SCOPED_TRACE(change_columns);
        for (const bool gpu : {false, true}) {
            SCOPED_TRACE(gpu);
            ScopedPass reused;
            ASSERT_NO_FATAL_FAILURE(Initialize(reused.pass(), gpu));
            reused.pass().set_evidence_enabled(true);
            const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT);
            const auto full_palette = root / "data/common/foliage/scatter_set.json";
            const auto small_palette = root / "test/rendering/fixtures/foliage_palette_small.json";
            auto chunks = Chunks(2);
            std::uint64_t frame_id = 1;
            Rebuild(reused.pass(), chunks, frame_id++);
            for (const std::size_t columns : {2u, 1u, 2u}) {
                const auto& palette = columns == 1 ? small_palette : full_palette;
                chunks = Chunks(change_columns ? columns : 2u);
                const auto generation = reused.pass().build_generation();
                ASSERT_TRUE(reused.pass().load_scatter_set(palette));
                Rebuild(reused.pass(), chunks, frame_id++);
                EXPECT_EQ(reused.pass().build_generation(), generation + 1);
                const auto records = Records(reused.pass(), gpu);
                ASSERT_FALSE(records.empty());
                const auto hash = reused.pass().uploaded_input_hash();
                if (gpu) {
                    EXPECT_EQ(hash, LegacyUploadedHash(reused.pass(), chunks.size()));
                    GLint64 palette_size = 0;
                    glGetNamedBufferParameteri64v(Binding(4), GL_BUFFER_SIZE, &palette_size);
                    EXPECT_EQ(
                        palette_size,
                        static_cast<GLint64>(reused.pass().archetype_count() * 8 * sizeof(float)));
                }
                ScopedPass fresh;
                ASSERT_NO_FATAL_FAILURE(Initialize(fresh.pass(), gpu));
                ASSERT_TRUE(fresh.pass().load_scatter_set(palette));
                fresh.pass().set_evidence_enabled(true);
                Rebuild(fresh.pass(), chunks, frame_id);
                EXPECT_EQ(hash, fresh.pass().uploaded_input_hash());
                ExpectSame(records, Records(fresh.pass(), gpu));
            }
        }
    }
}

TEST_F(FoliageRebuildTest, DistantAndZeroDensityUploadsDoNotRebuildEitherBackend) {
    for (const bool gpu : {false, true}) {
        SCOPED_TRACE(gpu);
        ScopedPass scoped;
        auto& pass = scoped.pass();
        ASSERT_NO_FATAL_FAILURE(Initialize(pass, gpu));
        pass.use_rendered_ground();
        UploadGround(pass, 1, {0, 0, 0});
        UploadGround(pass, 2, {1, 0, 0});
        auto chunks = SupportedChunks(3);
        chunks.back().density = 0;
        auto distant = SupportedChunks(1).front();
        distant.chunk_xz = {40, 0};
        distant.origin.x = 40 * kColumnExtent;
        chunks.push_back(distant);
        RebuildAttributed(pass, chunks, 1);
        const auto original = Records(pass, gpu);
        ASSERT_FALSE(original.empty());
        const auto generation = pass.build_generation();

        UploadGround(pass, 90, {40, 0, 0});
        UploadGround(pass, 91, {2, 0, 0});
        ExpectReused(RebuildAttributed(pass, chunks, 2), gpu);
        EXPECT_EQ(pass.build_generation(), generation);
        ExpectSame(original, Records(pass, gpu));

        UploadGround(pass, 90, {40, 0, 0}, 6);
        ExpectReused(RebuildAttributed(pass, chunks, 3), gpu);
        pass.remove_ground_mesh(90);
        pass.remove_ground_mesh(91);
        ExpectReused(RebuildAttributed(pass, chunks, 4), gpu);
        // Streaming scatter entries outside admission cannot invalidate either.
        chunks.resize(2);
        ExpectReused(RebuildAttributed(pass, chunks, 5), gpu);
        EXPECT_EQ(pass.build_generation(), generation);
        ExpectSame(original, Records(pass, gpu));
    }
}

TEST_F(FoliageRebuildTest, ContributingUploadAndEditResampleOnlyTheChangedColumn) {
    for (const bool gpu : {false, true}) {
        SCOPED_TRACE(gpu);
        ScopedPass scoped;
        auto& pass = scoped.pass();
        ASSERT_NO_FATAL_FAILURE(Initialize(pass, gpu));
        pass.use_rendered_ground();
        const auto chunks = SupportedChunks(2);
        UploadGround(pass, 1, {0, 0, 0});
        RebuildAttributed(pass, chunks, 1); // Second column has no support yet.
        const auto first_column = Records(pass, gpu);
        ASSERT_FALSE(first_column.empty());

        UploadGround(pass, 2, {1, 0, 0});
        const auto uploaded = RebuildAttributed(pass, chunks, 2);
        EXPECT_EQ(uploaded.reasons, Attribution::GroundRevision);
        EXPECT_EQ(uploaded.surface_misses, 1u);
        EXPECT_EQ(uploaded.admitted_columns, 2u);
        const auto original = Records(pass, gpu);
        ASSERT_GT(original.size(), first_column.size());
        const auto generation = pass.build_generation();

        UploadGround(pass, 2, {1, 0, 0}, 6);
        const auto edited = RebuildAttributed(pass, chunks, 3);
        EXPECT_EQ(edited.reasons, Attribution::GroundRevision);
        EXPECT_EQ(edited.surface_misses, 1u);
        EXPECT_GT(edited.uploaded_bytes, 0u);
        EXPECT_FALSE(edited.backlog);
        EXPECT_EQ(pass.build_generation(), generation + 1);
        const auto changed = Records(pass, gpu);
        ASSERT_EQ(changed.size(), original.size());
        for (std::size_t index = 0; index < changed.size(); ++index) {
            if (original[index].pos[0] < kColumnExtent) {
                EXPECT_EQ(std::memcmp(std::as_bytes(std::span(&original[index], 1)).data(),
                                      std::as_bytes(std::span(&changed[index], 1)).data(),
                                      sizeof(changed[index])),
                          0);
            } else {
                EXPECT_NEAR(changed[index].pos[1], original[index].pos[1] - 2, 0.0001f);
            }
        }
        ExpectReused(RebuildAttributed(pass, chunks, 4), gpu);
    }
}

TEST_F(FoliageRebuildTest, LodReplacementInvalidatesContributingSupport) {
    for (const bool gpu : {false, true}) {
        SCOPED_TRACE(gpu);
        ScopedPass scoped;
        auto& pass = scoped.pass();
        ASSERT_NO_FATAL_FAILURE(Initialize(pass, gpu));
        pass.use_rendered_ground();
        const auto chunks = SupportedChunks(1);
        UploadGround(pass, 1, {0, 0, 0});
        RebuildAttributed(pass, chunks, 1);
        const auto original = Records(pass, gpu);
        ASSERT_FALSE(original.empty());

        // LOD adoption replaces the same resident source through update_ground_mesh.
        const auto vertices = GroundVertices(6);
        const std::vector<Luminumbra::u32> coarse_indices{0, 2, 1};
        pass.update_ground_mesh(1, {0, 0, 0}, vertices, coarse_indices);
        const auto replaced = RebuildAttributed(pass, chunks, 2);
        EXPECT_EQ(replaced.reasons, Attribution::GroundRevision);
        EXPECT_EQ(replaced.surface_misses, 1u);
        const auto coarse = Records(pass, gpu);
        ASSERT_FALSE(coarse.empty());
        EXPECT_LT(coarse.size(), original.size());
        const Luminumbra::Rendering::FoliageGroundMesh mesh(glm::vec3(0), vertices, coarse_indices);
        for (const auto& record : coarse) {
            const auto sample = mesh.sample(record.pos[0], record.pos[2]);
            ASSERT_TRUE(sample.valid);
            EXPECT_NEAR(record.pos[1], sample.height, 0.0001f);
        }
        ExpectReused(RebuildAttributed(pass, chunks, 3), gpu);
    }
}

TEST_F(FoliageRebuildTest, SupportLossAndRegainTrackAllSourcesInAColumn) {
    for (const bool gpu : {false, true}) {
        SCOPED_TRACE(gpu);
        ScopedPass scoped;
        auto& pass = scoped.pass();
        ASSERT_NO_FATAL_FAILURE(Initialize(pass, gpu));
        pass.use_rendered_ground();
        const auto chunks = SupportedChunks(1);
        UploadGround(pass, 1, {0, 0, 0});
        UploadGround(pass, 2, {0, 1, 0}, 0);
        RebuildAttributed(pass, chunks, 1);
        const auto upper = Records(pass, gpu);
        ASSERT_FALSE(upper.empty());

        pass.remove_ground_mesh(2);
        const auto lost_upper = RebuildAttributed(pass, chunks, 2);
        EXPECT_EQ(lost_upper.reasons, Attribution::GroundRevision);
        EXPECT_EQ(lost_upper.surface_misses, 1u);
        const auto lower = Records(pass, gpu);
        ASSERT_FALSE(lower.empty());
        for (const auto& record : lower) {
            EXPECT_LT(record.pos[1], 12);
        }
        pass.remove_ground_mesh(1);
        const auto lost_all = RebuildAttributed(pass, chunks, 3);
        EXPECT_EQ(lost_all.reasons, Attribution::GroundRevision);
        EXPECT_EQ(lost_all.surface_misses, 1u);
        EXPECT_TRUE(Records(pass, gpu).empty());
        ExpectReused(RebuildAttributed(pass, chunks, 4), gpu);
        // An absent source may cache empty results, never the former present hits.
        pass.remove_ground_mesh(1);
        ExpectReused(RebuildAttributed(pass, chunks, 5), gpu);

        UploadGround(pass, 2, {0, 1, 0}, 0);
        const auto regained = RebuildAttributed(pass, chunks, 6);
        EXPECT_EQ(regained.reasons, Attribution::GroundRevision);
        EXPECT_EQ(regained.surface_misses, 1u);
        ExpectSame(upper, Records(pass, gpu));
        // Loss and regain between draws must also evict the cached support.
        pass.remove_ground_mesh(2);
        UploadGround(pass, 2, {0, 1, 0}, 0);
        EXPECT_EQ(RebuildAttributed(pass, chunks, 7).reasons, Attribution::GroundRevision);
        ExpectSame(upper, Records(pass, gpu));
    }
}

TEST_F(FoliageRebuildTest, ColumnSignatureIsStableAndIndependentOfScatterOrder) {
    for (const bool gpu : {false, true}) {
        SCOPED_TRACE(gpu);
        ScopedPass scoped;
        auto& pass = scoped.pass();
        ASSERT_NO_FATAL_FAILURE(Initialize(pass, gpu));
        pass.use_rendered_ground();
        auto chunks = SupportedChunks(2);
        UploadGround(pass, 2, {1, 0, 0});
        UploadGround(pass, 1, {0, 0, 0});
        RebuildAttributed(pass, chunks, 1);
        const auto original = Records(pass, gpu);
        ASSERT_FALSE(original.empty());
        const auto generation = pass.build_generation();
        ExpectReused(RebuildAttributed(pass, chunks, 2), gpu);
        std::reverse(chunks.begin(), chunks.end());
        ExpectReused(RebuildAttributed(pass, chunks, 3), gpu);
        EXPECT_EQ(pass.build_generation(), generation);
        ExpectSame(original, Records(pass, gpu));

        UploadGround(pass, 1, {0, 0, 0}, 6);
        EXPECT_EQ(RebuildAttributed(pass, chunks, 4).reasons, Attribution::GroundRevision);
        const auto changed = Records(pass, gpu);
        std::reverse(chunks.begin(), chunks.end());
        ExpectReused(RebuildAttributed(pass, chunks, 5), gpu);
        EXPECT_EQ(pass.build_generation(), generation + 1);
        ExpectSame(changed, Records(pass, gpu));
    }
}

TEST_F(FoliageRebuildTest, MovingASourceInvalidatesBothOldAndNewColumns) {
    for (const bool gpu : {false, true}) {
        SCOPED_TRACE(gpu);
        ScopedPass scoped;
        auto& pass = scoped.pass();
        ASSERT_NO_FATAL_FAILURE(Initialize(pass, gpu));
        pass.use_rendered_ground();
        const auto chunks = SupportedChunks(2);
        UploadGround(pass, 1, {0, 0, 0});
        RebuildAttributed(pass, chunks, 1);
        ASSERT_FALSE(Records(pass, gpu).empty());
        UploadGround(pass, 1, {1, 0, 0});
        const auto moved = RebuildAttributed(pass, chunks, 2);
        EXPECT_EQ(moved.reasons, Attribution::GroundRevision);
        EXPECT_EQ(moved.surface_misses, 2u);
        const auto records = Records(pass, gpu);
        ASSERT_FALSE(records.empty());
        for (const auto& record : records) {
            EXPECT_GE(record.pos[0], kColumnExtent);
        }
        UploadGround(pass, 1, {40, 0, 0});
        EXPECT_EQ(RebuildAttributed(pass, chunks, 3).reasons, Attribution::GroundRevision);
        EXPECT_TRUE(Records(pass, gpu).empty());
    }
}

TEST_F(FoliageRebuildTest, RepeatedScatterColumnsStillInvalidateOnSupportLoss) {
    for (const bool gpu : {false, true}) {
        SCOPED_TRACE(gpu);
        ScopedPass scoped;
        auto& pass = scoped.pass();
        ASSERT_NO_FATAL_FAILURE(Initialize(pass, gpu));
        pass.use_rendered_ground();
        auto chunks = SupportedChunks(1);
        chunks.push_back(chunks.front());
        UploadGround(pass, 1, {0, 0, 0});
        RebuildAttributed(pass, chunks, 1);
        ASSERT_FALSE(Records(pass, gpu).empty());
        pass.remove_ground_mesh(1);
        const auto removed = RebuildAttributed(pass, chunks, 2);
        EXPECT_EQ(removed.reasons, Attribution::GroundRevision);
        EXPECT_EQ(removed.surface_misses, 1u);
        EXPECT_TRUE(Records(pass, gpu).empty());
        ExpectReused(RebuildAttributed(pass, chunks, 3), gpu);
    }
}

TEST_F(FoliageRebuildTest, SelectingRenderedSupportDiscardsProceduralCacheEntries) {
    for (const bool gpu : {false, true}) {
        SCOPED_TRACE(gpu);
        ScopedPass scoped;
        auto& pass = scoped.pass();
        ASSERT_NO_FATAL_FAILURE(Initialize(pass, gpu));
        const auto chunks = SupportedChunks(1);
        RebuildAttributed(pass, chunks, 1);
        ASSERT_FALSE(Records(pass, gpu).empty());
        const auto generation = pass.build_generation();
        UploadGround(pass, 1, {0, 0, 0});
        ExpectReused(RebuildAttributed(pass, chunks, 2), gpu);
        pass.remove_ground_mesh(1);
        ExpectReused(RebuildAttributed(pass, chunks, 3), gpu);
        pass.use_rendered_ground();
        const auto selected = RebuildAttributed(pass, chunks, 4);
        EXPECT_EQ(selected.surface_misses, 1u);
        EXPECT_EQ(pass.build_generation(), generation + 1);
        EXPECT_TRUE(Records(pass, gpu).empty());
        UploadGround(pass, 1, {0, 0, 0});
        EXPECT_EQ(RebuildAttributed(pass, chunks, 5).reasons, Attribution::GroundRevision);
        ASSERT_FALSE(Records(pass, gpu).empty());
        pass.use_rendered_ground();
        ExpectReused(RebuildAttributed(pass, chunks, 6), gpu);
    }
}

TEST_F(FoliageRebuildTest, LocalizedReuseMatchesLegacyForcedRebuildBytesAndHash) {
    for (const bool gpu : {false, true}) {
        SCOPED_TRACE(gpu);
        ScopedPass scoped;
        auto& pass = scoped.pass();
        ASSERT_NO_FATAL_FAILURE(Initialize(pass, gpu));
        pass.use_rendered_ground();
        pass.set_evidence_enabled(true);
        const auto chunks = SupportedChunks(2);
        UploadGround(pass, 1, {0, 0, 0});
        UploadGround(pass, 2, {1, 0, 0});
        Rebuild(pass, chunks, 1);
        const auto original = Records(pass, gpu);
        ASSERT_FALSE(original.empty());
        const auto original_hash = pass.uploaded_input_hash();
        const auto generation = pass.build_generation();
        UploadGround(pass, 90, {40, 0, 0});
        Rebuild(pass, chunks, 2); // Also exercise elision without attribution enabled.
        EXPECT_EQ(pass.build_generation(), generation);
        ExpectSame(original, Records(pass, gpu));

        // The former global revision forced this whole-scatter rebuild after a
        // distant upload. Phase changes request that same rebuild through the
        // public interface, with the original placement and evidence recipes.
        pass.set_evidence_frame(3, 2);
        pass.rebuild_instances(
            chunks,
            +[](void*, float, float) { return FoliagePass::SurfaceSample{100, 0, 1, true}; },
            nullptr,
            kCamera);
        EXPECT_EQ(pass.build_generation(), generation + 1);
        ExpectSame(original, Records(pass, gpu));
        EXPECT_EQ(pass.uploaded_input_hash(), original_hash);
        if (gpu) {
            const auto rebuilt_hash = pass.uploaded_input_hash();
            ASSERT_TRUE(rebuilt_hash.has_value());
            if (rebuilt_hash.has_value()) {
                EXPECT_EQ(*rebuilt_hash, LegacyUploadedHash(pass, chunks.size()));
            }
        } else {
            EXPECT_EQ(pass.instance_hash(),
                      Fnv(original.data(), original.size() * sizeof(original[0])));
        }
        // Resampling identical support must preserve every record byte too.
        UploadGround(pass, 1, {0, 0, 0});
        Rebuild(pass, chunks, 4);
        ExpectSame(original, Records(pass, gpu));
        EXPECT_EQ(pass.uploaded_input_hash(), original_hash);
    }
}

TEST_F(FoliageRebuildTest, StableSlotsUploadOnlyDirtySurfacesAndRetainMetadataAndPalette) {
    ScopedPass scoped;
    auto& pass = scoped.pass();
    ASSERT_NO_FATAL_FAILURE(Initialize(pass));
    pass.use_rendered_ground();
    pass.set_evidence_enabled(true);
    const auto chunks = SupportedChunks(2);
    UploadGround(pass, 1, {0, 0, 0});
    UploadGround(pass, 2, {1, 0, 0});
    const auto initial = RebuildAttributed(pass, chunks, 1);
    EXPECT_EQ(initial.dirty_columns, 2u);
    {
        RebuildGlCalls calls;
        ExpectReused(RebuildAttributed(pass, chunks, 2), true);
        EXPECT_EQ(calls.uploaded_bytes, 0u);
        EXPECT_EQ(calls.scratch_allocations(), 0u);
    }
    // Request compute work with identical surfaces through the public phase input.
    {
        RebuildGlCalls calls;
        Attribution::FoliageFrameScope frame(true);
        pass.set_evidence_frame(3, 2);
        pass.rebuild_instances(
            chunks,
            +[](void*, float, float) { return FoliagePass::SurfaceSample{0, 0, 0, false}; },
            nullptr,
            kCamera);
        EXPECT_EQ(frame.snapshot().rebuild.dirty_columns, 0u);
        EXPECT_EQ(frame.snapshot().rebuild.uploaded_bytes, 5u * sizeof(GLuint));
        EXPECT_EQ(calls.uploaded_bytes, 5u * sizeof(GLuint));
        EXPECT_EQ(calls.surface_upload_bytes, 0u);
        EXPECT_EQ(calls.scratch_allocations(), 0u);
    }
    UploadGround(pass, 2, {1, 0, 0}, 6);
    {
        RebuildGlCalls calls;
        const auto edited = RebuildAttributed(pass, chunks, 4);
        EXPECT_EQ(edited.dirty_columns, 1u);
        EXPECT_EQ(edited.surface_misses, 1u);
        EXPECT_EQ(calls.surface_uploads, 1u);
        EXPECT_EQ(calls.surface_upload_bytes, 8192u * sizeof(glm::vec4));
        EXPECT_EQ(calls.uploaded_bytes, 8192u * sizeof(glm::vec4) + 5u * sizeof(GLuint));
        EXPECT_EQ(edited.uploaded_bytes, calls.uploaded_bytes);
        EXPECT_EQ(edited.uploads, calls.uploads);
        EXPECT_EQ(calls.scratch_allocations(), 0u);
    }
    EXPECT_EQ(pass.uploaded_input_hash(), LegacyUploadedHash(pass, chunks.size()));
}

TEST_F(FoliageRebuildTest, CameraReorderUploadsMetadataOnceAndPrefixReplacesEveryCommandWord) {
    ScopedPass reused;
    ASSERT_NO_FATAL_FAILURE(Initialize(reused.pass()));
    reused.pass().set_evidence_enabled(true);
    const auto chunks = Chunks(3);
    // Attribution retains its own signature only while a collector is active.
    // Establish that baseline before measuring either camera-only transition.
    const auto initial = RebuildAttributed(reused.pass(), chunks, 1);
    EXPECT_EQ(initial.reasons, Attribution::Initial);
    EXPECT_EQ(initial.path, Attribution::FoliagePath::Gpu);
    EXPECT_EQ(reused.pass().uploaded_input_hash(),
              LegacyUploadedHash(reused.pass(), chunks.size()));
    const auto count_buffer = Binding(3);
    struct Metadata {
        std::array<float, 24> params{};
        std::array<std::uint32_t, 3> slots{};
    };
    const auto metadata = [] {
        Metadata result;
        glGetNamedBufferSubData(Binding(0), 0, sizeof(result.params), result.params.data());
        glGetNamedBufferSubData(Binding(7),
                                std::size_t{512} * 8 * sizeof(float),
                                sizeof(result.slots),
                                result.slots.data());
        return result;
    };
    const auto original = metadata();
    std::uint64_t frame = 1;
    for (const glm::vec3 camera : {glm::vec3{kCamera.x + 32, kCamera.y, kCamera.z}, kCamera}) {
        SCOPED_TRACE(camera.x);
        // No CPU reset may mask an incomplete prefix write on a metadata upload.
        const std::array<GLuint, 5> poison{91, 92, 93, 94, 95};
        glNamedBufferSubData(count_buffer, 0, sizeof(poison), poison.data());
        {
            RebuildGlCalls calls;
            const auto work = RebuildAttributed(reused.pass(), chunks, ++frame, camera);
            EXPECT_EQ(work.reasons, Attribution::CameraCell);
            EXPECT_EQ(work.surface_misses, 0u);
            EXPECT_EQ(work.dirty_columns, 0u);
            EXPECT_FALSE(work.backlog);
            EXPECT_EQ(work.uploads, 1u);
            EXPECT_EQ(work.uploads, calls.uploads);
            EXPECT_EQ(work.uploaded_bytes, 512u * (8u * sizeof(float) + sizeof(std::uint32_t)));
            EXPECT_EQ(work.uploaded_bytes, calls.uploaded_bytes);
            EXPECT_EQ(calls.scratch_allocations(), 0u);
        }
        const auto reordered = metadata();
        EXPECT_EQ(reordered.params[4], camera.x == kCamera.x ? 0.0f : 1.0f);
        for (std::size_t before = 0; before < chunks.size(); ++before) {
            std::size_t matches = 0;
            for (std::size_t after = 0; after < chunks.size(); ++after) {
                if (original.params[before * 8 + 4] == reordered.params[after * 8 + 4]) {
                    EXPECT_EQ(original.slots[before], reordered.slots[after]);
                    ++matches;
                }
            }
            EXPECT_EQ(matches, 1u);
        }
        const auto records = GpuRecords();
        ASSERT_FALSE(records.empty());
        std::array<GLuint, 5> command{};
        glGetNamedBufferSubData(Binding(3), 0, sizeof(command), command.data());
        EXPECT_EQ(command,
                  (std::array<GLuint, 5>{static_cast<GLuint>(records.size()),
                                         12,
                                         static_cast<GLuint>(records.size()),
                                         0,
                                         0}));
        const auto hash = reused.pass().uploaded_input_hash();
        EXPECT_EQ(hash, LegacyUploadedHash(reused.pass(), chunks.size(), camera));
        {
            RebuildGlCalls calls;
            ExpectReused(RebuildAttributed(reused.pass(), chunks, ++frame, camera), true);
            EXPECT_EQ(calls.uploads, 0u);
            EXPECT_EQ(calls.uploaded_bytes, 0u);
        }
        for (const bool gpu : {false, true}) {
            ScopedPass fresh;
            ASSERT_NO_FATAL_FAILURE(Initialize(fresh.pass(), gpu));
            fresh.pass().set_evidence_enabled(true);
            Rebuild(fresh.pass(), chunks, frame, camera);
            if (gpu) {
                ExpectSame(records, GpuRecords());
                EXPECT_EQ(hash, fresh.pass().uploaded_input_hash());
            } else {
                // Pin CPU/GPU candidate membership and logical order without
                // requiring identical floating-point color/size intermediates.
                const auto& cpu = fresh.pass().instances();
                ASSERT_EQ(records.size(), cpu.size());
                for (std::size_t index = 0; index < records.size(); ++index) {
                    for (std::size_t axis = 0; axis < 3; ++axis) {
                        EXPECT_EQ(records[index].pos[axis], cpu[index].pos[axis]);
                    }
                    EXPECT_EQ(records[index].phase, cpu[index].phase);
                    EXPECT_EQ(records[index].facing, cpu[index].facing);
                }
            }
        }
    }
}

TEST_F(FoliageRebuildTest, SlotReuseAfterEditsAndHorizonMotionMatchesFreshFullBuild) {
    ScopedPass reused;
    ASSERT_NO_FATAL_FAILURE(Initialize(reused.pass()));
    reused.pass().use_rendered_ground();
    reused.pass().set_evidence_enabled(true);
    const auto all = SupportedChunks(3);
    for (int column = 0; column < 3; ++column)
        UploadGround(reused.pass(), (static_cast<Luminumbra::ChunkID>(column) + 1), {column, 0, 0});
    std::uint64_t frame = 1;
    constexpr std::array<std::array<std::size_t, 2>, 5> horizons{
        {{0, 1}, {0, 1}, {1, 2}, {2, 0}, {0, 1}}};
    for (const auto indices : horizons) {
        const bool edited = frame >= 2;
        if (frame == 2)
            UploadGround(reused.pass(), 2, {1, 0, 0}, 6);
        const std::vector<FoliagePass::ChunkScatter> chunks{all[indices[0]], all[indices[1]]};
        const auto rebuild = RebuildAttributed(reused.pass(), chunks, frame);
        EXPECT_EQ(rebuild.dirty_columns, frame == 1 ? 2u : 1u);
        const auto records = GpuRecords();
        ASSERT_FALSE(records.empty());
        const auto hash = reused.pass().uploaded_input_hash();
        EXPECT_EQ(hash, LegacyUploadedHash(reused.pass(), chunks.size()));
        ScopedPass fresh;
        ASSERT_NO_FATAL_FAILURE(Initialize(fresh.pass()));
        fresh.pass().use_rendered_ground();
        fresh.pass().set_evidence_enabled(true);
        for (int column = 0; column < 3; ++column)
            UploadGround(fresh.pass(),
                         (static_cast<Luminumbra::ChunkID>(column) + 1),
                         {column, 0, 0},
                         edited && column == 1 ? 6.0f : 8.0f);
        Rebuild(fresh.pass(), chunks, frame++);
        EXPECT_EQ(hash, fresh.pass().uploaded_input_hash());
        ExpectSame(records, GpuRecords());
    }
}

TEST_F(FoliageRebuildTest, ColumnCapFallsBackBeforeSurfaceUploadsAndRecovers) {
    ScopedPass scoped;
    auto& pass = scoped.pass();
    ASSERT_NO_FATAL_FAILURE(Initialize(pass));
    const auto chunks = Chunks(1);
    Rebuild(pass, chunks, 1);
    const auto reference = GpuRecords();
    // Duplicate entries stay inside the distance horizon and exercise the
    // admitted-column cap without a large terrain fixture or sampling workload.
    const std::vector<FoliagePass::ChunkScatter> overflow(
        Luminumbra::Rendering::FoliageSurfaceSlots::kCapacity + 1, chunks.front());
    {
        RebuildGlCalls calls;
        const auto fallback = RebuildAttributed(pass, overflow, 2);
        EXPECT_EQ(fallback.path, Attribution::FoliagePath::Cpu);
        EXPECT_EQ(fallback.fallback, Attribution::FallbackReason::ColumnCapacity);
        EXPECT_EQ(fallback.dirty_columns, 0u);
        EXPECT_EQ(calls.surface_upload_bytes, 0u);
        EXPECT_FALSE(pass.instances().empty());
    }
    const auto recovered = RebuildAttributed(pass, chunks, 3);
    EXPECT_EQ(recovered.path, Attribution::FoliagePath::Gpu);
    ExpectSame(reference, GpuRecords());
}

TEST_F(FoliageRebuildTest, DuplicateColumnsShareUploadsAndDistinctFootprintsKeepExactInputs) {
    ScopedPass scoped;
    auto& pass = scoped.pass();
    ASSERT_NO_FATAL_FAILURE(Initialize(pass));
    pass.use_rendered_ground();
    UploadGround(pass, 1, {0, 0, 0});
    pass.set_evidence_enabled(true);
    auto chunks = Chunks(1);
    chunks.push_back(chunks.front());
    {
        RebuildGlCalls calls;
        const auto rebuilt = RebuildAttributed(pass, chunks, 1);
        EXPECT_EQ(rebuilt.path, Attribution::FoliagePath::Gpu);
        EXPECT_EQ(rebuilt.admitted_columns, 2u);
        EXPECT_EQ(rebuilt.dirty_columns, 1u);
        EXPECT_EQ(calls.surface_uploads, 1u);
    }
    EXPECT_EQ(pass.uploaded_input_hash(), LegacyUploadedHash(pass, chunks.size()));
    chunks.back().origin.x += 1;
    {
        RebuildGlCalls calls;
        const auto rebuilt = RebuildAttributed(pass, chunks, 2);
        EXPECT_EQ(rebuilt.path, Attribution::FoliagePath::Gpu);
        EXPECT_EQ(rebuilt.admitted_columns, 2u);
        EXPECT_EQ(calls.surface_uploads, 2u); // Growth reconstructs the old slot too.
    }
    EXPECT_EQ(pass.uploaded_input_hash(), LegacyUploadedHash(pass, chunks.size()));
    const auto records = GpuRecords();
    const auto hash = pass.uploaded_input_hash();
    ScopedPass fresh;
    ASSERT_NO_FATAL_FAILURE(Initialize(fresh.pass()));
    fresh.pass().use_rendered_ground();
    UploadGround(fresh.pass(), 1, {0, 0, 0});
    fresh.pass().set_evidence_enabled(true);
    Rebuild(fresh.pass(), chunks, 2);
    EXPECT_EQ(hash, fresh.pass().uploaded_input_hash());
    ExpectSame(records, GpuRecords());
    UploadGround(pass, 1, {0, 0, 0}, 6);
    const auto edited = RebuildAttributed(pass, chunks, 3);
    EXPECT_EQ(edited.surface_misses, 2u);
    EXPECT_EQ(edited.dirty_columns, 2u);
    const auto edited_records = GpuRecords();
    const auto edited_hash = pass.uploaded_input_hash();
    EXPECT_EQ(edited_hash, LegacyUploadedHash(pass, chunks.size()));
    UploadGround(fresh.pass(), 1, {0, 0, 0}, 6);
    Rebuild(fresh.pass(), chunks, 3);
    EXPECT_EQ(edited_hash, fresh.pass().uploaded_input_hash());
    ExpectSame(edited_records, GpuRecords());
}

TEST_F(FoliageRebuildTest, WorkerResultsMatchSynchronousInstanceBytesAndInputHash) {
    for (const bool gpu : {false, true}) {
        Luminumbra::JobSystem jobs;
        jobs.startup(1);
        ScopedPass scoped;
        auto& pass = scoped.pass();
        ASSERT_NO_FATAL_FAILURE(Initialize(pass, gpu));
        pass.use_rendered_ground();
        pass.attach_job_system(&jobs);
        pass.set_evidence_enabled(true);
        const auto chunks = SupportedChunks(2);
        UploadGround(pass, 1, {0, 0, 0});
        UploadGround(pass, 2, {1, 0, 0}, 6);
        const auto submitted = RebuildAttributed(pass, chunks, 1);
        EXPECT_EQ(submitted.worker_dispatched, 2u);
        EXPECT_EQ(submitted.admitted_columns, 0u);
        EXPECT_TRUE(submitted.backlog);
        jobs.shutdown(); // Deterministic test barrier, never a render-path wait.
        const auto completed = RebuildAttributed(pass, chunks, 2);
        EXPECT_EQ(completed.worker_completed, 2u);
        EXPECT_EQ(completed.worker_stale_rejected, 0u);
        EXPECT_EQ(completed.worker_queue_age_frames, 1u);
        EXPECT_FALSE(completed.backlog);
        const auto records = Records(pass, gpu);
        ASSERT_FALSE(records.empty());
        const auto hash = pass.uploaded_input_hash();
        if (gpu) {
            EXPECT_EQ(hash, LegacyUploadedHash(pass, chunks.size()));
        }

        ScopedPass fresh;
        ASSERT_NO_FATAL_FAILURE(Initialize(fresh.pass(), gpu));
        fresh.pass().use_rendered_ground();
        fresh.pass().set_evidence_enabled(true);
        UploadGround(fresh.pass(), 1, {0, 0, 0});
        UploadGround(fresh.pass(), 2, {1, 0, 0}, 6);
        Rebuild(fresh.pass(), chunks, 2);
        ExpectSame(records, Records(fresh.pass(), gpu));
        EXPECT_EQ(hash, fresh.pass().uploaded_input_hash());
        EXPECT_EQ(pass.instance_hash(), fresh.pass().instance_hash());
    }
}

TEST_F(FoliageRebuildTest, FlowingWaterPreservesPendingAndCompletedDryRoots) {
    using namespace Luminumbra;
    for (const bool gpu : {false, true}) {
        SCOPED_TRACE(gpu);
        JobSystem jobs;
        jobs.startup(1);
        ScopedPass scoped;
        auto& pass = scoped.pass();
        ASSERT_NO_FATAL_FAILURE(Initialize(pass, gpu));
        pass.use_rendered_ground();
        pass.attach_job_system(&jobs);
        auto chunks = SupportedChunks(1);
        auto flat = GroundVertices();
        for (auto& vertex : flat)
            vertex.position.y = 8.25f;
        pass.update_ground_mesh(1, {0, 0, 0}, flat, {0, 2, 3, 0, 3, 1});
        Systems::SHIELD_WorldSystem world(
            nullptr, nullptr, Luminumbra::Test::SyntheticTerrainParams(), 777);
        Chunk source(IVec3(0));
        source.has_water_sim.store(true);
        source.current_water_resolution.store(16);
        source.water_depth_mm.resize(256);
        for (std::size_t i = 0; i < source.water_depth_mm.size(); ++i)
            source.water_depth_mm[i] = i % 16 < 8 ? 500 : 0;
        const auto level = [&](float height) {
            source.water_level_data.assign(256, height);
            chunks.front().set_water(World::MarchingCubes::CaptureWaterSurface(world, source));
        };

        level(8.05f);
        ASSERT_EQ(RebuildAttributed(pass, chunks, 1).worker_dispatched, 1u);
        jobs.shutdown();
        jobs.startup(1);
        level(8.10f); // Cross the clearance threshold before the owner polls.
        const auto ready = RebuildAttributed(pass, chunks, 2);
        ASSERT_EQ(ready.worker_completed, 1u);
        EXPECT_EQ(ready.worker_stale_rejected, 0u);
        EXPECT_EQ(ready.worker_dispatched, 0u);
        EXPECT_FALSE(ready.backlog);
        const auto dry = Records(pass, gpu);
        ASSERT_FALSE(dry.empty());
        for (const auto& root : dry)
            ASSERT_GE(root.pos[0], kColumnExtent * .5f);

        Rendering::FoliageGroundVersion wet_version;
        const auto* wet = pass.finished_ground_samples(chunks.front(), wet_version);
        ASSERT_NE(wet, nullptr);
        auto restored = *wet;
        ASSERT_TRUE(
            std::any_of(wet->begin(), wet->end(), [](const auto& hit) { return hit.w < 0; }));
        for (auto& hit : restored)
            hit.w = std::abs(hit.w);
        for (std::uint64_t frame = 3; frame <= 8; ++frame) {
            level(8.10f + static_cast<float>(frame - 2) * .001f);
            const auto update = RebuildAttributed(pass, chunks, frame);
            ExpectReused(update, gpu);
            EXPECT_EQ(update.surface_samples, 0u);
            EXPECT_EQ(update.worker_dispatched, 0u);
            EXPECT_EQ(update.worker_stale_rejected, 0u);
            Rendering::FoliageGroundVersion version;
            ASSERT_NE(pass.finished_ground_samples(chunks.front(), version), nullptr);
            EXPECT_EQ(version, wet_version);
            ExpectSame(dry, Records(pass, gpu));
        }
        chunks.front().water.reset();
        const auto drained = RebuildAttributed(pass, chunks, 9);
        EXPECT_EQ(drained.worker_dispatched, 0u);
        EXPECT_EQ(drained.surface_misses, 0u);
        EXPECT_FALSE(drained.backlog);
        Rendering::FoliageGroundVersion dry_version;
        const auto* cleared = pass.finished_ground_samples(chunks.front(), dry_version);
        ASSERT_NE(cleared, nullptr);
        EXPECT_EQ(dry_version.mesh, wet_version.mesh);
        EXPECT_EQ(dry_version.support, wet_version.support);
        EXPECT_NE(dry_version.visibility, wet_version.visibility);
        EXPECT_EQ(*cleared, restored);
        auto all = Records(pass, gpu);
        ASSERT_GT(all.size(), dry.size());
        std::erase_if(all, [](const auto& root) { return root.pos[0] < kColumnExtent * .5f; });
        ExpectSame(dry, all);
        jobs.shutdown();
    }
}

TEST_F(FoliageRebuildTest, FinishedGroundSamplesRefreshOutsideGrassRangeAndDirtyReentry) {
    using namespace Luminumbra;
    for (const bool gpu : {false, true}) {
        SCOPED_TRACE(gpu);
        JobSystem jobs;
        jobs.startup(1);
        ScopedPass scoped;
        auto& pass = scoped.pass();
        ASSERT_NO_FATAL_FAILURE(Initialize(pass, gpu));
        pass.set_fade_distances(0.0f, 36.9f);
        pass.use_rendered_ground();
        pass.attach_job_system(&jobs);

        auto chunks = SupportedChunks(1);
        auto flat = GroundVertices();
        for (auto& vertex : flat)
            vertex.position.y = 8.0f;
        pass.update_ground_mesh(1, {0, 0, 0}, flat, {0, 2, 3, 0, 3, 1});
        const glm::vec3 near_eye{8.0f, 9.0f, 8.0f};
        Rebuild(pass, chunks, 1, near_eye);
        jobs.shutdown();
        jobs.startup(1);
        Rebuild(pass, chunks, 2, near_eye);
        const auto dry_records = Records(pass, gpu);
        ASSERT_FALSE(dry_records.empty());

        Rendering::FoliageGroundVersion dry_version;
        const auto* dry_samples = pass.finished_ground_samples(chunks.front(), dry_version);
        ASSERT_NE(dry_samples, nullptr);
        ASSERT_TRUE(std::any_of(
            dry_samples->begin(), dry_samples->end(), [](const auto& hit) { return hit.w > 0; }));

        // Move beyond standalone grass range (center distance 56 - 16 = 40 m > 36.9 m) and flood.
        const glm::vec3 outside_grass{64.0f, 9.0f, 8.0f};
        ASSERT_FALSE(pass.contributes_to_scatter(chunks.front(), outside_grass));
        Rebuild(pass, chunks, 3, outside_grass);

        Systems::SHIELD_WorldSystem world(
            nullptr, nullptr, Luminumbra::Test::SyntheticTerrainParams(), 777);
        Chunk source(IVec3(0));
        source.has_water_sim.store(true);
        source.current_water_resolution.store(8);
        source.water_depth_mm.assign(64, 500);
        source.water_level_data.assign(64, 8.5f);
        chunks.front().set_water(World::MarchingCubes::CaptureWaterSurface(world, source));

        // Grass rebuild skips the out-of-range column; plant consumer still gets freshly masked
        // samples without causing a spurious grass rebuild while still outside grass range.
        RebuildAttributed(pass, chunks, 4, outside_grass);
        Rendering::FoliageGroundVersion wet_version;
        const auto* wet_samples = pass.finished_ground_samples(chunks.front(), wet_version);
        ASSERT_NE(wet_samples, nullptr);
        EXPECT_NE(wet_version.visibility, dry_version.visibility);
        EXPECT_TRUE(std::none_of(
            wet_samples->begin(), wet_samples->end(), [](const auto& hit) { return hit.w > 0; }));
        ExpectReused(RebuildAttributed(pass, chunks, 5, outside_grass), gpu);

        // Re-entering grass range consumes the visibility_dirty flag and hides all flooded grass.
        const auto reentry = RebuildAttributed(pass, chunks, 6, near_eye);
        EXPECT_NE(reentry.reasons & Attribution::ScatterChunks, 0u);
        EXPECT_EQ(reentry.surface_misses, 0u);
        EXPECT_TRUE(Records(pass, gpu).empty());

        // Refreshing via finished_ground_samples while already in range still invalidates grass.
        chunks.front().water.reset();
        Rendering::FoliageGroundVersion drained_version;
        const auto* drained_samples = pass.finished_ground_samples(chunks.front(), drained_version);
        ASSERT_NE(drained_samples, nullptr);
        EXPECT_NE(drained_version.visibility, wet_version.visibility);
        const auto restored = RebuildAttributed(pass, chunks, 7, near_eye);
        EXPECT_NE(restored.reasons & Attribution::ScatterChunks, 0u);
        EXPECT_EQ(restored.surface_misses, 0u);
        ExpectSame(dry_records, Records(pass, gpu));
        jobs.shutdown();
    }
}

TEST_F(FoliageRebuildTest, ConflictingDuplicateColumnsAreOrderIndependentAcrossRebuilds) {
    using namespace Luminumbra;
    const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT);
    const auto atlas = World::BiomeTable::Load(root / "data/common/atlas_biomes.json");
    ASSERT_TRUE(atlas.ok());
    for (const bool gpu : {false, true}) {
        SCOPED_TRACE(gpu);
        Systems::SHIELD_WorldSystem world(
            nullptr, nullptr, Luminumbra::Test::SyntheticTerrainParams(), 777);
        Chunk source(IVec3(0));
        source.has_water_sim.store(true);
        source.current_water_resolution.store(16);
        source.water_depth_mm.resize(256);
        for (std::size_t i = 0; i < source.water_depth_mm.size(); ++i)
            source.water_depth_mm[i] = i % 16 < 8 ? 500 : 0;
        source.water_level_data.assign(256, 8.5f);

        auto base = SupportedChunks(1);
        base.front().biome_id = 2;
        base.front().density = 0.6f;
        auto dry = base.front();
        auto wet = base.front();
        wet.set_water(World::MarchingCubes::CaptureWaterSurface(world, source));
        ASSERT_TRUE(wet.water);
        ASSERT_FALSE(dry.water);

        auto flat = GroundVertices();
        for (auto& vertex : flat)
            vertex.position.y = 8.0f;

        const std::vector<FoliagePass::ChunkScatter> dry_first{dry, wet};
        const std::vector<FoliagePass::ChunkScatter> wet_first{wet, dry};

        ScopedPass scoped_a, scoped_b;
        auto& pass_a = scoped_a.pass();
        auto& pass_b = scoped_b.pass();
        ASSERT_NO_FATAL_FAILURE(Initialize(pass_a, gpu));
        ASSERT_NO_FATAL_FAILURE(Initialize(pass_b, gpu));
        ASSERT_TRUE(
            pass_a.load_scatter_set(root / "data/common/foliage/scatter_set.json", &atlas, 424242));
        ASSERT_TRUE(
            pass_b.load_scatter_set(root / "data/common/foliage/scatter_set.json", &atlas, 424242));
        pass_a.use_rendered_ground();
        pass_b.use_rendered_ground();
        pass_a.update_ground_mesh(1, {0, 0, 0}, flat, {0, 2, 3, 0, 3, 1});
        pass_b.update_ground_mesh(1, {0, 0, 0}, flat, {0, 2, 3, 0, 3, 1});

        RebuildAttributed(pass_a, dry_first, 1);
        Rebuild(pass_b, wet_first, 1);
        const auto records_a = Records(pass_a, gpu);
        const auto records_b = Records(pass_b, gpu);
        ASSERT_FALSE(records_a.empty());
        ExpectSame(records_a, records_b);
        for (const auto& root : records_a)
            EXPECT_GE(root.pos[0], kColumnExtent * .5f);

        // Alternating duplicate order across consecutive rebuilds must elide without dirtying
        // slots.
        for (std::uint64_t frame = 2; frame <= 5; ++frame) {
            const auto& ordered = (frame % 2 == 0) ? wet_first : dry_first;
            const auto update = RebuildAttributed(pass_a, ordered, frame);
            ExpectReused(update, gpu);
            ExpectSame(records_a, Records(pass_a, gpu));
        }
    }
}

TEST_F(FoliageRebuildTest, WorkerCompletionsAfterRemeshRemovalOrSupportChangeAreNeverDrawn) {
    for (const bool gpu : {false, true}) {
        for (const int edit : {0, 1, 2}) {
            SCOPED_TRACE(edit);
            Luminumbra::JobSystem jobs;
            jobs.startup(1);
            ScopedPass scoped;
            auto& pass = scoped.pass();
            ASSERT_NO_FATAL_FAILURE(Initialize(pass, gpu));
            pass.use_rendered_ground();
            pass.attach_job_system(&jobs);
            pass.set_evidence_enabled(true);
            auto chunks = SupportedChunks(1);
            UploadGround(pass, 1, {0, 0, 0});
            EXPECT_EQ(RebuildAttributed(pass, chunks, 1).worker_dispatched, 1u);
            if (edit == 0)
                UploadGround(pass, 1, {0, 0, 0}, 6);
            else if (edit == 1)
                pass.remove_ground_mesh(1);
            else
                chunks.front().origin.x += 0.5f;
            jobs.shutdown();
            jobs.startup(1);
            const auto rejected = RebuildAttributed(pass, chunks, 2);
            EXPECT_EQ(rejected.worker_completed, 1u);
            EXPECT_EQ(rejected.worker_stale_rejected, 1u);
            EXPECT_EQ(rejected.worker_dispatched, 1u);
            EXPECT_EQ(rejected.admitted_columns, 0u);
            EXPECT_EQ(rejected.dirty_columns, 0u);
            EXPECT_EQ(pass.frame_instance_count(), 0u);
            EXPECT_TRUE(pass.instances().empty());
            jobs.shutdown();
            const auto current = RebuildAttributed(pass, chunks, 3);
            EXPECT_EQ(current.worker_completed, 1u);
            EXPECT_EQ(current.worker_stale_rejected, 0u);
            EXPECT_FALSE(current.backlog);
            const auto records = Records(pass, gpu);
            const auto hash = pass.uploaded_input_hash();
            ScopedPass fresh;
            ASSERT_NO_FATAL_FAILURE(Initialize(fresh.pass(), gpu));
            fresh.pass().use_rendered_ground();
            fresh.pass().set_evidence_enabled(true);
            if (edit != 1)
                UploadGround(fresh.pass(), 1, {0, 0, 0}, edit == 0 ? 6.0f : 8.0f);
            Rebuild(fresh.pass(), chunks, 3);
            ExpectSame(records, Records(fresh.pass(), gpu));
            EXPECT_EQ(hash, fresh.pass().uploaded_input_hash());
        }
    }
}

// A parked executor makes admission tests independent of OS scheduling. All
// accepted jobs are drained before the gate/payload storage is destroyed.
struct ParkedFoliageJobs {
    struct Gate {
        std::mutex mutex;
        std::condition_variable condition;
        bool entered = false;
        bool released = false;
    };
    Luminumbra::JobSystem jobs;
    std::shared_ptr<Gate> gate = std::make_shared<Gate>();
    ParkedFoliageJobs() {
        jobs.startup(1);
        const bool accepted = jobs.try_dispatch(
            +[](void* data) {
                auto& state = *static_cast<Gate*>(data);
                std::unique_lock lock(state.mutex);
                state.entered = true;
                state.condition.notify_all();
                state.condition.wait(lock, [&] { return state.released; });
            },
            gate,
            1);
        EXPECT_TRUE(accepted);
        if (accepted) {
            std::unique_lock lock(gate->mutex);
            gate->condition.wait(lock, [&] { return gate->entered; });
        }
    }
    ~ParkedFoliageJobs() {
        drain();
    }
    void drain() {
        {
            std::unique_lock lock(gate->mutex);
            gate->released = true;
        }
        gate->condition.notify_all();
        jobs.shutdown();
    }
};

TEST_F(FoliageRebuildTest, NestedRenderedFramesRenewAdmissionAndRetryStaleColumns) {
    // The actual pipeline owns the boundary: no main-loop reset or explicit
    // begin_ground_frame calls are allowed in this nested rendering sequence.
    ParkedFoliageJobs executor;
    Luminumbra::Rendering::RenderPipeline pipeline;
    ASSERT_TRUE(pipeline.startup(64, 64, LUMINUMBRA_SOURCE_ROOT));
    pipeline.set_far_lod_enabled(false);
    auto& pass = *pipeline.foliage();
    ASSERT_TRUE(pass.gpu_scatter_active());
    pass.set_readback_enabled(false);
    pass.set_evidence_enabled(true);
    pass.set_fade_distances(900, 1000);
    pass.set_density_scale(1.6f);
    pass.set_wind({0, 0});
    ASSERT_TRUE(pass.load_scatter_set(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) /
                                      "data/common/foliage/scatter_set.json"));
    pass.attach_job_system(&executor.jobs);
    Luminumbra::Systems::TerrainGenParams params;
    params.biomes_enabled = params.structures_enabled = params.hydro_enabled = false;
    Luminumbra::Systems::SHIELD_WorldSystem world(nullptr, nullptr, params, 1337);
    entt::registry registry;
    const Luminumbra::Rendering::Camera camera(kCamera);
    auto chunks = SupportedChunks(6);
    for (int column = 0; column < 6; ++column)
        UploadGround(pass, static_cast<Luminumbra::ChunkID>(column + 1), {column, 0, 0});
    EXPECT_EQ(RebuildAttributed(pass, chunks, 1).worker_dispatched, 4u);
    EXPECT_EQ(RebuildAttributed(pass, chunks, 1).worker_dispatched, 0u);
    UploadGround(pass, 1, {0, 0, 0}, 6);
    chunks[1].origin.x += 0.5f;
    pipeline.render_frame(registry, world, camera, 1.0f / 60.0f);
    executor.drain();
    executor.jobs.startup(1);
    const auto retry = RebuildAttributed(pass, chunks, 2);
    EXPECT_EQ(retry.worker_completed, 4u);
    EXPECT_EQ(retry.worker_stale_rejected, 2u);
    EXPECT_EQ(retry.worker_dispatched, 4u);
    EXPECT_EQ(retry.worker_queue_age_frames, 1u);
    EXPECT_TRUE(retry.backlog);
    executor.jobs.shutdown();
    pipeline.render_frame(registry, world, camera, 1.0f / 60.0f);
    const auto complete = RebuildAttributed(pass, chunks, 3);
    EXPECT_EQ(complete.worker_completed, 4u);
    EXPECT_EQ(complete.worker_stale_rejected, 0u);
    EXPECT_FALSE(complete.backlog);
    const auto records = GpuRecords();
    ASSERT_FALSE(records.empty());
    const auto hash = pass.uploaded_input_hash();
    ASSERT_TRUE(hash.has_value());

    ScopedPass fresh;
    ASSERT_NO_FATAL_FAILURE(Initialize(fresh.pass()));
    fresh.pass().use_rendered_ground();
    fresh.pass().set_evidence_enabled(true);
    fresh.pass().set_fade_distances(900, 1000);
    for (int column = 0; column < 6; ++column)
        UploadGround(fresh.pass(),
                     static_cast<Luminumbra::ChunkID>(column + 1),
                     {column, 0, 0},
                     column == 0 ? 6.0f : 8.0f);
    Rebuild(fresh.pass(), chunks, 1);
    Rebuild(fresh.pass(), chunks, 2);
    ExpectSame(records, GpuRecords());
    EXPECT_EQ(hash, fresh.pass().uploaded_input_hash());
}

TEST_F(FoliageRebuildTest,
       CompletePreparationBuildsPreviewAfterSupportArrivesWithoutWorkerProgress) {
    for (const bool gpu : {false, true}) {
        SCOPED_TRACE(gpu);
        ParkedFoliageJobs executor;
        ScopedPass scoped;
        auto& pass = scoped.pass();
        ASSERT_NO_FATAL_FAILURE(Initialize(pass, gpu));
        pass.use_rendered_ground();
        pass.attach_job_system(&executor.jobs);
        pass.set_evidence_enabled(true);
        pass.set_fade_distances(900, 1000);
        const auto chunks = SupportedChunks(6); // More than one frame's deferred budget.
        const auto absent =
            RebuildAttributed(pass, chunks, 1, kCamera, FoliagePass::Preparation::Complete);
        EXPECT_EQ(absent.worker_dispatched, 0u);
        EXPECT_FALSE(absent.backlog);
        EXPECT_TRUE(Records(pass, gpu).empty());

        // Preview adoption precedes terrain uploads. The same scatter generation
        // must be rebuilt when support arrives on subsequent preview frames.
        for (int column = 0; column < 6; ++column)
            UploadGround(pass, static_cast<Luminumbra::ChunkID>(column + 1), {column, 0, 0});
        const auto ready =
            RebuildAttributed(pass, chunks, 2, kCamera, FoliagePass::Preparation::Complete);
        EXPECT_EQ(ready.worker_dispatched, 0u);
        EXPECT_EQ(ready.admitted_columns, chunks.size());
        EXPECT_EQ(ready.deferred_columns, 0u);
        EXPECT_FALSE(ready.backlog);
        EXPECT_EQ(executor.jobs.get_runtime_stats().queue_depth, 0u);
        const auto records = Records(pass, gpu);
        ASSERT_FALSE(records.empty());
        const auto hash = pass.uploaded_input_hash();
        if (gpu) {
            ASSERT_TRUE(hash.has_value());
        }

        ScopedPass fresh;
        ASSERT_NO_FATAL_FAILURE(Initialize(fresh.pass(), gpu));
        fresh.pass().use_rendered_ground();
        fresh.pass().set_evidence_enabled(true);
        fresh.pass().set_fade_distances(900, 1000);
        for (int column = 0; column < 6; ++column)
            UploadGround(
                fresh.pass(), static_cast<Luminumbra::ChunkID>(column + 1), {column, 0, 0});
        Rebuild(fresh.pass(), chunks, 1);
        Rebuild(fresh.pass(), chunks, 2); // Drain the existing synchronous four-column budget.
        ExpectSame(records, Records(fresh.pass(), gpu));
        EXPECT_EQ(hash, fresh.pass().uploaded_input_hash());
        ExpectReused(
            RebuildAttributed(pass, chunks, 3, kCamera, FoliagePass::Preparation::Complete), gpu);
    }
}

TEST_F(FoliageRebuildTest, CompleteCaptureMatchesFreshBuildWithBlockedAndStaleWorkers) {
    for (const bool gpu : {false, true}) {
        SCOPED_TRACE(gpu);
        ParkedFoliageJobs executor;
        ScopedPass scoped;
        auto& pass = scoped.pass();
        ASSERT_NO_FATAL_FAILURE(Initialize(pass, gpu));
        pass.use_rendered_ground();
        pass.attach_job_system(&executor.jobs);
        pass.set_evidence_enabled(true);
        pass.set_fade_distances(900, 1000);
        auto chunks = SupportedChunks(6);
        for (int column = 0; column < 6; ++column)
            UploadGround(pass, static_cast<Luminumbra::ChunkID>(column + 1), {column, 0, 0});
        pass.begin_ground_frame();
        EXPECT_EQ(RebuildAttributed(pass, chunks, 1).worker_dispatched, 4u);
        UploadGround(pass, 1, {0, 0, 0}, 6);
        chunks[1].origin.x += 0.5f;
        // Admission is exhausted and the worker is still parked. A capture must
        // nevertheless be complete, including the edited support and footprint.
        const auto captured =
            RebuildAttributed(pass, chunks, 1, kCamera, FoliagePass::Preparation::Complete);
        EXPECT_EQ(captured.worker_dispatched, 0u);
        EXPECT_EQ(captured.admitted_columns, chunks.size());
        EXPECT_FALSE(captured.backlog);
        const auto records = Records(pass, gpu);
        ASSERT_FALSE(records.empty());
        const auto hash = pass.uploaded_input_hash();
        if (gpu) {
            ASSERT_TRUE(hash.has_value());
        }
        EXPECT_EQ(executor.jobs.get_runtime_stats().queue_depth, 4u);

        executor.drain();
        pass.begin_ground_frame();
        const auto completed = RebuildAttributed(pass, chunks, 2);
        EXPECT_EQ(completed.worker_completed, 4u);
        EXPECT_EQ(completed.worker_stale_rejected, 2u);
        ExpectSame(records, Records(pass, gpu));
        EXPECT_EQ(hash, pass.uploaded_input_hash());

        ScopedPass fresh;
        ASSERT_NO_FATAL_FAILURE(Initialize(fresh.pass(), gpu));
        fresh.pass().use_rendered_ground();
        fresh.pass().set_evidence_enabled(true);
        fresh.pass().set_fade_distances(900, 1000);
        for (int column = 0; column < 6; ++column)
            UploadGround(fresh.pass(),
                         static_cast<Luminumbra::ChunkID>(column + 1),
                         {column, 0, 0},
                         column == 0 ? 6.0f : 8.0f);
        Rebuild(fresh.pass(), chunks, 1);
        Rebuild(fresh.pass(), chunks, 2);
        ExpectSame(records, Records(fresh.pass(), gpu));
        EXPECT_EQ(hash, fresh.pass().uploaded_input_hash());
    }
}

TEST_F(FoliageRebuildTest,
       WorkerInputHashAndInstanceBytesMatchFreshGpuBuildInEveryCompletionOrder) {
    std::array<int, 3> order{0, 1, 2};
    do {
        std::array<ParkedFoliageJobs, 3> executors;
        Luminumbra::JobSystem consumer_jobs;
        consumer_jobs.startup(1);
        ScopedPass scoped;
        auto& pass = scoped.pass();
        ASSERT_NO_FATAL_FAILURE(Initialize(pass));
        pass.use_rendered_ground();
        pass.set_evidence_enabled(true);
        const auto chunks = SupportedChunks(3);
        for (int column = 0; column < 3; ++column)
            UploadGround(pass,
                         static_cast<Luminumbra::ChunkID>(column + 1),
                         {column, 0, 0},
                         static_cast<float>(column + 6));
        std::uint64_t frame = 0;
        for (std::size_t index = 0; index < executors.size(); ++index) {
            pass.attach_job_system(&executors[index].jobs);
            const std::vector<FoliagePass::ChunkScatter> prefix(
                chunks.begin(), chunks.begin() + static_cast<std::ptrdiff_t>(index + 1));
            EXPECT_EQ(RebuildAttributed(pass, prefix, ++frame).worker_dispatched, 1u);
        }
        // Keep a live executor attached while releasing the three independent
        // submissions in each permutation. No synchronous fallback can fill a
        // pending surface and hide completion-order bugs.
        pass.attach_job_system(&consumer_jobs);
        for (const int index : order) {
            executors[static_cast<std::size_t>(index)].drain();
            const auto completed = RebuildAttributed(pass, chunks, ++frame);
            EXPECT_EQ(completed.worker_completed, 1u);
            EXPECT_EQ(completed.worker_stale_rejected, 0u);
            EXPECT_EQ(completed.worker_dispatched, 0u);
            EXPECT_EQ(completed.surface_misses, 0u);
            EXPECT_EQ(completed.dirty_columns, 1u);
        }
        const auto records = GpuRecords();
        ASSERT_FALSE(records.empty());
        const auto hash = pass.uploaded_input_hash();
        ASSERT_TRUE(hash);
        EXPECT_EQ(hash, LegacyUploadedHash(pass, chunks.size()));
        ScopedPass fresh;
        ASSERT_NO_FATAL_FAILURE(Initialize(fresh.pass()));
        fresh.pass().use_rendered_ground();
        fresh.pass().set_evidence_enabled(true);
        for (int column = 0; column < 3; ++column)
            UploadGround(fresh.pass(),
                         static_cast<Luminumbra::ChunkID>(column + 1),
                         {column, 0, 0},
                         static_cast<float>(column + 6));
        Rebuild(fresh.pass(), chunks, frame);
        EXPECT_EQ(hash, fresh.pass().uploaded_input_hash());
        ExpectSame(records, GpuRecords());
    } while (std::next_permutation(order.begin(), order.end()));
}

TEST_F(FoliageRebuildTest, WorkerAdmissionBoundsEveryFrameAndLeavesAFloodedExecutorAlone) {
    for (const bool gpu : {false, true}) {
        ParkedFoliageJobs executor;
        ScopedPass scoped;
        auto& pass = scoped.pass();
        ASSERT_NO_FATAL_FAILURE(Initialize(pass, gpu));
        pass.use_rendered_ground();
        pass.attach_job_system(&executor.jobs);
        pass.set_fade_distances(900, 1000);
        const auto chunks = SupportedChunks(12);
        for (int column = 0; column < 12; ++column)
            UploadGround(pass, static_cast<Luminumbra::ChunkID>(column + 1), {column, 0, 0});
        pass.begin_ground_frame();
        const auto first = RebuildAttributed(pass, chunks, 1);
        EXPECT_EQ(first.worker_dispatched, 4u);
        EXPECT_EQ(executor.jobs.get_runtime_stats().queue_depth, 4u);
        EXPECT_EQ(RebuildAttributed(pass, chunks, 1).worker_dispatched, 0u);
        EXPECT_EQ(executor.jobs.get_runtime_stats().queue_depth, 4u);
        pass.begin_ground_frame();
        const auto second = RebuildAttributed(pass, chunks, 2);
        EXPECT_EQ(second.worker_dispatched, 4u);
        EXPECT_EQ(executor.jobs.get_runtime_stats().queue_depth, 8u);
        pass.begin_ground_frame();
        const auto third = RebuildAttributed(pass, chunks, 3);
        EXPECT_EQ(third.worker_dispatched, 0u);
        EXPECT_EQ(third.worker_queue_age_frames, 2u);
        EXPECT_EQ(executor.jobs.get_runtime_stats().queue_depth, 8u);
        // Destroying the pass with queued jobs is safe: each job owns only
        // immutable snapshots, and the executor drains after the pass is gone.
    }
    ParkedFoliageJobs executor;
    auto calls = std::make_shared<std::atomic<int>>(0);
    for (std::size_t index = 0; index < 64; ++index)
        ASSERT_TRUE(executor.jobs.try_dispatch(
            +[](void* data) { static_cast<std::atomic<int>*>(data)->fetch_add(1); }, calls, 64));
    ScopedPass scoped;
    ASSERT_NO_FATAL_FAILURE(Initialize(scoped.pass()));
    scoped.pass().use_rendered_ground();
    scoped.pass().attach_job_system(&executor.jobs);
    const auto deferred = RebuildAttributed(scoped.pass(), SupportedChunks(1), 1);
    EXPECT_EQ(deferred.worker_dispatched, 0u);
    EXPECT_TRUE(deferred.backlog);
    EXPECT_EQ(executor.jobs.get_runtime_stats().queue_depth, 64u);
}

TEST_F(FoliageRebuildTest, DirtyBatchesStopAtCleanSlotsAndMatchFreshBuild) {
    ScopedPass reused;
    ASSERT_NO_FATAL_FAILURE(Initialize(reused.pass()));
    reused.pass().use_rendered_ground();
    auto chunks = SupportedChunks(9);
    for (std::size_t index = 0; index < chunks.size(); ++index) {
        const auto x = static_cast<int>(index % 3);
        const auto z = static_cast<int>(index / 3);
        chunks[index].chunk_xz = {x, z};
        chunks[index].origin = {
            static_cast<float>(x) * kColumnExtent, 0, static_cast<float>(z) * kColumnExtent};
        UploadGround(reused.pass(), static_cast<Luminumbra::ChunkID>(index + 1), {x, 0, z});
    }
    for (std::uint64_t frame = 1; frame <= 3; ++frame)
        Rebuild(reused.pass(), chunks, frame);
    ASSERT_FALSE(GpuRecords().empty());
    // Read the physical ownership map rather than assuming distance-sort order.
    std::array<std::uint32_t, 9> slots{};
    std::array<float, 9 * 8> params{};
    glGetNamedBufferSubData(
        Binding(7), std::size_t{512} * 8 * sizeof(float), sizeof(slots), slots.data());
    glGetNamedBufferSubData(Binding(0), 0, sizeof(params), params.data());
    std::array<bool, 9> edited{};
    for (std::size_t index = 0; index < slots.size(); ++index) {
        if (slots[index] <= 2 || slots[index] == 4) {
            const auto x = static_cast<int>(params[index * 8 + 4]);
            const auto z = static_cast<int>(params[index * 8 + 5]);
            ASSERT_GE(x, 0);
            ASSERT_LT(x, 3);
            ASSERT_GE(z, 0);
            ASSERT_LT(z, 3);
            const auto source = static_cast<std::size_t>(x) + static_cast<std::size_t>(z) * 3;
            edited[source] = true;
            UploadGround(reused.pass(), static_cast<Luminumbra::ChunkID>(source + 1), {x, 0, z}, 6);
        }
    }
    ASSERT_EQ(std::count(edited.begin(), edited.end(), true), 4);
    // A clean gap must neither join the transfer nor be copied into batch scratch.
    {
        RebuildGlCalls calls;
        const auto work = RebuildAttributed(reused.pass(), chunks, 4);
        EXPECT_EQ(work.surface_misses, 4u);
        EXPECT_EQ(work.dirty_columns, 4u);
        EXPECT_FALSE(work.backlog);
        EXPECT_EQ(work.uploads, 3u); // Three adjacent slots, one isolated slot, command.
        EXPECT_EQ(work.uploads, calls.uploads);
        EXPECT_EQ(work.uploaded_bytes, sizeof(glm::vec4) * 4u * 8192u + 5u * sizeof(GLuint));
        EXPECT_EQ(work.uploaded_bytes, calls.uploaded_bytes);
        EXPECT_EQ(work.copied_bytes,
                  chunks.size() * (sizeof(FoliagePass::ChunkScatter) + 8u * sizeof(float) +
                                   sizeof(std::uint32_t)) +
                      sizeof(glm::vec4) * 3u * 8192u);
    }
    const auto records = GpuRecords();
    ScopedPass fresh;
    ASSERT_NO_FATAL_FAILURE(Initialize(fresh.pass()));
    fresh.pass().use_rendered_ground();
    for (std::size_t index = 0; index < chunks.size(); ++index)
        UploadGround(fresh.pass(),
                     static_cast<Luminumbra::ChunkID>(index + 1),
                     {static_cast<int>(index % 3), 0, static_cast<int>(index / 3)},
                     edited[index] ? 6.0f : 8.0f);
    for (std::uint64_t frame = 1; frame <= 3; ++frame)
        Rebuild(fresh.pass(), chunks, frame);
    ExpectSame(records, GpuRecords());
}

TEST_F(FoliageRebuildTest, DeterministicWorkBudgetMovementEditDrainAndIdle) {
    using namespace Luminumbra::TestSupport;
    for (const bool gpu : {false, true}) {
        SCOPED_TRACE(gpu);
        ScopedPass scoped;
        auto& pass = scoped.pass();
        ASSERT_NO_FATAL_FAILURE(Initialize(pass, gpu));
        pass.use_rendered_ground();
        // Nine supported columns exceed the production four-column admission
        // bound. Fixture storage is bounded to 9 * 8192 candidate records.
        auto chunks = SupportedChunks(9);
        for (std::size_t index = 0; index < chunks.size(); ++index) {
            const auto x = static_cast<int>(index % 3);
            const auto z = static_cast<int>(index / 3);
            chunks[index].chunk_xz = {x, z};
            chunks[index].origin = {
                static_cast<float>(x) * kColumnExtent, 0, static_cast<float>(z) * kColumnExtent};
            UploadGround(pass, static_cast<Luminumbra::ChunkID>(index + 1), {x, 0, z});
        }
        const auto limits = WorkLimits("foliage");
        WorkCounts peak;
        std::uint64_t frame_id = 0;
        std::uint64_t previous_backlog = 0;
        const auto measure = [&](const glm::vec3& camera, std::uint64_t step) {
            RebuildGlCalls calls;
            const auto work = RebuildAttributed(
                pass, chunks, ++frame_id, camera, FoliagePass::Preparation::Deferred);
            if (gpu) {
                EXPECT_EQ(work.uploads, calls.uploads);
                EXPECT_EQ(work.uploaded_bytes, calls.uploaded_bytes);
            }
            const auto growth = work.deferred_columns > previous_backlog
                                    ? work.deferred_columns - previous_backlog
                                    : 0;
            previous_backlog = work.deferred_columns;
            const WorkCounts observed{{"surface_misses", work.surface_misses},
                                      {"surface_samples", work.surface_samples},
                                      {"uploaded_bytes", work.uploaded_bytes},
                                      {"uploads", work.uploads},
                                      {"copied_bytes", work.copied_bytes},
                                      {"hashed_bytes", work.hashed_bytes},
                                      {"deferred_columns", work.deferred_columns},
                                      {"backlog_growth", growth},
                                      {"drain_steps", step}};
            EXPECT_TRUE(CheckWork(observed, "foliage"));
            PeakWork(peak, observed);
            EXPECT_EQ(work.backlog, work.deferred_columns != 0);
            return work;
        };
        Attribution::FoliageRebuild work{};
        for (std::uint64_t step = 1; step <= limits.at("drain_steps"); ++step) {
            work = measure(kCamera, step);
            if (step == 1) {
                EXPECT_EQ(work.surface_misses, 4u);
                EXPECT_GT(work.surface_samples, 0u);
                EXPECT_EQ(work.deferred_columns, 5u);
                EXPECT_EQ(work.uploads, gpu ? 4u : 1u);
            }
            if (!work.backlog)
                break;
        }
        ASSERT_FALSE(work.backlog) << "foliage failed to converge in the pinned step bound";
        ASSERT_EQ(work.deferred_columns, 0u);
        EXPECT_EQ(pass.gpu_scatter_active(), gpu);
        EXPECT_FALSE(Records(pass, gpu).empty());

        // Cross a signature cell while reusing the same column support.
        const glm::vec3 moved_camera{kCamera.x + 16, kCamera.y, kCamera.z};
        const auto moved = measure(moved_camera, 1);
        EXPECT_EQ(moved.surface_misses, 0u);
        EXPECT_GT(moved.uploaded_bytes, 0u);
        EXPECT_EQ(moved.uploads, 1u);
        EXPECT_FALSE(moved.backlog);
        // A real support revision must invalidate exactly one column.
        UploadGround(pass, 1, {0, 0, 0}, 6);
        const auto edited = measure(moved_camera, 1);
        EXPECT_EQ(edited.surface_misses, 1u);
        EXPECT_GT(edited.surface_samples, 0u);
        EXPECT_GT(edited.uploaded_bytes, 0u);
        EXPECT_EQ(edited.uploads, gpu ? 2u : 1u);
        EXPECT_FALSE(edited.backlog);

        // A standing camera after settlement must do precisely zero work for
        // every idle counter, including a single upload/hash byte.
        for (int idle_step = 0; idle_step < 8; ++idle_step) {
            const auto idle = RebuildAttributed(
                pass, chunks, ++frame_id, moved_camera, FoliagePass::Preparation::Deferred);
            EXPECT_TRUE(CheckWork({{"uploaded_bytes", idle.uploaded_bytes},
                                   {"hashed_bytes", idle.hashed_bytes},
                                   {"uploads", idle.uploads},
                                   {"surface_misses", idle.surface_misses},
                                   {"surface_samples", idle.surface_samples},
                                   {"deferred_columns", idle.deferred_columns}},
                                  "idle"));
            ExpectReused(idle, gpu);
        }
        EXPECT_TRUE(CheckWork(peak, "foliage"));
    }
}

// Fixed 64x64 color storage for exercising the public draw path.
class ScopedDrawTarget {
public:
    GLuint framebuffer() const {
        return m_framebuffer;
    }
    ScopedDrawTarget() {
        glGenRenderbuffers(1, &m_color);
        glBindRenderbuffer(GL_RENDERBUFFER, m_color);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, 64, 64);
        glGenFramebuffers(1, &m_framebuffer);
        glBindFramebuffer(GL_FRAMEBUFFER, m_framebuffer);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, m_color);
    }
    ~ScopedDrawTarget() {
        glDeleteFramebuffers(1, &m_framebuffer);
        glDeleteRenderbuffers(1, &m_color);
    }

private:
    GLuint m_framebuffer = 0;
    GLuint m_color = 0;
};

class FoliagePaletteReloadTest : public FoliageRebuildTest {
protected:
    static void ExpectUniformsMatchNamedSetters(const FoliagePass& pass,
                                                const Luminumbra::Rendering::RenderContext& context,
                                                const Luminumbra::Rendering::Camera& camera) {
        const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT);
        Luminumbra::Rendering::Shader reference(
            (root / "res/shaders/foliage.vert").string().c_str(),
            (root / "res/shaders/foliage.frag").string().c_str());
        ASSERT_TRUE(reference.IsValid());
        reference.use();
        reference.setMat4("u_view", camera.GetViewMatrix());
        reference.setMat4(
            "u_projection",
            Luminumbra::Rendering::ReversedZPerspective(
                glm::radians(camera.Zoom), 1.0f, camera.GetNearPlane(), camera.GetFarPlane()));
        reference.setVec3("u_cameraPos", camera.Position);
        reference.setVec3("u_prevCameraPos", context.prev_eye.value_or(camera.Position));
        reference.setFloat("u_time", context.time_seconds);
        reference.setFloat("u_seasonPhase", context.season_phase);
        reference.setFloat("u_swayAmplitude", 0.25f);
        reference.setFloat("u_swaySpeed", 1.6f);
        reference.setFloat("u_fadeStart", pass.fade_start_m());
        reference.setFloat("u_fadeEnd", pass.fade_end_m());
        reference.setVec3("u_sunDirection", context.sun.direction);
        reference.setVec3("u_sunColor", context.sun.color);
        reference.setFloat("u_sunIntensity", context.sun.intensity);
        reference.setVec3("u_ambientColor", context.sky_ambient_color);
        reference.setVec3("u_moonDir", context.moon_light_dir);
        reference.setVec3("u_moonRadiance", context.moon_radiance);
        reference.setFloat("u_moonIllum", context.moon_illumination);
        const auto pass_program = RenderProbe::Program(pass.shader()->handle());
        const auto reference_program = RenderProbe::Program(reference.handle());
        EXPECT_EQ(glGetUniformLocation(pass_program, "u_exposure"), -1);
        for (const char* name : {"u_moonRadiance", "u_moonIllum"}) {
            ASSERT_GE(glGetUniformLocation(pass_program, name), 0) << name;
        }
        const auto& cloud = context.cloud_state;
        reference.setInt("u_cloudShadowEnabled", cloud.enabled && cloud.shadow_enabled ? 1 : 0);
        reference.setVec3("u_cloudFieldMap", context.cloud_field.map);
        reference.setFloat("u_cloudCoverageAmount", cloud.coverage_amount);
        reference.setFloat("u_cloudPlaneHeight", cloud.plane_height);
        reference.setFloat("u_cloudShadowStrength", cloud.shadow_strength);
        reference.setVec3("u_cloudSunDir", cloud.sun_travel_dir);
        // At most sixteen float components per uniform. Unused
        // uniforms (including a stripped sun intensity) must agree as absent.
        for (const char* name : {"u_view",
                                 "u_projection",
                                 "u_cameraPos",
                                 "u_prevCameraPos",
                                 "u_time",
                                 "u_seasonPhase",
                                 "u_swayAmplitude",
                                 "u_swaySpeed",
                                 "u_fadeStart",
                                 "u_fadeEnd",
                                 "u_sunDirection",
                                 "u_sunColor",
                                 "u_sunIntensity",
                                 "u_ambientColor",
                                 "u_moonDir",
                                 "u_moonRadiance",
                                 "u_moonIllum",
                                 "u_exposure",
                                 "u_cloudShadowEnabled",
                                 "u_cloudFieldMap",
                                 "u_cloudCoverageAmount",
                                 "u_cloudPlaneHeight",
                                 "u_cloudShadowStrength",
                                 "u_cloudSunDir"}) {
            SCOPED_TRACE(name);
            const auto actual = glGetUniformLocation(pass_program, name);
            const auto expected = glGetUniformLocation(reference_program, name);
            ASSERT_EQ(actual >= 0, expected >= 0);
            if (actual >= 0 && expected >= 0) {
                std::array<float, 16> actual_values{}, expected_values{};
                glGetUniformfv(pass_program, actual, actual_values.data());
                glGetUniformfv(reference_program, expected, expected_values.data());
                EXPECT_EQ(actual_values, expected_values);
            }
        }
    }

    static void ExpectNoDraws(FoliagePass& pass,
                              const Luminumbra::Rendering::RenderContext& context,
                              const Luminumbra::Rendering::Camera& camera) {
        EXPECT_TRUE(pass.instances().empty());
        EXPECT_EQ(pass.frame_instance_count(), 0u);
        EXPECT_FALSE(pass.instances_from_gpu_readback());
        EXPECT_FALSE(pass.uploaded_input_hash().has_value());
        EXPECT_FALSE(pass.build_pending());
        pass.execute(context, camera);
        EXPECT_EQ(pass.last_draw_calls(), 0u);
    }

    // Loads with no current context: the failure path must not touch GL objects.
    static bool LoadWithoutContext(FoliagePass& pass, const std::filesystem::path& path) {
        auto* const current = glfwGetCurrentContext();
        glfwMakeContextCurrent(nullptr);
        const bool loaded = pass.load_scatter_set(path);
        glfwMakeContextCurrent(current);
        return loaded;
    }

    void ExpectFailedReloadRetiresDraws(bool gpu, const char* contents) {
        const Luminumbra::TestSupport::ScopedTempFile file("foliage-palette-", ".json");
        if (contents) {
            std::ofstream out(file.Path());
            out << contents;
            out.close();
            ASSERT_TRUE(out.good());
        }
        ScopedPass scoped;
        auto& pass = scoped.pass();
        ASSERT_NO_FATAL_FAILURE(Initialize(pass, gpu));
        pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
        ASSERT_TRUE(pass.shader()->IsValid());
        pass.set_evidence_enabled(true);
        pass.set_readback_enabled(true);
        const ScopedDrawTarget target;
        ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER),
                  static_cast<GLenum>(GL_FRAMEBUFFER_COMPLETE));
        Luminumbra::Rendering::RenderContext context;
        Luminumbra::Rendering::RenderResourceRegistry fixture_resources;
        context.registry = &fixture_resources;
        context.screen_width = context.screen_height = 64;
        context.fullscreen.scene.target = RenderProbe::Target(context, target.framebuffer());
        const Luminumbra::Rendering::Camera camera(kCamera);
        const auto chunks = Chunks(1);
        RebuildAttributed(pass, chunks, 1);
        const auto original = Records(pass, gpu);
        ASSERT_FALSE(original.empty());
        const auto generation = pass.build_generation();
        const auto input_hash = pass.uploaded_input_hash();
        glFinish();
        ExpectReused(RebuildAttributed(pass, chunks, 2), gpu);
        EXPECT_EQ(pass.build_generation(), generation);
        EXPECT_EQ(pass.uploaded_input_hash(), input_hash);
        ASSERT_FALSE(pass.instances().empty());
        pass.execute(context, camera);
        ASSERT_EQ(pass.last_draw_calls(), 1u);

        if (gpu) {
            ASSERT_TRUE(input_hash.has_value());
            ASSERT_TRUE(pass.instances_from_gpu_readback());
            // Keep a held snapshot and another pending copy of the old build.
            pass.set_readback_enabled(false);
            pass.set_readback_enabled(true);
            ExpectReused(RebuildAttributed(pass, chunks, 3), gpu);
        }
        ASSERT_FALSE(LoadWithoutContext(pass, file.Path()));
        const auto failed_generation = pass.build_generation();
        EXPECT_GT(failed_generation, generation);
        EXPECT_EQ(pass.archetype_count(), 0u);
        ExpectNoDraws(pass, context, camera);
        glFinish();
        const auto inactive = RebuildAttributed(pass, chunks, 4);
        EXPECT_EQ(inactive.path, Attribution::FoliagePath::Inactive);
        EXPECT_EQ(pass.build_generation(), failed_generation + 1);
        ExpectNoDraws(pass, context, camera);
        Rebuild(pass, chunks, 5);
        ExpectNoDraws(pass, context, camera);

        ASSERT_TRUE(pass.load_scatter_set(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) /
                                          "data/common/foliage/scatter_set.json"));
        const auto restored = RebuildAttributed(pass, chunks, 6);
        EXPECT_EQ(restored.path,
                  gpu ? Attribution::FoliagePath::Gpu : Attribution::FoliagePath::Cpu);
        ExpectSame(original, Records(pass, gpu));
        EXPECT_EQ(pass.uploaded_input_hash(), input_hash);
        pass.execute(context, camera);
        EXPECT_EQ(pass.last_draw_calls(), 1u);
        const auto restored_generation = pass.build_generation();
        glFinish();
        ExpectReused(RebuildAttributed(pass, chunks, 7), gpu);
        EXPECT_EQ(pass.build_generation(), restored_generation);
        ExpectSame(original, pass.instances());
        EXPECT_EQ(pass.instance_generation(), restored_generation);
    }
};

TEST_F(FoliagePaletteReloadTest, DrawUniformCacheSurvivesReloadResetAndInvalidShader) {
    for (const bool gpu : {false, true}) {
        SCOPED_TRACE(gpu);
        ScopedPass scoped;
        auto& pass = scoped.pass();
        ASSERT_NO_FATAL_FAILURE(Initialize(pass, gpu));
        Rebuild(pass, Chunks(1), 1);
        const ScopedDrawTarget target;
        ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER),
                  static_cast<GLenum>(GL_FRAMEBUFFER_COMPLETE));
        Luminumbra::Rendering::RenderContext context;
        Luminumbra::Rendering::RenderResourceRegistry fixture_resources;
        context.registry = &fixture_resources;
        context.screen_width = context.screen_height = 64;
        context.fullscreen.scene.target = RenderProbe::Target(context, target.framebuffer());
        context.sun.direction = {0.1f, -0.8f, 0.2f};
        context.sun.color = {0.3f, 0.4f, 0.5f};
        context.sun.intensity = 0.7f;
        context.sky_ambient_color = {0.05f, 0.1f, 0.15f};
        context.moon_light_dir = {0.4f, 0.7f, 0.2f};
        context.moon_radiance = {0.2f, 0.3f, 0.4f};
        context.moon_illumination = 0.5f;
        context.exposure = 0.65f;
        context.cloud_state.enabled = context.cloud_state.shadow_enabled = true;
        context.cloud_state.scroll_offset = {1, 2};
        context.cloud_state.coverage_amount = 0.6f;
        context.cloud_state.biome_variation = 0.2f;
        context.cloud_state.plane_height = 600;
        context.cloud_state.shadow_strength = 0.4f;
        context.cloud_state.sun_travel_dir = {0.2f, -0.9f, 0.3f};
        const Luminumbra::Rendering::Camera camera(kCamera);
        {
            const RebuildGlCalls calls;
            pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
            ASSERT_TRUE(pass.shader()->IsValid());
            // Includes the season clock, card palette, local precipitation field, motion-vector and
            // cover surface uniforms (page rows, three page textures and the settled snow).
            EXPECT_EQ(calls.uniform_queries(), 46u);
        }
        for (int draw = 0; draw < 4; ++draw) {
            SCOPED_TRACE(draw);
            context.time_seconds = static_cast<float>(draw) + 2.5f;
            context.season_phase = static_cast<float>(draw) * .25f;
            context.cloud_state.shadow_enabled = draw % 2 == 0;
            if (draw == 1) {
                ASSERT_TRUE(pass.shader()->Reload());
            } else if (draw == 2) {
                pass.reset_shader();
                pass.execute(context, camera);
                EXPECT_EQ(pass.last_draw_calls(), 0u);
                pass.init_shader(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) /
                                 "missing-foliage-root");
                ASSERT_FALSE(pass.shader()->IsValid());
                pass.execute(context, camera);
                EXPECT_EQ(pass.last_draw_calls(), 0u);
                pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
                ASSERT_TRUE(pass.shader()->IsValid());
            }
            {
                const RebuildGlCalls calls;
                pass.execute(context, camera);
                EXPECT_EQ(pass.last_draw_calls(), 1u);
                EXPECT_EQ(calls.uniform_queries(), draw == 1 ? 46u : 0u);
            }
            ExpectUniformsMatchNamedSetters(pass, context, camera);
            const auto program = RenderProbe::Program(pass.shader()->handle());
            const auto location = glGetUniformLocation(program, "u_seasonRamps[0]");
            ASSERT_GE(location, 0);
            std::array<GLuint, 3> uploaded{};
            glGetUniformuiv(program, location, uploaded.data());
            const auto& fern = pass.archetype(2);
            ASSERT_TRUE(fern.seasonRamp);
            if (!fern.seasonRamp)
                return;
            EXPECT_EQ(uploaded, fern.seasonRamp->Pack());
        }
    }
}

TEST_F(FoliagePaletteReloadTest, FailedPaletteReloadRetiresDrawsAndReadbacksUntilValidReload) {
    const std::array<const char*, 7> invalid_palettes{nullptr,
                                                      "{",
                                                      "{}",
                                                      R"({"archetypes": {}})",
                                                      R"({"archetypes": []})",
                                                      R"({"archetypes": [null]})",
                                                      R"({"archetypes": [{}, null]})"};
    for (const bool gpu : {false, true}) {
        SCOPED_TRACE(gpu);
        for (const char* contents : invalid_palettes) {
            SCOPED_TRACE(contents ? contents : "missing file");
            ASSERT_NO_FATAL_FAILURE(ExpectFailedReloadRetiresDraws(gpu, contents));
        }
    }
}

TEST_F(FoliageRebuildTest, GpuDrawsSurviveChurnBeforeFirstSnapshotAndAfterEmptySnapshot) {
    ScopedPass scoped;
    auto& pass = scoped.pass();
    ASSERT_NO_FATAL_FAILURE(Initialize(pass));
    pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
    ASSERT_TRUE(pass.shader()->IsValid());
    pass.set_readback_enabled(true);
    const ScopedDrawTarget target;
    ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER),
              static_cast<GLenum>(GL_FRAMEBUFFER_COMPLETE));
    Luminumbra::Rendering::RenderContext context;
    Luminumbra::Rendering::RenderResourceRegistry fixture_resources;
    context.registry = &fixture_resources;
    context.screen_width = context.screen_height = 64;
    context.fullscreen.scene.target = RenderProbe::Target(context, target.framebuffer());
    const Luminumbra::Rendering::Camera camera(kCamera);
    auto chunks = Chunks(1);
    // Retire each result, then invalidate it before adoption. CPU counts remain
    // unknown while the current indirect GPU command must still be submitted.
    for (std::uint64_t frame = 1; frame <= 4; ++frame) {
        pass.set_wind({static_cast<float>(frame), 0});
        Rebuild(pass, chunks, frame);
        ASSERT_FALSE(GpuRecords().empty());
        EXPECT_TRUE(pass.instances().empty());
        EXPECT_FALSE(pass.frame_instance_count_known());
        pass.execute(context, camera);
        EXPECT_EQ(pass.last_draw_calls(), 1u);
        glFinish();
    }
    // A valid zero snapshot must not prevent a later nonempty GPU draw either.
    // A zero scale normalizes to 1.0f. Chunks(1) sets every chunk's density to
    // 0.5f; with kMaxCandidatesPerChunk == 8192 this positive scale gives exactly
    // 0.5 * 8192 / 16384 == 0.25. Both CPU std::lround and GPU round therefore
    // yield zero candidates for every chunk, without a rounding tie.
    pass.set_density_scale(1.0f / 16384.0f);
    Rebuild(pass, chunks, 5);
    glFinish();
    Rebuild(pass, chunks, 6);
    ASSERT_TRUE(pass.frame_instance_count_known());
    EXPECT_EQ(pass.frame_instance_count(), 0u);
    pass.execute(context, camera);
    EXPECT_EQ(pass.last_draw_calls(), 1u); // The indirect command owns the zero count.
    pass.set_density_scale(1.6f);
    Rebuild(pass, chunks, 7);
    ASSERT_FALSE(GpuRecords().empty());
    EXPECT_TRUE(pass.instances().empty());
    pass.execute(context, camera);
    EXPECT_EQ(pass.last_draw_calls(), 1u);
    glFinish();
    Rebuild(pass, chunks, 8);
    EXPECT_FALSE(pass.instances().empty());
    EXPECT_EQ(pass.frame_instance_count_generation(), pass.build_generation());
    // Empty input clears the draw guard even with a previously held snapshot.
    chunks.clear();
    Rebuild(pass, chunks, 9);
    pass.execute(context, camera);
    EXPECT_EQ(pass.last_draw_calls(), 0u);
}

TEST_F(FoliageRebuildTest, OutdatedRevisionReadbackIsDiscardedBeforeAdoption) {
    ScopedPass scoped;
    auto& pass = scoped.pass();
    ASSERT_NO_FATAL_FAILURE(Initialize(pass));
    pass.use_rendered_ground();
    pass.set_readback_enabled(true);
    const auto chunks = SupportedChunks(1);
    UploadGround(pass, 1, {0, 0, 0});
    Rebuild(pass, chunks, 1);
    const auto outdated_generation = pass.build_generation();
    // Finish commands without consuming the public asynchronous result. This
    // makes readiness deterministic; no timing value participates in the test.
    glFinish();
    ASSERT_FALSE(GpuRecords().empty());
    ASSERT_TRUE(pass.instances().empty());
    UploadGround(pass, 1, {0, 0, 0}, 6);
    const auto changed = RebuildAttributed(pass, chunks, 2);
    EXPECT_EQ(changed.stale_results, 1u);
    EXPECT_EQ(pass.build_generation(), outdated_generation + 1);
    EXPECT_TRUE(pass.instances().empty());
    EXPECT_NE(pass.frame_instance_count_generation(), outdated_generation);
    glFinish();
    Rebuild(pass, chunks, 3);
    ASSERT_FALSE(pass.instances().empty());
    EXPECT_EQ(pass.frame_instance_count_generation(), pass.build_generation());
    for (const auto& record : pass.instances())
        EXPECT_LT(record.pos[1], 8.0f);
}
} // namespace FoliageTest
