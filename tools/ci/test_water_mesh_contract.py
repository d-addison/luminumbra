"""Source contracts for live water mesh interpolation and consumer-driven preparation."""

import importlib.util
import math
from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[2]


def source(path):
    text = (ROOT / path).read_text(encoding="utf-8-sig")
    text = re.sub(r"//[^\n]*|/\*.*?\*/", "", text, flags=re.DOTALL)
    return re.sub(r"\s+", " ", text)


class DurableResidencyWaterContract(unittest.TestCase):
    @staticmethod
    def retry_body(text, name):
        marker = f"TEST(WorldDurableResidency, {name}) {{"
        before, remaining = text.split(marker, 1)
        depth = 1
        for end, char in enumerate(remaining):
            depth += (char == "{") - (char == "}")
            if depth == 0:
                return before + marker, remaining[:end], remaining[end:]
        raise AssertionError(f"Unclosed residency test: {name}")

    def assert_retry_freezes_water(self, body):
        save = body.rindex("ASSERT_TRUE(fx.session->SaveWorldState());")
        # Streaming updates also step saved water bookkeeping. A save followed
        # by an eviction assertion needs frozen authority, regardless of which
        # edited chunk an unordered resident snapshot happens to select.
        self.assertIn("water->SetBootPaused(true);", body[:save])
        self.assertIn("ASSERT_NE(water, nullptr);", body[:save])
        after = body[save:]
        settle = after.index("fx.Settle(")
        self.assertIn("ASSERT_FALSE(edited->is_voxel_data_dirty());", after[:settle])
        self.assertIn("ASSERT_FALSE(edited->is_water_state_dirty());", after[:settle])
        self.assertIn("EXPECT_FALSE(fx.world->find_streamed_chunk(coords));", after[settle:])

    OWNER_CHECKS_BEFORE_SETTLE = ("ASSERT_FALSE(chunk->is_voxel_data_dirty());",
                                  "ASSERT_FALSE(chunk->is_water_state_dirty());")
    OWNER_CHECKS_AFTER_SETTLE = ("EXPECT_FALSE(chunk->is_voxel_data_dirty());",
                                 "EXPECT_FALSE(chunk->is_water_state_dirty());",
                                 "EXPECT_FALSE(fx.world->find_streamed_chunk(chunk->get_coords()));")

    def assert_byte_limit_checks_every_owner(self, body):
        # Snapshot order differs across standard libraries, so `edited` alone can be any
        # terrain-authoritative owner; every one of them must be clean and evicted.
        self.assertIn("return !chunk->has_terrain_authority();", body)
        save = body.rindex("ASSERT_TRUE(fx.session->SaveWorldState());")
        after = body[save:]
        settle = after.index("fx.Settle(")
        for check in self.OWNER_CHECKS_BEFORE_SETTLE:
            self.assertIn(check, after[:settle])
        for check in self.OWNER_CHECKS_AFTER_SETTLE:
            self.assertIn(check, after[settle:])

    def test_byte_limit_retry_checks_every_terrain_owner(self):
        text = source("test/common/WorldDurableResidency_test.cpp")
        body = self.retry_body(text, "ByteLimitKeepsDirtyChunkResidentAndRequestsSave")[1]
        self.assert_byte_limit_checks_every_owner(body)
        for removed in ("return !chunk->has_terrain_authority();",
                        *self.OWNER_CHECKS_BEFORE_SETTLE, *self.OWNER_CHECKS_AFTER_SETTLE):
            with self.subTest(removed=removed):
                self.assertIn(removed, body)
                with self.assertRaises(AssertionError):
                    self.assert_byte_limit_checks_every_owner(body.replace(removed, ""))

    def test_post_save_eviction_retries_freeze_water(self):
        text = source("test/common/WorldDurableResidency_test.cpp")
        for name in ("ByteLimitKeepsDirtyChunkResidentAndRequestsSave",
                     "FailedSessionSaveRearmsDirtyChunkForRetry"):
            with self.subTest(test=name):
                self.assert_retry_freezes_water(self.retry_body(text, name)[1])

    def test_detector_rejects_missing_or_late_pause_and_missing_clean_checks(self):
        text = source("test/common/WorldDurableResidency_test.cpp")
        for name in ("ByteLimitKeepsDirtyChunkResidentAndRequestsSave",
                     "FailedSessionSaveRearmsDirtyChunkForRetry"):
            body = self.retry_body(text, name)[1]
            self.assert_retry_freezes_water(body)
            for removed in ("water->SetBootPaused(true);",
                            "ASSERT_FALSE(edited->is_voxel_data_dirty());",
                            "ASSERT_FALSE(edited->is_water_state_dirty());"):
                with self.subTest(test=name, removed=removed):
                    self.assertIn(removed, body)
                    with self.assertRaises(AssertionError):
                        self.assert_retry_freezes_water(body.replace(removed, ""))
            late = body.replace("water->SetBootPaused(true);", "")
            save = "ASSERT_TRUE(fx.session->SaveWorldState());"
            late = late.replace(save, save + " water->SetBootPaused(true);")
            with self.subTest(test=name, late_pause=True), self.assertRaises(AssertionError):
                self.assert_retry_freezes_water(late)


