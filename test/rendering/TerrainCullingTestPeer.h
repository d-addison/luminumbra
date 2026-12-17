#pragma once

#include "luminumbra_client/rendering/Camera.h"
#include "luminumbra_client/rendering/RenderPipeline.h"
#include "luminumbra_client/rendering/passes/ShadowPass.h"

#include <algorithm>
#include <glad/glad.h>
#include <nlohmann/json.hpp>
#include <set>

namespace Luminumbra::Rendering {

struct TerrainCullingTestPeer {
    // The persistent client mapping is write-only. Observe the actual store
    // without changing the caller's array or copy-buffer bindings.
    static VoxelVertex ReadPoolVertex(const ChunkGeometryPool::Block& block, u32 offset) {
        VoxelVertex vertex{};
        glGetNamedBufferSubData(block.vbo,
                                static_cast<GLintptr>(offset * sizeof(VoxelVertex)),
                                sizeof(vertex),
                                &vertex);
        return vertex;
    }

    static void SeedRetainedLegacyInventory(RenderPipeline& pipeline,
                                            std::size_t bytes,
                                            std::size_t vertex_arrays) {
        pipeline.m_legacy_far_resident_bytes = bytes;
        pipeline.m_legacy_far_vertex_arrays = vertex_arrays;
    }
    // Shadow qualification mutates only the fixture transport it needs; callers
    // retain const renderer access for residency and selection observations.
    static FarWorldRefusal
    BindShadowFarWorldFixture(RenderPipeline& pipeline,
                              JobSystem& jobs,
                              std::unique_ptr<FarVolumeGpuDriver> driver,
                              std::shared_ptr<const FarWorldPristineFixture> fixture) {
        pipeline.m_far_world->InstallBackend(std::move(driver));
        return pipeline.m_far_world->BindFixture(
            jobs, std::move(fixture), 1, 1, FarWorldDevelopmentLimits());
    }
    static bool AdvanceShadowFarWorldFrame(RenderPipeline& pipeline,
                                           std::uint64_t frame,
                                           const std::array<double, 3>& camera,
                                           std::span<const FarVolumeWantedRequest> requests) {
        return pipeline.m_far_world->AdvanceFrame(frame, camera, requests);
    }
    static bool PublishEmptyShadowFarWorldOwnership(RenderPipeline& pipeline, std::uint64_t frame) {
        pipeline.m_far_world->BeginLiveOwnership(frame);
        return pipeline.m_far_world->FinishLiveOwnership();
    }
    static FarWorldSubmitStats SubmitShadowFarWorld(RenderPipeline& pipeline,
                                                    const std::array<double, 3>& camera,
                                                    const FarWorldPrepareDraw& prepare) {
        return pipeline.m_far_world->Submit(camera, prepare);
    }
    // Shadow exclusion qualification: initialize only the real shadow resources
    // and enter the production stage, including its production terrain submitter.
    // Test-only access through the existing peer; no shipping behavior changes.
    static ShadowPass&
    InitShadow(RenderPipeline& pipeline, const std::filesystem::path& root, u32 resolution) {
        pipeline.m_screen_width = pipeline.m_internal_width = resolution;
        pipeline.m_screen_height = pipeline.m_internal_height = resolution;
        auto& pass = *pipeline.m_shadow_pass;
        pass.shadow_map().resolution = resolution;
        pass.init_shader(root);
        pass.init_shadow_map(pipeline.m_render_registry);
        return pass;
    }
    static void ExecuteShadow(RenderPipeline& pipeline, const Camera& camera) {
        pipeline.m_frame_far_selection = pipeline.m_far_world->Selection(FarWorldPurpose::World);
        camera.SelectFarWorldPlane(pipeline.m_frame_far_selection.effective);
        pipeline.execute_stage_shadow(camera);
    }
    static GBufferPass& GBuffer(RenderPipeline& pipeline) {
        return *pipeline.m_gbuffer_pass;
    }
    static void SelectFarWorldFrame(RenderPipeline& pipeline,
                                    FarWorldSelection selection,
                                    const Camera& camera) {
        pipeline.select_frame_far_world(selection, camera);
    }
    static void PrepareCamera(RenderPipeline& pipeline,
                              const Camera& camera,
                              u32 width,
                              u32 height,
                              glm::vec2 jitter,
                              glm::vec4 (&planes)[6]) {
        pipeline.m_screen_width = width;
        pipeline.m_screen_height = height;
        pipeline.m_taau_jitter_ndc = jitter;
        pipeline.prepare_camera_projection(camera);
        std::copy_n(pipeline.m_frame_prepared.frustum_planes, 6, planes);
    }
    static nlohmann::json CaptureCamera(const RenderPipeline& pipeline) {
        return pipeline.terrain_coverage_camera_metadata();
    }

    static std::set<ChunkID> Cull(const std::vector<IVec3>& coordinates,
                                  const glm::vec4 (&planes)[6],
                                  bool terrain_culling = true) {
        std::vector<RenderPipeline::ChunkMeshSnapshot> snapshots;
        for (const auto& coords : coordinates) {
            RenderPipeline::ChunkMeshSnapshot snapshot;
            snapshot.id = Chunk::calculate_id(coords);
            snapshot.coords = coords;
            snapshot.terrain_vertex_count = 3;
            snapshot.terrain_index_count = 3;
            snapshots.push_back(snapshot);
        }
        RenderPipeline::HierarchicalCuller culler;
        culler.enabled = terrain_culling;
        culler.BuildHierarchy(snapshots);
        std::vector<const RenderPipeline::ChunkCullEntry*> visible;
        culler.CullHierarchical(planes, visible);
        std::set<ChunkID> result;
        for (const auto* chunk : visible)
            result.insert(chunk->id);
        return result;
    }
};

} // namespace Luminumbra::Rendering
