"""Cross-check scheduled passes, command producers and actual raster submissions."""

from pathlib import Path
import re
import runpy
import unittest

ROOT = Path(__file__).resolve().parents[2]
CLIENT = ROOT / "src/luminumbra_client"
RENDER = CLIENT / "rendering"
GL = runpy.run_path(str(ROOT / "tools/ci/check_raw_gl.py"))
cpp_mask = GL["cpp_mask"]

# The stage inventory includes subdraws and explicitly separates copies and compute.
STAGES = {
    "shadow": "rigid foliage skinned transparent",
    "gbuffer": "rigid water foliage skinned",
    "plant_procgen": "foliage",
    "ground_decals": "other",
    "ssao": "other",
    "ssao_blur": "other",
    "lighting": "other",
    "skybox": "sky",
    "water": "water",
    "waterfall": "water",
    "glass_oit_accum": "transparent",
    "glass_oit_resolve": "transparent",
    "god_rays": "transparent",
    "foliage": "foliage",
    "weather_overlay": "transparent",
    "aerial": "transparent",
    "taau_resolve": "other",
    "particles": "particles",
    "lightning_overlay": "transparent",
    "final_blit": "other",
    "debug_view": "other",
}
NON_DRAW = {"depth_blit_to_lighting", "opaque_snapshot", "god_rays_opaque_snapshot",
            "weather_opaque_snapshot", "froxel_inject", "froxel_integrate", "luminance_meter"}

# Fixed tags live on the actual command, draw state or direct renderer.
FIXED = {
    "rigid": "Submission Command DiagnosticTerrainDraw StaticBatch TerrainDraw",
    "skinned": "SkinnedDraw SkinnedCasterDraw",
    "foliage": "ImpostorDraw FoliageDraw PlantDraw",
    "water": "WaterDraw WaterDrawItem WaterMotionDraw WaterfallDraw CausticsDraw",
    "particles": "ParticleDraw",
    "transparent": ("GlassAccum GlassResolve GlassPaneItem StaticGlass RuntimeGlassBatch "
                    "Overlay ShadowDraw LocalShadowDraw"),
    "sky": "Dome Composite",
    "other": ("AtlasBake DecalDraw DecalBoxes Presentation ClearColor Deferred Resolve UiDraw "
              "DebugViewPass FogReadback WorldLoadingVisualizer LoadingDraw LineDraw "
              "ImGuiBackend"),
}