class WaterSpecularContract(unittest.TestCase):
    def setUp(self):
        shader = source("res/shaders/water.frag")
        self.assertIn("vec3 view_dir = normalize(fs_in.world_pos - u_camera_pos);", shader)
        # Evaluate the shipping expression's signs, rather than an independent
        # corrected formula. Unknown expressions fail instead of using a fallback.
        expression = re.search(
            r"water_specular_power\(\s*surface_normal,\s*(-?)\s*u_sun_direction,"
            r"\s*(-?)\s*view_dir\s*\)",
            shader)
        self.assertIsNotNone(expression)
        self.light_sign = -1 if expression[1] == "-" else 1
        self.view_sign = -1 if expression[2] == "-" else 1
        function = re.search(r"float water_specular_power\([^)]*\) \{(.*?)\n?\} void main",
                             shader)
        self.assertIsNotNone(function)
        body = function[1]
        self.assertIn("vec3 half_sum = to_light + to_eye;", body)
        # Evaluate the shipping guard threshold and exponent, not copies of them.
        guard = re.search(r"if \(dot\(half_sum, half_sum\) < ([0-9.e+-]+)\)", body)
        self.assertIsNotNone(guard)
        self.guard_squared_length = float(guard[1])
        exponent = re.search(r"pow\(max\(0\.0, dot\(surface_normal, half_vector\)\), ([0-9.]+)\)",
                             body)
        self.assertIsNotNone(exponent)
        self.shininess = float(exponent[1])
        # The zero-length guard must return before normalize() sees the sum.
        self.assertIn("if (dot(half_sum, half_sum) < 1e-6) { return 0.0; }", body)
        self.assertLess(body.index("return 0.0;"), body.index("normalize(half_sum)"))
        self.assertIn('setVec3("u_sun_direction", ctx.sun.direction);',
                      source("src/luminumbra_client/rendering/passes/WaterPass.cpp"))

    @staticmethod
    def dot(left, right):
        return sum(a * b for a, b in zip(left, right))

    def normalized(self, vector):
        length = math.sqrt(self.dot(vector, vector))
        self.assertGreater(length, 1e-12, "half vector must be defined at the reflection")
        return tuple(value / length for value in vector)

    def half_vector(self, travel, view):
        return self.normalized(tuple(self.light_sign * light + self.view_sign * eye
                                     for light, eye in zip(travel, view)))

    def test_sun_reflection_aligns_half_vector_with_flat_and_ripple_normals(self):
        # Fixed 24 cases, each using three-component vectors. Reflection of the
        # incident light independently constructs the surface-to-camera ray.
        normals = ((0, 1, 0), self.normalized((.08, 1, -.06)))
        for elevation in (5, 30, 60, 90):
            height, radius = math.sin(math.radians(elevation)), math.cos(math.radians(elevation))
            for azimuth in (0, 90, 225):
                angle = math.radians(azimuth)
                travel = (-radius * math.cos(angle), -height, -radius * math.sin(angle))
                for normal in normals:
                    with self.subTest(elevation=elevation, azimuth=azimuth, normal=normal):
                        incidence = self.dot(travel, normal)
                        self.assertLess(incidence, 0)
                        to_eye = tuple(light - 2 * incidence * axis
                                       for light, axis in zip(travel, normal))
                        view = tuple(-axis for axis in to_eye)
                        half = self.half_vector(travel, view)
                        ndoth = self.dot(normal, half)
                        self.assertAlmostEqual(ndoth, 1, places=12)
                        self.assertAlmostEqual(max(0, ndoth) ** 64, 1, places=12)
                        self.assertEqual(max(0, -ndoth) ** 64, 0)
                        # The old formula is tangent to the surface, or zero at
                        # exact normal incidence; neither can produce the peak.
                        old = tuple(light - eye for light, eye in zip(travel, view))
                        if self.dot(old, old) > 1e-24:
                            self.assertAlmostEqual(self.dot(normal, self.normalized(old)),
                                                   0, places=12)
                        else:
                            self.assertLessEqual(self.dot(old, old), 1e-24)

    def specular_power(self, normal, travel, view):
        # Mirrors water_specular_power(): the shipping signs, then the shipping guard.
        half_sum = tuple(self.light_sign * light + self.view_sign * eye
                         for light, eye in zip(travel, view))
        if self.dot(half_sum, half_sum) < self.guard_squared_length:
            return 0.0
        half = self.normalized(half_sum)
        return max(0.0, self.dot(normal, half)) ** self.shininess

    def test_degenerate_half_vector_has_no_highlight(self):
        normal = (0, 1, 0)
        travel = (0, -1, 0)
        # Camera under the surface looking at the sun: surface-to-eye is exactly
        # opposite surface-to-light, so the half vector sum vanishes.
        opposed_view = tuple(-self.light_sign * self.view_sign * axis for axis in travel)
        self.assertEqual(self.specular_power(normal, travel, opposed_view), 0.0)
        # A residual inside the guard is still treated as degenerate.
        root = math.sqrt(self.guard_squared_length)
        inside = (0, opposed_view[1] + 0.5 * root * self.view_sign, 0)
        self.assertEqual(self.specular_power(normal, travel, inside), 0.0)
        # Just outside the guard the lobe is defined, finite and bounded.
        outside = (0, opposed_view[1] + 2.0 * root * self.view_sign, 0)
        value = self.specular_power(normal, travel, outside)
        self.assertTrue(math.isfinite(value))
        self.assertTrue(0.0 <= value <= 1.0)

    def test_mirror_direction_peaks_and_back_facing_normal_is_dark(self):
        travel = (-math.sqrt(.5), -math.sqrt(.5), 0)
        # The surface-to-camera ray is the mirror of the light travel about the
        # flat normal; the camera looks along its negation.
        view = (-travel[0], travel[1], -travel[2])
        self.assertAlmostEqual(self.specular_power((0, 1, 0), travel, view), 1.0, places=12)
        self.assertEqual(self.specular_power((0, -1, 0), travel, view), 0.0)
        # The half vector here is straight up, so a normal whose cosine to it is
        # 0.99 reads exactly 0.99 ** 64 of the peak.
        self.assertEqual(self.shininess, 64.0)
        tilted_cosine = self.normalized((math.sqrt(1 - .99 ** 2), .99, 0))
        self.assertAlmostEqual(self.specular_power(tilted_cosine, travel, view), .99 ** 64,
                               places=12)
        # Tilting the normal away from the half vector lowers the lobe monotonically.
        previous = 1.0
        for tilt in (.02, .05, .1, .2):
            tilted = self.normalized((tilt, 1, 0))
            current = self.specular_power(tilted, travel, view)
            self.assertLess(current, previous)
            previous = current

    def test_camera_away_from_the_sun_road_has_no_peak(self):
        travel = (-math.sqrt(.75), -.5, 0)
        # Same camera elevation, a quarter-turn away from the reflected sun.
        view = (0, -.5, -math.sqrt(.75))
        half = self.half_vector(travel, view)
        self.assertLess(max(0, half[1]) ** 64, 1e-10)


