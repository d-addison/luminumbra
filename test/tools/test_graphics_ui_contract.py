"""Authored backdrop coverage and settings wiring for issue #393; no native runtime."""

from pathlib import Path
import re
import unittest
import xml.etree.ElementTree as ET


ROOT = Path(__file__).resolve().parents[2]


def compact_cpp(path):
    source = path.read_text(encoding="utf-8")
    tokens = re.compile(r'"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'|//[^\n]*|/\*.*?\*/', re.S)
    source = tokens.sub(lambda match: "" if match[0].startswith(("//", "/*"))
                        else match[0], source)
    return re.sub(r"\s+", "", source)


def rules(path):
    text = re.sub(r"/\*.*?\*/", "", path.read_text(encoding="utf-8"), flags=re.S)
    return [
        ([selector.strip() for selector in selectors.split(",")], body)
        for selectors, body in re.findall(r"([^{}]+)\{([^{}]*)\}", text)
    ]


class GraphicsUiContract(unittest.TestCase):
    def test_refinement_presets_reuse_approved_visuals_and_preserve_saved_revisions(self):
        header = compact_cpp(ROOT / "src/luminumbra_common/core/GraphicsPresets.h")
        resolver = compact_cpp(ROOT / "src/luminumbra_common/core/GraphicsPresets.cpp")
        loader = compact_cpp(ROOT / "src/luminumbra_common/core/SystemConfig.cpp")
        self.assertIn("kGraphicsPresetRevision=6;", header)
        self.assertIn("constexprstd::arraykRevision2{kUltraRevision1,kUltraRevision1,"
                      "kUltraRevision1,kUltraRevision1};", resolver)
        self.assertIn("settings.preset_revision==kGraphicsPresetRevision?kRevision6[index]:"
                      "settings.preset_revision==5?kRevision5[index]:"
                      "settings.preset_revision==4?kRevision4[index]:"
                      "settings.preset_revision==2?kRevision2[index]:kRevision1[index]", resolver)
        self.assertIn("autovalues=kRevision1;values[2].terrain_near_refinement=true;"
                      "values[3].terrain_near_refinement=true;returnvalues;", resolver)
        self.assertIn("settings.preset_revision=kGraphicsPresetRevision;", resolver)
        self.assertIn('values.terrain_near_refinement=*enabled;', resolver)
        ordered = ["ResolvedGraphicsresolved{.values=base,",
                   "ApplyGraphicsOverrides(settings.overrides,resolved.values,error)",
                   "ApplyGraphicsOverrides(session_overrides,resolved.values,error)",
                   "result=std::move(resolved);"]
        positions = [resolver.index(fragment) for fragment in ordered]
        self.assertEqual(positions, sorted(positions))
        self.assertIn("settings.preset_revision!=1&&settings.preset_revision!=2&&"
                      "settings.preset_revision!=3&&settings.preset_revision!=4&&"
                      "settings.preset_revision!=5&&"
                      "settings.preset_revision!=kGraphicsPresetRevision", resolver)
        self.assertIn('parsed.preset_revision=graphics["preset_revision"].get<std::uint32_t>();', loader)
        self.assertIn('(graphics["preset_revision"]!=1&&graphics["preset_revision"]!=2&&'
                      'graphics["preset_revision"]!=3&&graphics["preset_revision"]!=4&&'
                      'graphics["preset_revision"]!=5&&'
                      'graphics["preset_revision"]!=kGraphicsPresetRevision)', loader)

    def test_frame_pacing_choices_reach_resolved_graphics_and_persistence(self):
        header = compact_cpp(ROOT / "src/luminumbra_common/core/GraphicsPresets.h")
        resolver = compact_cpp(ROOT / "src/luminumbra_common/core/GraphicsPresets.cpp")
        loader = compact_cpp(ROOT / "src/luminumbra_common/core/SystemConfig.cpp")
        main = compact_cpp(ROOT / "src/luminumbra_client/main_client.cpp")
        self.assertIn("FramePacingframe_pacing{.vsync=true,.frame_cap=0};", header)
        self.assertIn("if(!IsValidFrameCap(frame_pacing.frame_cap)){", resolver)
        self.assertLess(resolver.index("if(!IsValidFrameCap(frame_pacing.frame_cap)){"),
                        resolver.index("result=std::move(resolved);"))
        self.assertIn(".frame_pacing=frame_pacing,", resolver)
        self.assertIn('{"vsync",resolved.frame_pacing.vsync}', loader)
        self.assertIn('{"frame_cap",resolved.frame_pacing.frame_cap}', loader)
        pacing = ("{.vsync=g_systemConfig.user().vsync,"
                  ".frame_cap=g_systemConfig.user().frame_cap}")
        self.assertIn("resolved_graphics,graphics_error," + pacing + ");", main)
        self.assertIn("candidate,graphics_error," + pacing + ")&&", main)
        self.assertIn("display.effective.frame_pacing=" + pacing + ";", main)

    def test_first_launch_does_not_save_after_renderer_apply_failure(self):
        main = compact_cpp(ROOT / "src/luminumbra_client/main_client.cpp")
        self.assertIn("graphics_ready=renderPipeline.apply_graphics(resolved_graphics);", main)
        self.assertIn("if(graphics_ready&&(graphics_first_launch||graphics_detect_requested))"
                      "graphics_state.ScheduleSave(glfwGetTime());", main)

    def test_every_authored_backdrop_has_off_and_half_rules(self):
        # The pause document links both sheets, so a backdrop authored in the
        # theme may take its quality overrides from the page sheet.
        quality = {}
        for name in ("game_theme.rcss", "pages.rcss"):
            for selectors, body in rules(ROOT / "data/ui" / name):
                match = re.search(r"backdrop-filter\s*:\s*([^;]+);", body)
                if match:
                    for selector in selectors:
                        quality[selector] = match[1].strip()
        expected = {"#pause #nav button": 12, "#graphics_reset": 12, ".settings-panel": 22,
                    ".creation-panel": 22, ".folio": 22, ".pause-overlay": 10,
                    ".pause-panel": 10}
        for selector, radius in expected.items():
            self.assertEqual(quality[selector], f"blur({radius}px)")

        def scoped(mode, selector):
            # "#pause x" is scoped by the body id, so its overrides read "body#pause.mode x".
            body_id, _, rest = selector.partition(" ")
            if body_id.startswith("#") and rest:
                return f"body{body_id}.backdrop-{mode} {rest}"
            return f"body.backdrop-{mode} {selector}"

        authored = 0
        for selector, value in quality.items():
            if "backdrop-" in selector or value == "none":
                continue
            with self.subTest(selector=selector):
                radius = re.fullmatch(r"blur\((\d+(?:\.\d+)?)px\)", value)
                self.assertIsNotNone(radius)
                authored += 1
                half = float(radius.group(1)) / 2
                self.assertEqual(quality[scoped("half", selector)], f"blur({half:g}px)")
                self.assertEqual(quality[scoped("off", selector)], "none")
        self.assertFalse(any("backdrop-full" in selector for selector in quality))
        self.assertEqual(authored, len(expected))

    def test_preset_targets_ranges_and_enum_choices(self):
        body = ET.parse(ROOT / "data/ui/settings.rml").getroot()
        controls = {element.get("id"): element for element in body.iter() if element.get("id")}
        self.assertEqual([option.get("value") for option in controls["graphics_preset"]],
                         ["low", "medium", "high", "ultra"])
        numeric = {
            "render_scale": (0.5, 1.0), "grass_density": (0.1, 2.0),
            "grass_fade_start_m": (0.0, 160.0), "grass_fade_end_m": (1.0, 160.0),
            "far_terrain_radius_m": (768.0, 3000.0), "shadow_distance": (50.0, 250.0),
        }
        for key, bounds in numeric.items():
            with self.subTest(key=key):
                element = controls[f"graphics_{key}"]
                self.assertEqual((float(element.get("min")), float(element.get("max"))), bounds)
                self.assertGreater(float(element.get("step")), 0)
                self.assertEqual(element.get("data-key"), key)
        for key, choices in {
            "shadow_resolution": ["1024", "1536", "2048"],
            "bloom_quality": ["0", "1", "2"],
            "volumetric_quality": ["0", "1"], "ui_blur": ["off", "half", "full"],
            "grass_enabled": ["on", "off"], "live_menu_preview": ["on", "off"],
            "lighting": ["low", "high", "ultra-rt"], "look": ["natural", "film", "painterly"],
        }.items():
            self.assertEqual([option.get("value") for option in controls[f"graphics_{key}"]], choices)
        for key in ("graphics_state", "graphics_hardware", "graphics_status", "graphics_reset",
                    "graphics_detect", "graphics_retry_save"):
            self.assertIn(key, controls)

    def test_only_first_launch_or_explicit_action_selects_detection_at_startup(self):
        main = (ROOT / "src/luminumbra_client/main_client.cpp").read_text(encoding="utf-8")
        detection = main.index("g_app.hardwareInfo = Luminumbra::Client::DetectHardwareInfo(window)")
        target_startup = main.index("renderPipeline.startup(", detection)
        startup = main[detection:target_startup]
        self.assertIn('HasCommandLineFlag(argc, argv, "--detect-and-apply-graphics")', startup)
        self.assertIn("g_systemConfig.settings_load_report().needs_first_launch_detection", startup)
        self.assertIn("if (graphics_first_launch || graphics_detect_requested)", startup)

    def test_explicit_saves_share_graphics_and_developer_transaction(self):
        main = (ROOT / "src/luminumbra_client/main_client.cpp").read_text(encoding="utf-8")
        bridge = main.split("sb.Save = [&] {", 1)[1].split("};", 1)[0]
        self.assertEqual(bridge.strip(), "return developerConsole.SavePreferences();")
        host = main.split("developerHost.save = [&] {", 1)[1].split(
            "developerHost.gameplay_help", 1)[0]
        self.assertRegex(host, r"if \(!apply_pending_graphics\(\)\)\s+return false;")
        ordered = [
            "if (!apply_pending_graphics())", "auto& preferences",
            "preferences.widgets[", "preferences.layouts[", "preferences.bindings[",
            "return save_graphics();",
        ]
        positions = [host.index(fragment) for fragment in ordered]
        self.assertEqual(positions, sorted(positions))
        writer = main.split("const auto save_graphics = [&] {", 1)[1].split("};", 1)[0]
        self.assertIn("graphics_state.Saved(saved);", writer)
        self.assertIn("return saved;", writer)
        # Every overlay writer in the client must participate in the shared transaction.
        writers = []
        for path in sorted((ROOT / "src/luminumbra_client").rglob("*.cpp")):
            for line in path.read_text(encoding="utf-8").splitlines():
                if ".SaveUserOverlay(" in line:
                    writers.append(path.name)
        self.assertEqual(writers, ["main_client.cpp"])
        overlays = (ROOT / "src/luminumbra_client/app/DebugOverlays.cpp").read_text(encoding="utf-8")
        settings_save = overlays.split('ImGui::Button("Save settings")', 1)[1].split("}", 1)[0]
        self.assertIn("const bool ok = console.SavePreferences();", settings_save)

    def test_saved_window_settings_reach_the_startup_window(self):
        main = compact_cpp(ROOT / "src/luminumbra_client/main_client.cpp")
        ordered = [
            "g_systemConfig=luminumbra::core::SystemConfig::LoadFromRuntimeRoot(",
            "ResolveStartupDisplay(",
            ".saved_mode=g_systemConfig.user().window_mode,",
            ".saved_resolution=g_systemConfig.user().resolution})",
            "startup_window_mode=display->mode;create_width=display->width;"
            "create_height=display->height;",
            # Equal modes are a no-op, so the created window must be recorded as windowed.
            "g_windowState.mode=WindowMode::Windowed;",
            "window_host.create({.width=create_width,.height=create_height,",
            "ApplyWindowMode(window,g_windowState,startup_window_mode);",
        ]
        positions = [main.index(fragment) for fragment in ordered]
        self.assertEqual(positions, sorted(positions))

    def test_every_graphics_row_has_a_setting_and_a_place_for_its_reason(self):
        document = ET.parse(ROOT / "data/ui/settings.rml").getroot()
        ids = {element.get("id") for element in document.iter()}
        screens = (ROOT / "src/luminumbra_client/app/GameScreens.h").read_text(encoding="utf-8")
        keys = {element.get("data-key") for element in document.iter() if element.get("data-key")}
        self.assertLessEqual({"backend", "upscaler", "ray_tracing", "hdr", "latency",
                              "temporal_aa"}, keys)
        for key in keys:
            self.assertIn(f"graphics_{key}_session", ids)
            self.assertIn(f'"graphics_{key}"', screens)

    def test_host_reports_runtime_limits_and_applies_temporal_aa(self):
        main = compact_cpp(ROOT / "src/luminumbra_client/main_client.cpp")
        bridge = main.split("sb.GetGraphics=[&]{", 1)[1].split("sb.EditGraphics=", 1)[0]
        self.assertIn("if(renderPipeline.volumetric_quality()<"
                      "display.effective.values.volumetric_quality)", bridge)
        self.assertIn('display.rows["volumetric_quality"].reason=', bridge)
        self.assertIn("FarWorldSettingMessage(renderPipeline.far_world_reporting_state()"
                      ".selection);!message.empty())"
                      'display.rows["far_terrain_radius_m"].reason=message;', bridge)
        self.assertIn("sb.FramePacingOverridden=[&]{return", main)
        apply = main.split("constautoapply_pending_graphics=[&]{", 1)[1].split("};", 1)[0]
        self.assertIn("renderPipeline.set_taau_enabled(resolved_graphics.values.taau);", main)
        self.assertIn("ResolveForApply(graphics_capabilities(),", apply)

    def test_live_menu_background_setting_controls_the_menu_world(self):
        main = compact_cpp(ROOT / "src/luminumbra_client/main_client.cpp")
        menu = compact_cpp(ROOT / "src/luminumbra_client/app/MenuScreens.cpp")
        # Startup and every later apply.
        self.assertEqual(main.count("g_app.menu.live_background="
                                    "resolved_graphics.values.live_menu_preview;"), 2)
        self.assertIn("constboolwant_backdrop=offer_backdrop&&g_app.menu.live_background;", main)
        self.assertIn('g_app.menu.live_background_skipped)display.rows["live_menu_preview"]'
                      ".reason=", main)
        self.assertIn("constboolscenic=!previewActive&&app.menu.live_background&&", menu)

    def test_saved_lighting_and_look_reach_the_renderer(self):
        main = compact_cpp(ROOT / "src/luminumbra_client/main_client.cpp")
        choices = main.split("constautoapply_lighting_choices=", 1)[1].split("};", 1)[0]
        self.assertIn("if(!lighting_from_command_line)lighting_settings.preset=", choices)
        self.assertIn("if(!look_from_command_line)look_follower.set_model(", choices)
        # Startup and every later apply.
        self.assertEqual(main.count(
            "apply_lighting_choices(graphics_state.Settings().features);"), 2)
        self.assertIn("LightingSettingMessage(renderPipeline.resolve_lighting().report.tier);"
                      '!message.empty())display.rows["lighting"].reason=message;', main)
        for row in ("lighting", "look"):
            self.assertIn(f'display.rows["{row}"]={{.locked=true,', main)

    def test_the_look_follows_the_player(self):
        main = compact_cpp(ROOT / "src/luminumbra_client/main_client.cpp")
        frame = main.split("renderPipeline.set_look(look_follower.update({.biome=", 1)[1]
        frame = frame.split("deltaTime));", 1)[0]
        for part in ("border.primary", "border.neighbor", "border.neighbor_weight",
                     '"underwater"', '"underground"', ".x=at.x", ".z=at.z"):
            self.assertIn(part, frame)

    def test_a_shadow_distance_change_refits_every_cascade(self):
        shadow = compact_cpp(ROOT / "src/luminumbra_client/rendering/passes/ShadowPass.h")
        self.assertIn("if(splits!=m_cascade_splits)m_schedule.invalidate();", shadow)


if __name__ == "__main__":
    unittest.main()