# In source order, including repeat submissions. The second column names the
# tagged command or the DrawState alternative selected by a shared encoder.
PRODUCERS = {
    "RenderPipeline.cpp": [("draw_shadow_casters", "CasterDraw"), ("submit", "Submission"),
                           ("draw_creature_casters", "SkinnedCasterDraw"),
                           ("draw_shadow_casters", "CasterDraw"), ("draw_held_casters", "CasterDraw")],
    "FarLodSystem.cpp": [("draw", "FarRegionDraw"), ("draw", "FarRegionDraw")],
    "FarVolumeGpuBackend.cpp": [("DrawOwnedPooledTile", "FarWorldDrawCommand"),
                                ("DrawPooledTile", "FarWorldDrawCommand"),
                                ("DrawOwnedTile", "FarWorldDrawCommand"),
                                ("DrawIndexed", "FarWorldDrawCommand")],
    "FarVolumeGpuBackend.h": [("DrawOwnedFarDrawRecords", "FarWorldDrawCommand")],
    "ImpostorBake.cpp": [("bake_atlas", "AtlasBake")],
    "WorldLoadingVisualizer.cpp": [("draw", "LoadingDraw")],
    "passes/AerialPass.cpp": [("draw_fullscreen", "Blend")],
    "passes/DecalBoxPass.cpp": [("draw_decal_boxes", "DecalBoxes")],
    "passes/FoliagePass.cpp": [("draw_foliage", "FoliageDraw")],
    "passes/GBufferPass.cpp": [("draw_casters", "CasterDraw"),
                               ("draw_casters", "CasterDraw"),
                               ("DrawCasters", "StaticCasterBatch"), ("draw_gbuffer", "FarRegionDraw"),
                               ("draw_casters", "CasterDraw"),
                               ("draw_instances", "InstanceDraw"), ("draw_impostors", "ImpostorDraw"),
                               ("draw_skinned_caster", "SkinnedCasterDraw"),
                               ("draw_skinned_caster", "SkinnedCasterDraw"),
                               ("draw_skinned", "SkinnedDraw")],
    "passes/GlassOitPass.cpp": [("draw_glass", "GlassAccum"), ("resolve_glass", "GlassResolve")],
    "passes/GodRaysPass.cpp": [("draw_fullscreen", "Blend")],
    "passes/GroundDecalPass.cpp": [("draw_scene", "DecalDraw")],
    "passes/LightingPass.cpp": [("draw_fullscreen", "Deferred"), ("draw_fullscreen", "Overlay")],
    "passes/ParticlePass.cpp": [("draw_particles", "ParticleDraw")],
    "passes/PlantProcgenPass.cpp": [("draw_scene", "PlantDraw")],
    "passes/PostPass.h": [("draw_fullscreen", "Presentation")],
    "passes/LocalShadowPass.cpp": [("draw_local_shadow", "LocalShadowDraw")],
    "passes/ShadowPass.cpp": [("draw_shadow_casters", "SkinnedCasterDraw"),
                              ("draw_creature_casters", "SkinnedCasterDraw"),
                              ("draw_held_casters", "CasterDraw"),
                              ("draw_shadow", "ShadowDraw"),
                              ("draw_bush_casters", "CasterDraw"),
                              ("draw_shadow", "ShadowDraw"), ("draw_shadow", "ShadowDraw")],
    "passes/SkyboxPass.cpp": [("draw", "Dome"), ("draw_fullscreen", "Overlay"),
                              ("draw_fullscreen", "Composite")],
    "passes/SsaoPass.cpp": [("draw_fullscreen", "ClearColor"), ("draw_fullscreen", "ClearColor")],
    "passes/StaticDrawPass.cpp": [("draw_static", "StaticBatch"),
                                  ("draw_static_casters", "StaticCasterBatch")],
    "passes/TaauPass.cpp": [("draw_fullscreen", "Resolve")],
    "passes/WaterPass.cpp": [("draw_water", "WaterDraw")],
    "passes/WaterfallPass.cpp": [("draw_waterfalls", "WaterfallDraw")],
    "rhi/diligent/FarDraw.cpp": [("draw_far_tiles", "FarWorldDrawCommand")],
    "rhi/diligent/FullscreenDevice.cpp": [("DrawIndirect", "SceneDraw"),
                                          ("DrawIndexedIndirect", "InstanceDraw SceneDraw"),
                                          ("DrawIndexed", "WaterDraw"), ("Draw", "Draw")],
    "rhi/diligent/InstanceDraw.h": [("DrawIndexedIndirect", "InstanceDraw")],
    "rhi/diligent/TerrainOcclusion.cpp": [("draw_culled_terrain", "TerrainDraw")] * 2,
    # Shows the finished picture. Its history was settled by the draws before it.
    "rhi/diligent/Window.cpp": [("Draw", "Draw")],
    "rhi/gl/FarDraw.cpp": [("draw_region", "FarRegionDraw")],
    # Draws the fog of a frame again for a capture. Class other, like FogReadback on OpenGL.
    "rhi/gl/CoverageCapture.cpp": [("draw_fullscreen", "Presentation")],
    "rhi/gl/DebugView.cpp": [("draw_fullscreen", "Presentation")],
    "rhi/gl/TerrainPool.cpp": [("draw_terrain", "TerrainDraw")],
    "rhi/gl/Ui.cpp": [("draw_ui", "UiDraw")],
    "rhi/gl/LoadingDraw.cpp": [("draw_lines", "LoadingDraw")],
    "rhi/gl/ImGuiOverlay.cpp": [("draw_ui", "UiDraw")],
}