class WaterMeshContract(unittest.TestCase):
    maxDiff = 1000

    def setUp(self):
        self.mesh = source("src/luminumbra_common/world/MarchingCubes.cpp")
        self.sampler = self.mesh.split("float SampleChunkWaterLevel(", 1)[1].split(
            "u32 FallbackTransitionMaterial(", 1)[0]
        self.producer = self.mesh.split("void VisitWaterQuads(", 1)[1].split(
            "WaterSurface CaptureWaterSurface(", 1)[0]

    def test_rendering_and_root_sampling_consume_the_same_quads(self):
        mesher = self.mesh.split("void GenerateWaterMesh(", 1)[1]
        capture = self.mesh.split("WaterSurface CaptureWaterSurface(", 1)[1].split(
            "float WaterSurface::at(", 1)[0]
        self.assertIn("VisitWaterQuads(world_system, chunk, source, resolution, "
                      "chunk.water_mesh_min_y, chunk.water_mesh_max_y, emit);", mesher)
        self.assertIn("VisitWaterQuads(world, source, source, side, -infinity, infinity, capture);",
                      capture)
        self.assertIn("position += ShorelineOffset(", self.producer)
        self.assertIn("return BankCornerLevel(", self.producer)

    def test_dry_bed_samples_cannot_contribute_to_a_wet_surface(self):
        # The footprint is the four cells around a corner, in a fixed world order.
        self.assertIn("for (int offset_z = -1; offset_z <= 0; ++offset_z)", self.sampler)
        self.assertIn("for (int offset_x = -1; offset_x <= 0; ++offset_x)", self.sampler)
        self.assertIn("level = chunk.water_level_data[index];", self.sampler)
        self.assertIn("standing = !have_depth || chunk.water_depth_mm[index] > "
                      "kMinRenderableWaterDepthMm;", self.sampler)
        self.assertRegex(self.sampler, r"if \(std::isfinite\(level\) && standing\) \{ "
                         r"contributors\[contributor_count\+\+\] = \{level, 1.0f\}; \}")
        # Clustering depends only on the footprint, so every quad at a corner agrees.
        self.assertIn("contributors[end].level - cluster_min <= kMaxWaterWeldStepM",
                      self.sampler)
        self.assertIn("std::clamp(height, lower, upper)", self.sampler)
        self.assertIn("float reference_surface,", self.sampler)
        self.assertIn("constexpr float kMaxWaterCornerBandM = 0.5f;", self.mesh)
        # Steps a river takes down a slope stay welded; taller falls stay hard steps.
        self.assertIn("constexpr float kMaxWaterWeldStepM = 3.0f;", self.mesh)
        calls = re.findall(r"SampleChunkWaterLevel\(([^;]+)\);", self.producer)
        self.assertEqual(len(calls), 4)
        for call in calls:
            self.assertTrue(call.startswith("water_source,"))
            self.assertTrue(call.endswith("resolution, surface, ring"))

    def test_sampling_and_quad_culling_use_one_strict_threshold(self):
        self.assertEqual(self.mesh.count("constexpr std::int32_t kMinRenderableWaterDepthMm"), 1)
        self.assertIn("kMinRenderableWaterDepthMm = 50;", self.mesh)
        self.assertIn("StandingWaterAt(water_source, unprojected, x, z, resolution, ring)",
                      self.producer)
        self.assertIn("depth_mm = grid.water_depth_mm[index];", self.sampler)
        self.assertIn("if (!std::isfinite(level) || depth_mm <= kMinRenderableWaterDepthMm) "
                      "return std::nullopt;", self.sampler)
        self.assertIn("if (renderable) {", self.producer)

    def test_missing_partial_and_fully_wet_grids_preserve_legacy_interpolation(self):
        self.assertIn("const bool have_depth = chunk.water_depth_mm.size() == cells;",
                      self.sampler)
        self.assertLess(self.sampler.index("chunk.water_depth_mm.size() == cells"),
                        self.sampler.index("chunk.water_depth_mm[index]"))
        self.assertIn("if (reference_index == contributor_count) { return reference_surface; }",
                      self.sampler)
        # Both inline and worker lanes copy the depth grid into their scratch chunk.
        world = source("src/luminumbra_common/systems/SHIELD_WorldSystem.cpp")
        # The worker snapshot copies depth from the shared column water source.
        self.assertIn("snapshot.water_depth_mm = water_source.water_depth_mm;", world)
        self.assertIn("auto& snapshot = *scratch_owner;", world)
        self.assertIn("auto& scratch = *scratch_owner;", world)
        self.assertIn("*m_water_system, *this, scratch);", world)
        # Initial presentation captures the same column source and owner interval.
        for capture in ("presentation.water_depth_mm = water_source.water_depth_mm;",
                        "presentation.water_mesh_min_y = chunk->water_mesh_min_y;",
                        "presentation.water_mesh_max_y = chunk->water_mesh_max_y;",
                        "presentation.water_mesh_inputs_captured = true;"):
            self.assertIn(capture, world)

    def test_border_corners_read_adjacent_columns_through_a_captured_ring(self):
        # Corners on a chunk border read the neighbouring chunk's cells, so both
        # chunks derive one height. The ring is captured with the other inputs.
        self.assertIn("ring.level->size() == WaterRingCellCount(resolution)", self.sampler)
        self.assertIn("level = (*ring.level)[slot];", self.sampler)
        self.assertNotIn("std::clamp(x0", self.sampler)
        self.assertIn("world_system.capture_water_mesh_ring(", self.producer)
        self.assertIn("chunk.water_mesh_inputs_captured", self.producer)
        world = source("src/luminumbra_common/systems/SHIELD_WorldSystem.cpp")
        for capture in ("snapshot.water_mesh_ring_level,", "presentation.water_mesh_ring_level,"):
            self.assertIn(capture, world)
        refresh = world.split("void SHIELD_WorldSystem::refresh_column_water_mesh_border(", 1)[1]
        refresh, invalidate = refresh.split("void SHIELD_WorldSystem::invalidate_column_water_mesh(", 1)
        self.assertIn("horizontal_chunk_key(coords.x + dx, coords.z + dz)", refresh)
        invalidate = invalidate.split("const std::vector<Luminumbra::Chunk*>&", 1)[0]
        self.assertIn("refresh_column_water_mesh_border(chunk);", invalidate)

    def test_native_and_source_regressions_are_registered(self):
        native = source("test/shield/async_water_meshing_test.cpp")
        for name in ("DryBedsCannotPullStandingWaterOntoBanksOrIntoExcavations",
                     "WetNeighboursBeyondTheWeldStepAreNotBlendedIntoCorners",
                     "RiverSteppingDownASlopeStaysOneWatertightSheet",
                     "NonFiniteNeighboursCannotRemoveFiniteSurfaceQuads",
                     "WetGradientsAndIncompleteDepthGridsKeepBilinearHeights",
                     "MultiLevelGradientsShareOneHeightPerCorner",
                     "RoundedBandIntersectionCollapsesToSharedBoundary",
                     "AdjacentChunksShareBitIdenticalEdgeAndCornerHeights",
                     "SeamBlendIgnoresDryAbsentAndMismatchedNeighbours",
                     "RingSlotsCoverEveryBorderCellExactlyOnce"):
            self.assertIn(f"TEST(WaterMesh, {name})", native)
        self.assertIn("TEST(AsyncWaterMeshing, NeighbourWaterChangeRemeshesAdjacentColumnsOnly)",
                      native)
        for name in ("PendingMeshCannotRetireLaterNeighbourAdoptionWake",
                     "LosingLastUsableSourceWithDryResidentsWakesAdjacentWater",
                     "InteriorOnlyCadencesDoNotWakeEightWetNeighbours",
                     "BorderMetadataChangesWakeNeighboursOnlyWhenCapturedCellsChange",
                     "EquivalentSourceReplacementAndWorldResetDoNotWakeNeighbours",
                     "DirectRingCaptureRemembersSourceInitializedAfterAdoption"):
            self.assertIn(f"TEST(AsyncWaterMeshing, {name})", native)
        self.assertIn("shield/async_water_meshing_test.cpp", source("test/CMakeLists.txt"))
        spec = importlib.util.spec_from_file_location("water_ci_paths", ROOT / "tools/ci/ci_paths.py")
        gate = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(gate)
        self.assertIn("tools/ci/test_water_mesh_contract.py", gate.PYTHON_TESTS)
        self.assertTrue(gate.needs_python("src/luminumbra_common/world/MarchingCubes.cpp"))
        self.assertTrue(gate.needs_python("res/shaders/water.frag"))
        self.assertRegex(source("tools/CMakeLists.txt"), r"NAME WaterMeshContract COMMAND "
                         r'"\$\{Python3_EXECUTABLE\}" -I -B '
                         r'"\$\{CMAKE_CURRENT_SOURCE_DIR\}/ci/test_water_mesh_contract.py"')
        for workflow in ("ci.yml", "windows-build.yml"):
            self.assertIn("tools/ci/ci_paths.py python-tests",
                          (ROOT / ".github/workflows" / workflow).read_text(encoding="utf-8"))