# A shared GL helper can submit several kinds of command. Keep all owners here.
SUBMISSIONS = {
    "rhi/gl/CoverageCapture.cpp": [("glDrawArrays", "FogReadback")],
    "rhi/gl/DebugView.cpp": [("glDrawArrays", "DebugViewPass")] * 2,
    "rhi/gl/AtlasBake.cpp": [("glDrawElements", "AtlasBake")],
    "rhi/gl/DecalBoxDraw.cpp": [("glDrawArraysInstanced", "DecalBoxes")],
    "rhi/gl/FarDraw.cpp": [
        ("glMultiDrawElementsIndirect", "FarWorldDrawCommand"),
        ("glDrawElementsInstancedBaseVertexBaseInstance", "FarWorldDrawCommand"),
        ("glDrawElements", "FarWorldDrawCommand"), ("glDrawElements", "FarWorldDrawCommand"),
        ("glDrawElementsBaseVertex", "FarWorldDrawCommand"),
        ("glDrawElementsBaseVertex", "FarWorldDrawCommand"), ("glDrawElements", "FarRegionDraw")],
    "rhi/gl/FoliageDraw.cpp": [("glDrawArraysInstancedBaseInstance", "FoliageDraw"),
                              ("glDrawArraysIndirect", "FoliageDraw"),
                              ("glDrawArraysInstanced", "FoliageDraw")],
    "rhi/gl/GBufferDraw.cpp": [("glDrawElements", "SkinnedDraw SkinnedCasterDraw"),
                              ("counted", "InstanceDraw"),
                              ("glMultiDrawElementsIndirect", "InstanceDraw"),
                              ("glDrawElementsInstanced", "InstanceDraw CasterDraw"),
                              ("glDrawElementsInstancedBaseInstance", "InstanceDraw"),
                              ("glDrawArraysInstanced", "ImpostorDraw")],
    "rhi/gl/GlassDraw.cpp": [("glDrawElements", "RuntimeGlassBatch"),
                            ("glDrawArrays", "GlassAccum"), ("glDrawArrays", "GlassResolve")],
    "rhi/gl/GraphicsDevice.cpp": [("glDrawArrays", "Draw"), ("glDrawElements", "UiDraw")],
    "rhi/gl/ImGuiBackend.cpp": [("ImGui_ImplOpenGL3_RenderDrawData", "ImGuiBackend")],
    "rhi/gl/LoadingDraw.cpp": [("glDrawElementsInstanced", "LoadingDraw")],
    "rhi/gl/ParticleDraw.cpp": [("glDrawArraysInstanced", "ParticleDraw")],
    "rhi/gl/SceneDraw.cpp": [(entry, "SceneDraw") for entry in (
        "glDrawArrays", "glDrawArraysInstancedBaseInstance", "glDrawElements",
        "glDrawElementsInstancedBaseVertexBaseInstance", "glMultiDrawElementsIndirect",
        "glMultiDrawArraysIndirect")],
    "rhi/gl/ShadowDraw.cpp": [("glDrawArrays", "GlassPaneItem")],
    "rhi/gl/StaticDraw.cpp": [("glDrawElements", "StaticDraw StaticBatch StaticGlass"),
                              ("glDrawElementsInstanced", "StaticCasterBatch")],
    "rhi/gl/TerrainPool.cpp": [("glDrawElementsIndirect", "DiagnosticTerrainDraw"),
                              ("glMultiDrawElementsIndirect", "Submission"),
                              ("glMultiDrawElementsIndirect", "Submission")],
    "rhi/gl/WaterDraw.cpp": [("glDrawArrays", "CausticsDraw"), ("glDrawElements", "WaterDraw")],
    "rhi/gl/WaterfallDraw.cpp": [("submit_arrays", "WaterfallDraw"),
                                ("glDrawArrays", "WaterfallDraw")],
}

PRODUCER = re.compile(r"(?:\.|->)\s*(draw(?:_\w+|[A-Z]\w*)?|Draw\w*|resolve_glass|bake_atlas)\s*\("
                      r"|\bm_mdi_stream\s*\.\s*(submit)\s*\(")
SUBMIT = re.compile(r"\bAttributedGl\s*::\s*Submit\s*\(\s*(\w+)"
                    r"|\b((?:glad_)?gl(?:Multi)?Draw(?!Buffers?\b)\w*|vkCmdDraw\w*|"
                    r"ImGui_Impl\w+_RenderDrawData)\s*\(")


def sites(code, pattern):
    return [first or second for first, second in pattern.findall(code)
            if first != "glDispatchCompute"]


def check_sites(source, pattern, inventory):
    actual = {file: calls for file, code in source.items() if (calls := sites(code, pattern))}
    expected = {file: [entry for entry, _ in rows] for file, rows in inventory.items()}
    for file in sorted(actual.keys() | expected.keys()):
        if actual.get(file) != expected.get(file):
            raise AssertionError(f"{file}: review history_class for {actual.get(file)} "
                                 f"(inventory {expected.get(file)})")


def fixed_tags(code):
    return {owner: tag.lower() for owner, tag in re.findall(
        r"\b(?:class|struct|namespace)\s+(\w+)\s*\{\s*(?:public:\s*)?"
        r"(?:static|inline)\s+constexpr\s+(?:Rendering::)?HistoryClass\s+history_class\s*=\s*"
        r"(?:Rendering::)?HistoryClass::(\w+)\s*;", code)}


class DrawHistoryInventory(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.sources = {}
        for file in CLIENT.rglob("*"):
            if file.suffix.lower() not in GL["SUFFIXES"]:
                continue
            text = file.read_text(encoding="utf-8")
            if not re.search(r"draw|Draw|Submit|history_class|resolve_glass|bake_atlas", text):
                continue
            key = file.relative_to(RENDER).as_posix() if RENDER in file.parents else str(file)
            cls.sources[key] = cpp_mask(text).replace("\\\n", "")

    def test_scheduled_passes(self):
        pipeline = (RENDER / "RenderPipeline.cpp").read_text(encoding="utf-8")
        table = pipeline.split("RenderPipeline::stage_executor_table() {", 1)[1].split("};", 1)[0]
        names = re.findall(r'\{\s*"(\w+)"\s*,\s*&RenderPipeline::execute_stage_', table)
        self.assertCountEqual(names, [*STAGES, *NON_DRAW])
        for stage, tags in STAGES.items():
            self.assertTrue(tags.split() and set(tags.split()) <= FIXED.keys(), stage)

    def test_history_classes(self):
        header = self.sources["DrawHistory.h"]
        enum = header.split("enum class HistoryClass", 1)[1].split("{", 1)[1].split("}", 1)[0]
        self.assertCountEqual(re.findall(r"\w+", enum.lower()), FIXED)
        routes = re.findall(r"case HistoryClass::(\w+)\s*:", header)
        self.assertCountEqual([name.lower() for name in routes], FIXED)

    def test_command_tags(self):
        tags = fixed_tags("\n".join(self.sources.values()))
        self.assertEqual(tags, {owner: tag for tag, names in FIXED.items() for owner in names.split()})
        device = self.sources["rhi/GraphicsDevice.h"]
        states = re.search(r"using DrawState\s*=\s*std::variant<([^>]+)>", device)[1]
        tags["Blend"] = "transparent"
        for state in states.split(","):
            self.assertIn(state.strip(), tags)
        self.assertIn("return State::history_class;", device)
        self.assertRegex(device, r"is_same_v<State, Blend>\)\s*return HistoryClass::Transparent;")
        for name in ("InstanceDraw", "CasterDraw", "StaticCasterBatch", "FarWorldDrawCommand"):
            header = {"FarWorldDrawCommand": "FarWorldSelection.h",
                      "StaticCasterBatch": "rhi/StaticDraw.h"}.get(name, "rhi/GBufferDraw.h")
            body = self.sources[header].split("struct " + name + " {", 1)[1].split("}", 1)[0]
            self.assertIn("HistoryClass history_class(", body)
            self.assertIn("HistoryClass::Rigid", body)
            self.assertIn("HistoryClass::Water" if name == "FarWorldDrawCommand"
                          else "HistoryClass::Foliage", body)
        for name in ("SceneDraw", "FarRegionDraw"):
            header = "rhi/SceneDraw.h" if name == "SceneDraw" else "rhi/FarDraw.h"
            self.assertRegex(self.sources[header], rf"struct {name} \{{\s*HistoryClass history_class;")
        for owner in ("PlantDraw", "DecalDraw"):
            self.assertRegex(self.sources[f"rhi/gl/{owner}.cpp"],
                             r"SceneDraw\s+\w+\{\s*history_class,")
        self.assertEqual(re.findall(r"FarRegionDraw\s+\w+\{\s*HistoryClass::(\w+)",
                                    self.sources["FarLodSystem.cpp"]), ["Rigid", "Water"])
        self.assertIn("HistoryClass history_class(const StaticDraw& draw)",
                      self.sources["rhi/gl/StaticDraw.cpp"])
        owners = tags.keys() | {"Draw", "InstanceDraw", "CasterDraw", "StaticCasterBatch",
                               "FarWorldDrawCommand",
                               "SceneDraw", "FarRegionDraw", "StaticDraw",
                               # Owns the OpenGL storage; its commands are tagged DecalBoxes.
                               "DecalBoxDraw",
                               # A region's buffers. FarRegionDraw tags the draw that uses them.
                               "RegionMesh"}
        for file, code in self.sources.items():
            if file.startswith("rhi/") and file.endswith(".h"):
                for name in re.findall(r"\b(?:class|struct)\s+(\w*Draw)\s*\{", code):
                    self.assertIn(name, owners, file)
        for inventory in (PRODUCERS, SUBMISSIONS):
            for file, rows in inventory.items():
                for entry, names in rows:
                    self.assertTrue(names.split() and set(names.split()) <= owners, (file, entry))
        # Include future encoder methods even if their names do not start with draw.
        encoder = device.split("class CommandEncoder {", 1)[1].split("};", 1)[0]
        methods = re.findall(r"\[\[nodiscard\]\]\s+(?:virtual\s+)?\w+\s+(\w+)\s*\(", encoder)
        non_draw = {"dispatch", "present", "copy_depth", "copy_color", "begin_gbuffer",
                    "bind_gbuffer", "clear_ui", "copy_ui"}
        commands = dict(re.findall(r"\b(\w+)\s*\(const (\w+)&", encoder))
        self.assertIn("draw", methods)
        for method in set(methods) - non_draw:
            self.assertIn(commands[method], owners, method)
            self.assertTrue(any(method == entry for rows in PRODUCERS.values() for entry, _ in rows))

    def test_fullscreen_state_selection(self):
        for file, rows in PRODUCERS.items():
            expected = [owner for _, owner in rows if owner in {
                "Blend", "Dome", "Composite", "Overlay", "Deferred", "ClearColor",
                "Resolve", "Presentation"}]
            if not expected:
                continue
            source = self.sources[file]
            declarations = re.findall(r"const Rhi::(\w+)\s+(\w+)\s*\{", source)
            types = {name: kind for kind, name in declarations}
            states = re.findall(r"\.state\s*=\s*(?:Rhi::)?(\w+)", source)
            self.assertEqual([types.get(state, state) for state in states], expected, file)

    def test_draw_sites(self):
        rendering = {file: code for file, code in self.sources.items() if not Path(file).is_absolute()}
        check_sites(rendering, PRODUCER, PRODUCERS)
        check_sites(self.sources, SUBMIT, SUBMISSIONS)

    def test_new_draw_in_an_existing_pass_requires_a_tag(self):
        for pattern, inventory, file, extra in (
            (PRODUCER, PRODUCERS, "passes/SkyboxPass.cpp", "encoder.draw_fullscreen(command);"),
            (SUBMIT, SUBMISSIONS, "rhi/gl/ParticleDraw.cpp", "AttributedGl::Submit(glDrawArrays, x);"),
            (SUBMIT, SUBMISSIONS, "passes/NewPass.h", "glDrawElements(mode, n, type, ptr);"),
        ):
            with self.subTest(file=file):
                source = {path: self.sources[path] for path in inventory}
                source[file] = source.get(file, "") + extra
                with self.assertRaisesRegex(AssertionError, re.escape(file)):
                    check_sites(source, pattern, inventory)

    def test_comment_cannot_replace_a_command_tag(self):
        code = self.sources["rhi/ParticleDraw.h"]
        self.assertEqual(fixed_tags(code)["ParticleDraw"], "particles")
        broken = code.replace("static constexpr HistoryClass", "// static constexpr HistoryClass")
        self.assertNotIn("ParticleDraw", fixed_tags(cpp_mask(broken)))


if __name__ == "__main__":
    unittest.main()