class WaterPreparationContract(unittest.TestCase):
    def test_preparation_requires_the_submitted_water_glass_or_capture_consumer(self):
        pipeline = source("src/luminumbra_client/rendering/RenderPipeline.cpp")
        snapshot = pipeline.split("void RenderPipeline::execute_stage_opaque_snapshot(", 1)[1].split(
            "void RenderPipeline::execute_stage_water(", 1)[0]
        # The list is reused only for unchanged inputs and the same water revision.
        preparation = source("src/luminumbra_client/rendering/DrawPreparation.h")
        reused = ("if (reuse && m_cached_inputs == inputs && "
                  "m_water_revision == scene.water_revision()) {")
        self.assertIn(reused, preparation)
        self.assertIn("m_cached_inputs.reset(); m_input.draw_items.clear();", preparation)
        rebuild = preparation.split(reused, 1)[1]
        self.assertLess(rebuild.index("reset();"), rebuild.index("m_input.draw_items.push_back("))
        self.assertIn("!WaterPreparationDrawConsumes(it->second.element_count)", rebuild)
        self.assertIn("!it->second.PresentedLadderWaterEligible(inputs.shader_ready)", rebuild)
        self.assertIn("m_isolation_config.renders(Client::ScenarioHarness::IsolationLayer::Water)",
                      snapshot)
        # The graph prunes the snapshot unless water, glass or an outside capture consumes it.
        self.assertEqual(pipeline.count("plan_frame_passes();"), 1)
        self.assertLess(snapshot.index("m_water_draw_preparation.prepare("),
                        snapshot.index("auto frame_plan = plan_frame_passes();"))
        self.assertIn("m_frame_plan = std::move(frame_plan);", snapshot)
        self.assertIn('const bool snapshot_pruned = m_frame_plan.prunes("opaque_snapshot");',
                      snapshot)
        self.assertRegex(snapshot, r"if \(!snapshot_pruned\) \{ "
                         r"begin_gpu_pass_timer\(GpuTimerPass::OpaqueSnapshot\); "
                         r"m_lighting_pass->copy_lighting_color_to_opaque_texture\(m_frame_lighting_ctx\); "
                         r"end_gpu_pass_timer\(GpuTimerPass::OpaqueSnapshot\);")
        # The frame facts come from one helper that the snapshot and glass stages share.
        plan = pipeline.split("Rendering::RenderGraphPlan RenderPipeline::plan_frame_passes() const {", 1)[1].split(
            "void RenderPipeline::execute_stage_opaque_snapshot(", 1)[0]
        self.assertIn("facts.water_has_draws = !m_water_draw_preparation.input().draw_items.empty();", plan)
        # Static kit glass meshes also schedule the OIT stages, with or without pane quads.
        self.assertIn("facts.glass_has_work = (!m_glass_pane_items.empty() && m_scene.glass()) || "
                      "m_gbuffer_pass->static_glass();", plan)
        self.assertIn("facts.glass_can_resolve = m_scene.screen() && "
                      "!(resolve_shader && !resolve_shader->IsValid());", plan)
        self.assertIn("facts.glass_capture_active = GBufferDiagnosticCapture::Current() != nullptr;", plan)
        self.assertIn("facts.snapshot_read_outside = m_terrain_coverage_enabled || "
                      "m_water_visibility_capture_enabled;", plan)
        self.assertIn("facts.weather_overlay_runs = weather_overlay_will_run();", plan)
        self.assertIn("return schedule.graph.plan_frame(schedule.order, "
                      "Rendering::BuildFrameGraphInputs(facts));", plan)
        graph = source("src/luminumbra_client/rendering/RenderGraph.h")
        mapping = graph.split("inline RenderGraphFrameInputs BuildFrameGraphInputs(", 1)[1].split(
            "class RenderGraph", 1)[0]
        self.assertIn("if (!facts.water_has_draws) { inputs.idle_nodes.push_back(\"water\"); }", mapping)
        self.assertIn("if (!facts.weather_overlay_runs) { "
                      "inputs.idle_nodes.push_back(\"weather_overlay\"); }", mapping)
        self.assertIn("if (!facts.glass_has_work) { inputs.idle_nodes.push_back(\"glass_oit_accum\"); }",
                      mapping)
        self.assertIn("if (!facts.glass_has_work || !facts.glass_can_resolve) { "
                      "inputs.idle_nodes.push_back(\"glass_oit_resolve\"); }", mapping)
        self.assertIn("if (facts.glass_capture_active) { "
                      "inputs.externally_consumed.push_back(\"glass_oit_accum\"); }", mapping)
        self.assertIn("facts.force_snapshot = !PerformanceLevers().Enabled(PerfLever::OpaqueCopyPrune);",
                      plan)
        self.assertIn("if (facts.snapshot_read_outside || facts.force_snapshot) { "
                      "inputs.externally_consumed.push_back(\"opaque_snapshot\"); }", mapping)
        # Dispatch applies one plan to both glass stages and the later snapshots.
        dispatch = pipeline.split("void RenderPipeline::dispatch_stages(", 1)[1].split(
            "RenderPipeline::stage_executor_table()", 1)[0]
        guard = ("if (!plan->runs(node) && fn != &RenderPipeline::execute_stage_water) { "
                 "record_frame_stage(node.c_str()); continue; }")
        self.assertLess(dispatch.index(guard), dispatch.index("(this->*fn)(camera);"))
        self.assertIn("if (fn == &RenderPipeline::execute_stage_opaque_snapshot) "
                      "plan = &m_frame_plan;", dispatch)
        self.assertIn("if (!plan.unknown_inputs.empty()) { plan.live = order; return plan; }", graph)
        for stage, node in (("accum", "glass_oit_accum"), ("resolve", "glass_oit_resolve")):
            body = pipeline.split(f"void RenderPipeline::execute_stage_glass_oit_{stage}(", 1)[1].split(
                "void RenderPipeline::", 1)[0]
            self.assertLess(body.index(f'record_frame_stage("{node}");'),
                            body.index(f"m_glass_oit_pass->execute_{stage}("))
            self.assertNotIn("plan_frame_passes()", body)
        water = pipeline.split("void RenderPipeline::execute_stage_water(", 1)[1].split(
            "const WaterVisibilityMask&", 1)[0]
        self.assertIn("water_ctx, water_input, camera, m_water_visibility_capture_enabled",
                      water)
        self.assertIn("const auto& water_input = m_water_draw_preparation.input();", water)
        self.assertNotIn("draw_items.push_back", water)

    def test_weather_snapshot_uses_the_graph_and_preserves_the_activation_guard(self):
        pipeline = source("src/luminumbra_client/rendering/RenderPipeline.cpp")
        helper = pipeline.split("bool RenderPipeline::weather_overlay_will_run() const {", 1)[1].split(
            "void RenderPipeline::execute_stage_weather_opaque_snapshot(", 1)[0]
        self.assertIn("const FrameBufferObject& lighting_fbo = m_lighting_pass->lighting_fbo();", helper)
        self.assertIn("const bool overlay_will_run = m_weather_type != WeatherType::None && "
                      "m_weather_intensity > 0.0f && m_skybox_pass->weather_shader() && "
                      "m_skybox_pass->weather_shader()->IsValid() && lighting_fbo.scene.target && "
                      "lighting_fbo.scene.opaque && m_scene.screen(); "
                      "return overlay_will_run;", helper)
        snapshot = pipeline.split("void RenderPipeline::execute_stage_weather_opaque_snapshot(", 1)[1].split(
            "void RenderPipeline::execute_stage_god_rays_opaque_snapshot(", 1)[0]
        for statement in ('PassGl::ScopedDebugGroup group("weather_opaque_snapshot");',
                          'LUMIN_PROFILE_ZONE_N("GL weather_opaque_snapshot");',
                          'record_frame_stage("weather_opaque_snapshot");'):
            self.assertIn(statement, snapshot)
        self.assertIn("facts.weather_overlay_runs = weather_overlay_will_run();", pipeline)
        self.assertIn('{"weather_opaque_snapshot", &RenderPipeline::execute_stage_weather_opaque_snapshot}',
                      pipeline)
        self.assertIn("m_lighting_pass->copy_lighting_color_to_opaque_texture(weather_ctx);", snapshot)
        self.assertNotIn("plan_frame_passes()", snapshot)
        self.assertNotIn("m_weather_type", snapshot)

    def test_empty_and_overflow_draws_cannot_trigger_caustics(self):
        water = source("src/luminumbra_client/rendering/passes/WaterPass.cpp")
        execute = water.split("WaterDrawStats WaterPass::execute(", 1)[1]
        self.assertIn("m_caustics_valid = false;", execute)
        self.assertIn("return WaterPreparationDrawConsumes(item.element_count);", execute)
        self.assertIn(".water = water_draws, .capture = capture_visibility_requested", execute)
        self.assertRegex(execute, r"if \(\(consumers.caustics\(\) \|\| "
                         r"!PerformanceLevers\(\).Enabled\(PerfLever::WaterCausticsSkip\)\) && "
                         r"m_textures.generator && m_caustics_shader && m_caustics_shader->IsValid\(\)\) "
                         r"\{ caustics = \{m_caustics_shader->handle\(\),")
        self.assertEqual(execute.count("m_caustics_shader->handle()"), 1)
        self.assertIn(".caustics = caustics,", execute)
        adapter = source("src/luminumbra_client/rendering/rhi/gl/WaterDraw.cpp")
        self.assertIn("std::numeric_limits<GLsizei>::max() == std::numeric_limits<std::int32_t>::max()", adapter)
        self.assertIn("if (generator) { generate_caustics(generation, generator, quad, scene, draw.extent); "
                      "result.generated = true; }", adapter)
        self.assertEqual(adapter.count("generate_caustics("), 2)
        self.assertIn("m_caustics_valid = result.generated;", execute)
        helper = source("src/luminumbra_client/rendering/passes/WaterPass.h")
        self.assertIn("return water || capture;", helper)
        self.assertIn("elements != 0 && elements <= "
                      "static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max())",
                      helper)

    def test_remaining_readers_have_current_producers(self):
        # Deferred lighting/debug views have no sampler for either resource.
        for path in ("res/shaders/lighting_pass.frag", "res/shaders/debug_view.frag"):
            self.assertNotRegex(source(path), r"uniform sampler\w* .*?(?:caustic|opaque)")
        pipeline = source("src/luminumbra_client/rendering/RenderPipeline.cpp")
        for name in ("god_rays", "weather"):
            stage = pipeline.split(f"void RenderPipeline::execute_stage_{name}_opaque_snapshot(",
                                   1)[1].split("void RenderPipeline::", 1)[0]
            self.assertIn("copy_lighting_color_to_opaque_texture", stage)
        capture = source("src/luminumbra_client/core/ScenarioRunnerCapture.cpp")
        capture = capture.split("void ScenarioRunnerImpl::captureWaterVisual(", 1)[1]
        capture = capture.split("void ScenarioRunnerImpl::", 1)[0]
        probe = capture.split("SampleCausticsTextureDelta(", 1)[0]
        producer_guard = "if (!water_visual_capture_written && render_pass_stats.water_draws > 0 &&"
        self.assertIn(producer_guard, probe)
        guarded_probe = probe.split(producer_guard, 1)[1]
        self.assertEqual(guarded_probe.count("{") - guarded_probe.count("}"), 1)
        self.assertIn("ReadScenarioSkyMask(", guarded_probe)
        self.assertIn("if (!sky_mask.valid_for(sample_width, sample_height))", guarded_probe)
        refusal = guarded_probe.split("if (!sky_mask.valid_for(sample_width, sample_height))", 1)[1]
        refusal = refusal.split("}", 1)[0]
        self.assertIn('refuseScenarioCapture("scenario_geometry_readback_unavailable")', refusal)
        self.assertIn("return;", refusal)
        self.assertIn("SampleBackbufferWaterLuminance(", guarded_probe)
        self.assertLess(guarded_probe.index("ReadScenarioSkyMask("),
                        guarded_probe.index("SampleBackbufferWaterLuminance("))
        terrain = source("src/luminumbra_client/rendering/TerrainCoverageCapture.cpp")
        terrain = terrain.split("bool RenderPipeline::capture_terrain_coverage(", 1)[1]
        self.assertIn("!m_terrain_coverage_enabled", terrain)
        self.assertIn("Rhi::capture_coverage_sources(", terrain)
        self.assertIn("auto context = m_frame_lighting_ctx;", terrain)
        coverage = source("src/luminumbra_client/rendering/rhi/gl/CoverageCapture.cpp")
        self.assertIn("const auto& scene = context.fullscreen.scene;", coverage)
        self.assertIn('"opaque-scene", Resources::name(resources, scene.opaque)', coverage)
        shader = source("res/shaders/caustics_generator.frag")
        self.assertNotIn("sampler", shader)
        self.assertEqual(re.findall(r"uniform \w+ (\w+)", shader), ["u_time", "u_resolution"])

    def test_far_worker_carries_inland_water_with_the_sea(self):
        worker = source("src/luminumbra_client/rendering/FarLodSystem.cpp")
        self.assertIn("BuildFarLodWaterSheet(tile, result.water_mesh); "
                      "AppendFarLodInlandWater(*world, tile, result.water_mesh);", worker)

    def test_registered_native_work_counters_and_equivalence_cover_the_contract(self):
        native = source("test/rendering/render_smoke_test.cpp")
        for name in ("WaterPreparationConsumerTruthTableAndDrawLimits",
                     "WaterPreparationCountsActualWritesForDryGlassCaptureAndWaterFrames",
                     "WaterCausticsRegenerateIdenticallyAfterSkippedFrames"):
            self.assertIn(f"TEST(RenderSmokeTest, {name})", native)
        self.assertIn("glad_glDrawArrays = Draw;", native)
        self.assertIn("glad_glCopyTexSubImage2D = Copy;", native)
        self.assertIn("EXPECT_EQ(sample(4.0f, true), expected);", native)
        self.assertIn("render(0, 0);", native)
        self.assertIn("render(1, 1);", native)
        self.assertIn("rendering/render_smoke_test.cpp", source("test/CMakeLists.txt"))
        spec = importlib.util.spec_from_file_location("water_prep_ci_paths", ROOT / "tools/ci/ci_paths.py")
        gate = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(gate)
        for path in ("RenderPipeline.cpp", "passes/WaterPass.cpp",
                     "passes/WaterPass.h"):
            self.assertTrue(gate.needs_python("src/luminumbra_client/rendering/" + path))


if __name__ == "__main__":
    unittest.main()
